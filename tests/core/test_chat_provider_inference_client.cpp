// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

// SEN-RT-001: manual inference through a router-resolved IChatProvider keeps its request
// settings (deadline, output budget, sampling, cancellation) and maps replies faithfully.

#include "sentinel/core/runtime/ChatProviderInferenceClient.h"

#include <QtTest>

using namespace sentinel::core;

namespace {

class RecordingProvider final : public IChatProvider {
public:
    QString name() const override {
        return QStringLiteral("recording");
    }
    ChatProviderStatus status() const override {
        return ChatProviderStatus::Ready;
    }
    ChatProviderReply sendMessage(const QString& message) override {
        return sendRequest(message, {});
    }
    ChatProviderReply sendRequest(const QString& message,
                                  const ChatRequestOptions& options) override {
        prompt = message;
        seen = options;
        return reply;
    }
    bool supportsStreaming() const override {
        return streaming;
    }
    ChatProviderReply sendMessageStreaming(const QString& message,
                                           const std::function<void(const QString&)>& onDelta,
                                           const std::shared_ptr<std::atomic_bool>& token,
                                           const ChatRequestOptions& options) override {
        prompt = message;
        seen = options;
        streamToken = token;
        for (const auto& delta : deltas)
            onDelta(delta);
        return reply;
    }
    QString prompt;
    ChatRequestOptions seen;
    std::shared_ptr<std::atomic_bool> streamToken;
    ChatProviderReply reply;
    QStringList deltas;
    bool streaming = true;
};

LocalInferenceRequest request() {
    LocalInferenceRequest request;
    request.prompt = QStringLiteral("hello");
    request.options.model = QStringLiteral("gpt-test");
    request.options.timeoutMs = 4321;
    request.options.maxTokens = 256;
    request.options.temperature = 0.2;
    request.options.topP = 0.5;
    request.options.cancellationToken = std::make_shared<std::atomic_bool>(false);
    return request;
}

} // namespace

class ChatProviderInferenceClientTest final : public QObject {
    Q_OBJECT

private slots:
    void forwardsSettingsAndMapsSuccess() {
        auto provider = std::make_shared<RecordingProvider>();
        provider->reply = ChatProviderReply{true, QStringLiteral("answer"), {}};
        provider->reply.httpStatus = 200;
        provider->reply.diagnostics.insert(QStringLiteral("deadline_ms"), 4321);
        ChatProviderInferenceClient client(provider, ModelBinding{"openai", "gpt-test"});
        const auto input = request();
        const auto response = client.infer(input);
        QCOMPARE(provider->prompt, QString("hello"));
        QCOMPARE(provider->seen.deadlineMs, 4321);
        QCOMPARE(provider->seen.maxOutputTokens, 256);
        QCOMPARE(provider->seen.temperature.value_or(-1), 0.2);
        QCOMPARE(provider->seen.topP.value_or(-1), 0.5);
        QCOMPARE(provider->seen.cancellationToken, input.options.cancellationToken);
        QCOMPARE(response.status, LocalInferenceStatus::Succeeded);
        QCOMPARE(response.text, QString("answer"));
        QCOMPARE(response.httpStatus, 200);
        QCOMPARE(response.timeoutMs, 4321);
        QCOMPARE(response.model, QString("gpt-test"));
    }

    void mapsFailureCategories() {
        auto provider = std::make_shared<RecordingProvider>();
        ChatProviderInferenceClient client(provider, ModelBinding{"openai", "gpt-test"});
        provider->reply.errorMessage = QStringLiteral("timed out after 4321 ms");
        provider->reply.category = ChatProviderErrorCategory::Timeout;
        auto response = client.infer(request());
        QCOMPARE(response.status, LocalInferenceStatus::Error);
        QCOMPARE(response.error, LocalInferenceError::Timeout);
        QCOMPARE(response.summary, QString("timed out after 4321 ms"));
        QCOMPARE(response.providerErrorCategory, int(ChatProviderErrorCategory::Timeout));
        provider->reply.category = ChatProviderErrorCategory::ModelNotFound;
        QCOMPARE(client.infer(request()).error, LocalInferenceError::ModelUnavailable);
        // No reported deadline: the applied one is shown (request value, else cloud default).
        auto unbounded = request();
        unbounded.options.timeoutMs = 0;
        QCOMPARE(client.infer(unbounded).timeoutMs, kDefaultCloudRequestTimeoutMs);
        QCOMPARE(ChatProviderInferenceClient(provider, ModelBinding{"lm-studio", "local"})
                     .infer(unbounded)
                     .timeoutMs,
                 0);
        QCOMPARE(client.infer(request()).timeoutMs, 4321);
        QCOMPARE(ChatProviderInferenceClient(nullptr, {}).infer(request()).error,
                 LocalInferenceError::ClientUnavailable);
    }

    void streamsChunksAndReportsCancellation() {
        auto provider = std::make_shared<RecordingProvider>();
        provider->deltas = {QStringLiteral("par"), QString(), QStringLiteral("tial")};
        provider->reply = ChatProviderReply{true, {}, {}};
        ChatProviderInferenceStreamClient client(provider, ModelBinding{"openai", "gpt-test"});
        QStringList seen;
        const auto input = request();
        auto result = client.startStream(
            input, [&](const LocalInferenceStreamChunk& chunk) { seen << chunk.text; });
        QCOMPARE(seen, (QStringList{"par", "tial"}));
        QCOMPARE(result.status, LocalInferenceStreamStatus::Completed);
        QCOMPARE(result.accumulatedText, QString("partial"));
        QCOMPARE(provider->streamToken, input.options.cancellationToken);
        QCOMPARE(provider->seen.temperature.value_or(-1), 0.2);

        provider->deltas = {};
        provider->reply = {};
        provider->reply.category = ChatProviderErrorCategory::Cancelled;
        result = client.startStream(input, {});
        QCOMPARE(result.status, LocalInferenceStreamStatus::Cancelled);
        QVERIFY(result.cancelled);

        provider->streaming = false;
        QVERIFY(!client.isAvailable());
        QCOMPARE(client.startStream(input, {}).status, LocalInferenceStreamStatus::Refused);
    }
};

QTEST_GUILESS_MAIN(ChatProviderInferenceClientTest)
#include "test_chat_provider_inference_client.moc"
