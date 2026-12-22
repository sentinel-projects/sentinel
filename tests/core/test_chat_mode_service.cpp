// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../support/ScriptedProviderTransport.h"
#include "sentinel/core/agent/ContextEngine.h"
#include "sentinel/core/app/AppSettings.h"
#include "sentinel/core/app/IClock.h"
#include "sentinel/core/app/SettingsService.h"
#include "sentinel/core/chat/ChatModeService.h"
#include "sentinel/core/chat/ChatSession.h"
#include "sentinel/core/chat/InMemoryConversationStore.h"
#include "sentinel/core/chat/SQLiteConversationStore.h"
#include "sentinel/core/interfaces/IChatProvider.h"
#include "sentinel/core/memory/InMemorySettingsStore.h"
#include "sentinel/core/memory/InMemoryStore.h"
#include "sentinel/core/memory/SQLiteMemoryStore.h"
#include "sentinel/core/model/ModelService.h"
#include "sentinel/core/runtime/LocalInference.h"
#include <QBuffer>
#include <QTemporaryDir>

#include <QScopeGuard>
#include <QSemaphore>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QThread>
#include <QtTest>
#include <mutex>

using namespace sentinel::core;

namespace {

class FixtureProvider final : public IChatProvider {
public:
    enum class ReplyMode {
        FinalOnly,
        StreamWithEmptyFinal,
        Failure,
        EchoPrompt,
        IgnoresCancellation,
        RepeatsItself
    };

    explicit FixtureProvider(ReplyMode mode, std::shared_ptr<std::atomic_int> finished = {})
        : mode_(mode), finished_(std::move(finished)) {}

    QString name() const override {
        return QStringLiteral("chat-fixture");
    }
    ChatProviderStatus status() const override {
        return ChatProviderStatus::Ready;
    }
    ChatProviderConcurrency concurrency() const override {
        return ChatProviderConcurrency::Supported;
    }
    bool supportsStreaming() const override {
        return mode_ == ReplyMode::StreamWithEmptyFinal || mode_ == ReplyMode::RepeatsItself;
    }

    bool supportsBoundedStreaming() const override {
        return supportsStreaming();
    }
    ChatProviderReply sendMessageStreaming(const QString& prompt,
                                           const std::function<void(const QString&)>& onDelta,
                                           const std::shared_ptr<std::atomic_bool>& cancellation,
                                           const ChatRequestOptions& options) override {
        Q_ASSERT(options.maxOutputTokens > 0 && options.deadlineMs > 0);
        if (beforeReply)
            beforeReply();
        if (mode_ == ReplyMode::RepeatsItself) {
            onDelta(QStringLiteral("Tabii. "));
            for (int i = 0; i < 2000 && !cancellation->load(); ++i) {
                onDelta(QStringLiteral("Bu dosya projenin ana dosyasıdır. "));
                ++repeatsSent;
            }
            ChatProviderReply stopped;
            stopped.category = ChatProviderErrorCategory::Cancelled;
            stopped.lifecycle = ChatRequestLifecycle::Cancelled;
            return stopped;
        }
        return sendMessageStreaming(prompt, onDelta, cancellation);
    }
    ChatProviderReply sendMessage(const QString&) override {
        return {};
    }
    std::function<void()> beforeReply;
    std::atomic_int repeatsSent = 0;
    ChatProviderReply sendRequest(const QString& prompt, const ChatRequestOptions&) override {
        if (beforeReply) {
            beforeReply();
        }
        if (mode_ == ReplyMode::Failure) {
            ChatProviderReply result;
            result.errorMessage = QStringLiteral("Fixture transport failure.");
            result.category = ChatProviderErrorCategory::ConnectionFailed;
            result.lifecycle = ChatRequestLifecycle::Failed;
            return result;
        }
        if (mode_ == ReplyMode::IgnoresCancellation)
            QThread::msleep(100);
        ChatProviderReply result;
        result.success = true;
        result.message = mode_ == ReplyMode::EchoPrompt ? prompt : QStringLiteral("SENTINEL_CHAT_PIPELINE_OK");
        result.lifecycle = ChatRequestLifecycle::Completed;
        if (finished_)
            ++*finished_;
        return result;
    }
    ChatProviderReply sendMessageStreaming(const QString&,
                                           const std::function<void(const QString&)>& onDelta,
                                           const std::shared_ptr<std::atomic_bool>&) override {
        onDelta(QStringLiteral("SENTINEL_"));
        onDelta(QStringLiteral("CHAT_PIPELINE_OK"));
        ChatProviderReply result;
        result.success = true;
        result.lifecycle = ChatRequestLifecycle::Completed;
        return result;
    }

private:
    ReplyMode mode_;
    std::shared_ptr<std::atomic_int> finished_;
};

// Records what a provider with structured-conversation support receives.
struct StructuredCapture {
    std::mutex mutex;
    QString prompt;
    ChatRequestOptions options;
};
class StructuredFixtureProvider final : public IChatProvider {
public:
    explicit StructuredFixtureProvider(std::shared_ptr<StructuredCapture> capture)
        : capture_(std::move(capture)) {}
    QString name() const override {
        return QStringLiteral("structured-fixture");
    }
    ChatProviderStatus status() const override {
        return ChatProviderStatus::Ready;
    }
    ChatProviderConcurrency concurrency() const override {
        return ChatProviderConcurrency::Supported;
    }
    bool supportsStructuredConversation() const override {
        return true;
    }
    ChatProviderReply sendMessage(const QString&) override {
        return {};
    }
    ChatProviderReply sendRequest(const QString& prompt,
                                  const ChatRequestOptions& options) override {
        {
            std::lock_guard lock(capture_->mutex);
            capture_->prompt = prompt;
            capture_->options = options;
        }
        ChatProviderReply result;
        result.success = true;
        result.message = QStringLiteral("reply to: ") + prompt;
        result.lifecycle = ChatRequestLifecycle::Completed;
        return result;
    }

private:
    std::shared_ptr<StructuredCapture> capture_;
};

struct Harness {
    explicit Harness(FixtureProvider::ReplyMode mode) : session(std::make_unique<SystemClock>()) {
        models.registerProvider(QStringLiteral("ollama"), [mode](const ModelBinding&) {
            return std::make_shared<FixtureProvider>(mode);
        });
        conversationId = store.createConversation(QStringLiteral("Chat fixture")).id;
    }

    ModelService models;
    ChatSession session;
    InMemoryConversationStore store;
    QString conversationId;
};

} // namespace

class ChatModeServiceTest final : public QObject {
    Q_OBJECT

private slots:

    // An answer that loops is stopped early and kept, with the repeated sentence once; the
    // chat is ready for the next message.
    void loopingAnswerIsCutAndKept() {
        ModelService models;
        auto provider =
            std::make_shared<FixtureProvider>(FixtureProvider::ReplyMode::RepeatsItself);
        models.registerProvider("ollama", [provider](const ModelBinding&) { return provider; });
        InMemoryConversationStore store;
        ChatSession session(std::make_unique<SystemClock>());
        const auto conversation = store.createConversation("loop").id;
        ChatModeService service(models, session, store);
        QVERIFY(service.send(conversation, "Dosya ne yapıyor?", {}, {"ollama", "fixture"}));
        QTRY_VERIFY(!service.busy());
        const auto answer = session.messages().last();
        QCOMPARE(answer.status, ChatMessageStatus::Completed);
        QVERIFY(answer.content.startsWith(QStringLiteral("Tabii. Bu dosya")));
        QCOMPARE(answer.content.count(QStringLiteral("ana dosyasıdır")), 1);
        QVERIFY(answer.content.contains(QStringLiteral("kendini tekrarlamaya")));
        QVERIFY2(provider->repeatsSent < 60, qPrintable(QString::number(provider->repeatsSent)));
        QVERIFY(service.send(conversation, "Tekrar", {}, {"ollama", "fixture"}));
        QTRY_VERIFY(!service.busy());
    }

    void lateStreamingSuccessCannotCompletePastSavedTotal() {
        AppSettings settings(std::make_unique<InMemorySettingsStore>(),
                             inMemoryTestCredentialStore());
        ModelService models(&settings);
        auto provider =
            std::make_shared<FixtureProvider>(FixtureProvider::ReplyMode::StreamWithEmptyFinal);
        provider->beforeReply = [] { QThread::msleep(30); }; // Deliberately noncooperative fixture.
        ModelCapabilities caps;
        caps.streaming = CapabilitySupport::Supported;
        models.registerProvider(
            "lm-studio", [provider](const ModelBinding&) { return provider; }, caps);
        models.setSelectedModel({"lm-studio", "fixture"});
        InferenceTimeoutProfile custom;
        custom.mode = InferenceTimeoutMode::Custom;
        custom.totalMs = 10;
        SettingsService preferences(settings, &models);
        QVERIFY(preferences.set("models.inference-timeout", custom.json()).accepted);
        InMemoryConversationStore store;
        const auto conversation = store.createConversation("fixture");
        ChatSession session(std::make_unique<SystemClock>());
        ChatModeService chat(models, session, store);
        QVERIFY(chat.send(conversation.id, "fixture"));
        QTRY_VERIFY_WITH_TIMEOUT(!chat.busy(), 1000);
        QCOMPARE(session.messages().last().status, ChatMessageStatus::Failed);
        QCOMPARE(chat.lastError(), ChatProviderErrorCategory::Timeout);
    }
    void savedTimeoutReachesRealStreamingTransport() {
        AppSettings settings(std::make_unique<InMemorySettingsStore>(),
                             inMemoryTestCredentialStore());
        ModelService models(&settings);
        auto state = std::make_shared<sentinel::test::ScriptedTransportState>();
        // The settings profile uses milliseconds here to keep deterministic idle
        // tests small; the Desktop displays and edits seconds.
        qint64 now = 0;
        state->clock = [&] { return now; };
        state->responder = [&](const auto&) {
            auto response = sentinel::test::ScriptedHttpResponse::streaming(
                {"data: {\"choices\":[{\"delta\":{\"content\":\"prefix\"}}]}\n\n",
                 ": heartbeat\n\n"},
                false);
            response.beforeFrame = [&](int index) { now = index == 0 ? 1 : 31; };
            response.emitMetadataSignal = true;
            return response;
        };
        ModelCapabilities caps;
        caps.streaming = CapabilitySupport::Supported;
        models.registerProvider(
            "lm-studio",
            [state](const ModelBinding& binding) {
                LMStudioConfig config;
                config.networkFactory =
                    std::make_shared<sentinel::test::ScriptedNetworkFactory>(state);
                return makeSelectedEndpointChatProvider(binding, config, 0);
            },
            caps);
        models.setSelectedModel({"lm-studio", "fixture"});
        InferenceTimeoutProfile custom;
        custom.mode = InferenceTimeoutMode::Custom;
        custom.progress = {100, 30};
        custom.totalMs = 1000;
        SettingsService service(settings, &models);
        QVERIFY(service.set("models.inference-timeout", custom.json()).accepted);
        InMemoryConversationStore store;
        const auto conversation = store.createConversation("fixture");
        ChatSession session(std::make_unique<SystemClock>());
        ChatModeService chat(models, session, store);
        QVERIFY(chat.send(conversation.id, "fixture"));
        QTRY_VERIFY_WITH_TIMEOUT(!chat.busy(), 2000);
        QCOMPARE(session.messages().last().status, ChatMessageStatus::Failed);
        QCOMPARE(chat.lastError(), ChatProviderErrorCategory::Timeout);
        QCOMPARE(state->requests.size(), 1);
        const auto applied = chat.budgetDiagnostics().value("inference_timeout_policy").toObject();
        QCOMPARE(applied.value("initialMs").toInt(), 100);
        QCOMPARE(applied.value("idleMs").toInt(), 30);
        QCOMPARE(applied.value("totalMs").toInt(), 1000);
        // A provider switch must reject a saved unsupported requirement before POST.
        models.registerProvider("ollama", [](const ModelBinding&) {
            return std::make_shared<FixtureProvider>(FixtureProvider::ReplyMode::FinalOnly);
        });
        models.setSelectedModel({"ollama", "fixture"});
        QVERIFY(chat.send(conversation.id, "fixture", {}, {"ollama", "fixture"}));
        QTRY_VERIFY_WITH_TIMEOUT(!chat.busy(), 1000);
        QCOMPARE(session.messages().last().status, ChatMessageStatus::Failed);
        QCOMPARE(state->requests.size(), 1);
    }
    void admittedWorkerBlocksMaintenanceAndLateShutdownSuccess() {
        QTemporaryDir profile;
        auto authority = std::make_shared<StorageAdmission>();
        SQLiteConversationStore store(profile.filePath("chat.sqlite"), authority);
        const auto conversation = store.createConversation("fixture");
        ModelService models;
        ChatSession session(std::make_unique<SystemClock>());
        QSemaphore entered, release;
        auto provider = std::make_shared<FixtureProvider>(FixtureProvider::ReplyMode::FinalOnly);
        provider->beforeReply = [&] {
            entered.release();
            release.tryAcquire(1, 5000);
        };
        models.registerProvider("ollama", [provider](const ModelBinding&) { return provider; });
        ChatModeService service(models, session, store);
        service.setStorageAdmission(authority);
        auto cleanup = qScopeGuard([&] { release.release(); });
        QVERIFY(service.send(conversation.id, "task", {}, {"ollama", "fixture"}));
        QVERIFY(entered.tryAcquire(1, 1000));
        QCOMPARE(authority->prepareLocal(std::chrono::milliseconds(0)),
                 StorageAdmission::Result::TimedOut);
        QCOMPARE(authority->snapshot().generation, 1u);
        const auto durable = store.loadMessages(conversation.id);
        authority->shutdown();
        release.release();
        QTRY_VERIFY(!service.busy());
        QCOMPARE(session.messages().last().status, ChatMessageStatus::Failed);
        QCOMPARE(store.loadMessages(conversation.id).last().content, durable.last().content);
        QTRY_COMPARE(authority->snapshot().writers, 0u);
    }

    void boundedShutdownRetainsProviderAndRejectsLateSuccess() {
        Harness h(FixtureProvider::ReplyMode::FinalOnly);
        QSemaphore entered, release;
        auto provider = std::make_shared<FixtureProvider>(FixtureProvider::ReplyMode::FinalOnly);
        provider->beforeReply = [&] {
            entered.release();
            release.tryAcquire(1, 5000);
        };
        h.models.registerProvider(QStringLiteral("ollama"),
                                  [provider](const ModelBinding&) { return provider; });
        ChatModeService service(h.models, h.session, h.store);
        auto cleanup = qScopeGuard([&] { release.release(); });
        QVERIFY(service.send(h.conversationId, QStringLiteral("task"), {}, {"ollama", "fixture"}));
        QVERIFY(entered.tryAcquire(1, 1000));
        QVERIFY(!service.tryShutdown(0));
        QVERIFY(!service.busy());
        QCOMPARE(h.session.messages().last().status, ChatMessageStatus::Cancelled);
        QVERIFY(
            !service.send(h.conversationId, QStringLiteral("new task"), {}, {"ollama", "fixture"}));
        QVERIFY(!service.tryShutdown(0));
        release.release();
        QTRY_VERIFY(service.tryShutdown(0));
        QCoreApplication::processEvents();
        QCOMPARE(h.session.messages().last().status, ChatMessageStatus::Cancelled);
        QVERIFY(!h.session.messages().last().content.contains(
            QStringLiteral("SENTINEL_CHAT_PIPELINE_OK")));
        QVERIFY(service.tryShutdown(0));
    }

    void finalOnlyReplyUpdatesPersistedPlaceholder();
    void emptyStreamingFinalDoesNotEraseDeltas();
    void providerFailureDoesNotLeaveEmptyAssistantMessage();
    void bindingFailureDoesNotLeaveEmptyAssistantMessage();
    void lateSuccessfulCallbackAfterCancellationStaysCancelled();
    void shutdownJoinsCancelledAndReplacementWorkers();
    void sqliteStoreAcceptsInitiallyEmptyAssistantPlaceholder();
    void geminiPreservesAuthoritativeJsonSchema();
    void responseProfileChangesRequestWithoutChangingUserMessage();
    void structuredProviderReceivesSeparateMessagesWithoutUiNotices();
    void scopedMemoryControlsProductionPrompt();
    void rankedMemoryDrivesProductionPrompt();
    void restoredV2MemoryFeedsProductionPrompt();
    void managedCorrectionsAndDeletionAffectSubsequentRequests();
    void shortPromptCharacterization();
    void largeHistoryPreservesActiveAndReportsReduction();
    void insufficientBudgetNeverDispatches();
    void workspaceAndModelChangesCannotRedirectAcceptedRequest();
};

void ChatModeServiceTest::workspaceAndModelChangesCannotRedirectAcceptedRequest() {
    Harness h(FixtureProvider::ReplyMode::EchoPrompt);
    InMemoryStore memory;
    MemoryAccessContext access{h.conversationId, "p1", {"p1"}, false};
    memory.writeScopedMemory({MemoryScope::Project, "orchid", "ORIGINAL_PROJECT"}, access);
    QSemaphore entered, release;
    auto provider = std::make_shared<FixtureProvider>(FixtureProvider::ReplyMode::EchoPrompt);
    provider->beforeReply = [&] {
        entered.release();
        release.tryAcquire(1, 5000);
    };
    h.models.registerProvider("ollama", [provider](const ModelBinding&) { return provider; });
    ChatModeService service(h.models, h.session, h.store);
    service.setScopedMemory(&memory, [&](const QString&) { return access; });
    auto cleanup = qScopeGuard([&] { release.release(); });
    QVERIFY(service.send(h.conversationId, "Recall orchid", {}, {"ollama", "original"}));
    QVERIFY(entered.tryAcquire(1, 1000));
    access.workspaceId = "p2";
    access.authorizedWorkspaceIds = {"p2"};
    memory.writeScopedMemory({MemoryScope::Project, "orchid", "OTHER_PROJECT"}, access);
    h.models.setSelectedModel({"ollama", "replacement"});
    release.release();
    QTRY_VERIFY(!service.busy());
    const auto result = h.session.messages().last();
    QCOMPARE(result.modelUsed, QString("original"));
    QVERIFY(result.content.contains("ORIGINAL_PROJECT"));
    QVERIFY(!result.content.contains("OTHER_PROJECT"));
}

void ChatModeServiceTest::largeHistoryPreservesActiveAndReportsReduction() {
    Harness h(FixtureProvider::ReplyMode::EchoPrompt);
    for (int i = 0; i < 40; ++i) {
        h.session.appendUserMessage(QString("old-%1 ").arg(i) + QString(1500, 'x'));
        h.session.appendAssistantMessage(QString("answer-%1 ").arg(i),
                                         ChatMessageStatus::Completed);
    }
    ChatModeService service(h.models, h.session, h.store);
    QVERIFY(service.send(h.conversationId, "ACTIVE_UNICODE_🌸", {}, {"ollama", "fixture"}));
    QTRY_VERIFY(!service.busy());
    const auto sent = h.session.messages().last();
    QCOMPARE(sent.status, ChatMessageStatus::Completed);
    QVERIFY(sent.content.endsWith("User: ACTIVE_UNICODE_🌸"));
    QVERIFY(!sent.content.contains("old-0 "));
    QVERIFY(sent.content.contains("old-39 "));
    QVERIFY(service.budgetDiagnostics().value("omitted").toInt() > 0);
}
void ChatModeServiceTest::insufficientBudgetNeverDispatches() {
    Harness h(FixtureProvider::ReplyMode::FinalOnly);
    int calls = 0;
    auto provider = std::make_shared<FixtureProvider>(FixtureProvider::ReplyMode::FinalOnly);
    provider->beforeReply = [&] { ++calls; };
    h.models.registerProvider("ollama", [provider](const ModelBinding&) { return provider; });
    ModelCapabilities capabilities;
    capabilities.contextWindow = 1024;
    capabilities.provenance.contextWindow = ModelMetadataSource::RuntimeReported;
    h.models.setModelCapabilities("ollama", "fixture", capabilities);
    ChatModeService service(h.models, h.session, h.store);
    QVERIFY(service.send(h.conversationId, "Keep this complete", {}, {"ollama", "fixture"}));
    QVERIFY(!service.busy());
    QCOMPARE(calls, 0);
    QCOMPARE(h.session.messages().last().status, ChatMessageStatus::Failed);
    QCOMPARE(service.lastError(), ChatProviderErrorCategory::RequestRejected);
    QCOMPARE(h.session.messages().first().content, QString("Keep this complete"));
}

void ChatModeServiceTest::shortPromptCharacterization() {
    Harness h(FixtureProvider::ReplyMode::EchoPrompt);
    ChatModeService service(h.models, h.session, h.store);
    QVERIFY(service.send(h.conversationId, "Explain recursion", {}, {"ollama", "fixture"}));
    QTRY_VERIFY(!service.busy());
    // The Sentinel contract leads every request, then the conversation.
    const auto prompt = h.session.messages().last().content;
    QVERIFY(prompt.startsWith("You are Sentinel"));
    QVERIFY(prompt.contains("\"fixture\""));
    QVERIFY(prompt.contains("Mode: written chat"));
    QVERIFY(prompt.endsWith("User: Explain recursion"));
}

void ChatModeServiceTest::managedCorrectionsAndDeletionAffectSubsequentRequests() {
    Harness h(FixtureProvider::ReplyMode::EchoPrompt);
    InMemoryStore memory;
    MemoryManagementContext authority{{h.conversationId, "p1", {"p1"}, false}, false};
    auto made = memory
                    .writeScopedMemory({MemoryScope::Session, "orchid", "BEFORE_P803",
                                        MemoryProvenance::GeneratedSummary, "summary:original"},
                                       authority.access)
                    .records.first();
    ChatModeService service(h.models, h.session, h.store);
    service.setScopedMemory(&memory, [&](const QString&) { return authority.access; });
    QVERIFY(service.send(h.conversationId, "Recall orchid", {}, {"ollama", "fixture"}));
    QTRY_VERIFY(!service.busy());
    QVERIFY(h.session.messages().last().content.startsWith("Retrieved scoped memory"));
    MemoryMutation edit;
    edit.kind = MemoryMutation::Kind::Correct;
    edit.record = made;
    edit.record.value = "AFTER_P803";
    edit.expectedRevision = made.revision;
    const auto corrected = memory.mutateManagedMemory({edit}, authority);
    QCOMPARE(corrected.status, MemoryManagementStatus::Ready);
    QCOMPARE(corrected.records.first().provenance, MemoryProvenance::GeneratedSummary);
    QVERIFY(service.send(h.conversationId, "Recall orchid again", {}, {"ollama", "fixture"}));
    QTRY_VERIFY(!service.busy());
    const auto prompt = h.session.messages().last().content;
    const auto memoryBlock = prompt.left(prompt.indexOf("\n\nUser:"));
    QVERIFY(memoryBlock.contains("AFTER_P803"));
    QVERIFY(!memoryBlock.contains("BEFORE_P803"));
    QVERIFY(memoryBlock.contains("generated-summary"));
    AgentContextInput input;
    input.goal = "orchid";
    input.memoryStore = &memory;
    input.memoryAccess = authority.access;
    QString agentMemory;
    for (const auto& item : ContextEngine{}.build(input).items) {
        if (item.kind == AgentContextKind::Memory) {
            agentMemory += item.content;
        }
    }
    QVERIFY(agentMemory.contains("AFTER_P803"));
    MemoryMutation remove;
    remove.kind = MemoryMutation::Kind::Delete;
    remove.record = corrected.records.first();
    remove.expectedRevision = remove.record.revision;
    QCOMPARE(memory.mutateManagedMemory({remove}, authority).status, MemoryManagementStatus::Ready);
    QVERIFY(service.send(h.conversationId, "Recall orchid once more", {}, {"ollama", "fixture"}));
    QTRY_VERIFY(!service.busy());
    QVERIFY(h.session.messages().last().content.startsWith("You are Sentinel"));
    QVERIFY(h.session.messages().last().content.contains("\nUser:"));
    for (const auto& item : ContextEngine{}.build(input).items) {
        QVERIFY(item.kind != AgentContextKind::Memory);
    }
}

void ChatModeServiceTest::restoredV2MemoryFeedsProductionPrompt() {
    Harness h(FixtureProvider::ReplyMode::EchoPrompt);
    QTemporaryDir dir;
    SQLiteMemoryStore source(dir.filePath("source.db")), target(dir.filePath("target.db"));
    MemoryAccessContext access{h.conversationId, "p1", {"p1"}, false};
    MemoryManagementContext authority{access, false};
    const auto original =
        source
            .writeScopedMemory({MemoryScope::Session, "orchid", "RESTORED_P805",
                                MemoryProvenance::GeneratedSummary, "summary:source"},
                               access)
            .records.first();
    QBuffer archive;
    archive.open(QIODevice::ReadWrite);
    QVERIFY(SQLiteMemoryStore::exportArchiveSnapshot(source.databasePath(), archive,
                                                     MemoryScope::Session, authority, {}, {})
                .ok());
    QVERIFY(target.restoreArchive(archive, MemoryScope::Session, authority, {}, {}, false).ok());
    ChatModeService service(h.models, h.session, h.store);
    service.setScopedMemory(&target, [&](const QString&) { return access; });
    QVERIFY(service.send(h.conversationId, "orchid", {}, {"ollama", "fixture"}));
    QTRY_VERIFY(!service.busy());
    const auto prompt = h.session.messages().last().content;
    QVERIFY(prompt.contains(original.id));
    QVERIFY(prompt.contains("RESTORED_P805"));
    QVERIFY(prompt.contains("generated-summary"));
    QVERIFY(prompt.contains("importedUnverified"));
}

void ChatModeServiceTest::rankedMemoryDrivesProductionPrompt() {
    Harness h(FixtureProvider::ReplyMode::EchoPrompt);
    InMemoryStore memory;
    MemoryAccessContext authority{h.conversationId, "p1", {"p1"}, false};
    const auto exact =
        memory
            .writeScopedMemory({MemoryScope::Project, "release checklist", "verified release steps",
                                MemoryProvenance::GeneratedSummary, "summary:original"},
                               authority)
            .records.first();
    for (int i = 0; i < 12; ++i) {
        memory.writeScopedMemory(
            {MemoryScope::Session, QString("partial%1").arg(i), "release only"}, authority);
    }
    memory.put("release checklist", "LEGACY_P804_SECRET");
    memory.writeScopedMemory({MemoryScope::Project, "release checklist", "FOREIGN_P804_SECRET"},
                             {"other", "p2", {"p2"}, false});
    ChatModeService service(h.models, h.session, h.store);
    service.setScopedMemory(&memory, [&](const QString&) { return authority; });
    QVERIFY(service.send(h.conversationId, "release checklist", {}, {"ollama", "fixture"}));
    QTRY_VERIFY(!service.busy());
    const auto prompt = h.session.messages().last().content;
    QVERIFY(prompt.startsWith("Retrieved scoped memory"));
    QVERIFY(prompt.contains(exact.id));
    QVERIFY(prompt.contains("generated-summary"));
    QVERIFY(!prompt.contains("LEGACY_P804_SECRET"));
    QVERIFY(!prompt.contains("FOREIGN_P804_SECRET"));
    QVERIFY(prompt.indexOf(exact.id) < prompt.indexOf("partial"));
}

void ChatModeServiceTest::scopedMemoryControlsProductionPrompt() {
    Harness h(FixtureProvider::ReplyMode::EchoPrompt);
    InMemoryStore memory;
    MemoryAccessContext own{h.conversationId, "p1", {"p1"}, false};
    auto other = own;
    other.sessionId = "other-session";
    auto foreign = other;
    foreign.workspaceId = "p2";
    foreign.authorizedWorkspaceIds = {"p2"};
    QCOMPARE(memory
                 .writeScopedMemory({MemoryScope::Session, "orchid", "SAME_SESSION",
                                     MemoryProvenance::GeneratedSummary, "summary:fixture"},
                                    own)
                 .status,
             ScopedMemoryStatus::Ready);
    memory.writeScopedMemory({MemoryScope::Session, "orchid", "FOREIGN_SESSION"}, other);
    memory.writeScopedMemory({MemoryScope::Project, "orchid", "PROJECT_ONE"}, own);
    memory.writeScopedMemory({MemoryScope::Project, "orchid", "PROJECT_TWO"}, foreign);
    auto personal = own;
    personal.includePersonal = true;
    memory.writeScopedMemory({MemoryScope::Personal, "orchid", "PERSONAL_SECRET"}, personal);
    memory.put("orchid", "LEGACY_SECRET");
    ChatModeService service(h.models, h.session, h.store);
    service.setScopedMemory(&memory, [own](const QString&) { return own; });
    QVERIFY(service.send(h.conversationId, "Please recall orchid", {}, {"ollama", "fixture"}));
    QTRY_VERIFY(!service.busy());
    const auto delivered = h.session.messages().last().content;
    QVERIFY(delivered.contains("SAME_SESSION"));
    QVERIFY(delivered.contains("PROJECT_ONE"));
    QVERIFY(delivered.contains("generated-summary"));
    QVERIFY(delivered.contains("summary:fixture"));
    QVERIFY(!delivered.contains("FOREIGN_SESSION"));
    QVERIFY(!delivered.contains("PROJECT_TWO"));
    QVERIFY(!delivered.contains("PERSONAL_SECRET"));
    QVERIFY(!delivered.contains("LEGACY_SECRET"));
}

void ChatModeServiceTest::responseProfileChangesRequestWithoutChangingUserMessage() {
    Harness harness(FixtureProvider::ReplyMode::EchoPrompt);
    ChatModeService service(harness.models, harness.session, harness.store);
    service.setResponseProfileInstructions("Use concrete learning examples.");
    QVERIFY(service.send(harness.conversationId, "Explain recursion", {}, {"ollama", "fixture"}));
    QTRY_VERIFY(!service.busy());
    QCOMPARE(harness.session.messages().first().content, QString("Explain recursion"));
    QVERIFY(harness.session.messages().last().content.contains("Use concrete learning examples."));
    QVERIFY(harness.session.messages().last().content.contains("grants no tool or data access"));
    service.setResponseProfileInstructions({});
    QVERIFY(service.send(harness.conversationId, "Next question", {}, {"ollama", "fixture"}));
    QTRY_VERIFY(!service.busy());
    // The prior assistant may quote its request, but no active profile block is prepended.
    const auto prompt = harness.session.messages().last().content;
    const auto firstTurn = prompt.indexOf("User: ");
    QVERIFY(firstTurn > 0);
    QVERIFY(!prompt.left(firstTurn).contains("USER RESPONSE PROFILE"));
    QVERIFY(prompt.mid(firstTurn).startsWith("User: Explain recursion"));
}

// A provider that supports it receives a system message, the earlier turns and the latest user
// message separately, plus the user's sampling settings. UI notices never reach the model.
void ChatModeServiceTest::structuredProviderReceivesSeparateMessagesWithoutUiNotices() {
    auto capture = std::make_shared<StructuredCapture>();
    ModelService models;
    models.registerProvider(QStringLiteral("ollama"), [capture](const ModelBinding&) {
        return std::make_shared<StructuredFixtureProvider>(capture);
    });
    ChatSession session(std::make_unique<SystemClock>());
    InMemoryConversationStore store;
    const auto conversationId = store.createConversation(QStringLiteral("Structured")).id;
    session.appendSystemMessage(QStringLiteral("Sentinel Core online."),
                                ChatMessageStatus::Received);
    ChatModeService service(models, session, store);
    service.setResponseProfileInstructions(QStringLiteral("Prefer short answers."));
    service.setSampling(0.2, 0.5);
    QVERIFY(service.send(conversationId, QStringLiteral("My name is Semih."), {},
                         {QStringLiteral("ollama"), QStringLiteral("fixture")}));
    QTRY_VERIFY(!service.busy());
    QVERIFY(service.send(conversationId, QStringLiteral("What is my name?"), {},
                         {QStringLiteral("ollama"), QStringLiteral("fixture")}));
    QTRY_VERIFY(!service.busy());

    std::lock_guard lock(capture->mutex);
    QCOMPARE(capture->prompt, QStringLiteral("What is my name?"));
    const auto& options = capture->options;
    QVERIFY(options.systemPrompt.contains(QStringLiteral("You are Sentinel")));
    QVERIFY(options.systemPrompt.contains(QStringLiteral("Prefer short answers.")));
    QCOMPARE(options.history.size(), 2);
    QCOMPARE(options.history.at(0).role, ChatTurn::Role::User);
    QCOMPARE(options.history.at(0).content, QStringLiteral("My name is Semih."));
    QCOMPARE(options.history.at(1).role, ChatTurn::Role::Assistant);
    QCOMPARE(options.history.at(1).content, QStringLiteral("reply to: My name is Semih."));
    QCOMPARE(options.temperature, std::optional<double>(0.2));
    QCOMPARE(options.topP, std::optional<double>(0.5));
    for (const auto& turn : options.history)
        QVERIFY(!turn.content.contains(QStringLiteral("Sentinel Core online")));
    QVERIFY(!options.systemPrompt.contains(QStringLiteral("Sentinel Core online")));
    QVERIFY(!capture->prompt.contains(QStringLiteral("User:")));
}

void ChatModeServiceTest::geminiPreservesAuthoritativeJsonSchema() {
    ToolDescriptor tool;
    tool.id = QStringLiteral("list-directory");
    tool.description = QStringLiteral("List actual entries");
    tool.inputSchema = QJsonObject{
        {QStringLiteral("type"), QStringLiteral("object")},
        {QStringLiteral("additionalProperties"), false},
        {QStringLiteral("properties"),
         QJsonObject{{QStringLiteral("path"),
                      QJsonObject{{QStringLiteral("type"), QStringLiteral("string")}}}}}};
    const auto declaration = geminiFunctionDeclaration(tool);
    QCOMPARE(declaration.value(QStringLiteral("name")).toString(), tool.id);
    QVERIFY(!declaration.contains(QStringLiteral("parameters")));
    QCOMPARE(declaration.value(QStringLiteral("parametersJsonSchema")).toObject(),
             tool.inputSchema);
}

void ChatModeServiceTest::finalOnlyReplyUpdatesPersistedPlaceholder() {
    Harness harness(FixtureProvider::ReplyMode::FinalOnly);
    ChatModeService service(harness.models, harness.session, harness.store);
    QSignalSpy changed(&service, &ChatModeService::messagesChanged);

    QVERIFY(service.send(harness.conversationId, QStringLiteral("fixture prompt"), {},
                         {QStringLiteral("ollama"), QStringLiteral("fixture")}, false));
    QTRY_VERIFY_WITH_TIMEOUT(!service.busy(), 3000);
    QCOMPARE(harness.session.messages().last().content,
             QStringLiteral("SENTINEL_CHAT_PIPELINE_OK"));
    QCOMPARE(harness.session.messages().last().status, ChatMessageStatus::Completed);
    QCOMPARE(harness.store.loadMessages(harness.conversationId).last().content,
             QStringLiteral("SENTINEL_CHAT_PIPELINE_OK"));
    QVERIFY(changed.count() >= 2);
}

void ChatModeServiceTest::emptyStreamingFinalDoesNotEraseDeltas() {
    Harness harness(FixtureProvider::ReplyMode::StreamWithEmptyFinal);
    ChatModeService service(harness.models, harness.session, harness.store);

    QVERIFY(service.send(harness.conversationId, QStringLiteral("fixture prompt"), {},
                         {QStringLiteral("ollama"), QStringLiteral("fixture")}, false));
    QTRY_VERIFY_WITH_TIMEOUT(!service.busy(), 3000);
    QCOMPARE(harness.session.messages().last().content,
             QStringLiteral("SENTINEL_CHAT_PIPELINE_OK"));
    QCOMPARE(harness.session.messages().last().status, ChatMessageStatus::Completed);
    QVERIFY(!harness.session.messages().last().partial);
}

void ChatModeServiceTest::providerFailureDoesNotLeaveEmptyAssistantMessage() {
    Harness harness(FixtureProvider::ReplyMode::Failure);
    ChatModeService service(harness.models, harness.session, harness.store);

    QVERIFY(service.send(harness.conversationId, QStringLiteral("fixture prompt"), {},
                         {QStringLiteral("ollama"), QStringLiteral("fixture")}, false));
    QTRY_VERIFY_WITH_TIMEOUT(!service.busy(), 3000);
    const auto& message = harness.session.messages().last();
    QCOMPARE(message.status, ChatMessageStatus::Failed);
    QVERIFY(!message.content.trimmed().isEmpty());
    QCOMPARE(message.errorCategory, ChatProviderErrorCategory::ConnectionFailed);
}

void ChatModeServiceTest::bindingFailureDoesNotLeaveEmptyAssistantMessage() {
    Harness harness(FixtureProvider::ReplyMode::FinalOnly);
    ChatModeService service(harness.models, harness.session, harness.store);

    QVERIFY(service.send(harness.conversationId, QStringLiteral("fixture prompt"), {},
                         {QStringLiteral("unknown-provider"), QStringLiteral("fixture")}, false));
    QVERIFY(!service.busy());
    const auto& message = harness.session.messages().last();
    QCOMPARE(message.status, ChatMessageStatus::Failed);
    QVERIFY(!message.content.trimmed().isEmpty());
    QCOMPARE(message.errorCategory, ChatProviderErrorCategory::ProviderUnavailable);
}

void ChatModeServiceTest::lateSuccessfulCallbackAfterCancellationStaysCancelled() {
    Harness harness(FixtureProvider::ReplyMode::IgnoresCancellation);
    QSemaphore entered;
    harness.models.registerProvider("ollama", [&entered](const ModelBinding&) {
        auto provider =
            std::make_shared<FixtureProvider>(FixtureProvider::ReplyMode::IgnoresCancellation);
        provider->beforeReply = [&entered] { entered.release(); };
        return provider;
    });
    ChatModeService service(harness.models, harness.session, harness.store);

    QVERIFY(service.send(harness.conversationId, QStringLiteral("fixture prompt"), {},
                         {QStringLiteral("ollama"), QStringLiteral("fixture")}, false));
    QVERIFY(entered.tryAcquire(1, 1000));
    QVERIFY(service.stop());
    // A provider may return late even after it receives cancellation.  The service
    // must close the visible request immediately, then ignore that late success.
    QVERIFY(!service.busy());
    QTest::qWait(150);
    const auto& message = harness.session.messages().last();
    QCOMPARE(message.status, ChatMessageStatus::Cancelled);
    QCOMPARE(message.errorCategory, ChatProviderErrorCategory::Cancelled);
    QVERIFY(!message.content.trimmed().isEmpty());
}

void ChatModeServiceTest::shutdownJoinsCancelledAndReplacementWorkers() {
    Harness harness(FixtureProvider::ReplyMode::IgnoresCancellation);
    auto finished = std::make_shared<std::atomic_int>(0);
    QSemaphore entered;
    harness.models.registerProvider(
        QStringLiteral("ollama"), [finished, &entered](const ModelBinding&) {
            auto provider = std::make_shared<FixtureProvider>(
                FixtureProvider::ReplyMode::IgnoresCancellation, finished);
            provider->beforeReply = [&entered] { entered.release(); };
            return provider;
        });
    auto service =
        std::make_unique<ChatModeService>(harness.models, harness.session, harness.store);
    QVERIFY(service->send(harness.conversationId, QStringLiteral("First cancelled turn"), {},
                          {QStringLiteral("ollama"), QStringLiteral("fixture")}));
    QVERIFY(entered.tryAcquire(1, 1000));
    QVERIFY(service->stop());
    QVERIFY(service->send(harness.conversationId, QStringLiteral("Replacement turn"), {},
                          {QStringLiteral("ollama"), QStringLiteral("fixture")}));
    QVERIFY(entered.tryAcquire(1, 1000));
    service.reset();
    QCOMPARE(finished->load(), 2);
}

void ChatModeServiceTest::sqliteStoreAcceptsInitiallyEmptyAssistantPlaceholder() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    SQLiteConversationStore store(directory.filePath(QStringLiteral("conversations.sqlite3")));
    QCOMPARE(store.status(), ConversationStoreStatus::Ready);
    const auto conversation = store.createConversation(QStringLiteral("SQLite fixture"));
    QVERIFY(!conversation.id.isEmpty());

    ModelService models;
    models.registerProvider(QStringLiteral("ollama"), [](const ModelBinding&) {
        return std::make_shared<FixtureProvider>(FixtureProvider::ReplyMode::FinalOnly);
    });
    ChatSession session(std::make_unique<SystemClock>());
    ChatModeService service(models, session, store);

    QVERIFY(service.send(conversation.id, QStringLiteral("fixture prompt"), {},
                         {QStringLiteral("ollama"), QStringLiteral("fixture")}, false));
    QTRY_VERIFY_WITH_TIMEOUT(!service.busy(), 3000);
    const auto persisted = store.loadMessages(conversation.id);
    QCOMPARE(persisted.size(), 2);
    QCOMPARE(persisted.last().role, ChatRole::Assistant);
    QCOMPARE(persisted.last().content, QStringLiteral("SENTINEL_CHAT_PIPELINE_OK"));
    QCOMPARE(persisted.last().status, ChatMessageStatus::Completed);
}

QTEST_MAIN(ChatModeServiceTest)
#include "test_chat_mode_service.moc"
