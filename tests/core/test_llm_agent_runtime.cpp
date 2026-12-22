// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/project/ProjectSpace.h"
#include <QJsonDocument>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QtTest>
#include <algorithm>

#include "sentinel/core/agent/LlmAgentRuntime.h"
#include "sentinel/core/agent/NullAgentRuntime.h"
#include "sentinel/core/chat/IChatHistoryStore.h"
#include "sentinel/core/model/ModelLibrary.h"
#include "sentinel/core/runtime/BuiltInToolProvider.h"
#include "sentinel/core/runtime/IToolHandler.h"
#include "sentinel/core/runtime/InMemoryToolRegistry.h"
#include "sentinel/core/runtime/ToolOutputTruncator.h"
#include "sentinel/core/security/ExternalDirectoryGate.h"
#include "sentinel/core/security/PathGuard.h"

using namespace sentinel::core;

namespace {

class FakeChatProvider final : public IChatProvider {
public:
    QString name() const override {
        return QStringLiteral("FakeChatProvider");
    }
    bool supportsStreaming() const override {
        return bounded;
    }
    bool supportsBoundedStreaming() const override {
        return bounded;
    }
    ChatProviderReply sendMessageStreaming(const QString& message,
                                           const std::function<void(const QString&)>&,
                                           const std::shared_ptr<std::atomic_bool>&,
                                           const ChatRequestOptions& options) override {
        return sendRequest(message, options);
    }
    ChatProviderStatus status() const override {
        return ChatProviderStatus::Ready;
    }

    ChatProviderReply sendMessage(const QString& message) override {
        prompts.append(message);
        if (failNext) {
            failNext = false;
            return {false, {}, QStringLiteral("provider offline")};
        }
        return {true, scriptedReply, {}};
    }

    ChatProviderReply sendRequest(const QString& message,
                                  const ChatRequestOptions& options) override {
        prompts.append(message);
        requestOptions.append(options);
        if (onRequest)
            onRequest(options);
        if (!options.structuredOutput && !options.nativeToolCalling) {
            if (!scriptedPlainResults.isEmpty())
                return scriptedPlainResults.takeFirst();
            if (failNext) {
                failNext = false;
                return {false, {}, QStringLiteral("provider offline")};
            }
            if (!scriptedPlainReplies.isEmpty())
                return {true, scriptedPlainReplies.takeFirst(), {}};
            return {true, scriptedReply, {}};
        }
        if (scriptedRequests.isEmpty())
            return {false, {}, QStringLiteral("missing scripted request")};
        return scriptedRequests.takeFirst();
    }

    QStringList prompts;
    QString scriptedReply;
    QStringList scriptedPlainReplies;
    QList<ChatProviderReply> scriptedPlainResults;
    QList<ChatProviderReply> scriptedRequests;
    QList<ChatRequestOptions> requestOptions;
    bool failNext = false;
    bool bounded = false;
    bool structuredConversation = false;
    bool supportsStructuredConversation() const override {
        return structuredConversation;
    }
    std::function<void(const ChatRequestOptions&)> onRequest;
};

// A shared history holding another conversation's messages.
class OtherConversationsStore final : public IChatHistoryStore {
public:
    QList<ChatMessage> loadMessages() const override {
        return messages;
    }
    QList<ChatMessage> recentMessages(int) const override {
        return messages;
    }
    QList<ChatMessage> searchMessages(const QString&, int, int) const override {
        return messages;
    }
    void appendMessage(const ChatMessage& message) override {
        messages.append(message);
    }
    void clear() override {
        messages.clear();
    }
    QList<ChatMessage> messages;
};

AgentStepRecord sampleRecord() {
    AgentStepRecord record;
    record.index = 1;
    record.thought = QStringLiteral("first step");
    record.toolId = QStringLiteral("run-command");
    record.toolName = QStringLiteral("Run Command");
    record.statusText = QStringLiteral("Succeeded");
    record.observation = QStringLiteral("hello-from-step");
    return record;
}

} // namespace

class LlmAgentRuntimeTest final : public QObject {
    Q_OBJECT

private slots:

    void defaultProviderCannotIgnoreParentBudget() {
        class LegacyProvider final : public IChatProvider {
        public:
            int calls = 0;
            QString name() const override {
                return "fixture";
            }
            ChatProviderStatus status() const override {
                return ChatProviderStatus::Ready;
            }
            ChatProviderReply sendMessage(const QString&) override {
                ++calls;
                return {true, "unsafe", {}};
            }
        } provider;
        qint64 now = 0;
        ChatRequestOptions options;
        options.operationDeadline = std::make_shared<OperationDeadline>(10, [&] { return now; });
        QCOMPARE(provider.sendRequest("fixture", options).category,
                 ChatProviderErrorCategory::CapabilityUnsupported);
        now = 10;
        QCOMPARE(provider.sendRequest("fixture", options).category,
                 ChatProviderErrorCategory::Timeout);
        QCOMPARE(provider.calls, 0);
    }

    void cancellationWhileWaitingForSerializedProvider() {
        auto provider = std::make_shared<FakeChatProvider>();
        provider->scriptedReply = R"({"action":"final","grounding":"context","answer":"hello"})";
        LlmAgentRuntime root({}, provider.get());
        root.bindModel({"cloud-api", "fixture"}, provider);
        auto first = root.forkForSubagent({});
        auto waiting = root.forkForSubagent({});
        auto token = std::make_shared<std::atomic_bool>(false);
        waiting->setStreamObserver({}, token);
        waiting->setOperationClockForTesting([] { return 0; });
        bool observed = false;
        provider->onRequest = [&](const auto&) {
            QTimer::singleShot(0, [token] { token->store(true); });
            QElapsedTimer elapsed;
            elapsed.start();
            const auto rejected = waiting->nextStep("Explain", {});
            QVERIFY(elapsed.elapsed() < 1000);
            QVERIFY(rejected.providerFailure);
            QCOMPARE(rejected.providerFailure->category, ChatProviderErrorCategory::Cancelled);
            observed = true;
        };
        const auto accepted = first->nextStep("Explain", {});
        QVERIFY(observed);
        QCOMPARE(accepted.kind, AgentStepDecision::Kind::FinalAnswer);
        QCOMPARE(provider->requestOptions.size(), 1);
    }

    void parentDeadlineFencesPlannerChildren_data() {
        QTest::addColumn<QString>("scenario");
        for (const auto* name : {"repair-remaining", "repair-expired", "late-success",
                                 "backoff-expired", "cancelled", "local-long"})
            QTest::newRow(name) << QString(name);
    }
    void parentDeadlineFencesPlannerChildren() {
        QFETCH(QString, scenario);
        qint64 now = 0;
        auto token = std::make_shared<std::atomic_bool>(scenario == "cancelled");
        auto provider = std::make_shared<FakeChatProvider>();
        const QString valid = R"({"action":"final","grounding":"context","answer":"hello"})";
        provider->scriptedPlainReplies = {scenario == "late-success" ? valid : "invalid", valid};
        if (scenario == "backoff-expired") {
            ChatProviderReply failed;
            failed.category = ChatProviderErrorCategory::ProviderUnavailable;
            failed.httpStatus = 503;
            provider->scriptedPlainResults = {failed};
        }
        provider->onRequest = [&](const auto&) {
            if (provider->requestOptions.size() == 1) {
                now = scenario == "repair-remaining"  ? 119000
                      : scenario == "local-long"      ? 900000
                      : scenario == "backoff-expired" ? 119999
                                                      : 120000;
                if (scenario == "backoff-expired")
                    QTimer::singleShot(0, [&] { now = 120000; });
            }
        };
        LlmAgentRuntime runtime({}, provider.get());
        runtime.bindModel({scenario == "local-long" ? "lm-studio" : "cloud-api", "fixture"},
                          provider);
        runtime.setOperationClockForTesting([&] { return now; });
        runtime.setStreamObserver({}, token);
        const auto decision = runtime.nextStep("Explain a fictional scenario", {});
        const bool success = scenario == "repair-remaining" || scenario == "local-long";
        QCOMPARE(provider->requestOptions.size(), scenario == "cancelled" ? 0 : success ? 2 : 1);
        if (success) {
            QCOMPARE(decision.kind, AgentStepDecision::Kind::FinalAnswer);
            QCOMPARE(provider->requestOptions.last().deadlineMs,
                     scenario == "local-long" ? 0 : 1000);
        } else {
            QCOMPARE(decision.kind, AgentStepDecision::Kind::GiveUp);
            QVERIFY(decision.providerFailure);
            QCOMPARE(decision.providerFailure->category, scenario == "cancelled"
                                                             ? ChatProviderErrorCategory::Cancelled
                                                             : ChatProviderErrorCategory::Timeout);
        }
    }
    void monotonicOperationBudgetBoundaries() {
        qint64 now = 10;
        OperationDeadline parent(100, [&] { return now; });
        QCOMPARE(parent.remainingMs(), 100);
        now = 109;
        QCOMPARE(parent.childTimeoutMs(80), 1);
        QVERIFY(!parent.expired());
        now = 110;
        QVERIFY(parent.expired());
        QCOMPARE(parent.childTimeoutMs(100), 0);
        now = 111;
        QVERIFY(parent.expired());
        OperationDeadline local(0, [&] { return now; });
        now += 10000000;
        QVERIFY(!local.expired());
        QCOMPARE(local.childTimeoutMs(0), 0);
        QCOMPARE(local.childTimeoutMs(42000), 42000);
    }
    void emptyVerifiedFinalReachesEvidenceGate_data() {
        QTest::addColumn<QString>("providerId");
        for (const auto& id : {"ollama", "lm-studio", "llama-cpp-server"})
            QTest::newRow(id) << QString(id);
    }
    void emptyVerifiedFinalReachesEvidenceGate() {
        QFETCH(QString, providerId);
        auto provider = std::make_shared<FakeChatProvider>();
        provider->scriptedReply =
            R"({"action":"final","grounding":"verified","answer":"","claims":[]})";
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.providerId = providerId;
        binding.capabilities.contextWindow = 32768;
        runtime.bindModel(binding, provider);
        ObservationIntent intent;
        intent.requirements = {{ObservationDomain::FileSystem, "/fixture/result.txt",
                                EvidenceFreshness::TurnScoped, ObservationPurpose::Operate}};
        runtime.setObservationIntent(intent);
        EvidenceRecord operation;
        operation.toolId = "write-file";
        operation.resource = "/fixture/result.txt";
        operation.domain = ObservationDomain::FileSystem;
        operation.scope = EvidenceScope::Operation;
        operation.outcome = EvidenceOutcome::Verified;
        operation.toolCallId = "write";
        operation.stepIndex = 1;
        runtime.setEvidence({operation});
        const auto final = runtime.nextStep("Create fixture result", {sampleRecord()});
        QCOMPARE(final.kind, AgentStepDecision::Kind::FinalAnswer);
        QVERIFY(!final.answer.trimmed().isEmpty());
        QCOMPARE(final.grounding, GroundingMode::Verified);
        QCOMPARE(provider->prompts.size(), 1);
        // This is only a final proposal. AgentLoop must still reject its receipt-only evidence.
    }
    // Providers without native tool calls (Ollama) use the JSON-plan path; it carries the
    // same Sentinel contract as the model-led path, never its own identity sentence.
    void jsonPlanPathCarriesTheSentinelContract() {
        auto provider = std::make_shared<FakeChatProvider>();
        provider->scriptedReply =
            "{\"action\":\"final\",\"grounding\":\"context\",\"answer\":\"Merhaba\"}";
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.providerId = QStringLiteral("ollama");
        binding.modelId = QStringLiteral("qwen3:4b");
        binding.capabilities.contextWindow = 32768;
        runtime.bindModel(binding, provider);
        QVERIFY(!runtime.modelLed());
        runtime.setObservationIntent({});
        QCOMPARE(runtime.nextStep(QStringLiteral("Sen kimsin, bugün ne yapıyoruz?"), {}).kind,
                 AgentStepDecision::Kind::FinalAnswer);
        QVERIFY(!provider->prompts.isEmpty());
        const auto prompt = provider->prompts.first();
        QVERIFY(prompt.startsWith(
            QStringLiteral("You are Sentinel, the user's private assistant in Ro-ASD")));
        QVERIFY(prompt.contains(QStringLiteral("\"qwen3:4b\"")));
        QVERIFY(prompt.contains(QStringLiteral("language is Turkish")));
        QVERIFY(prompt.contains(QStringLiteral("Return exactly one JSON decision")));
        QVERIFY(!prompt.contains(QStringLiteral("conversational assistant with optional tools")));
    }

    void localPlanningHasNoDeadlineAndKeepsCancellationAndBudget() {
        for (const auto& id : {"lm-studio", "ollama", "llama-cpp-server", "openai-compatible-local",
                               "cloud-api", "unknown"}) {
            auto provider = std::make_shared<FakeChatProvider>();
            provider->bounded = true;
            provider->scriptedReply =
                "{\"action\":\"final\",\"grounding\":\"context\",\"answer\":\"hello\"}";
            LlmAgentRuntime runtime({}, provider.get());
            ModelBinding binding;
            binding.providerId = id;
            binding.modelId = "fixture";
            binding.capabilities.streaming = CapabilitySupport::Supported;
            runtime.bindModel(binding, provider);
            runtime.setObservationIntent({});
            auto token = std::make_shared<std::atomic_bool>(false);
            runtime.setStreamObserver([](const QString&) {}, token);
            const auto result = runtime.nextStep("hello", {});
            QCOMPARE(result.kind, AgentStepDecision::Kind::FinalAnswer);
            const auto options = provider->requestOptions.first();
            const bool remote = QString(id) == "cloud-api" || QString(id) == "unknown";
            QVERIFY(remote ? options.deadlineMs > 0 && options.deadlineMs <= 120000
                           : options.deadlineMs == 0);
            QCOMPARE(options.requireBoundedStreaming, remote);
            QCOMPARE(options.cancellationToken, token);
            QVERIFY(options.maxOutputTokens > 0 && options.maxOutputTokens <= 2048);
        }
    }
    void truncatedPlannerAnswerGetsOneBudgetAdmittedRetry() {
        for (bool recover : {false, true}) {
            FakeChatProvider provider;
            ChatProviderReply truncated;
            truncated.category = ChatProviderErrorCategory::RequestRejected;
            truncated.httpStatus = 200;
            truncated.diagnostics.insert("output_limit_reached", true);
            ChatProviderReply success{
                true, "{\"action\":\"final\",\"grounding\":\"context\",\"answer\":\"hello\"}", {}};
            provider.scriptedPlainResults = {truncated, recover ? success : truncated};
            LlmAgentRuntime runtime({}, &provider);
            runtime.setObservationIntent({});
            const auto result = runtime.nextStep("hello", {});
            QCOMPARE(provider.requestOptions.size(), 2);
            QCOMPARE(provider.requestOptions.first().maxOutputTokens, 2048);
            QCOMPARE(provider.requestOptions.last().maxOutputTokens, 4096);
            QCOMPARE(result.kind, recover ? AgentStepDecision::Kind::FinalAnswer
                                          : AgentStepDecision::Kind::GiveUp);
        }
    }
    void outputLimitDoesNotRetryPastModelCap() {
        auto provider = std::make_shared<FakeChatProvider>();
        ChatProviderReply truncated;
        truncated.category = ChatProviderErrorCategory::RequestRejected;
        truncated.httpStatus = 200;
        truncated.diagnostics.insert("output_limit_reached", true);
        provider->scriptedPlainResults = {truncated};
        LlmAgentRuntime runtime({}, provider.get());
        ModelBinding binding;
        binding.providerId = "fixture";
        binding.modelId = "capped";
        binding.capabilities.maxOutputTokens = 2048;
        runtime.bindModel(binding, provider);
        runtime.setObservationIntent({});
        const auto result = runtime.nextStep("hello", {});
        QCOMPARE(result.kind, AgentStepDecision::Kind::GiveUp);
        QCOMPARE(provider->requestOptions.size(), 1);
    }
    void emptyCloudPlannerAnswerGetsOnlyOneBoundedRepair() {
        for (bool recover : {false, true}) {
            FakeChatProvider provider;
            ChatProviderReply empty;
            empty.category = ChatProviderErrorCategory::MalformedResponse;
            empty.httpStatus = 200;
            empty.diagnostics.insert("empty_visible_content", true);
            empty.errorMessage = "No visible content";
            ChatProviderReply success{
                true, "{\"action\":\"final\",\"grounding\":\"context\",\"answer\":\"hello\"}", {}};
            provider.scriptedPlainResults = {empty, recover ? success : empty};
            LlmAgentRuntime runtime({}, &provider);
            runtime.setObservationIntent({});
            const auto result = runtime.nextStep("hello", {});
            QCOMPARE(provider.prompts.size(), 2);
            if (recover)
                QVERIFY2(result.kind == AgentStepDecision::Kind::FinalAnswer,
                         qPrintable(result.reason));
            QCOMPARE(result.kind, recover ? AgentStepDecision::Kind::FinalAnswer
                                          : AgentStepDecision::Kind::GiveUp);
            QVERIFY(provider.prompts.last().contains("no visible answer"));
            QVERIFY(provider.prompts.first().contains("knownDirectories"));
            QVERIFY(provider.prompts.first().contains("exact required ID"));
            QVERIFY(provider.prompts.first().contains("\"assertion\":true"));
            QVERIFY(provider.prompts.first().contains("Copy every required ID"));
            QVERIFY(provider.requestOptions.last().deadlineMs > 0);
            QVERIFY(provider.requestOptions.last().maxOutputTokens <= 2048);
        }
    }
    void emptyStreamingPlannerAnswerRepairsThroughBoundedPlainRequest() {
        auto provider = std::make_shared<FakeChatProvider>();
        provider->bounded = true;
        ChatProviderReply empty;
        empty.category = ChatProviderErrorCategory::MalformedResponse;
        empty.httpStatus = 200;
        empty.diagnostics.insert("empty_visible_content", true);
        ChatProviderReply success{
            true, "{\"action\":\"final\",\"grounding\":\"context\",\"answer\":\"hello\"}", {}};
        provider->scriptedPlainResults = {empty, success};
        LlmAgentRuntime runtime({}, provider.get());
        ModelBinding binding;
        binding.providerId = "fixture";
        binding.modelId = "fixed";
        binding.capabilities.streaming = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        runtime.setObservationIntent({});
        runtime.setStreamObserver([](const QString&) {});
        const auto result = runtime.nextStep("hello", {});
        QVERIFY2(result.kind == AgentStepDecision::Kind::FinalAnswer, qPrintable(result.reason));
        QCOMPARE(provider->requestOptions.size(), 2);
        QVERIFY(provider->requestOptions.first().requireBoundedStreaming);
        QVERIFY(!provider->requestOptions.last().requireBoundedStreaming);
        QVERIFY(provider->requestOptions.last().deadlineMs > 0 &&
                provider->requestOptions.last().deadlineMs <= 120000);
        QVERIFY(provider->requestOptions.last().maxOutputTokens <= 2048);
    }
    void budgetRefusesBeforeProviderAndNeverReturnsSuccess() {
        auto provider = std::make_shared<FakeChatProvider>();
        provider->scriptedReply =
            "{\"action\":\"final\",\"grounding\":\"context\",\"answer\":\"Successful answer\"}";
        LlmAgentRuntime runtime({}, provider.get());
        ModelBinding binding;
        binding.providerId = "fixture";
        binding.modelId = "small";
        binding.capabilities.contextWindow = 1024;
        binding.capabilities.provenance.contextWindow = ModelMetadataSource::RuntimeReported;
        runtime.bindModel(binding, provider);
        const auto result = runtime.nextStep("Do the task", {});
        QCOMPARE(result.kind, AgentStepDecision::Kind::GiveUp);
        QVERIFY(result.reason.startsWith("Context budget refused"));
        QVERIFY(provider->prompts.isEmpty());
        QCOMPARE(runtime.modelBinding().modelId, QString("small"));
    }
    void oversizedNativeObservationStopsBeforeFinalDispatch() {
        auto provider = std::make_shared<FakeChatProvider>();
        ChatProviderReply call;
        call.success = true;
        call.toolCalls = {{"call-1", "read-file", {{"path", "example"}}, {}}};
        provider->scriptedRequests = {call};
        ToolDescriptor tool;
        tool.id = "read-file";
        LlmAgentRuntime runtime({tool}, provider.get());
        ModelBinding binding;
        binding.providerId = "fixture";
        binding.modelId = "fixed";
        binding.capabilities.contextWindow = 8192;
        binding.capabilities.provenance.contextWindow = ModelMetadataSource::RuntimeReported;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        QCOMPARE(runtime.nextStep("Read example", {}).kind, AgentStepDecision::Kind::ToolCall);
        auto observation = sampleRecord();
        observation.toolId = "read-file";
        observation.observation = QString(50000, 'x') + "NECESSARY_FAILURE_EVIDENCE";
        const auto result = runtime.nextStep("Read example", {observation});
        QCOMPARE(result.kind, AgentStepDecision::Kind::GiveUp);
        QCOMPARE(provider->prompts.size(), 1);
        QCOMPARE(runtime.budgetDiagnostics().value("status").toInt(),
                 static_cast<int>(ContextBudgetStatus::InsufficientCapacity));
    }
    void skippedNativeCallNeverReusesOldHistory_data() {
        QTest::addColumn<bool>("feedback");
        QTest::newRow("loop-skip-repair") << true;
        QTest::newRow("missing-result-fails-closed") << false;
    }
    void skippedNativeCallNeverReusesOldHistory() {
        QFETCH(bool, feedback);
        auto provider = std::make_shared<FakeChatProvider>();
        ChatProviderReply call;
        call.success = true;
        call.toolCalls.append({"new-call", "read-file", QJsonObject{{"path", "calc.py"}}, {}});
        ChatProviderReply final;
        final.success = true;
        final.message =
            R"({"action":"final","grounding":"verified","claims":[],"answer":"No new observation was executed."})";
        provider->scriptedRequests = {call, final};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 131072;
        binding.capabilities.provenance.contextWindow = ModelMetadataSource::ProgrammaticMetadata;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        auto old = sampleRecord();
        old.toolId = "read-file";
        old.observation = "OLDER_OBSERVATION_SHOULD_NOT_BE_REBOUND";
        QCOMPARE(runtime.nextStep("Read calc.py", {old}).kind, AgentStepDecision::Kind::ToolCall);
        if (feedback)
            runtime.setPlannerFeedback(
                "Repeated read was not executed. Choose missing verification or final.");
        const auto decision = runtime.nextStep("Read calc.py", {old});
        if (feedback) {
            QCOMPARE(provider->requestOptions.size(), 2);
            QVERIFY(provider->requestOptions.last().priorToolCalls.isEmpty());
            QVERIFY(provider->requestOptions.last().toolResults.isEmpty());
            QCOMPARE(decision.kind, AgentStepDecision::Kind::FinalAnswer);
        } else {
            QCOMPARE(provider->requestOptions.size(), 1);
            QCOMPARE(decision.kind, AgentStepDecision::Kind::GiveUp);
            QVERIFY(decision.reason.contains("missing"));
        }
    }
    void mismatchedNativeResultFailsClosed() {
        auto provider = std::make_shared<FakeChatProvider>();
        ChatProviderReply call;
        call.success = true;
        call.toolCalls.append({"read-call", "read-file", QJsonObject{{"path", "calc.py"}}, {}});
        provider->scriptedRequests = {call};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 131072;
        binding.capabilities.provenance.contextWindow = ModelMetadataSource::ProgrammaticMetadata;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        QCOMPARE(runtime.nextStep("Read calc.py", {}).kind, AgentStepDecision::Kind::ToolCall);
        auto wrong = sampleRecord();
        wrong.toolId = "git-diff";
        const auto rejected = runtime.nextStep("Read calc.py", {wrong});
        QCOMPARE(rejected.kind, AgentStepDecision::Kind::GiveUp);
        QVERIFY(rejected.reason.contains("does not match"));
        QCOMPARE(provider->requestOptions.size(), 1);
    }

    void pendingVerificationIsExplicitAndDisappearsAfterObservation() {
        FakeChatProvider provider;
        provider.scriptedReply = R"({"action":"giveup","reason":"fixture stop"})";
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), &provider);
        ObservationIntent intent;
        intent.requirements = {{ObservationDomain::FileSystem, "/fixture/calc.py",
                                EvidenceFreshness::TurnScoped, ObservationPurpose::Operate},
                               {ObservationDomain::FileSystem, "/fixture/test_calc.py"},
                               {ObservationDomain::Workspace, "/fixture"}};
        intent.requirements[1].toolId = "read-file";
        intent.requirements[2].toolId = "git-diff";
        runtime.setObservationIntent(intent);
        runtime.setEvidence({});
        runtime.nextStep("Fix calc.py, run the test and inspect git-diff", {});
        auto pending = provider.prompts.last().section("REMAINING REQUIRED OBSERVATIONS", 1);
        QVERIFY(pending.contains("/fixture/test_calc.py"));
        QVERIFY(pending.contains("git-diff"));
        EvidenceRecord read;
        read.domain = ObservationDomain::FileSystem;
        read.resource = "/fixture/test_calc.py";
        read.scope = EvidenceScope::ExactResource;
        read.outcome = EvidenceOutcome::Verified;
        read.toolId = "read-file";
        runtime.setEvidence({read});
        runtime.nextStep("Fix calc.py, run the test and inspect git-diff", {});
        pending = provider.prompts.last().section("REMAINING REQUIRED OBSERVATIONS", 1);
        QVERIFY(!pending.contains("/fixture/test_calc.py"));
        QVERIFY(pending.contains("git-diff"));
        EvidenceRecord diff = read;
        diff.domain = ObservationDomain::Workspace;
        diff.resource = "/fixture";
        diff.toolId = "git-diff";
        runtime.setEvidence({read, diff});
        runtime.nextStep("Fix calc.py, run the test and inspect git-diff", {});
        QVERIFY(!provider.prompts.last().contains("REMAINING REQUIRED OBSERVATIONS"));
    }

    void pendingOperateActionIsNamedAndDisappearsAfterMutation() {
        FakeChatProvider provider;
        provider.scriptedReply = R"({"action":"giveup","reason":"fixture stop"})";
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), &provider);
        ObservationIntent intent;
        intent.requirements = {{ObservationDomain::FileSystem, "/fixture/notes.txt",
                                EvidenceFreshness::TurnScoped, ObservationPurpose::Operate}};
        runtime.setObservationIntent(intent);
        runtime.setEvidence({});
        runtime.nextStep("Create notes.txt with a greeting", {});
        const auto pending =
            provider.prompts.last().section("REQUIRED ACTIONS NOT YET PERFORMED", 1);
        QVERIFY(pending.contains("/fixture/notes.txt"));
        QVERIFY(pending.contains("write-file"));
        EvidenceRecord write;
        write.domain = ObservationDomain::FileSystem;
        write.resource = "/fixture/notes.txt";
        write.scope = EvidenceScope::Operation;
        write.outcome = EvidenceOutcome::Verified;
        write.toolId = "write-file";
        runtime.setEvidence({write});
        runtime.nextStep("Create notes.txt with a greeting", {});
        QVERIFY(!provider.prompts.last().contains("REQUIRED ACTIONS NOT YET PERFORMED"));
    }

    void focusesLocalCodingToolsWithoutExpandingProfile() {
        FakeChatProvider provider;
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), &provider);
        ObservationIntent intent;
        intent.requirements.append({ObservationDomain::FileSystem, QStringLiteral("fixture.cpp")});
        runtime.setObservationIntent(intent);
        const auto ids = [&] {
            QStringList result;
            for (const auto& tool : runtime.availableTools())
                result.append(tool.id);
            return result;
        };
        QVERIFY(ids().contains(QStringLiteral("system-info")));
        QVERIFY(ids().contains(QStringLiteral("read-file")));
        QVERIFY(ids().contains(QStringLiteral("git-diff")));
        QVERIFY(!ids().contains(QStringLiteral("write-file")));
        QVERIFY(!ids().contains(QStringLiteral("run-command")));
        QVERIFY(!ids().contains(QStringLiteral("web-search")));
        intent.requirements.first().purpose = ObservationPurpose::Operate;
        runtime.setObservationIntent(intent);
        QVERIFY(ids().contains(QStringLiteral("system-info")));
        QVERIFY(ids().contains(QStringLiteral("edit-file")));
        QVERIFY(ids().contains(QStringLiteral("run-command")));
        QVERIFY(ids().contains(QStringLiteral("todo-write")));
        QVERIFY(!ids().contains(QStringLiteral("voice-speak")));
        intent.requirements.append(
            {ObservationDomain::Network, QStringLiteral("https://example.test")});
        runtime.setObservationIntent(intent);
        QVERIFY(ids().contains(QStringLiteral("web-search")));
        runtime.setAllowedToolIds({QStringLiteral("read-file")});
        QCOMPARE(ids(), QStringList{QStringLiteral("read-file")});
    }
    void nativeRequestHonorsPerRequestDeadline_data() {
        QTest::addColumn<int>("requestedBudget");
        QTest::addColumn<int>("modelLimit");
        QTest::addColumn<int>("expectedBudget");
        QTest::newRow("unknown-small") << 128 << 0 << 128;
        QTest::newRow("unknown-reasoning-budget") << 2048 << 0 << 2048;
        QTest::newRow("known-model-cap") << 2048 << 512 << 512;
    }
    void nativeRequestHonorsPerRequestDeadline() {
        QFETCH(int, requestedBudget);
        QFETCH(int, modelLimit);
        QFETCH(int, expectedBudget);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        QList<QTcpSocket*> sockets;
        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto* socket = server.nextPendingConnection();
            sockets.append(socket); // Accept and deliberately never respond.
        });
        ModelService service;
        service.setLmStudioEndpoint(QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()));
        ModelBinding binding;
        binding.providerId = "lm-studio";
        binding.modelId = "fixture";
        binding.capabilities.contextWindow = 131072;
        binding.capabilities.provenance.contextWindow = ModelMetadataSource::ProgrammaticMetadata;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        binding.capabilities.contextWindow = 8192;
        if (modelLimit > 0)
            binding.capabilities.maxOutputTokens = modelLimit;
        auto provider = service.constructProvider(binding);
        ChatRequestOptions options;
        options.nativeToolCalling = true;
        options.deadlineMs = 100;
        options.maxOutputTokens = requestedBudget;
        QElapsedTimer timer;
        timer.start();
        const auto reply = provider->sendRequest("Synthetic stall", options);
        QVERIFY(!reply.success);
        QCOMPARE(reply.category, ChatProviderErrorCategory::Timeout);
        QCOMPARE(reply.attempts, 1);
        QVERIFY(timer.elapsed() < 2000);
        QCOMPARE(reply.diagnostics.value("requested_output_tokens").toInt(), expectedBudget);
        QCOMPARE(sockets.size(), 1);
    }

    void nativeOutputLimitIsNotAnEmptyResponse() {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto* socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::readyRead, socket, [socket] {
                socket->readAll();
                const QByteArray body =
                    R"({"model":"fixture","choices":[{"finish_reason":"length","message":{"content":"","reasoning_content":"PRIVATE_REASONING","tool_calls":[]}}],"usage":{"prompt_tokens":123,"completion_tokens":1024,"completion_tokens_details":{"reasoning_tokens":1024}}})";
                socket->write(
                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                    QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
                socket->disconnectFromHost();
            });
        });
        ModelService service;
        service.setLmStudioEndpoint(QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()));
        ModelBinding binding;
        binding.providerId = QStringLiteral("lm-studio");
        binding.modelId = QStringLiteral("fixture");
        binding.capabilities.contextWindow = 131072;
        binding.capabilities.provenance.contextWindow = ModelMetadataSource::ProgrammaticMetadata;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        binding.capabilities.contextWindow = 8192;
        auto provider = service.constructProvider(binding);
        QVERIFY(provider);
        ChatRequestOptions options;
        options.nativeToolCalling = true;
        const auto reply = provider->sendRequest(QStringLiteral("PRIVATE_PROMPT"), options);
        QVERIFY(!reply.success);
        QCOMPARE(reply.category, ChatProviderErrorCategory::RequestRejected);
        QVERIFY(reply.errorMessage.contains(QStringLiteral("output budget")));
        QVERIFY(!reply.errorMessage.contains(QStringLiteral("PRIVATE_REASONING")));
        QVERIFY(reply.toolCalls.isEmpty());
        QCOMPARE(reply.diagnostics.value(QStringLiteral("finish_reason")).toString(),
                 QStringLiteral("length"));
        QCOMPARE(reply.diagnostics.value(QStringLiteral("completion_tokens")).toInt(), 1024);
        QCOMPARE(reply.diagnostics.value(QStringLiteral("reasoning_tokens")).toInt(), 1024);
    }
    void nativeDiagnostics_data() {
        QTest::addColumn<QByteArray>("body");
        QTest::addColumn<int>("httpStatus");
        QTest::addColumn<QString>("outcome");
        QTest::addColumn<bool>("success");
        QTest::newRow("content-usage")
            << QByteArray(
                   R"({"choices":[{"finish_reason":"stop","message":{"content":"answer","reasoning_content":"PRIVATE_REASONING"}}],"usage":{"prompt_tokens":12,"completion_tokens":3,"total_tokens":15,"private_field":"PRIVATE_SECRET"}})")
            << 200 << QStringLiteral("content") << true;
        QTest::newRow("empty-without-usage")
            << QByteArray(
                   R"({"choices":[{"finish_reason":"stop","message":{"content":"","reasoning_content":"PRIVATE_REASONING"}}]})")
            << 200 << QStringLiteral("empty_response") << false;
        QTest::newRow("malformed-tool")
            << QByteArray(
                   R"({"choices":[{"finish_reason":"tool_calls","message":{"tool_calls":[{"id":"x","function":{"name":"read-file","arguments":"invalid"}}]}}]})")
            << 200 << QStringLiteral("response_format_failure") << false;
        QTest::newRow("length-with-call")
            << QByteArray(
                   R"({"choices":[{"finish_reason":"length","message":{"tool_calls":[{"id":"x","function":{"name":"read-file","arguments":"{}"}}]}}]})")
            << 200 << QStringLiteral("output_limit") << false;
        QTest::newRow("context-http400")
            << QByteArray(R"({"error":{"message":"Context size has been exceeded."}})") << 400
            << QStringLiteral("context_exhausted") << false;
        QTest::newRow("schema-http400")
            << QByteArray(R"({"error":{"message":"Invalid tool schema for get_context."}})") << 400
            << QStringLiteral("provider_request_rejected") << false;
    }
    void nativeDiagnostics() {
        QFETCH(QByteArray, body);
        QFETCH(int, httpStatus);
        QFETCH(QString, outcome);
        QFETCH(bool, success);
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        connect(&server, &QTcpServer::newConnection, &server, [&] {
            auto* socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::readyRead, socket, [socket, body, httpStatus] {
                socket->readAll();
                socket->write("HTTP/1.1 " + QByteArray::number(httpStatus) +
                              " Reply\r\nContent-Type: application/json\r\nContent-Length: " +
                              QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" +
                              body);
                socket->disconnectFromHost();
            });
        });
        ModelService service;
        service.setLmStudioEndpoint(QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()));
        ModelBinding binding;
        binding.providerId = QStringLiteral("lm-studio");
        binding.modelId = QStringLiteral("fixture");
        binding.capabilities.contextWindow = 131072;
        binding.capabilities.provenance.contextWindow = ModelMetadataSource::ProgrammaticMetadata;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        binding.capabilities.contextWindow = 8192;
        auto provider = service.constructProvider(binding);
        QVERIFY(provider);
        ChatRequestOptions options;
        options.nativeToolCalling = true;
        options.tools = BuiltInToolProvider::descriptors();
        options.priorToolCalls.append(
            {QStringLiteral("call-1"), QStringLiteral("read-file"),
             QJsonObject{{QStringLiteral("path"), QStringLiteral("PRIVATE_PATH")}}});
        options.toolResults.append(
            {QStringLiteral("call-1"), QStringLiteral("PRIVATE_OBSERVATION")});
        const auto reply = provider->sendRequest(QStringLiteral("PRIVATE_PROMPT"), options);
        QCOMPARE(reply.success, success);
        QCOMPARE(reply.httpStatus, httpStatus);
        QCOMPARE(reply.diagnostics.value(QStringLiteral("outcome")).toString(), outcome);
        QCOMPARE(reply.diagnostics.value(QStringLiteral("reported_context_tokens")).toInt(), 8192);
        QCOMPARE(reply.diagnostics.value(QStringLiteral("requested_output_tokens")).toInt(), 1024);
        QCOMPARE(reply.diagnostics.value(QStringLiteral("continuation_calls")).toInt(), 1);
        const auto sizes =
            reply.diagnostics.value(QStringLiteral("tool_observation_bytes")).toArray();
        QCOMPARE(sizes.size(), 1);
        QCOMPARE(sizes.first().toInt(), int(QByteArray("PRIVATE_OBSERVATION").size()));
        if (!success)
            QVERIFY(reply.toolCalls.isEmpty());
        const auto encoded = QJsonDocument(reply.diagnostics).toJson();
        QVERIFY(!encoded.contains("PRIVATE_"));
        QVERIFY(!encoded.contains("private_field"));
        if (success) {
            QCOMPARE(reply.diagnostics.value(QStringLiteral("prompt_tokens")).toInt(), 12);
            QCOMPARE(reply.diagnostics.value(QStringLiteral("total_tokens")).toInt(), 15);
        } else if (httpStatus == 200) {
            QVERIFY(!reply.diagnostics.contains(QStringLiteral("prompt_tokens")));
        }
        if (outcome == QLatin1String("context_exhausted"))
            QCOMPARE(reply.category, ChatProviderErrorCategory::RequestRejected);
        else if (httpStatus == 400)
            QCOMPARE(reply.category, ChatProviderErrorCategory::CapabilityUnsupported);
    }
    void byteBoundedToolPreviewRetainsFailureTailAndUtf8() {
        QTemporaryDir dir;
        TruncationConfig config;
        config.outputDir = dir.path();
        config.maxBytes = 512;
        config.previewLines = 50;
        const auto original = (QStringLiteral("build started\n") + QString(4000, QChar(0x0131)) +
                               QStringLiteral("\nTEST_FAILURE: expected 5 got -1"))
                                  .toUtf8();
        ToolOutputTruncator truncator(config);
        const auto result = truncator.truncate(original, QStringLiteral("run-command"));
        QVERIFY(result.truncated);
        QVERIFY(result.preview.toUtf8().size() <= config.maxBytes);
        QVERIFY(result.preview.contains(QStringLiteral("TEST_FAILURE: expected 5 got -1")));
        QVERIFY(!result.preview.contains(QChar(0xfffd)));
        QCOMPARE(truncator.readFullOutput(result.fullOutputPath), original);
    }
    // #94: every truncated observation gets its own artifact, published only when written.
    void truncationArtifactsAreUniqueAndVerified() {
        QTemporaryDir dir;
        TruncationConfig config;
        config.outputDir = dir.path();
        config.maxBytes = 12;
        ToolOutputTruncator truncator(config);
        QSet<QString> paths;
        for (int i = 0; i < 100; ++i) {
            const auto output = QStringLiteral("output number %1 with padding").arg(i).toUtf8();
            const auto result = truncator.truncate(output, QStringLiteral("read-file"), "run-a");
            QVERIFY(result.truncated);
            QVERIFY(!result.fullOutputPath.isEmpty());
            QVERIFY(!paths.contains(result.fullOutputPath));
            paths.insert(result.fullOutputPath);
            QCOMPARE(truncator.readFullOutput(result.fullOutputPath), output);
        }
        // Earlier artifacts are never overwritten by later ones.
        for (const auto& path : paths)
            QVERIFY(truncator.readFullOutput(path).startsWith("output number "));
        // A run scope or tool name cannot escape the artifact directory.
        const auto escaped = truncator.truncate(QByteArray(64, 'z'), "../../x", "../../evil");
        QVERIFY(QFileInfo(escaped.fullOutputPath).absolutePath().startsWith(dir.path() + "/"));
        QVERIFY(!escaped.fullOutputPath.contains(QStringLiteral("..")));
        // A symlinked or otherwise non-private root is refused, not followed.
        QTemporaryDir elsewhere;
        const auto link = dir.filePath(QStringLiteral("linked-root"));
        QVERIFY(QFile::link(elsewhere.path(), link));
        TruncationConfig linked = config;
        linked.outputDir = link;
        const auto refused = ToolOutputTruncator(linked).truncate(QByteArray(64, 'q'), "grep", "s");
        QVERIFY(refused.fullOutputPath.isEmpty());
        QVERIFY(QDir(elsewhere.path()).isEmpty());
        // The artifact files themselves are owner-only.
        QCOMPARE(QFileInfo(*paths.cbegin()).permissions() &
                     (QFileDevice::ReadGroup | QFileDevice::ReadOther),
                 QFileDevice::Permissions{});
        // A session's authorized root is fixed once and never moved by a later call.
        ExternalDirectoryGate gate;
        gate.allowArtifactReads(QStringLiteral("s1"), dir.path() + QStringLiteral("/run-a"));
        gate.allowArtifactReads(QStringLiteral("s1"), elsewhere.path());
        gate.setSecuritySessionId(QStringLiteral("s1"));
        QVERIFY(gate.isOwnArtifact(PathGuard::canonicalPath(*paths.cbegin())));
        QVERIFY(!gate.isOwnArtifact(PathGuard::canonicalPath(elsewhere.path()) + "/x.txt"));
        gate.setSecuritySessionId(QStringLiteral("s2"));
        QVERIFY(!gate.isOwnArtifact(PathGuard::canonicalPath(*paths.cbegin())));
        // An unusable output root yields no path instead of a nonexistent one.
        QFile blocker(dir.filePath(QStringLiteral("not-a-directory")));
        QVERIFY(blocker.open(QIODevice::WriteOnly));
        blocker.close();
        config.outputDir = blocker.fileName();
        const auto failed = ToolOutputTruncator(config).truncate(QByteArray(64, 'y'), "grep");
        QVERIFY(failed.truncated);
        QVERIFY(failed.fullOutputPath.isEmpty());
        QVERIFY(!failed.artifactError.isEmpty());
    }
    void workspaceReadsAreNotExternalDirectories() {
        QTemporaryDir workspace;
        QTemporaryDir outside;
        QVERIFY(QDir(workspace.path()).mkpath(QStringLiteral("src")));
        ExternalDirectoryGate gate;
        QVERIFY(gate.isInsideWorkspace(workspace.filePath(QStringLiteral("src/main.cpp")),
                                       workspace.path()));
        QVERIFY(gate.isInsideWorkspace(QStringLiteral("src"), workspace.path()));
        QVERIFY(
            !gate.isInsideWorkspace(outside.filePath(QStringLiteral("x.txt")), workspace.path()));
        QVERIFY(!gate.isInsideWorkspace(workspace.filePath(QStringLiteral("../escape")),
                                        workspace.path()));
        // A workspace bound to the home directory or a root ("/", "C:/") does not open everything.
        QVERIFY(!gate.isInsideWorkspace(QDir::home().filePath(QStringLiteral("notes.txt")),
                                        QDir::homePath()));
        QVERIFY(!gate.isInsideWorkspace(QStringLiteral("/etc/hosts"), QStringLiteral("/")));
        QVERIFY(!gate.isInsideWorkspace(QDir(QDir::rootPath()).filePath(QStringLiteral("x.txt")),
                                        QDir::rootPath()));
        QVERIFY(!gate.isInsideWorkspace(workspace.filePath(QStringLiteral("a")), QString()));
    }
    void agentContextUsesOnlyItsOwnConversation() {
        OtherConversationsStore shared;
        ChatMessage foreign;
        foreign.id = 7;
        foreign.role = ChatRole::User;
        foreign.content = QStringLiteral("secret from another chat");
        shared.messages = {foreign};
        ChatMessage earlier;
        earlier.id = 1;
        earlier.role = ChatRole::User;
        earlier.content = QStringLiteral("my name is Semih");
        ChatMessage reply;
        reply.id = 2;
        reply.role = ChatRole::Assistant;
        reply.content = QStringLiteral("Nice to meet you, Semih");

        AgentContextInput input;
        input.goal = QStringLiteral("Write my name into name.md");
        input.chatHistoryStore = &shared;
        input.conversation = QList<ChatMessage>{earlier, reply};
        input.workspaceContext.id = QStringLiteral("w");
        input.workspaceContext.rootPath = QStringLiteral("/tmp/project");
        const auto context = ContextEngine{}.build(input);
        QString all;
        for (const auto& item : context.items)
            all += item.content + QLatin1Char('\n');
        QVERIFY(all.contains(QStringLiteral("my name is Semih")));
        QVERIFY(all.contains(QStringLiteral("Nice to meet you, Semih")));
        QVERIFY(!all.contains(QStringLiteral("secret from another chat")));
        QVERIFY(all.contains(QStringLiteral("Working folder: /tmp/project")));

        // Without a conversation (older callers) the shared store is still used.
        input.conversation.reset();
        QString legacy;
        for (const auto& item : ContextEngine{}.build(input).items)
            legacy += item.content;
        QVERIFY(legacy.contains(QStringLiteral("secret from another chat")));
    }
    void processObservationRetainsFailureTailInPlanningContext() {
        AgentContextInput input;
        input.goal = QStringLiteral("Diagnose the failed build");
        AgentStepRecord step;
        step.index = 1;
        step.toolId = QStringLiteral("run-command");
        step.statusText = QStringLiteral("Failed");
        step.observation = QStringLiteral("Command execution failed. (exit=1)\n") +
                           QString(12000, QLatin1Char('x')) +
                           QStringLiteral("\nTEST_FAILURE: expected 5 got -1");
        input.steps.append(step);
        const auto context = ContextEngine{}.build(input);
        bool found = false;
        for (const auto& item : context.items) {
            if (item.kind != AgentContextKind::Observation)
                continue;
            found = true;
            QVERIFY(item.content.contains(QStringLiteral("exit=1")));
            QVERIFY(item.content.contains(QStringLiteral("TEST_FAILURE: expected 5 got -1")));
            QVERIFY(item.content.contains(step.observation));
            QVERIFY(item.untrusted);
        }
        QVERIFY(found);
        QCOMPARE(input.steps.first().observation, step.observation);
    }
    void compactsOnlyOlderObservations() {
        AgentContextInput input;
        input.goal = QStringLiteral("Review a long tool history");
        for (int i = 1; i <= 6; ++i) {
            AgentStepRecord step;
            step.index = i;
            step.toolId = QStringLiteral("run-command");
            step.statusText = QStringLiteral("Succeeded");
            step.observation = QStringLiteral("step-%1-head ").arg(i) +
                               QString(4000, QLatin1Char('x')) +
                               QStringLiteral(" step-%1-tail").arg(i);
            input.steps.append(step);
        }
        const auto context = ContextEngine{}.build(input);
        auto observationFor = [&](int index) -> QString {
            for (const auto& item : context.items) {
                if (item.kind == AgentContextKind::Observation &&
                    item.source == QString::number(index))
                    return item.content;
            }
            return {};
        };
        const auto newest = observationFor(6);
        QVERIFY(newest.contains(QString(4000, QLatin1Char('x'))));
        for (int i = 1; i <= 3; ++i) {
            const auto older = observationFor(i);
            QVERIFY(!older.isEmpty());
            QVERIFY(older.contains(QStringLiteral("older observation compacted")));
            QVERIFY(older.contains(QStringLiteral("step-%1-head").arg(i)));
            QVERIFY(older.contains(QStringLiteral("step-%1-tail").arg(i)));
        }
    }
    void runCheckpointPreservesProgressAndBlockersOutsideObservations() {
        AgentContextInput input;
        input.goal = QStringLiteral("Keep working through a long run");
        for (int i = 1; i <= 8; ++i) {
            AgentStepRecord step;
            step.index = i;
            step.toolId = i == 4 ? QStringLiteral("write-file") : QStringLiteral("read-file");
            step.statusText = i == 5 ? QStringLiteral("Blocked") : QStringLiteral("Succeeded");
            step.succeeded = i != 5;
            step.observation = QString(2000, QLatin1Char('x'));
            input.steps.append(step);
        }
        EvidenceRecord mutation;
        mutation.domain = ObservationDomain::FileSystem;
        mutation.resource = QStringLiteral("src/changed.cpp");
        mutation.scope = EvidenceScope::Operation;
        mutation.outcome = EvidenceOutcome::Verified;
        mutation.toolId = QStringLiteral("write-file");
        mutation.stepIndex = 4;
        input.evidence.append(mutation);
        const auto context = ContextEngine{}.build(input);
        const auto checkpoint =
            std::find_if(context.items.cbegin(), context.items.cend(), [](const auto& item) {
                return item.kind == AgentContextKind::Checkpoint;
            });
        QVERIFY(checkpoint != context.items.cend());
        QVERIFY(checkpoint->content.contains(QStringLiteral("executed=8")));
        QVERIFY(checkpoint->content.contains(QStringLiteral("succeeded=7")));
        QVERIFY(checkpoint->content.contains(QStringLiteral("failed=1")));
        QVERIFY(checkpoint->content.contains(QStringLiteral("#5 read-file Blocked")));
        QVERIFY(checkpoint->content.contains(QStringLiteral("src/changed.cpp")));
        QVERIFY(checkpoint->untrusted);
    }

    void serializedNativeRequestIsBudgetedBeforeNetwork() {
        ModelService service;
        service.setLmStudioEndpoint(QStringLiteral("http://127.0.0.1:1"));
        ModelBinding binding;
        binding.providerId = QStringLiteral("lm-studio");
        binding.modelId = QStringLiteral("synthetic-budget-test");
        binding.capabilities.contextWindow = 131072;
        binding.capabilities.provenance.contextWindow = ModelMetadataSource::ProgrammaticMetadata;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        binding.capabilities.contextWindow = 512;
        auto provider = service.constructProvider(binding);
        QVERIFY(provider);
        ChatRequestOptions options;
        options.nativeToolCalling = true;
        options.tools = BuiltInToolProvider::descriptors();
        const auto reply = provider->sendRequest(QStringLiteral("Read config.json"), options);
        QVERIFY(!reply.success);
        QCOMPARE(reply.category, ChatProviderErrorCategory::RequestRejected);
        QVERIFY(reply.errorMessage.startsWith(QStringLiteral("Context budget exceeded")));
        QCOMPARE(reply.httpStatus, 0);
        QVERIFY(!reply.diagnostics.value(QStringLiteral("transport_attempted")).toBool());
        QVERIFY(!reply.diagnostics.contains(QStringLiteral("prompt_tokens")));
    }
    void loadedContextIsNotPublishedMaximum() {
        LMStudioNativeCatalogAdapter catalog;
        QVERIFY(catalog.acceptResponse(
            R"({"models":[{"key":"m","max_context_length":1048576,"loaded_instances":[{"config":{"context_length":8192}},{"config":{"context_length":4096}}]}]})"));
        QCOMPARE(catalog.discoveredModels().first().capabilities.contextWindow.value_or(0), 4096);
        QVERIFY(catalog.acceptResponse(
            R"({"models":[{"key":"m","max_context_length":1048576,"loaded_instances":[]}]})"));
        QCOMPARE(catalog.discoveredModels().first().capabilities.contextWindow.value_or(0),
                 1048576);
    }
    void contextExhaustionStopsWithoutRetryOrClaimingSuccess() {
        // The native scripted response exercises provider context rejection.
        auto shared = std::make_shared<FakeChatProvider>();
        ChatProviderReply rejected;
        rejected.errorMessage = QStringLiteral("Context size has been exceeded.");
        rejected.category = ChatProviderErrorCategory::ProviderFailure;
        shared->scriptedRequests.append(rejected);
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), shared.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 131072;
        binding.capabilities.provenance.contextWindow = ModelMetadataSource::ProgrammaticMetadata;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, shared);
        const auto decision = runtime.nextStep(QStringLiteral("Read math.h"), {});
        QCOMPARE(decision.kind, AgentStepDecision::Kind::GiveUp);
        QVERIFY(decision.reason.startsWith(QStringLiteral("Context exhausted:")));
        QCOMPARE(shared->prompts.size(), 1);
    }
    void toolIndexPreservesDiscoveryUnderDetailedContractBudget() {
        AgentContextInput input;
        input.goal = QStringLiteral("Fix the arithmetic function");
        input.tools = BuiltInToolProvider::descriptors();
        std::sort(input.tools.begin(), input.tools.end(),
                  [](const auto& a, const auto& b) { return a.id < b.id; });
        const auto context = ContextEngine{}.build(input);
        QString catalog;
        for (const auto& item : context.items)
            if (item.kind == AgentContextKind::Tool)
                catalog += item.content + QLatin1Char('\n');
        for (const auto& tool : input.tools)
            QVERIFY2(catalog.contains(tool.id + QLatin1Char('(')) ||
                         catalog.contains(tool.id + QStringLiteral(" |")),
                     qPrintable(tool.id));
        QVERIFY(catalog.contains(QStringLiteral("content!")));
        QVERIFY(context.estimatedTokens < 8192);
    }

    void responseProfileReachesPlannerAsPreferenceExactlyOnce() {
        FakeChatProvider provider;
        provider.scriptedReply =
            "{\"action\":\"final\",\"grounding\":\"context\",\"answer\":\"Helpful answer\"}";
        LlmAgentRuntime runtime({}, &provider);
        AgentContextInput input;
        input.goal = "Explain recursion";
        input.responseProfileInstructions = "Use [PROFILE_EXAMPLE] concrete examples.";
        runtime.setPlanningContext(ContextEngine{}.build(input));
        runtime.nextStep(input.goal, {});
        QCOMPARE(provider.prompts.last().count("[PROFILE_EXAMPLE]"), 1);
        QVERIFY(provider.prompts.last().contains(
            "grants no tool, workspace, network or credential authority"));
        input.responseProfileInstructions.clear();
        runtime.setPlanningContext(ContextEngine{}.build(input));
        runtime.nextStep(input.goal, {});
        QVERIFY(!provider.prompts.last().contains("[PROFILE_EXAMPLE]"));
    }
    void budgetedSkillContextReachesProviderExactlyOnce() {
        FakeChatProvider provider;
        provider.scriptedReply = "{\"action\":\"final\",\"grounding\":\"context\",\"answer\":"
                                 "\"Specific contextual answer\"}";
        LlmAgentRuntime runtime({}, &provider);
        AgentContextInput input;
        input.goal = "task";
        Skill skill;
        skill.name = "test";
        skill.content = "Append [SKILL_OK].";
        input.skills = {skill};
        runtime.setPlanningContext(ContextEngine{}.build(input));
        runtime.nextStep(input.goal, {});
        QCOMPARE(provider.prompts.last().count("[SKILL_OK]"), 1);
        input.skills.first().state = SkillState::Disabled;
        runtime.setPlanningContext(ContextEngine{}.build(input));
        runtime.nextStep(input.goal, {});
        QVERIFY(!provider.prompts.last().contains("[SKILL_OK]"));
    }
    void registryChangesPlannerDiscovery() {
        FakeChatProvider provider;
        provider.scriptedReply = QStringLiteral("{\"action\":\"final\",\"answer\":\"done\"}");
        LlmAgentRuntime runtime({}, &provider);
        InMemoryToolRegistry registry;
        ToolDescriptor first{QStringLiteral("tool-a"), QStringLiteral("Tool A"),
                             QStringLiteral("First tool")};
        ToolDescriptor second{QStringLiteral("tool-b"), QStringLiteral("Tool B"),
                              QStringLiteral("Second tool")};
        ToolDescriptor disabled{QStringLiteral("disabled-tool"), QStringLiteral("Disabled"),
                                QStringLiteral("Disabled tool")};
        disabled.enabled = false;
        class Handler final : public IToolHandler {
        public:
            IToolExecutor::Cancel execute(const ToolExecutionRequest&, const QString&,
                                          const QString&, IToolExecutor::Output,
                                          IToolExecutor::Completion completion) override {
                completion({ToolExecutionStatus::Succeeded, QStringLiteral("done")});
                return {};
            }
        };
        auto handler = std::make_shared<Handler>();
        QVERIFY(registry.registerTool({first, handler}));
        QVERIFY(registry.registerTool({second, handler}));
        QVERIFY(registry.registerTool({disabled, handler}));
        runtime.setToolRegistry(&registry);
        QCOMPARE(runtime.availableTools().size(), 2);
        runtime.nextStep(QStringLiteral("goal"), {});
        QVERIFY(provider.prompts.last().contains(QStringLiteral("tool-a")));
        QVERIFY(provider.prompts.last().contains(QStringLiteral("tool-b")));
        QVERIFY(!provider.prompts.last().contains(QStringLiteral("disabled-tool")));
        QVERIFY(registry.setEnabled(QStringLiteral("tool-a"), false));
        runtime.nextStep(QStringLiteral("goal"), {});
        QVERIFY(!provider.prompts.last().contains(QStringLiteral("tool-a")));
        QVERIFY(registry.setEnabled(QStringLiteral("tool-a"), true));
        runtime.nextStep(QStringLiteral("goal"), {});
        QVERIFY(provider.prompts.last().contains(QStringLiteral("tool-a")));
        QVERIFY(registry.unregisterTool(QStringLiteral("tool-b")));
        runtime.nextStep(QStringLiteral("goal"), {});
        QVERIFY(!provider.prompts.last().contains(QStringLiteral("tool-b")));
    }
    void turkishDirectoryRequestsNeverBecomeShellFallback() {
        FakeChatProvider provider;
        provider.scriptedReply = QStringLiteral("malformed planner output");
        LlmAgentRuntime runtime(NullAgentRuntime::standardTools(), &provider);
        for (const QString& goal :
             {QStringLiteral("masaüstümde hangi dosyalar var bunu bana söyle"),
              QStringLiteral(
                  "~/Desktop dizinindeki dosya ve klasörleri listele. Bunun için uygun filesystem "
                  "tool'unu kullan, kullanıcı mesajımı shell komutu olarak çalıştırma.")}) {
            const auto decision = runtime.nextStep(goal, {});
            QCOMPARE(decision.kind, AgentStepDecision::Kind::GiveUp);
            QCOMPARE(provider.prompts.size() % 2, 0);
        }
    }

    void modelCanSelectDirectoryToolForTurkishGoal() {
        FakeChatProvider provider;
        provider.scriptedReply = QStringLiteral("{\"action\":\"tool\",\"tool\":\"list-directory\","
                                                "\"args\":{\"path\":\"~/Desktop\"}}");
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), &provider);
        const auto decision =
            runtime.nextStep(QStringLiteral("masaüstümde hangi dosyalar var bunu bana söyle"), {});
        QCOMPARE(decision.kind, AgentStepDecision::Kind::ToolCall);
        QCOMPARE(decision.toolId, QStringLiteral("list-directory"));
        QCOMPARE(decision.arguments.first().value, QStringLiteral("~/Desktop"));
    }

    void parsesPlainToolJson() {
        FakeChatProvider provider;
        provider.scriptedReply = QStringLiteral(
            "{\"thought\":\"list files\",\"action\":\"tool\",\"tool\":\"run-command\","
            "\"args\":{\"command\":\"ls -la\"}}");

        LlmAgentRuntime runtime(NullAgentRuntime::standardTools(), &provider);
        const auto decision = runtime.nextStep(QStringLiteral("show home files"), {});

        QCOMPARE(decision.kind, AgentStepDecision::Kind::ToolCall);
        QCOMPARE(decision.toolId, QStringLiteral("run-command"));
        QVERIFY(decision.thought.isEmpty());
        QCOMPARE(decision.arguments.size(), 1);
        QCOMPARE(decision.arguments.first().id, QStringLiteral("command"));
        QCOMPARE(decision.arguments.first().value, QStringLiteral("ls -la"));
        QVERIFY(runtime.lastDecisionUsedLlm());
        QVERIFY(provider.prompts.first().contains(QStringLiteral("run-command")));
        QVERIFY(provider.prompts.first().contains(QStringLiteral("show home files")));
    }

    void parsesFencedJson() {
        FakeChatProvider provider;
        provider.scriptedReply = QStringLiteral(
            "Here is my decision:\n```json\n{\"action\":\"tool\",\"tool\":\"web-search\","
            "\"args\":{\"query\":\"quantum news\"},\"thought\":\"search\"}\n```\nThanks.");

        LlmAgentRuntime runtime(NullAgentRuntime::standardTools(), &provider);
        const auto decision = runtime.nextStep(QStringLiteral("news"), {});

        QCOMPARE(decision.kind, AgentStepDecision::Kind::GiveUp);
        QVERIFY(!runtime.lastDecisionUsedLlm());
    }

    void parsesFinalAnswer() {
        FakeChatProvider provider;
        provider.scriptedReply = QStringLiteral("{\"action\":\"final\",\"grounding\":\"context\","
                                                "\"answer\":\"Everything is done.\"}");

        LlmAgentRuntime runtime(NullAgentRuntime::standardTools(), &provider);
        const auto decision = runtime.nextStep(QStringLiteral("goal"), {});

        QCOMPARE(decision.kind, AgentStepDecision::Kind::FinalAnswer);
        QCOMPARE(decision.answer, QStringLiteral("Everything is done."));
        QVERIFY(runtime.lastDecisionUsedLlm());
    }

    void conversationalFinalDoesNotRequestTools() {
        FakeChatProvider provider;
        provider.scriptedReply =
            QStringLiteral("{\"action\":\"final\",\"grounding\":\"context\","
                           "\"answer\":\"Merhaba! Sana nasıl yardımcı olabilirim?\"}");
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), &provider);
        runtime.setObservationIntent({});
        const auto decision = runtime.nextStep(QStringLiteral("merhaba"), {});
        QCOMPARE(decision.kind, AgentStepDecision::Kind::FinalAnswer);
        QCOMPARE(decision.grounding, GroundingMode::Context);
        QVERIFY(decision.toolId.isEmpty());
        QVERIFY(provider.prompts.first().contains(QStringLiteral("Tools are optional")));
        QVERIFY(!provider.prompts.first().contains(QStringLiteral("authorization=")));
    }

    void acceptsBriefConversationalGreeting() {
        FakeChatProvider provider;
        provider.scriptedReply = QStringLiteral(
            "{\"action\":\"final\",\"grounding\":\"context\",\"answer\":\"Merhaba!\"}");
        LlmAgentRuntime runtime({}, &provider);
        runtime.setObservationIntent({});
        QCOMPARE(runtime.nextStep(QStringLiteral("Merhaba"), {}).kind,
                 AgentStepDecision::Kind::FinalAnswer);
    }

    void modelLedRunIsAPlainMessageExchange() {
        // On an OpenAI-compatible endpoint with native tools the run is a message exchange:
        // short system message, the conversation's earlier turns, the task, every tool round
        // of the run, and a reply without tool calls is the answer.
        auto provider = std::make_shared<FakeChatProvider>();
        provider->structuredConversation = true;
        ChatProviderReply read;
        read.success = true;
        read.toolCalls = {{QStringLiteral("call-1"),
                           QStringLiteral("read-file"),
                           QJsonObject{{QStringLiteral("path"), QStringLiteral("/w/calc.py")}},
                           {}}};
        ChatProviderReply edit;
        edit.success = true;
        edit.toolCalls = {{QStringLiteral("call-2"),
                           QStringLiteral("read-file"),
                           QJsonObject{{QStringLiteral("path"), QStringLiteral("/w/test.py")}},
                           {}}};
        ChatProviderReply done;
        done.success = true;
        done.message = QStringLiteral("add() in /w/calc.py subtracts; the test expects a sum.");
        provider->scriptedRequests = {read, edit, done};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 32768;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        QVERIFY(runtime.modelLed());
        ChatMessage earlier;
        earlier.role = ChatRole::User;
        earlier.content = QStringLiteral("my project is in /w");
        ChatMessage notice;
        notice.role = ChatRole::System;
        notice.content = QStringLiteral("Sentinel Core online.");
        runtime.setModelLedContext({notice, earlier}, QStringLiteral("/w"), {});

        const QString goal = QStringLiteral("What is wrong in calc.py?");
        QCOMPARE(runtime.nextStep(goal, {}).kind, AgentStepDecision::Kind::ToolCall);
        auto first = sampleRecord();
        first.toolId = QStringLiteral("read-file");
        first.observation = QStringLiteral("def add(a, b): return a - b");
        first.succeeded = true;
        QCOMPARE(runtime.nextStep(goal, {first}).kind, AgentStepDecision::Kind::ToolCall);
        auto second = first;
        second.index = 2;
        second.observation = QStringLiteral("assert add(2, 3) == 5");
        EvidenceRecord evidence;
        evidence.toolId = QStringLiteral("read-file");
        evidence.toolCallId = QStringLiteral("call-2");
        evidence.outcome = EvidenceOutcome::Verified;
        runtime.setEvidence({evidence});
        const auto answer = runtime.nextStep(goal, {first, second});

        QCOMPARE(answer.kind, AgentStepDecision::Kind::FinalAnswer);
        QCOMPARE(answer.answer, done.message);
        QCOMPARE(answer.grounding, GroundingMode::Verified);
        QCOMPARE(provider->requestOptions.size(), 3);
        const auto& last = provider->requestOptions.last();
        QVERIFY(last.nativeToolCalling);
        QVERIFY(!last.structuredOutput);
        QVERIFY(last.systemPrompt.contains(QStringLiteral("reply to the user in plain text")));
        // The startup notice is not a conversation turn; the user's earlier turn is.
        QCOMPARE(last.history.size(), 1);
        QCOMPARE(last.history.first().content, earlier.content);
        // Both earlier tool rounds travel as messages, oldest first.
        QCOMPARE(last.toolRounds.size(), 2);
        QCOMPARE(last.toolRounds.first().calls.first().callId, QStringLiteral("call-1"));
        QVERIFY(last.toolRounds.first().results.first().content.contains(QStringLiteral("a - b")));
        QCOMPARE(last.toolRounds.last().calls.first().callId, QStringLiteral("call-2"));
        QVERIFY(last.priorToolCalls.isEmpty());
        // The task message is the goal and the working folder, not a planner contract.
        QVERIFY(provider->prompts.last().startsWith(goal));
        QVERIFY(provider->prompts.last().contains(QStringLiteral("Working folder: /w")));
        QVERIFY(provider->prompts.last().size() < 200);
    }

    void modelLedProjectWorkStartsAndClosesWithAPlan() {
        auto provider = std::make_shared<FakeChatProvider>();
        provider->structuredConversation = true;
        ChatProviderReply edit;
        edit.success = true;
        edit.toolCalls = {{QStringLiteral("call-0"),
                           QStringLiteral("write-file"),
                           QJsonObject{{QStringLiteral("path"), QStringLiteral("/w/a.txt")},
                                       {QStringLiteral("content"), QStringLiteral("x")}},
                           {}}};
        ChatProviderReply plan;
        plan.success = true;
        plan.toolCalls = {
            {QStringLiteral("call-1"),
             QStringLiteral("todo-write"),
             QJsonObject{{QStringLiteral("todos"),
                          QJsonArray{QJsonObject{
                              {QStringLiteral("content"), QStringLiteral("Fix")},
                              {QStringLiteral("status"), QStringLiteral("in_progress")}}}}},
             {}}};
        ChatProviderReply early{true, QStringLiteral("Fixed."), {}};
        ChatProviderReply close;
        close.success = true;
        close.toolCalls = {
            {QStringLiteral("call-2"),
             QStringLiteral("todo-write"),
             QJsonObject{{QStringLiteral("todos"),
                          QJsonArray{QJsonObject{
                              {QStringLiteral("content"), QStringLiteral("Fix")},
                              {QStringLiteral("status"), QStringLiteral("completed")}}}}},
             {}}};
        ChatProviderReply done{true, QStringLiteral("The checklist is complete."), {}};
        provider->scriptedRequests = {edit, plan, early, close, done};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 32768;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        const QString goal = QStringLiteral("calc.py work");

        // A change without a plan is held once (nothing runs) and the plan comes first.
        const auto first = runtime.nextStep(goal, {});
        QCOMPARE(first.kind, AgentStepDecision::Kind::ToolCall);
        QCOMPARE(first.toolId, QStringLiteral("todo-write"));
        QVERIFY(provider->requestOptions.first().continuationNote.isEmpty());
        QVERIFY(
            provider->requestOptions.at(1).continuationNote.contains(QStringLiteral("todo-write")));
        auto record = sampleRecord();
        record.toolId = QStringLiteral("todo-write");
        record.succeeded = true;
        // An answer while the plan is open is held once for the closing list.
        QCOMPARE(runtime.nextStep(goal, {record}).kind, AgentStepDecision::Kind::ToolCall);
        QVERIFY(
            provider->requestOptions.at(3).continuationNote.contains(QStringLiteral("open steps")));
        auto closing = record;
        closing.index = 2;
        const auto answer = runtime.nextStep(goal, {record, closing});
        QCOMPARE(answer.kind, AgentStepDecision::Kind::FinalAnswer);
        QCOMPARE(answer.answer, done.message);
        QCOMPARE(provider->requestOptions.size(), 5);
    }

    // In a project folder (.sentinel/ present) the model sees the project's memory, is asked
    // once to update it after changing files, and Sentinel records the run itself.
    void modelLedProjectRunUpdatesTheProjectMemory_data() {
        QTest::addColumn<bool>("described");
        QTest::newRow("nobody-wrote-a-summary") << false;
        QTest::newRow("summary-already-written") << true;
    }
    void modelLedProjectRunUpdatesTheProjectMemory() {
        QFETCH(bool, described);
        QTemporaryDir root;
        ProjectSpace space(root.path());
        QVERIFY(space.ensure());
        if (described)
            QVERIFY(space.writeSummary(QStringLiteral("Hesap makinesi projesi.")));
        auto provider = std::make_shared<FakeChatProvider>();
        provider->structuredConversation = true;
        const auto todo = [](const QString& id, const QString& status) {
            ChatProviderReply reply;
            reply.success = true;
            reply.toolCalls = {
                {id,
                 QStringLiteral("todo-write"),
                 QJsonObject{{QStringLiteral("todos"),
                              QJsonArray{QJsonObject{
                                  {QStringLiteral("content"), QStringLiteral("calc.py düzelt")},
                                  {QStringLiteral("status"), status}}}}},
                 {}}};
            return reply;
        };
        ChatProviderReply edit;
        edit.success = true;
        // Real work: three changes. A single small change is not worth a summary round.
        for (const auto* name : {"calc.py", "test_calc.py", "README.md"}) {
            QFile file(root.filePath(QLatin1String(name)));
            QVERIFY(file.open(QIODevice::WriteOnly));
            edit.toolCalls.append({QStringLiteral("call-%1").arg(QLatin1String(name)),
                                   QStringLiteral("write-file"),
                                   QJsonObject{{QStringLiteral("path"), file.fileName()},
                                               {QStringLiteral("content"), QStringLiteral("x")}},
                                   {}});
        }
        ChatProviderReply early{true, QStringLiteral("Düzelttim."), {}};
        ChatProviderReply done{true, QStringLiteral("calc.py düzeltildi."), {}};
        provider->scriptedRequests = {todo("call-1", "in_progress"), edit, early,
                                      todo("call-2", "completed"),   done, done};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 32768;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        runtime.setModelLedContext({}, root.path(), {});
        const QString goal = QStringLiteral("calc.py'deki hatayı düzelt");
        QCOMPARE(runtime.nextStep(goal, {}).toolId, QStringLiteral("todo-write"));
        QVERIFY(provider->requestOptions.first().systemPrompt.contains(
            QStringLiteral("Mode: project")));
        QCOMPARE(provider->requestOptions.first().systemPrompt.contains(
                     QStringLiteral("Hesap makinesi projesi.")),
                 described);
        QVERIFY(
            space.read(QStringLiteral("harita.md")).startsWith(QStringLiteral("# Proje haritası")));
        auto plan = sampleRecord();
        plan.toolId = QStringLiteral("todo-write");
        plan.succeeded = true;
        QCOMPARE(runtime.nextStep(goal, {plan}).toolId, QStringLiteral("write-file"));
        auto write = plan;
        write.index = 2;
        write.toolId = QStringLiteral("write-file");
        auto write2 = write, write3 = write;
        write2.index = 3;
        write3.index = 4;
        // The early answer is held for the open checklist.
        QCOMPARE(runtime.nextStep(goal, {plan, write, write2, write3}).toolId,
                 QStringLiteral("todo-write"));
        auto close = plan;
        close.index = 5;
        // Files changed in a project nobody has described: asked once, then the answer is
        // taken. With a summary there is no extra round.
        const auto answer = runtime.nextStep(goal, {plan, write, write2, write3, close});
        QCOMPARE(answer.kind, AgentStepDecision::Kind::FinalAnswer);
        QCOMPARE(provider->requestOptions.size(), described ? 5 : 6);
        if (!described)
            QVERIFY(provider->requestOptions.at(5).continuationNote.contains(
                QStringLiteral("update the project's memory")));
        QVERIFY(space.read(QStringLiteral("yapilacaklar.md"))
                    .contains(QStringLiteral("- [x] calc.py düzelt")));
        const auto log = space.read(QStringLiteral("gunluk.md"));
        QVERIFY(log.startsWith(QStringLiteral("# Oturum günlüğü")));
        QVERIFY(log.contains(QStringLiteral("İstek: calc.py'deki hatayı düzelt")));
        QVERIFY(log.contains(QStringLiteral("Değişen: calc.py, test_calc.py, README.md")));
        QVERIFY(log.contains(QStringLiteral("calc.py düzeltildi.")));
        // A written summary is kept as it is (no automatic summary over it).
        if (described)
            QCOMPARE(space.read(QStringLiteral("ozet.md")),
                     QStringLiteral("Hesap makinesi projesi.\n"));
    }

    // A project question answered with file names before any lookup is sent back once.
    void modelLedProjectAnswerNamingUnseenFilesIsSentToLook() {
        QTemporaryDir root;
        QVERIFY(ProjectSpace(root.path()).ensure());
        auto provider = std::make_shared<FakeChatProvider>();
        provider->structuredConversation = true;
        ChatProviderReply guess{true, QStringLiteral("It is in voice/voice_controller.js."), {}};
        ChatProviderReply lookup;
        lookup.success = true;
        lookup.toolCalls = {{QStringLiteral("call-g"),
                             QStringLiteral("grep"),
                             QJsonObject{{QStringLiteral("pattern"), QStringLiteral("beginLive")},
                                         {QStringLiteral("path"),
                                          root.filePath(QStringLiteral(".sentinel/harita.md"))}},
                             {}}};
        provider->scriptedRequests = {guess, lookup};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 32768;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        runtime.setModelLedContext({}, root.path(), {});
        const auto step = runtime.nextStep(QStringLiteral("Where is the live voice started?"), {});
        QCOMPARE(step.kind, AgentStepDecision::Kind::ToolCall);
        QCOMPARE(step.toolId, QStringLiteral("grep"));
        QVERIFY(provider->requestOptions.at(1).continuationNote.contains(
            QStringLiteral("without looking")));
    }

    // Outside a project the same answer is taken as it is (plain questions stay fast).
    void modelLedAnswerOutsideProjectIsNotHeld() {
        auto provider = std::make_shared<FakeChatProvider>();
        provider->structuredConversation = true;
        provider->scriptedRequests = {ChatProviderReply{true, QStringLiteral("See main.py."), {}}};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 32768;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        QCOMPARE(runtime.nextStep(QStringLiteral("Where is main?"), {}).kind,
                 AgentStepDecision::Kind::FinalAnswer);
    }

    // Seen with Qwen3-4B: only todo-write ran, and the answer said "created hesap.py and
    // tested it". The claim is sent back once; still unbacked, the answer is marked.
    void modelLedClaimWithoutToolEvidenceIsChallengedThenMarked() {
        auto provider = std::make_shared<FakeChatProvider>();
        provider->structuredConversation = true;
        ChatProviderReply claim{
            true, QStringLiteral("hesap.py dosyasını oluşturdum ve test ettim."), {}};
        provider->scriptedRequests = {claim, claim};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 32768;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        const auto answer = runtime.nextStep(QStringLiteral("hesap.py hazır mı?"), {});
        QCOMPARE(answer.kind, AgentStepDecision::Kind::FinalAnswer);
        QCOMPARE(provider->requestOptions.size(), 2);
        QVERIFY(provider->requestOptions.at(1).continuationNote.contains(
            QStringLiteral("no tool in this run")));
        QVERIFY(answer.answer.startsWith(QStringLiteral("(Denenmedi:")));
        QVERIFY(answer.answer.endsWith(claim.message));
    }

    // A claim backed by a successful tool of the run passes untouched.
    void modelLedClaimWithToolEvidencePasses() {
        auto provider = std::make_shared<FakeChatProvider>();
        provider->structuredConversation = true;
        ChatProviderReply run;
        run.success = true;
        run.toolCalls = {
            {QStringLiteral("call-r"),
             QStringLiteral("run-command"),
             QJsonObject{{QStringLiteral("command"), QStringLiteral("python3 test.py")}},
             {}}};
        ChatProviderReply done{true, QStringLiteral("Testi çalıştırdım, geçti."), {}};
        // Commands need the plan first; a finished one-step plan keeps this test about claims.
        ChatProviderReply plan;
        plan.success = true;
        plan.toolCalls = {
            {QStringLiteral("call-p"),
             QStringLiteral("todo-write"),
             QJsonObject{{QStringLiteral("todos"),
                          QJsonArray{QJsonObject{
                              {QStringLiteral("content"), QStringLiteral("Test")},
                              {QStringLiteral("status"), QStringLiteral("completed")}}}}},
             {}}};
        provider->scriptedRequests = {plan, run, done};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 32768;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        const QString goal = QStringLiteral("testi çalıştır");
        QCOMPARE(runtime.nextStep(goal, {}).toolId, QStringLiteral("todo-write"));
        auto planned = sampleRecord();
        planned.toolId = QStringLiteral("todo-write");
        planned.succeeded = true;
        QCOMPARE(runtime.nextStep(goal, {planned}).toolId, QStringLiteral("run-command"));
        auto record = sampleRecord();
        record.index = 2;
        record.succeeded = true;
        const auto answer = runtime.nextStep(goal, {planned, record});
        QCOMPARE(answer.kind, AgentStepDecision::Kind::FinalAnswer);
        QCOMPARE(answer.answer, done.message);
        QCOMPARE(provider->requestOptions.size(), 3);
    }

    // A reply cut at the output limit (a model repeating itself) gets one short retry; a
    // second cut ends the run with a plain reason, never the raw provider error.
    void modelLedTruncatedReplyGetsOneShortRetry() {
        for (const bool recovers : {true, false}) {
            auto provider = std::make_shared<FakeChatProvider>();
            provider->structuredConversation = true;
            ChatProviderReply cut;
            cut.success = false;
            cut.completion = ResponseCompletion::Truncated;
            cut.category = ChatProviderErrorCategory::RequestRejected;
            cut.errorMessage = QStringLiteral("finish_reason=length");
            cut.message = QString(500, QLatin1Char('a'));
            ChatProviderReply fine{true, QStringLiteral("Kısa cevap."), {}};
            provider->scriptedRequests = {cut, recovers ? fine : cut};
            LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
            ModelBinding binding;
            binding.capabilities.contextWindow = 32768;
            binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
            runtime.bindModel(binding, provider);
            const auto step = runtime.nextStep(QStringLiteral("Bir şey anlat"), {});
            QCOMPARE(provider->requestOptions.size(), 2);
            QVERIFY(provider->requestOptions.at(1).continuationNote.contains(
                QStringLiteral("output limit")));
            if (recovers) {
                QCOMPARE(step.kind, AgentStepDecision::Kind::FinalAnswer);
                QCOMPARE(step.answer, fine.message);
            } else {
                QCOMPARE(step.kind, AgentStepDecision::Kind::GiveUp);
                QVERIFY(step.reason.contains(QStringLiteral("repeating itself")));
                QVERIFY(!step.reason.contains(QStringLiteral("finish_reason")));
            }
        }
    }

    // Qwen2.5-Coder 7B under llama.cpp writes tool calls as text the server does not parse.
    // A reply that is only such an object for an available tool becomes that call; any other
    // text, JSON included, stays an answer.
    void modelLedTextToolCallIsRecovered_data() {
        QTest::addColumn<QString>("message");
        QTest::addColumn<bool>("call");
        QTest::newRow("fenced-double-braces")
            << QStringLiteral("```xml\n{{\"name\": \"read-file\", \"arguments\": {\"path\": "
                              "\"/w/README.md\"}}}\n```")
            << true;
        QTest::newRow("tool-call-tag")
            << QStringLiteral("<tool_call>\n{\"name\": \"read-file\", \"arguments\": {\"path\": "
                              "\"/w/README.md\"}}\n</tool_call>")
            << true;
        QTest::newRow("string-arguments")
            << QStringLiteral("{\"name\": \"read-file\", \"arguments\": \"{\\\"path\\\": "
                              "\\\"/w/README.md\\\"}\"}")
            << true;
        QTest::newRow("function-element")
            << QStringLiteral(
                   "<function name=\"read-file\" arguments='{\"path\": \"/w/README.md\"}' />")
            << true;
        QTest::newRow("json-fence-multiline")
            << QStringLiteral("```json\n{\n  \"name\": \"read-file\",\n  \"arguments\": {\n    "
                              "\"path\": \"/w/README.md\"\n  }\n}\n```")
            << true;
        QTest::newRow("unknown-tool")
            << QStringLiteral("{\"name\": \"format-disk\", \"arguments\": {}}") << false;
        QTest::newRow("prose-around-json")
            << QStringLiteral(
                   "Şunu çağırırdım: {\"name\": \"read-file\", \"arguments\": {\"path\": \"x\"}}")
            << false;
        QTest::newRow("other-json-answer") << QStringLiteral("{\"sonuc\": 5}") << false;
    }
    void modelLedTextToolCallIsRecovered() {
        QFETCH(QString, message);
        QFETCH(bool, call);
        auto provider = std::make_shared<FakeChatProvider>();
        provider->structuredConversation = true;
        provider->scriptedRequests = {ChatProviderReply{true, message, {}}};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 32768;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        const auto step = runtime.nextStep(QStringLiteral("README.md dosyasını oku"), {});
        if (call) {
            QCOMPARE(step.kind, AgentStepDecision::Kind::ToolCall);
            QCOMPARE(step.toolId, QStringLiteral("read-file"));
            QCOMPARE(step.arguments.first().value, QStringLiteral("/w/README.md"));
        } else {
            QCOMPARE(step.kind, AgentStepDecision::Kind::FinalAnswer);
        }
    }

    // One-time holds have their own flags: two of them in one step (an unbacked claim, then
    // a project-memory reminder) must not use up the invalid-reply repair and fail the run.
    void modelLedHoldsDoNotStackIntoAFailure() {
        QTemporaryDir root;
        QVERIFY(ProjectSpace(root.path()).ensure());
        auto provider = std::make_shared<FakeChatProvider>();
        provider->structuredConversation = true;
        ChatProviderReply plan;
        plan.success = true;
        plan.toolCalls = {
            {QStringLiteral("call-p"),
             QStringLiteral("todo-write"),
             QJsonObject{{QStringLiteral("todos"),
                          QJsonArray{QJsonObject{
                              {QStringLiteral("content"), QStringLiteral("Yaz")},
                              {QStringLiteral("status"), QStringLiteral("completed")}}}}},
             {}}};
        ChatProviderReply write;
        write.success = true;
        for (const auto* name : {"a.py", "b.py", "c.py"})
            write.toolCalls.append(
                {QStringLiteral("call-%1").arg(QLatin1String(name)),
                 QStringLiteral("write-file"),
                 QJsonObject{{QStringLiteral("path"), root.filePath(QLatin1String(name))},
                             {QStringLiteral("content"), QStringLiteral("x")}},
                 {}});
        ChatProviderReply claim{true, QStringLiteral("a.py dosyasını yazdım ve test ettim."), {}};
        ChatProviderReply plain{true, QStringLiteral("a.py yazıldı; test çalıştırılmadı."), {}};
        provider->scriptedRequests = {plan, write, claim, plain, plain};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 32768;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        runtime.setModelLedContext({}, root.path(), {});
        const QString goal = QStringLiteral("a.py yaz");
        QCOMPARE(runtime.nextStep(goal, {}).toolId, QStringLiteral("todo-write"));
        auto planned = sampleRecord();
        planned.toolId = QStringLiteral("todo-write");
        planned.succeeded = true;
        QCOMPARE(runtime.nextStep(goal, {planned}).toolId, QStringLiteral("write-file"));
        auto written = planned;
        written.index = 2;
        written.toolId = QStringLiteral("write-file");
        // claim ("tested" without a command) is held, then plain is held once for the project
        // memory, then plain is the answer.
        auto written2 = written, written3 = written;
        written2.index = 3;
        written3.index = 4;
        const auto answer = runtime.nextStep(goal, {planned, written, written2, written3});
        QCOMPARE(answer.kind, AgentStepDecision::Kind::FinalAnswer);
        QCOMPARE(answer.answer, plain.message);
        QCOMPARE(provider->requestOptions.size(), 5);
    }

    // A test command that printed no test result does not back "tests passed".
    void modelLedTestClaimNeedsATestResult_data() {
        QTest::addColumn<QString>("output");
        QTest::addColumn<bool>("accepted");
        QTest::newRow("silent") << QString() << false;
        QTest::newRow("unittest") << QStringLiteral("Ran 1 test in 0.000s\n\nOK") << true;
        QTest::newRow("pytest") << QStringLiteral("3 passed in 0.02s") << true;
        QTest::newRow("script") << QStringLiteral("Test passed successfully!") << true;
    }
    void modelLedTestClaimNeedsATestResult() {
        QFETCH(QString, output);
        QFETCH(bool, accepted);
        auto provider = std::make_shared<FakeChatProvider>();
        provider->structuredConversation = true;
        ChatProviderReply plan;
        plan.success = true;
        plan.toolCalls = {
            {QStringLiteral("call-p"),
             QStringLiteral("todo-write"),
             QJsonObject{{QStringLiteral("todos"),
                          QJsonArray{QJsonObject{
                              {QStringLiteral("content"), QStringLiteral("Test")},
                              {QStringLiteral("status"), QStringLiteral("completed")}}}}},
             {}}};
        ChatProviderReply run;
        run.success = true;
        run.toolCalls = {
            {QStringLiteral("call-r"),
             QStringLiteral("run-command"),
             QJsonObject{{QStringLiteral("command"), QStringLiteral("python3 test_hesap.py")}},
             {}}};
        ChatProviderReply claim{true, QStringLiteral("Testler başarıyla geçti."), {}};
        provider->scriptedRequests = {plan, run, claim, claim};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 32768;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        const QString goal = QStringLiteral("testi çalıştır");
        QCOMPARE(runtime.nextStep(goal, {}).toolId, QStringLiteral("todo-write"));
        auto planned = sampleRecord();
        planned.toolId = QStringLiteral("todo-write");
        planned.succeeded = true;
        QCOMPARE(runtime.nextStep(goal, {planned}).toolId, QStringLiteral("run-command"));
        auto command = sampleRecord();
        command.index = 2;
        command.succeeded = true;
        command.observation = output;
        const auto answer = runtime.nextStep(goal, {planned, command});
        QCOMPARE(answer.kind, AgentStepDecision::Kind::FinalAnswer);
        if (accepted) {
            QCOMPARE(answer.answer, claim.message);
            QCOMPARE(provider->requestOptions.size(), 3);
        } else {
            QVERIFY(provider->requestOptions.at(3).continuationNote.contains(
                QStringLiteral("no command output")));
            QVERIFY(answer.answer.startsWith(QStringLiteral("(Denenmedi:")));
        }
    }

    // A long run used to end with "no longer fits the model's context window": old output
    // was cut, but the text of old write-file calls never was. The oldest steps now become
    // one line each; the task and the latest steps stay whole.
    void modelLedLongRunIsSummarizedInsteadOfFailing_data() {
        QTest::addColumn<bool>("sameFile");
        QTest::newRow("writes-other-files") << false;
        QTest::newRow("writes-what-it-read") << true;
    }
    void modelLedLongRunIsSummarizedInsteadOfFailing() {
        QFETCH(bool, sameFile);
        auto provider = std::make_shared<FakeChatProvider>();
        provider->structuredConversation = true;
        const auto call = [sameFile](int i) {
            ChatProviderReply reply;
            reply.success = true;
            const bool write = i % 2 == 1;
            QJsonObject arguments{
                {QStringLiteral("path"),
                 (write && !sameFile ? QStringLiteral("/w/yeni%1.py") : QStringLiteral("/w/f%1.py"))
                     .arg(i / 2)}};
            if (write)
                arguments.insert(QStringLiteral("content"), QString(6000, QLatin1Char('k')));
            reply.toolCalls = {{QStringLiteral("call-%1").arg(i),
                                write ? QStringLiteral("write-file") : QStringLiteral("read-file"),
                                arguments,
                                {}}};
            return reply;
        };
        ChatProviderReply plan;
        plan.success = true;
        plan.toolCalls = {
            {QStringLiteral("call-p"),
             QStringLiteral("todo-write"),
             QJsonObject{{QStringLiteral("todos"),
                          QJsonArray{QJsonObject{
                              {QStringLiteral("content"), QStringLiteral("Yaz")},
                              {QStringLiteral("status"), QStringLiteral("completed")}}}}},
             {}}};
        provider->scriptedRequests = {plan};
        for (int i = 0; i < 16; ++i)
            provider->scriptedRequests.append(call(i));
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 24576;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        const QString goal = QStringLiteral("Bütün dosyaları düzenle");
        QList<AgentStepRecord> history;
        for (int i = 0; i < 16; ++i) {
            const auto step = runtime.nextStep(goal, history);
            QVERIFY2(step.kind == AgentStepDecision::Kind::ToolCall, qPrintable(step.reason));
            auto record = sampleRecord();
            record.index = i + 1;
            record.toolId = step.toolId;
            record.succeeded = true;
            record.observation = step.toolId == QLatin1String("read-file")
                                     ? QStringLiteral("BAS") + QString(5000, QLatin1Char('o')) +
                                           QStringLiteral("SON")
                                     : QStringLiteral("Wrote 6000 bytes.");
            history.append(record);
        }
        const auto& last = provider->requestOptions.last();
        const auto request = provider->prompts.last();
        QVERIFY(request.startsWith(goal));
        QVERIFY2(
            request.contains(QStringLiteral("write-file /w/%1.py: Succeeded, Wrote 6000 bytes.")
                                 .arg(sameFile ? QStringLiteral("f0") : QStringLiteral("yeni0"))),
            qPrintable(request));
        QVERIFY(last.toolRounds.size() >= 2 && last.toolRounds.size() < 15);
        // The two latest rounds (a read, then a write) are there; the read keeps its end.
        QCOMPARE(last.toolRounds.last().calls.first().toolId, QStringLiteral("write-file"));
        const auto& read = last.toolRounds.at(last.toolRounds.size() - 2);
        QCOMPARE(read.calls.first().toolId, QStringLiteral("read-file"));
        const auto content = read.results.first().content;
        if (sameFile) { // what it read was written over since: the old text only misleads
            QVERIFY(content.contains(QStringLiteral("left out")));
        } else { // shortened in the middle, start and end kept
            QVERIFY(content.contains(QStringLiteral("BAS")));
            QVERIFY(content.contains(QStringLiteral("SON")));
            QVERIFY(content.size() < 5000);
        }
    }

    // The project memory tool is offered only where there is a project memory.
    void projectRecordIsOfferedOnlyInAProject() {
        QTemporaryDir root;
        const auto offered = [](const LlmAgentRuntime& runtime) {
            const auto tools = runtime.availableTools();
            return std::any_of(tools.cbegin(), tools.cend(), [](const auto& tool) {
                return tool.id == QLatin1String("project-record");
            });
        };
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), nullptr);
        QVERIFY(!offered(runtime));
        runtime.setModelLedContext({}, root.path(), {});
        QVERIFY(!offered(runtime));
        QVERIFY(ProjectSpace(root.path()).ensure());
        QVERIFY(offered(runtime));
    }

    // Seen with Qwen3-1.7B: "I will run test_calc.py" and nothing ran. An asked-for action
    // that no tool took is sent back, and that request must be a tool call.
    void modelLedDescribedActionIsSentBackAsAToolCall_data() {
        QTest::addColumn<QString>("goal");
        QTest::addColumn<bool>("sentBack");
        QTest::newRow("run") << QStringLiteral(
                                    "python3 test_calc.py komutunu çalıştır ve sonucu söyle.")
                             << true;
        QTest::newRow("create") << QStringLiteral("selam.md dosyası oluştur, içine 'Merhaba' yaz.")
                                << true;
        QTest::newRow("english") << QStringLiteral("Fix the bug in calc.py") << true;
        QTest::newRow("question") << QStringLiteral("Bu betiği çalıştır mı demeliyim, düzelt mi?")
                                  << false;
        QTest::newRow("how") << QStringLiteral("Testi nasıl çalıştırırım, anlat") << false;
        QTest::newRow("past") << QStringLiteral("Dün oluşturduğun dosyayı anlat") << false;
    }
    void modelLedDescribedActionIsSentBackAsAToolCall() {
        QFETCH(QString, goal);
        QFETCH(bool, sentBack);
        auto provider = std::make_shared<FakeChatProvider>();
        provider->structuredConversation = true;
        const ChatProviderReply talk{true, QStringLiteral("Bunun için önce dosyaya bakılır."), {}};
        provider->scriptedRequests = {talk, talk, talk, talk, talk, talk, talk, talk};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 32768;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        const auto step = runtime.nextStep(goal, {});
        // Bounded: a model that still only talks gets its answer through.
        QCOMPARE(step.kind, AgentStepDecision::Kind::FinalAnswer);
        QCOMPARE(provider->requestOptions.size(), sentBack ? 7 : 1);
        QVERIFY(!provider->requestOptions.first().requireToolCall);
        if (sentBack) {
            QVERIFY(provider->requestOptions.at(1).requireToolCall);
            // Only tools that do it: a checklist or a note would satisfy the call, not the user.
            QStringList offered;
            for (const auto& tool : provider->requestOptions.at(1).tools)
                offered << tool.id;
            QVERIFY(offered.contains(QTest::currentDataTag() == QByteArray("run")
                                         ? QStringLiteral("run-command")
                                         : QStringLiteral("write-file")));
            QVERIFY(!offered.contains(QStringLiteral("todo-write")));
            QVERIFY(!offered.contains(QStringLiteral("project-record")));
            QVERIFY(provider->requestOptions.at(1).continuationNote.contains(
                QStringLiteral("no tool has done it")));
        }
    }

    // The last command failed and the answer is silent about it: asked once, with the error.
    void modelLedFailedCommandIsNotPassedOver_data() {
        QTest::addColumn<QString>("answer");
        QTest::addColumn<bool>("sentBack");
        QTest::newRow("silent") << QStringLiteral("Her şey hazır.") << true;
        QTest::newRow("admitted") << QStringLiteral("Test başarısız oldu: add hatali.") << false;
    }
    void modelLedFailedCommandIsNotPassedOver() {
        QFETCH(QString, answer);
        QFETCH(bool, sentBack);
        auto provider = std::make_shared<FakeChatProvider>();
        provider->structuredConversation = true;
        const ChatProviderReply reply{true, answer, {}};
        provider->scriptedRequests = {reply, reply};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 32768;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        auto failed = sampleRecord();
        failed.succeeded = false;
        failed.statusText = QStringLiteral("Failed");
        failed.observation = QStringLiteral("AssertionError: add hatali");
        const auto step = runtime.nextStep(QStringLiteral("testi çalıştır"), {failed});
        QCOMPARE(step.kind, AgentStepDecision::Kind::FinalAnswer);
        QCOMPARE(provider->requestOptions.size(), sentBack ? 2 : 1);
        if (sentBack)
            QVERIFY(provider->requestOptions.at(1).continuationNote.contains(
                QStringLiteral("add hatali")));
        // The user asked to run it, not to repair what it found.
        if (sentBack)
            QVERIFY(provider->requestOptions.at(1).continuationNote.contains(
                QStringLiteral("Do not change any file")));
    }

    // Small models write "/w/ hesap.py"; the file must not get a name starting with a space.
    void modelLedPathsLoseStraySpaces() {
        QTemporaryDir root;
        QFile odd(root.filePath(QStringLiteral(" kasten.txt")));
        QVERIFY(odd.open(QIODevice::WriteOnly));
        odd.close();
        const auto pathFor = [&](const QString& path) {
            auto provider = std::make_shared<FakeChatProvider>();
            provider->structuredConversation = true;
            ChatProviderReply read;
            read.success = true;
            read.toolCalls = {{QStringLiteral("c"),
                               QStringLiteral("read-file"),
                               QJsonObject{{QStringLiteral("path"), path}},
                               {}}};
            provider->scriptedRequests = {read};
            LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
            ModelBinding binding;
            binding.capabilities.contextWindow = 32768;
            binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
            runtime.bindModel(binding, provider);
            runtime.setModelLedContext({}, root.path(), {});
            return runtime.nextStep(QStringLiteral("oku"), {}).arguments.first().value;
        };
        QCOMPARE(pathFor(root.path() + QStringLiteral("/ hesap.py")),
                 root.path() + QStringLiteral("/hesap.py"));
        QCOMPARE(pathFor(QStringLiteral(" alt klasör/a.py ")), QStringLiteral("alt klasör/a.py"));
        // A file that really has such a name stays reachable.
        QCOMPARE(pathFor(root.path() + QStringLiteral("/ kasten.txt")),
                 root.path() + QStringLiteral("/ kasten.txt"));
    }

    // A small folder is listed with the task, so "README.md" is read instead of looked up in
    // the map (which made Qwen3-1.7B say the file does not exist).
    void modelLedTaskListsASmallFolder() {
        QTemporaryDir root;
        for (const auto* name : {"README.md", "calc.py"}) {
            QFile file(root.filePath(QLatin1String(name)));
            QVERIFY(file.open(QIODevice::WriteOnly));
        }
        auto provider = std::make_shared<FakeChatProvider>();
        provider->structuredConversation = true;
        provider->scriptedRequests = {ChatProviderReply{true, QStringLiteral("Tamam"), {}}};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 32768;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        runtime.setModelLedContext({}, root.path(), {});
        runtime.nextStep(QStringLiteral("Selam"), {});
        QVERIFY(provider->prompts.first().contains(
            QStringLiteral("Files in this folder: README.md, calc.py.")));
        QVERIFY(!provider->prompts.first().contains(QStringLiteral("harita.md")));
    }

    // What is still missing decides the tools of the forced request: the second file that was
    // asked for, a new run after a change, a repair while the check fails.
    void modelLedUnfinishedWorkNamesTheNextStep_data() {
        QTest::addColumn<QString>("goal");
        QTest::addColumn<QStringList>("done"); // tool ids; "!" marks a failure
        QTest::addColumn<QString>("asks");
        QTest::addColumn<QString>("offers");
        QTest::newRow("second-file")
            << "hesap.py oluştur, test_hesap.py dosyasına testini koy." << QStringList{"write-file"}
            << "work on test_hesap.py" << "write-file";
        QTest::newRow("run-after-change")
            << "calc.py içindeki hatayı düzelt ve doğrula"
            << QStringList{"run-command!", "edit-file"} << "run it again" << "run-command";
        QTest::newRow("repair") << "calc.py içindeki hatayı düzelt ve doğrula"
                                << QStringList{"edit-file", "run-command!"} << "still fails"
                                << "edit-file";
        QTest::newRow("finished") << "calc.py içindeki hatayı düzelt ve doğrula"
                                  << QStringList{"edit-file", "run-command"} << "" << "";
        // Saving a note after the test is not a change that needs the test again.
        QTest::newRow("noted-after-the-run")
            << "calc.py içindeki hatayı düzelt ve doğrula"
            << QStringList{"edit-file", "run-command", "project-record"} << "" << "";
        QTest::newRow("only-recorded")
            << "Bu kararı projeye ekle" << QStringList{"project-record"} << "" << "";
        QTest::newRow("deleted-file-stays-away")
            << "eski.py dosyasını sil" << QStringList{"delete-file"} << "" << "";
        // "Klasördeki dosyaları listeleyeceğim." and nothing more: promised, not done.
        QTest::newRow("promise") << "Bu klasörde hangi dosyalar var?" << QStringList{}
                                 << "said you would" << "list-directory";
        QTest::newRow("only-run-may-fail")
            << "test_calc.py komutunu çalıştır" << QStringList{"run-command!"} << "" << "";
    }
    void modelLedUnfinishedWorkNamesTheNextStep() {
        QFETCH(QString, goal);
        QFETCH(QStringList, done);
        QFETCH(QString, asks);
        QFETCH(QString, offers);
        QTemporaryDir root;
        for (const auto* name : {"calc.py", "test_calc.py", "hesap.py"}) {
            QFile file(root.filePath(QLatin1String(name)));
            QVERIFY(file.open(QIODevice::WriteOnly));
        }
        auto provider = std::make_shared<FakeChatProvider>();
        provider->structuredConversation = true;
        const bool promise = asks == QLatin1String("said you would");
        const ChatProviderReply talk{true,
                                     promise ? QStringLiteral("Dosyaları listeleyeceğim.")
                                             : QStringLiteral("Bir hata var."),
                                     {}};
        for (int i = 0; i < 9; ++i)
            provider->scriptedRequests.append(talk);
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 32768;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        runtime.setModelLedContext({}, root.path(), {});
        QList<AgentStepRecord> history;
        for (auto id : done) {
            auto record = sampleRecord();
            record.index = int(history.size()) + 1;
            record.succeeded = !id.endsWith(QLatin1Char('!'));
            record.toolId = id.remove(QLatin1Char('!'));
            history.append(record);
        }
        runtime.nextStep(goal, history);
        if (asks.isEmpty()) {
            QCOMPARE(provider->requestOptions.size(), 1);
            return;
        }
        const auto& forced = provider->requestOptions.at(1);
        QVERIFY(forced.requireToolCall);
        QVERIFY2(forced.continuationNote.contains(asks), qPrintable(forced.continuationNote));
        const auto tool = std::find_if(forced.tools.cbegin(), forced.tools.cend(),
                                       [&](const auto& entry) { return entry.id == offers; });
        QVERIFY(tool != forced.tools.cend());
        if (promise) // a question never leads to a forced change
            QVERIFY(std::none_of(forced.tools.cbegin(), forced.tools.cend(), [](const auto& entry) {
                return entry.id == QLatin1String("write-file") ||
                       entry.id == QLatin1String("run-command");
            }));
        if (offers == QLatin1String("edit-file")) {
            const auto paths = tool->inputSchema.value("properties")
                                   .toObject()
                                   .value("path")
                                   .toObject()
                                   .value("enum")
                                   .toArray();
            QVERIFY(paths.contains(root.filePath(QStringLiteral("calc.py"))));
            QVERIFY(!paths.contains(root.filePath(QStringLiteral("calcul.py"))));
        }
    }

    // Seen with Qwen3-1.7B: the work was done, then the same note was saved again and the
    // run ended as "stuck". Now it is asked for its answer, with no tool left to repeat.
    void modelLedRepeatedSuccessEndsInAnAnswer() {
        auto provider = std::make_shared<FakeChatProvider>();
        provider->structuredConversation = true;
        ChatProviderReply read;
        read.success = true;
        read.toolCalls = {{QStringLiteral("a"),
                           QStringLiteral("read-file"),
                           QJsonObject{{QStringLiteral("path"), QStringLiteral("/w/a.py")}},
                           {}}};
        auto again = read;
        again.toolCalls.first().callId = QStringLiteral("b");
        ChatProviderReply answer{true, QStringLiteral("a.py boş."), {}};
        provider->scriptedRequests = {read, again};
        provider->scriptedPlainResults = {answer}; // the request without tools
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 32768;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        const auto goal = QStringLiteral("a.py'de ne var?");
        QCOMPARE(runtime.nextStep(goal, {}).toolId, QStringLiteral("read-file"));
        auto record = sampleRecord();
        record.toolId = QStringLiteral("read-file");
        record.succeeded = true;
        const auto step = runtime.nextStep(goal, {record});
        QCOMPARE(step.kind, AgentStepDecision::Kind::FinalAnswer);
        QCOMPARE(step.answer, answer.message);
        QVERIFY(provider->requestOptions.last().tools.isEmpty());
        QVERIFY(!provider->requestOptions.last().nativeToolCalling);
        QVERIFY(provider->requestOptions.last().continuationNote.contains(
            QStringLiteral("already done")));
    }

    void modelLedQuestionNeedsNoPlan() {
        auto provider = std::make_shared<FakeChatProvider>();
        provider->structuredConversation = true;
        ChatProviderReply answer{true, QStringLiteral("Add edge-case tests."), {}};
        provider->scriptedRequests = {answer};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 32768;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        const auto decision = runtime.nextStep(QStringLiteral("Which tests should we add?"), {});
        QCOMPARE(decision.kind, AgentStepDecision::Kind::FinalAnswer);
        QCOMPARE(provider->requestOptions.size(), 1);
        QVERIFY(provider->requestOptions.first().continuationNote.isEmpty());
    }

    // Earlier English answers must not pull the model into English: the user's language is
    // named in the instructions and again in the message the model answers.
    void modelLedKeepsTheUsersLanguageOverEnglishHistory() {
        auto provider = std::make_shared<FakeChatProvider>();
        provider->structuredConversation = true;
        provider->scriptedRequests = {ChatProviderReply{true, QStringLiteral("Tamam."), {}},
                                      ChatProviderReply{true, QStringLiteral("Sure."), {}}};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 32768;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        ChatMessage asked;
        asked.role = ChatRole::User;
        asked.content = QStringLiteral("main.rs dosyasını incele");
        ChatMessage english;
        english.role = ChatRole::Assistant;
        english.content = QStringLiteral("I've examined the file; no changes are needed.");
        runtime.setModelLedContext({asked, english}, {}, {});
        // No Turkish letters in this message; the user's previous turn decides.
        runtime.nextStep(QStringLiteral("neden ingilizce cevap veriyorsun"), {});
        QVERIFY(
            provider->requestOptions.last().systemPrompt.contains(QStringLiteral("in Turkish")));
        QVERIFY(provider->prompts.last().endsWith(QStringLiteral("(Yanıtını Türkçe yaz.)")));

        runtime.setModelLedContext({}, {}, {});
        runtime.nextStep(QStringLiteral("Which tests should we add?"), {});
        QVERIFY(
            !provider->requestOptions.last().systemPrompt.contains(QStringLiteral("in Turkish")));
        QVERIFY(!provider->prompts.last().contains(QStringLiteral("Türkçe")));
    }

    void modelLedRejectedCallGetsOneCorrection() {
        auto provider = std::make_shared<FakeChatProvider>();
        provider->structuredConversation = true;
        ChatProviderReply unknown;
        unknown.success = true;
        unknown.toolCalls = {
            {QStringLiteral("call-1"), QStringLiteral("no-such-tool"), QJsonObject{}, {}}};
        ChatProviderReply answer{true, QStringLiteral("I cannot do that here."), {}};
        provider->scriptedRequests = {unknown, answer};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 32768;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        const auto decision = runtime.nextStep(QStringLiteral("Do it"), {});
        QCOMPARE(decision.kind, AgentStepDecision::Kind::FinalAnswer);
        QCOMPARE(decision.grounding, GroundingMode::Context);
        QCOMPARE(provider->requestOptions.size(), 2);
        QVERIFY(provider->requestOptions.last().continuationNote.contains(
            QStringLiteral("rejected and did not run")));
    }

    void nativeProseAfterSuccessfulToolUseIsTheFinalAnswer() {
        // As in other tool-calling agents, a plain reply without tool calls after successful
        // work ends the run. It is offered as a verified final, so the loop's evidence gate
        // still checks it; no extra JSON round trip is needed.
        auto provider = std::make_shared<FakeChatProvider>();
        ChatProviderReply call;
        call.success = true;
        call.toolCalls = {{QStringLiteral("call-1"),
                           QStringLiteral("read-file"),
                           QJsonObject{{QStringLiteral("path"), QStringLiteral("audit.txt")}},
                           {}}};
        ChatProviderReply final;
        final.success = true;
        final.message = QStringLiteral("The audit file contains a greeting.");
        provider->scriptedRequests = {call, final};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 131072;
        binding.capabilities.provenance.contextWindow = ModelMetadataSource::ProgrammaticMetadata;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        QCOMPARE(runtime.nextStep(QStringLiteral("Read audit.txt"), {}).kind,
                 AgentStepDecision::Kind::ToolCall);

        auto observation = std::make_shared<StructuredObservation>();
        observation->kind = StructuredObservationKind::FileContent;
        observation->data = {{QStringLiteral("path"), QStringLiteral("audit.txt")},
                             {QStringLiteral("content"), QStringLiteral("hello audit")}};
        EvidenceRecord evidence;
        evidence.toolId = QStringLiteral("read-file");
        evidence.toolCallId = QStringLiteral("call-1");
        evidence.stepIndex = 1;
        evidence.domain = ObservationDomain::FileSystem;
        evidence.resource = QStringLiteral("audit.txt");
        evidence.outcome = EvidenceOutcome::Verified;
        evidence.structuredObservation = observation;
        runtime.setEvidence({evidence});

        auto record = sampleRecord();
        record.toolId = QStringLiteral("read-file");
        record.observation = QStringLiteral("hello audit");
        record.succeeded = true;
        const auto answer = runtime.nextStep(QStringLiteral("Read audit.txt"), {record});
        QCOMPARE(provider->requestOptions.size(), 2);
        QCOMPARE(answer.kind, AgentStepDecision::Kind::FinalAnswer);
        QCOMPARE(answer.answer, final.message);
        QCOMPARE(answer.grounding, GroundingMode::Verified);
        QVERIFY(answer.groundingDeclared);
        // The instructions ask for plain text when done, not a mandatory JSON decision.
        QVERIFY(provider->prompts.first().contains(QStringLiteral("reply to the user in plain")));
    }

    void malformedNativeBlockerPreservesDenialContext() {
        auto provider = std::make_shared<FakeChatProvider>();
        ChatProviderReply prose{
            true, QStringLiteral("The requested path is outside the workspace."), {}};
        provider->scriptedRequests = {prose, prose};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 131072;
        binding.capabilities.provenance.contextWindow = ModelMetadataSource::ProgrammaticMetadata;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        auto denied = sampleRecord();
        denied.statusText = QStringLiteral("Blocked");
        denied.succeeded = false;
        denied.failureCategory = ToolFailureCategory::SecurityDenied;
        const auto result =
            runtime.nextStep(QStringLiteral("Create the requested folder"), {denied});
        QCOMPARE(provider->prompts.size(), 2);
        QCOMPARE(result.kind, AgentStepDecision::Kind::GiveUp);
        QCOMPARE(result.failure, AgentStepFailure::CompletionIndeterminate);
        QVERIFY(result.answer.isEmpty());
        QVERIFY(result.reason.contains(QStringLiteral("no final/giveup decision was accepted")));
        QVERIFY(result.reason.contains(QStringLiteral("active workspace scope")));
    }

    void incompleteHiddenScopeKeepsCanonicalRepresentation() {
        auto provider = std::make_shared<FakeChatProvider>();
        const QJsonObject explanation{
            {QStringLiteral("explanations"),
             QJsonArray{QJsonObject{
                 {QStringLiteral("interpretation"), QStringLiteral("No hidden files exist.")},
                 {QStringLiteral("evidence"),
                  QJsonArray{QJsonObject{{QStringLiteral("call_id"), QStringLiteral("call-1")},
                                         {QStringLiteral("quote"), QStringLiteral("alpha")}}}}}}}};
        provider->scriptedReply = QString::fromUtf8(
            QJsonDocument(
                QJsonObject{
                    {QStringLiteral("action"), QStringLiteral("final")},
                    {QStringLiteral("grounding"), QStringLiteral("verified")},
                    {QStringLiteral("answer"),
                     QString::fromUtf8(QJsonDocument(explanation).toJson(QJsonDocument::Compact))}})
                .toJson(QJsonDocument::Compact));
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 131072;
        binding.capabilities.provenance.contextWindow = ModelMetadataSource::ProgrammaticMetadata;
        runtime.bindModel(binding, provider);

        auto file = std::make_shared<StructuredObservation>();
        file->kind = StructuredObservationKind::FileContent;
        file->data = {{QStringLiteral("path"), QStringLiteral("dir/alpha.txt")},
                      {QStringLiteral("content"), QStringLiteral("alpha")}};
        EvidenceRecord fileEvidence;
        fileEvidence.toolId = QStringLiteral("read-file");
        fileEvidence.toolCallId = QStringLiteral("call-1");
        fileEvidence.stepIndex = 1;
        fileEvidence.domain = ObservationDomain::FileSystem;
        fileEvidence.resource = QStringLiteral("dir/alpha.txt");
        fileEvidence.outcome = EvidenceOutcome::Verified;
        fileEvidence.structuredObservation = file;

        auto listing = std::make_shared<StructuredObservation>();
        listing->kind = StructuredObservationKind::DirectoryListing;
        listing->data = {{QStringLiteral("scope"), QStringLiteral("dir")},
                         {QStringLiteral("hiddenEntriesPolicy"), QStringLiteral("excluded")},
                         {QStringLiteral("complete"), true},
                         {QStringLiteral("truncated"), false},
                         {QStringLiteral("cancelled"), false},
                         {QStringLiteral("permissionLimited"), false},
                         {QStringLiteral("issues"), QJsonArray{}},
                         {QStringLiteral("followSymlinks"), false},
                         {QStringLiteral("skippedSymlinks"), 0},
                         {QStringLiteral("entries"), QJsonArray{}}};
        EvidenceRecord listingEvidence;
        listingEvidence.toolId = QStringLiteral("list-directory");
        listingEvidence.toolCallId = QStringLiteral("call-2");
        listingEvidence.stepIndex = 2;
        listingEvidence.domain = ObservationDomain::FileSystem;
        listingEvidence.resource = QStringLiteral("dir");
        listingEvidence.outcome = EvidenceOutcome::Verified;
        listingEvidence.structuredObservation = listing;
        runtime.setEvidence({fileEvidence, listingEvidence});

        const auto answer = runtime.nextStep(QStringLiteral("Are there hidden files?"), {});
        QCOMPARE(answer.kind, AgentStepDecision::Kind::FinalAnswer);
        QCOMPARE(answer.grounding, GroundingMode::Verified);
        QVERIFY(answer.answer != provider->scriptedReply);
        QVERIFY(!answer.answer.contains(QStringLiteral("No hidden files exist")));
        QVERIFY(answer.answer.contains(QStringLiteral("Observed entries in \"dir\"")));
        QVERIFY(answer.answer.contains(QStringLiteral("hidden entries excluded")));
    }

    void nativeProviderCanAnswerWithoutToolsOrEvidence() {
        auto provider = std::make_shared<FakeChatProvider>();
        ChatProviderReply reply;
        reply.success = true;
        reply.message = QStringLiteral("Hello! How can I help?");
        provider->scriptedRequests = {reply};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 131072;
        binding.capabilities.provenance.contextWindow = ModelMetadataSource::ProgrammaticMetadata;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        runtime.setObservationIntent({});
        const auto decision = runtime.nextStep(QStringLiteral("hello"), {});
        QCOMPARE(decision.kind, AgentStepDecision::Kind::FinalAnswer);
        QCOMPARE(decision.grounding, GroundingMode::Context);
        QVERIFY(decision.toolId.isEmpty());
    }

    void allExposedDescriptorsResolveWithoutDanglingMetadata() {
        const auto tools = BuiltInToolProvider::descriptors();
        FakeChatProvider provider;
        LlmAgentRuntime runtime(tools, &provider);
        const auto exposed = runtime.availableTools();
        QVERIFY(!exposed.isEmpty());
        for (const auto& tool : exposed) {
            QVERIFY(tool.enabled);
            QVERIFY(tool.exposedToModel);
            QVERIFY(toolSupportedOnCurrentPlatform(tool));
            QJsonObject arguments;
            const auto properties = tool.inputSchema.value("properties").toObject();
            for (const auto& required : tool.inputSchema.value("required").toArray()) {
                const auto name = required.toString();
                const auto field = properties.value(name).toObject();
                const auto choices = field.value("enum").toArray();
                const auto type = field.value("type").toString();
                arguments.insert(name, !choices.isEmpty()  ? choices.first()
                                       : type == "integer" ? QJsonValue(1)
                                       : type == "array"   ? QJsonValue(QJsonArray{})
                                       : type == "object"  ? QJsonValue(QJsonObject{})
                                                           : QJsonValue("fixture"));
            }
            provider.scriptedReply = QString::fromUtf8(
                QJsonDocument(
                    QJsonObject{{"action", "tool"}, {"tool", tool.id}, {"args", arguments}})
                    .toJson(QJsonDocument::Compact));
            const auto decision = runtime.nextStep(QStringLiteral("explicit tool request"), {});
            QCOMPARE(decision.kind, AgentStepDecision::Kind::ToolCall);
            QCOMPARE(decision.toolId, tool.id);
            QCOMPARE(decision.toolName, tool.name);
            QCOMPARE(decision.riskLevel, tool.riskLevel);
            QCOMPARE(decision.executionMode, tool.executionMode);
        }
        const auto appLaunch =
            std::find_if(tools.cbegin(), tools.cend(), [](const ToolDescriptor& t) {
                return t.id == QLatin1String("app-launch");
            });
        QVERIFY(appLaunch != tools.cend());
#if !defined(Q_OS_MACOS) && !defined(Q_OS_WIN)
        // On Linux, app-launch detached desktop launching has no sandbox guarantee;
        // it must never be advertised as exposed or available.
        QVERIFY(!toolSupportedOnCurrentPlatform(*appLaunch));
        QVERIFY(std::none_of(exposed.cbegin(), exposed.cend(), [](const ToolDescriptor& t) {
            return t.id == QLatin1String("app-launch");
        }));
#else
        QVERIFY(toolSupportedOnCurrentPlatform(*appLaunch));
        QVERIFY(std::any_of(exposed.cbegin(), exposed.cend(), [](const ToolDescriptor& t) {
            return t.id == QLatin1String("app-launch");
        }));
#endif
    }

    void unsupportedPlatformCapabilityFailsClosedWithoutDispatch() {
        // Deterministic fixture: tool explicitly marked Unsupported on all platforms.
        ToolDescriptor unsupportedProbe;
        unsupportedProbe.id = QStringLiteral("unsupported-probe");
        unsupportedProbe.name = QStringLiteral("Unsupported Platform Probe");
        unsupportedProbe.category = QStringLiteral("System");
        unsupportedProbe.description =
            QStringLiteral("A capability not available on this platform.");
        unsupportedProbe.riskLevel = ToolRiskLevel::High;
        unsupportedProbe.executionMode = ToolExecutionMode::Local;
        unsupportedProbe.enabled = true;
        unsupportedProbe.exposedToModel = true;
        unsupportedProbe.inputSchema = QJsonObject{
            {QStringLiteral("type"), QStringLiteral("object")},
            {QStringLiteral("properties"),
             QJsonObject{{QStringLiteral("command"),
                          QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}}}},
            {QStringLiteral("required"), QJsonArray{QStringLiteral("command")}}};
        unsupportedProbe.platforms.linux = ToolPlatformSupport::Unsupported;
        unsupportedProbe.platforms.macOS = ToolPlatformSupport::Unsupported;
        unsupportedProbe.platforms.windows = ToolPlatformSupport::Unsupported;

        QVERIFY(!toolSupportedOnCurrentPlatform(unsupportedProbe));

        auto catalog = BuiltInToolProvider::descriptors();
        catalog.append(unsupportedProbe);

        FakeChatProvider provider;
        LlmAgentRuntime runtime(catalog, &provider);

        // 1. Must never be exposed/advertised as available to the model.
        const auto available = runtime.availableTools();
        QVERIFY(std::none_of(available.cbegin(), available.cend(), [](const ToolDescriptor& t) {
            return t.id == QLatin1String("unsupported-probe");
        }));

        // 2. Unsolicited model proposal for this unsupported capability must fail closed.
        provider.scriptedReply = QStringLiteral("{\"action\":\"tool\",\"tool\":\"unsupported-"
                                                "probe\",\"args\":{\"command\":\"status\"}}");

        const auto decision = runtime.nextStep(QStringLiteral("run unsupported capability"), {});
        // Expected terminal outcome: GiveUp, never ToolCall.
        QCOMPARE(decision.kind, AgentStepDecision::Kind::GiveUp);
        // No unauthorized tool dispatch.
        QVERIFY(decision.toolId.isEmpty());
        // No invented success or LLM acceptance.
        QVERIFY(!runtime.lastDecisionUsedLlm());
        // Bounded retry attempts: exactly initial proposal + 1 repair attempt, no infinite loop.
        QCOMPARE(provider.prompts.size(), 2);
        QVERIFY(provider.prompts.last().contains(QStringLiteral("Return one valid JSON action.")));

#if !defined(Q_OS_MACOS) && !defined(Q_OS_WIN)
        // Linux-specific regression check for app-launch
        provider.prompts.clear();
        provider.scriptedReply = QStringLiteral(
            "{\"action\":\"tool\",\"tool\":\"app-launch\",\"args\":{\"app\":\"calculator\"}}");
        const auto linuxDecision = runtime.nextStep(QStringLiteral("launch calculator"), {});
        QCOMPARE(linuxDecision.kind, AgentStepDecision::Kind::GiveUp);
        QVERIFY(linuxDecision.toolId.isEmpty());
        QVERIFY(!runtime.lastDecisionUsedLlm());
        QCOMPARE(provider.prompts.size(), 2);
#endif
    }

    void disabledAndInternalToolsAreNeverAdvertisedOrDispatched() {
        ToolDescriptor disabledProbe;
        disabledProbe.id = QStringLiteral("disabled-probe");
        disabledProbe.name = QStringLiteral("Disabled Probe");
        disabledProbe.category = QStringLiteral("System");
        disabledProbe.description = QStringLiteral("Administratively disabled tool.");
        disabledProbe.riskLevel = ToolRiskLevel::Low;
        disabledProbe.executionMode = ToolExecutionMode::Local;
        disabledProbe.enabled = false;
        disabledProbe.exposedToModel = true;
        disabledProbe.inputSchema = QJsonObject{{QStringLiteral("type"), QStringLiteral("object")}};

        ToolDescriptor internalProbe;
        internalProbe.id = QStringLiteral("internal-probe");
        internalProbe.name = QStringLiteral("Internal Probe");
        internalProbe.category = QStringLiteral("Agent");
        internalProbe.description = QStringLiteral("Internal metadata tool; not for model.");
        internalProbe.riskLevel = ToolRiskLevel::Low;
        internalProbe.executionMode = ToolExecutionMode::MetadataOnly;
        internalProbe.enabled = true;
        internalProbe.exposedToModel = false;
        internalProbe.inputSchema = QJsonObject{{QStringLiteral("type"), QStringLiteral("object")}};

        auto catalog = BuiltInToolProvider::descriptors();
        catalog.append(disabledProbe);
        catalog.append(internalProbe);

        FakeChatProvider provider;
        LlmAgentRuntime runtime(catalog, &provider);

        // Neither disabled nor internal tools may be visible in available tools.
        const auto available = runtime.availableTools();
        QVERIFY(std::none_of(available.cbegin(), available.cend(), [](const ToolDescriptor& t) {
            return t.id == QLatin1String("disabled-probe");
        }));
        QVERIFY(std::none_of(available.cbegin(), available.cend(), [](const ToolDescriptor& t) {
            return t.id == QLatin1String("internal-probe");
        }));
        // Built-in local-plan-summary is also internal and must never be exposed.
        QVERIFY(std::none_of(available.cbegin(), available.cend(), [](const ToolDescriptor& t) {
            return t.id == QLatin1String("local-plan-summary");
        }));

        // Attempting to invoke disabled tool fails closed.
        provider.scriptedReply =
            QStringLiteral("{\"action\":\"tool\",\"tool\":\"disabled-probe\",\"args\":{}}");
        auto decision = runtime.nextStep(QStringLiteral("invoke disabled"), {});
        QCOMPARE(decision.kind, AgentStepDecision::Kind::GiveUp);
        QVERIFY(decision.toolId.isEmpty());
        QVERIFY(!runtime.lastDecisionUsedLlm());

        // Attempting to invoke internal tool fails closed.
        provider.scriptedReply =
            QStringLiteral("{\"action\":\"tool\",\"tool\":\"internal-probe\",\"args\":{}}");
        decision = runtime.nextStep(QStringLiteral("invoke internal"), {});
        QCOMPARE(decision.kind, AgentStepDecision::Kind::GiveUp);
        QVERIFY(decision.toolId.isEmpty());
        QVERIFY(!runtime.lastDecisionUsedLlm());
    }

    void missingHandlerOrUnavailableIntegrationFailsClosedInRegistry() {
        InMemoryToolRegistry registry;

        // 1. Tool descriptor with missing handler (nullptr).
        ToolDescriptor missingHandlerTool;
        missingHandlerTool.id = QStringLiteral("missing-handler-tool");
        missingHandlerTool.name = QStringLiteral("Missing Handler Tool");
        missingHandlerTool.category = QStringLiteral("System");
        missingHandlerTool.description = QStringLiteral("Tool without execution handler.");
        missingHandlerTool.enabled = true;
        missingHandlerTool.exposedToModel = true;
        missingHandlerTool.inputSchema =
            QJsonObject{{QStringLiteral("type"), QStringLiteral("object")}};
        missingHandlerTool.platforms = {ToolPlatformSupport::Supported,
                                        ToolPlatformSupport::Supported,
                                        ToolPlatformSupport::Supported};
        QVERIFY(registry.registerTool(missingHandlerTool));

        // 2. Tool descriptor with unavailable OS integration.
        ToolDescriptor unavailableOsTool;
        unavailableOsTool.id = QStringLiteral("unavailable-os-tool");
        unavailableOsTool.name = QStringLiteral("Unavailable OS Tool");
        unavailableOsTool.category = QStringLiteral("System");
        unavailableOsTool.description = QStringLiteral("Tool requiring missing OS service.");
        unavailableOsTool.enabled = true;
        unavailableOsTool.exposedToModel = true;
        unavailableOsTool.inputSchema =
            QJsonObject{{QStringLiteral("type"), QStringLiteral("object")}};
        unavailableOsTool.platforms = {ToolPlatformSupport::Supported,
                                       ToolPlatformSupport::Supported,
                                       ToolPlatformSupport::Supported};

        class FixtureUnavailableHandler final : public IToolHandler {
        public:
            QString unavailableReason() const override {
                return QStringLiteral("Fixture OS service is not present in this session.");
            }
            IToolExecutor::Cancel execute(const ToolExecutionRequest&, const QString&,
                                          const QString&, IToolExecutor::Output,
                                          IToolExecutor::Completion completion) override {
                completion({ToolExecutionStatus::Failed, unavailableReason()});
                return {};
            }
        };

        auto mockHandler = std::make_shared<FixtureUnavailableHandler>();
        QVERIFY(registry.registerTool(IToolRegistry::Registration{unavailableOsTool, mockHandler}));

        // Both are registered in registry listTools(), but excluded from enabledTools().
        QCOMPARE(registry.listTools().size(), 2);
        QCOMPARE(registry.enabledTools().size(), 0);

        FakeChatProvider provider;
        LlmAgentRuntime runtime({}, &provider);
        runtime.setToolRegistry(&registry);

        // Neither tool may be available to the agent runtime.
        QCOMPARE(runtime.availableTools().size(), 0);

        // Attempting to invoke missing-handler tool must fail closed with GiveUp.
        provider.scriptedReply =
            QStringLiteral("{\"action\":\"tool\",\"tool\":\"missing-handler-tool\",\"args\":{}}");
        auto decision = runtime.nextStep(QStringLiteral("run missing handler"), {});
        QCOMPARE(decision.kind, AgentStepDecision::Kind::GiveUp);
        QVERIFY(decision.toolId.isEmpty());
        QVERIFY(!runtime.lastDecisionUsedLlm());

        // Attempting to invoke unavailable OS integration tool must fail closed with GiveUp.
        provider.scriptedReply =
            QStringLiteral("{\"action\":\"tool\",\"tool\":\"unavailable-os-tool\",\"args\":{}}");
        decision = runtime.nextStep(QStringLiteral("run unavailable os"), {});
        QCOMPARE(decision.kind, AgentStepDecision::Kind::GiveUp);
        QVERIFY(decision.toolId.isEmpty());
        QVERIFY(!runtime.lastDecisionUsedLlm());
    }

    void descriptorSchemaIdentityAndPlatformContract() {
        const auto tools = BuiltInToolProvider::descriptors();
        QVERIFY(tools.size() >= 38);
        for (const auto& tool : tools) {
            QVERIFY(!tool.id.trimmed().isEmpty());
            QVERIFY(!tool.name.trimmed().isEmpty());
            QVERIFY(!tool.category.trimmed().isEmpty());
            QVERIFY(!tool.description.trimmed().isEmpty());

            // Schema identity: valid JSON Schema object.
            QCOMPARE(tool.inputSchema.value(QStringLiteral("type")).toString(),
                     QStringLiteral("object"));
            const auto properties = tool.inputSchema.value(QStringLiteral("properties")).toObject();
            const auto required = tool.inputSchema.value(QStringLiteral("required")).toArray();
            for (const auto& req : required) {
                QVERIFY2(
                    properties.contains(req.toString()),
                    qPrintable(QStringLiteral(
                                   "Tool %1 required property %2 missing from schema properties")
                                   .arg(tool.id, req.toString())));
            }

            // Platform support contract: every platform entry is classified.
            const auto validPlatformSupport = [](ToolPlatformSupport s) {
                return s == ToolPlatformSupport::Supported ||
                       s == ToolPlatformSupport::PartiallySupported ||
                       s == ToolPlatformSupport::Unsupported;
            };
            QVERIFY(validPlatformSupport(tool.platforms.macOS));
            QVERIFY(validPlatformSupport(tool.platforms.linux));
            QVERIFY(validPlatformSupport(tool.platforms.windows));

            // Platform invariants.
            if (tool.id == QLatin1String("app-launch")) {
                QCOMPARE(tool.platforms.linux, ToolPlatformSupport::Unsupported);
            }
        }
    }

    void repairsArgumentsAgainstRegisteredSchemaBeforeExecution() {
        FakeChatProvider provider;
        provider.scriptedPlainReplies = {
            QStringLiteral("{\"action\":\"tool\",\"tool\":\"read-file\",\"args\":{\"filename\":"
                           "\"audit.txt\"}}"),
            QStringLiteral(
                "{\"action\":\"tool\",\"tool\":\"read-file\",\"args\":{\"path\":\"audit.txt\"}}")};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), &provider);
        const auto decision = runtime.nextStep(QStringLiteral("read audit.txt"), {});
        QCOMPARE(decision.kind, AgentStepDecision::Kind::ToolCall);
        QCOMPARE(decision.arguments.first().id, QStringLiteral("path"));
        QCOMPARE(provider.prompts.size(), 2);
        QVERIFY(
            provider.prompts.last().contains(QStringLiteral("Invalid arguments for read-file")));
    }

    void nativeArgumentRepairDoesNotPublishUnexecutedCalls() {
        auto provider = std::make_shared<FakeChatProvider>();
        ChatProviderReply invalid;
        invalid.success = true;
        invalid.toolCalls.append(
            {QStringLiteral("bad-call"),
             QStringLiteral("read-file"),
             QJsonObject{{QStringLiteral("filename"), QStringLiteral("audit.txt")}},
             {}});
        ChatProviderReply corrected;
        corrected.success = true;
        corrected.toolCalls.append(
            {QStringLiteral("good-call"),
             QStringLiteral("read-file"),
             QJsonObject{{QStringLiteral("path"), QStringLiteral("audit.txt")}},
             {}});
        ChatProviderReply final;
        final.success = true;
        final.message =
            R"({"action":"final","grounding":"verified","claims":[],"answer":"Observed audit content."})";
        provider->scriptedRequests = {invalid, corrected, final};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 131072;
        binding.capabilities.provenance.contextWindow = ModelMetadataSource::ProgrammaticMetadata;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        const auto tool = runtime.nextStep(QStringLiteral("Read audit.txt"), {});
        QCOMPARE(tool.kind, AgentStepDecision::Kind::ToolCall);
        QCOMPARE(provider->requestOptions.size(), 2);
        QVERIFY(provider->requestOptions.at(1).priorToolCalls.isEmpty());
        QVERIFY(provider->requestOptions.at(1).toolResults.isEmpty());
        auto record = sampleRecord();
        record.toolId = QStringLiteral("read-file");
        record.observation =
            QString(11970, QLatin1Char('x')) + QStringLiteral("\nTEST_FAILURE: expected 5 got -1");
        const auto answer = runtime.nextStep(QStringLiteral("Read audit.txt"), {record});
        QCOMPARE(answer.kind, AgentStepDecision::Kind::FinalAnswer);
        QCOMPARE(provider->requestOptions.last().toolResults.size(), 1);
        QCOMPARE(provider->requestOptions.last().toolResults.first().callId,
                 QStringLiteral("good-call"));
        const auto excerpt = provider->requestOptions.last().toolResults.first().content;
        QVERIFY(excerpt.contains(record.observation));
        QVERIFY(!excerpt.contains(QStringLiteral("excerpt truncated")));
        QVERIFY(excerpt.contains(QStringLiteral("TEST_FAILURE: expected 5 got -1")));
        QVERIFY(record.observation.size() >= 12000); // Authoritative evidence stays intact.
    }

    void unknownNativeCallCanRepairBeforeAnyExecution() {
        auto provider = std::make_shared<FakeChatProvider>();
        ChatProviderReply invalid;
        invalid.success = true;
        invalid.toolCalls.append(
            {QStringLiteral("bad-call"), QStringLiteral("invented-tool"), {}, {}});
        ChatProviderReply corrected;
        corrected.success = true;
        corrected.toolCalls.append(
            {QStringLiteral("good-call"),
             QStringLiteral("read-file"),
             QJsonObject{{QStringLiteral("path"), QStringLiteral("audit.txt")}},
             {}});
        provider->scriptedRequests = {invalid, corrected};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 131072;
        binding.capabilities.provenance.contextWindow = ModelMetadataSource::ProgrammaticMetadata;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        const auto tool = runtime.nextStep(QStringLiteral("Read audit.txt"), {});
        QCOMPARE(tool.kind, AgentStepDecision::Kind::ToolCall);
        QCOMPARE(tool.toolId, QStringLiteral("read-file"));
        QCOMPARE(provider->requestOptions.size(), 2);
        QVERIFY(provider->requestOptions.last().priorToolCalls.isEmpty());
    }

    void invalidNativeCallsStopAfterTwoPlanningAttempts() {
        auto provider = std::make_shared<FakeChatProvider>();
        ChatProviderReply invalid;
        invalid.success = true;
        invalid.toolCalls.append(
            {QStringLiteral("bad-call"), QStringLiteral("invented-tool"), {}, {}});
        provider->scriptedRequests = {invalid, invalid};
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.capabilities.contextWindow = 131072;
        binding.capabilities.provenance.contextWindow = ModelMetadataSource::ProgrammaticMetadata;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        QCOMPARE(runtime.nextStep(QStringLiteral("Read audit.txt"), {}).kind,
                 AgentStepDecision::Kind::GiveUp);
        QCOMPARE(provider->requestOptions.size(), 2);
        QVERIFY(!runtime.lastDecisionUsedLlm());
        ChatProviderReply corrected;
        corrected.success = true;
        corrected.toolCalls.append(
            {QStringLiteral("fresh-call"),
             QStringLiteral("read-file"),
             QJsonObject{{QStringLiteral("path"), QStringLiteral("audit.txt")}},
             {}});
        provider->scriptedRequests = {corrected};
        QCOMPARE(runtime.nextStep(QStringLiteral("Read audit.txt"), {}).kind,
                 AgentStepDecision::Kind::ToolCall);
        QVERIFY(provider->requestOptions.last().priorToolCalls.isEmpty());
    }

    void normalizesOnlyRegisteredToolAction() {
        FakeChatProvider provider;
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), &provider);
        provider.scriptedReply =
            QStringLiteral("{\"action\":\"read-file\",\"args\":{\"path\":\"audit.txt\"}}");
        auto decision = runtime.nextStep(QStringLiteral("read audit.txt"), {});
        QCOMPARE(decision.kind, AgentStepDecision::Kind::ToolCall);
        QCOMPARE(decision.toolId, QStringLiteral("read-file"));
        provider.scriptedReply = QStringLiteral("{\"action\":\"invented-tool\",\"args\":{}}");
        decision = runtime.nextStep(QStringLiteral("read audit.txt"), {});
        QCOMPARE(decision.kind, AgentStepDecision::Kind::GiveUp);
    }

    void acceptsSingleFencedDecision() {
        FakeChatProvider provider;
        provider.scriptedReply =
            QStringLiteral("```json\n{\"action\":\"final\",\"grounding\":\"context\","
                           "\"answer\":\"A useful explanation.\"}\n```");
        LlmAgentRuntime runtime({}, &provider);
        QCOMPARE(runtime.nextStep(QStringLiteral("explain"), {}).kind,
                 AgentStepDecision::Kind::FinalAnswer);
    }

    void acceptsNativeToolContinuationFinalWithEvidenceClaims() {
        auto provider = std::make_shared<FakeChatProvider>();
        ChatProviderReply toolCall;
        toolCall.success = true;
        toolCall.toolCalls.append({QStringLiteral("call-1"),
                                   QStringLiteral("list-directory"),
                                   QJsonObject{{QStringLiteral("path"), QStringLiteral(".")}},
                                   {}});
        ChatProviderReply finalReply;
        finalReply.success = true;
        finalReply.message =
            R"({"action":"final","grounding":"verified","claims":[{"id":"claim-1","assertion":true}],"answer":"The workspace contains CMakeLists.txt."})";
        provider->scriptedRequests = {toolCall, finalReply};

        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        ModelBinding binding;
        binding.providerId = QStringLiteral("local");
        binding.modelId = QStringLiteral("model");
        binding.capabilities.contextWindow = 131072;
        binding.capabilities.provenance.contextWindow = ModelMetadataSource::ProgrammaticMetadata;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        runtime.bindModel(binding, provider);
        ObservationIntent intent;
        intent.requirements.append({ObservationDomain::FileSystem, QStringLiteral("CMakeLists.txt"),
                                    EvidenceFreshness::TurnScoped, ObservationPurpose::Inspect,
                                    ClaimType::FileExists, QStringLiteral("claim-1")});
        runtime.setObservationIntent(intent);
        runtime.setStructuredFacts({{QStringLiteral("claim-1"),
                                     QStringLiteral("CMakeLists.txt"),
                                     true,
                                     {QStringLiteral("call-1")}}});

        const auto tool = runtime.nextStep(QStringLiteral("List the workspace"), {});
        QCOMPARE(tool.kind, AgentStepDecision::Kind::ToolCall);
        QCOMPARE(tool.toolId, QStringLiteral("list-directory"));
        QVERIFY(provider->requestOptions.first().nativeToolCalling);
        QVERIFY(provider->requestOptions.first().tools.size() > 0);
        QVERIFY(!provider->prompts.first().contains(QStringLiteral("risk=")));
        QVERIFY(provider->prompts.first().contains(QStringLiteral("native tool protocol")));
        QVERIFY(!provider->prompts.first().contains(QStringLiteral("Return one JSON decision")));
        QVERIFY(!provider->prompts.first().contains(QStringLiteral("NEXT JSON ACTION")));

        auto record = sampleRecord();
        record.toolId = QStringLiteral("list-directory");
        record.observation = QStringLiteral("CMakeLists.txt");
        const auto final = runtime.nextStep(QStringLiteral("List the workspace"), {record});
        QCOMPARE(final.kind, AgentStepDecision::Kind::FinalAnswer);
        QCOMPARE(final.answer, QStringLiteral("The workspace contains CMakeLists.txt."));
        QCOMPARE(final.grounding, GroundingMode::Verified);
        QVERIFY(final.groundingDeclared);
        QCOMPARE(final.claims.size(), 1);
        QCOMPARE(final.claims.first().id, QStringLiteral("claim-1"));
        QVERIFY(final.claims.first().value);
        QCOMPARE(provider->requestOptions.last().toolResults.first().callId,
                 QStringLiteral("call-1"));
        QVERIFY(!provider->prompts.last().contains(QStringLiteral("risk=")));
        QVERIFY(provider->prompts.last().contains(QStringLiteral("only observed evidence")));
    }

    void fallsBackToHeuristicOnGarbage() {
        FakeChatProvider provider;
        provider.scriptedReply = QStringLiteral("Sorry, I cannot produce JSON right now.");

        LlmAgentRuntime runtime(NullAgentRuntime::standardTools(), &provider);
        const auto decision = runtime.nextStep(QStringLiteral("run echo hi"), {});

        QCOMPARE(decision.kind, AgentStepDecision::Kind::GiveUp);
        QVERIFY(!runtime.lastDecisionUsedLlm());
    }

    void fallsBackToSummaryWhenProviderFailsWithHistory() {
        FakeChatProvider provider;
        provider.failNext = true;

        LlmAgentRuntime runtime(NullAgentRuntime::standardTools(), &provider);
        const auto decision =
            runtime.nextStep(QStringLiteral("goal"), QList<AgentStepRecord>{sampleRecord()});

        QCOMPARE(decision.kind, AgentStepDecision::Kind::GiveUp);
        QVERIFY(!runtime.lastDecisionUsedLlm());
    }

    void rejectsUnknownToolFromLlm() {
        FakeChatProvider provider;
        provider.scriptedReply = QStringLiteral(
            "{\"action\":\"tool\",\"tool\":\"warp-drive\",\"args\":{},\"thought\":\"go\"}");

        LlmAgentRuntime runtime(NullAgentRuntime::standardTools(), &provider);
        const auto decision = runtime.nextStep(QStringLiteral("run echo hi"), {});

        QCOMPARE(decision.kind, AgentStepDecision::Kind::GiveUp);
        QVERIFY(!runtime.lastDecisionUsedLlm());
    }

    void planReturnsPlannedInvocationFromLlm() {
        FakeChatProvider provider;
        provider.scriptedReply =
            QStringLiteral("{\"action\":\"tool\",\"tool\":\"web-search\",\"thought\":\"lookup\","
                           "\"args\":{\"query\":\"latest ai news\"}}");

        LlmAgentRuntime runtime(NullAgentRuntime::standardTools(), &provider);
        const auto plan = runtime.plan(AgentRequest{QStringLiteral("latest ai news"), {}});

        QCOMPARE(plan.status, ToolInvocationPlanStatus::Planned);
        QCOMPARE(plan.invocations.size(), 1);
        QCOMPARE(plan.invocations.first().toolId, QStringLiteral("web-search"));
    }

    void planReportsEmptyRequest() {
        FakeChatProvider provider;
        LlmAgentRuntime runtime(NullAgentRuntime::standardTools(), &provider);
        const auto plan = runtime.plan(AgentRequest{QStringLiteral("   "), {}});

        QCOMPARE(plan.status, ToolInvocationPlanStatus::EmptyRequest);
        QCOMPARE(provider.prompts.size(), 0);
    }

    void providerlessRuntimeStillPlansHeuristically() {
        LlmAgentRuntime runtime(NullAgentRuntime::standardTools(), nullptr);
        QCOMPARE(runtime.status(), AgentStatus::Unavailable);

        const auto decision = runtime.nextStep(QStringLiteral("run echo hi"), {});
        QCOMPARE(decision.kind, AgentStepDecision::Kind::GiveUp);
        QVERIFY(!runtime.lastDecisionUsedLlm());
    }

    void promptContainsStepHistory() {
        FakeChatProvider provider;
        provider.scriptedReply = QStringLiteral("{\"action\":\"final\",\"answer\":\"done\"}");

        LlmAgentRuntime runtime(NullAgentRuntime::standardTools(), &provider);
        runtime.nextStep(QStringLiteral("goal"), QList<AgentStepRecord>{sampleRecord()});

        QVERIFY(provider.prompts.first().contains(QStringLiteral("hello-from-step")));
        QVERIFY(provider.prompts.first().contains(QStringLiteral("Succeeded")));
    }
};

QTEST_MAIN(LlmAgentRuntimeTest)
#include "test_llm_agent_runtime.moc"
