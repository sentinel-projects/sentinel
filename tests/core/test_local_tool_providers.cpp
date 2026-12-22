// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

// Agent turns through the real Ollama and LM Studio adapters against a local HTTP server
// that answers in each product's documented wire format. No model runs.

#include "sentinel/core/agent/LlmAgentRuntime.h"
#include "sentinel/core/chat/OllamaChatProvider.h"
#include "sentinel/core/provider/SelectedEndpointChatProvider.h"
#include "sentinel/core/provider/protocols/ollama_chat/OllamaChatProtocol.h"
#include "sentinel/core/runtime/BuiltInToolProvider.h"
#include "sentinel/core/runtime/LocalInference.h"
#include "sentinel/core/runtime/OllamaRuntime.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QTcpServer>
#include <QTcpSocket>
#include <QtTest>

using namespace sentinel::core;

namespace {

struct Request {
    QByteArray path;
    QJsonObject body;
};

class FakeServer : public QObject {
public:
    std::function<QPair<int, QByteArray>(const Request&)> answer;
    QList<Request> requests;
    FakeServer() {
        server_.listen(QHostAddress::LocalHost);
        connect(&server_, &QTcpServer::newConnection, this, [this] {
            auto* socket = server_.nextPendingConnection();
            auto buffer = std::make_shared<QByteArray>();
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QTcpSocket::readyRead, socket, [this, socket, buffer] {
                buffer->append(socket->readAll());
                const auto end = buffer->indexOf("\r\n\r\n");
                if (end < 0)
                    return;
                qsizetype length = 0;
                for (const auto& line : buffer->left(end).split('\n'))
                    if (line.toLower().startsWith("content-length:"))
                        length = line.mid(15).trimmed().toLongLong();
                if (buffer->size() < end + 4 + length)
                    return;
                const Request request{
                    buffer->split(' ').value(1),
                    QJsonDocument::fromJson(buffer->mid(end + 4, length)).object()};
                buffer->clear();
                requests.append(request);
                const auto [status, bytes] = answer(request);
                socket->write("HTTP/1.1 " + QByteArray::number(status) +
                              " X\r\nContent-Type: application/json\r\nContent-Length: " +
                              QByteArray::number(bytes.size()) + "\r\nConnection: close\r\n\r\n" +
                              bytes);
                socket->disconnectFromHost();
            });
        });
    }
    QString url() const {
        return QStringLiteral("http://127.0.0.1:%1").arg(server_.serverPort());
    }
    QList<Request> to(const QByteArray& path) const {
        QList<Request> found;
        for (const auto& request : requests)
            if (request.path == path)
                found << request;
        return found;
    }

private:
    QTcpServer server_;
};

QByteArray json(const QJsonObject& object) {
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

AgentStepRecord readRecord() {
    AgentStepRecord record;
    record.index = 1;
    record.toolId = QStringLiteral("read-file");
    record.toolName = QStringLiteral("Read File");
    record.statusText = QStringLiteral("Succeeded");
    record.observation = QStringLiteral("Merhaba proje");
    record.succeeded = true;
    return record;
}

} // namespace

class TestLocalToolProviders final : public QObject {
    Q_OBJECT

private slots:
    void agentTurnReadsAFileAndAnswers_data() {
        QTest::addColumn<bool>("ollama");
        QTest::newRow("ollama") << true;
        QTest::newRow("lm-studio") << false;
    }
    void agentTurnReadsAFileAndAnswers() {
        QFETCH(bool, ollama);
        const QByteArray path = ollama ? "/api/chat" : "/v1/chat/completions";
        FakeServer server;
        server.answer = [&](const Request&) -> QPair<int, QByteArray> {
            const bool first = server.to(path).size() == 1;
            const QJsonObject arguments{{"path", "/w/README.md"}};
            if (ollama)
                return {200,
                        json({{"model", "m"},
                              {"done", true},
                              {"done_reason", "stop"},
                              {"message",
                               first ? QJsonObject{{"role", "assistant"},
                                                   {"content", ""},
                                                   {"tool_calls",
                                                    QJsonArray{QJsonObject{
                                                        {"function",
                                                         QJsonObject{{"name", "read-file"},
                                                                     {"arguments", arguments}}}}}}}
                                     : QJsonObject{{"role", "assistant"},
                                                   {"content", "README: Merhaba proje"}}}})};
            return {200,
                    json({{"choices",
                           QJsonArray{QJsonObject{
                               {"finish_reason", first ? "tool_calls" : "stop"},
                               {"message",
                                first ? QJsonObject{{"role", "assistant"},
                                                    {"content", ""},
                                                    {"tool_calls",
                                                     QJsonArray{QJsonObject{
                                                         {"id", "abc"},
                                                         {"type", "function"},
                                                         {"function",
                                                          QJsonObject{{"name", "read-file"},
                                                                      {"arguments",
                                                                       QString::fromUtf8(
                                                                           json(arguments))}}}}}}}
                                      : QJsonObject{{"role", "assistant"},
                                                    {"content", "README: Merhaba proje"}}}}}}})};
        };
        ModelBinding binding;
        binding.providerId = ollama ? QStringLiteral("ollama") : QStringLiteral("lm-studio");
        binding.modelId = QStringLiteral("qwen3:4b");
        binding.capabilities.contextWindow = 16384;
        binding.capabilities.nativeToolCalling = CapabilitySupport::Supported;
        binding.capabilities.streaming = CapabilitySupport::Supported;
        std::shared_ptr<IChatProvider> provider;
        if (ollama) {
            auto native = std::make_shared<OllamaChatProvider>(
                OllamaConfig::fromEndpoint(server.url()), 5000);
            native->setSelectedModel(binding.modelId);
            native->setContextTokens(16384);
            provider = native;
        } else {
            LMStudioConfig config;
            config.endpoint = QUrl(server.url());
            provider = makeSelectedEndpointChatProvider(binding, config, 5000);
        }
        LlmAgentRuntime runtime(BuiltInToolProvider::descriptors(), provider.get());
        runtime.bindModel(binding, provider);
        QVERIFY(runtime.modelLed());

        const QString goal = QStringLiteral("README.md'de ne yazıyor?");
        const auto step = runtime.nextStep(goal, {});
        QVERIFY2(step.kind == AgentStepDecision::Kind::ToolCall, qPrintable(step.reason));
        QCOMPARE(step.toolId, QStringLiteral("read-file"));
        QCOMPARE(step.arguments.first().value, QStringLiteral("/w/README.md"));
        const auto answer = runtime.nextStep(goal, {readRecord()});
        QVERIFY2(answer.kind == AgentStepDecision::Kind::FinalAnswer, qPrintable(answer.reason));
        QCOMPARE(answer.answer, QStringLiteral("README: Merhaba proje"));

        const auto sent = server.to(path);
        QCOMPARE(sent.size(), 2);
        QVERIFY(!sent.first().body.value("tools").toArray().isEmpty());
        const auto messages = sent.last().body.value("messages").toArray();
        QCOMPARE(messages.first().toObject().value("role").toString(), QStringLiteral("system"));
        QVERIFY(messages.first().toObject().value("content").toString().startsWith(
            QStringLiteral("You are Sentinel")));
        QJsonObject call, result;
        for (const auto& value : messages) {
            const auto message = value.toObject();
            if (message.contains("tool_calls"))
                call = message.value("tool_calls").toArray().first().toObject();
            if (message.value("role").toString() == QLatin1String("tool"))
                result = message;
        }
        QVERIFY(result.value("content").toString().contains(QStringLiteral("Merhaba proje")));
        const auto arguments = call.value("function").toObject().value("arguments");
        if (ollama) {
            QVERIFY(arguments.isObject()); // Ollama refuses arguments as a string
            QCOMPARE(result.value("tool_name").toString(), QStringLiteral("read-file"));
            QVERIFY(!result.contains("tool_call_id"));
            QCOMPARE(sent.last().body.value("options").toObject().value("num_ctx").toInt(), 16384);
        } else {
            QCOMPARE(sent.last().body.value("tool_choice").toString(), QStringLiteral("auto"));
            ChatRequestOptions forced;
            forced.nativeToolCalling = true;
            forced.requireToolCall = true;
            forced.tools = BuiltInToolProvider::descriptors();
            provider->sendRequest(QStringLiteral("oluştur"), forced);
            QCOMPARE(server.to(path).last().body.value("tool_choice").toString(),
                     QStringLiteral("required"));
            QVERIFY(arguments.isString());
            QCOMPARE(result.value("tool_call_id").toString(), QStringLiteral("abc"));
            QVERIFY(!sent.last().body.contains("options"));
        }
    }

    void ollamaSaysWhenAModelTakesNoTools() {
        FakeServer server;
        server.answer = [](const Request&) -> QPair<int, QByteArray> {
            return {400, R"({"error":"model does not support tools"})"};
        };
        OllamaChatProvider provider(OllamaConfig::fromEndpoint(server.url()), 5000);
        provider.setSelectedModel(QStringLiteral("gemma"));
        ChatRequestOptions options;
        options.nativeToolCalling = true;
        options.tools = BuiltInToolProvider::descriptors();
        const auto reply = provider.sendRequest(QStringLiteral("oku"), options);
        QVERIFY(!reply.success);
        QCOMPARE(reply.category, ChatProviderErrorCategory::CapabilityUnsupported);
        QCOMPARE(server.requests.size(), 1); // a rejection is not retried
    }

    void ollamaCutReplyIsTruncatedNotAnswered() {
        FakeServer server;
        server.answer = [](const Request&) -> QPair<int, QByteArray> {
            return {
                200,
                R"({"done":true,"done_reason":"length","message":{"role":"assistant","content":"aaa"}})"};
        };
        OllamaChatProvider provider(OllamaConfig::fromEndpoint(server.url()), 5000);
        provider.setSelectedModel(QStringLiteral("m"));
        ChatRequestOptions options;
        options.systemPrompt = QStringLiteral("s");
        const auto reply = provider.sendRequest(QStringLiteral("x"), options);
        QVERIFY(!reply.success);
        QCOMPARE(reply.completion, ResponseCompletion::Truncated);
    }

    // Written chat streams through /api/chat with the system message and earlier turns.
    void ollamaChatStreamsTheConversation() {
        FakeServer server;
        server.answer = [](const Request&) -> QPair<int, QByteArray> {
            return {
                200,
                QByteArray(
                    "{\"message\":{\"role\":\"assistant\",\"content\":\"\",\"thinking\":\"hmm\"},"
                    "\"done\":false}\n"
                    "{\"message\":{\"role\":\"assistant\",\"content\":\"Mer\"},\"done\":false}\n"
                    "{\"message\":{\"role\":\"assistant\",\"content\":\"haba\"},\"done\":false}\n"
                    "{\"message\":{\"role\":\"assistant\",\"content\":\"\"},\"done\":true,\"done_"
                    "reason\":\"stop\"}\n")};
        };
        OllamaChatProvider provider(OllamaConfig::fromEndpoint(server.url()), 5000);
        provider.setSelectedModel(QStringLiteral("m"));
        provider.setContextTokens(8192);
        ChatRequestOptions options;
        options.systemPrompt = QStringLiteral("Sen Sentinel'sin");
        options.history = {{ChatTurn::Role::User, QStringLiteral("önceki")},
                           {ChatTurn::Role::Assistant, QStringLiteral("cevap")}};
        QString streamed;
        const auto reply = provider.sendMessageStreaming(
            QStringLiteral("selam"), [&](const QString& delta) { streamed += delta; }, {}, options);
        QVERIFY2(reply.success, qPrintable(reply.errorMessage));
        QCOMPARE(reply.message, QStringLiteral("Merhaba"));
        QCOMPARE(streamed, QStringLiteral("Merhaba"));
        QCOMPARE(server.requests.first().path, QByteArray("/api/chat"));
        const auto body = server.requests.first().body;
        QCOMPARE(body.value("messages").toArray().size(), 4);
        QCOMPARE(body.value("options").toObject().value("num_ctx").toInt(), 8192);
        // A bare prompt keeps the simple endpoint.
        server.answer = [](const Request&) -> QPair<int, QByteArray> {
            return {200, "{\"response\":\"ok\",\"done\":true,\"done_reason\":\"stop\"}\n"};
        };
        QVERIFY(provider.sendMessageStreaming(QStringLiteral("x"), [](const QString&) {}, {}, {})
                    .success);
        QCOMPARE(server.requests.last().path, QByteArray("/api/generate"));
    }

    void ollamaDiscoveryReadsModelCapabilitiesOnce() {
        FakeServer server;
        server.answer = [](const Request& request) -> QPair<int, QByteArray> {
            if (request.path == "/api/tags")
                return {
                    200,
                    json({{"models",
                           QJsonArray{
                               QJsonObject{{"name", "qwen3:4b"}, {"modified_at", "a"}, {"size", 5}},
                               QJsonObject{
                                   {"name", "gemma:2b"}, {"modified_at", "b"}, {"size", 6}}}}})};
            const bool tools = request.body.value("model").toString() == QLatin1String("qwen3:4b");
            return {200, json({{"capabilities", tools ? QJsonArray{"completion", "tools"}
                                                      : QJsonArray{"completion", "vision"}},
                               {"model_info",
                                QJsonObject{{"general.architecture", "x"},
                                            {"x.context_length", tools ? 262144 : 8192}}}})};
        };
        const OllamaHttpRuntimeClient client(OllamaConfig::fromEndpoint(server.url()), 2000);
        const auto first = client.discoverModels();
        QVERIFY(first.succeeded());
        QCOMPARE(first.models.size(), 2);
        QCOMPARE(first.models.at(0).capabilities.nativeToolCalling, CapabilitySupport::Supported);
        // The model could take 256K; Sentinel asks for what a small GPU can hold.
        QCOMPARE(first.models.at(0).capabilities.contextWindow.value_or(0),
                 provider::kOllamaDefaultContextTokens);
        QCOMPARE(first.models.at(1).capabilities.nativeToolCalling, CapabilitySupport::Unsupported);
        QCOMPARE(first.models.at(1).capabilities.visionInput, CapabilitySupport::Supported);
        QCOMPARE(first.models.at(1).capabilities.contextWindow.value_or(0), 8192);
        const auto second = client.discoverModels();
        QCOMPARE(second.models.at(0).capabilities.nativeToolCalling, CapabilitySupport::Supported);
        QCOMPARE(server.to("/api/show").size(), 2);
        // A server that reports nothing leaves the facts unknown.
        QCOMPARE(provider::ollamaModelCapabilities({}).nativeToolCalling,
                 CapabilitySupport::Unknown);
    }
};

QTEST_GUILESS_MAIN(TestLocalToolProviders)
#include "test_local_tool_providers.moc"
