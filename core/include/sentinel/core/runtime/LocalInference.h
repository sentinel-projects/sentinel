// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "sentinel/core/interfaces/IChatProvider.h"
#include "sentinel/core/provider/ProviderRegistry.h"
#include "sentinel/core/runtime/LocalInferenceTransport.h"
#include "sentinel/core/runtime/OllamaRuntime.h"

#include <QHostAddress>
#include <QJsonObject>
#include <QList>
#include <QNetworkReply>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QThread>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <variant>

namespace sentinel::core {

// Bounds for a cloud request when neither the request nor the client configures a timeout
// (SEN-RT-001). Local runtimes keep "0 = unbounded" because a cold model load can take long;
// a remote request must never wait forever. Streaming gets the longest user-selectable value.
inline constexpr int kDefaultCloudRequestTimeoutMs = 120000;
inline constexpr int kDefaultCloudStreamTimeoutMs = 300000;

// The timeout a manual inference request runs with: the request's own value, else the
// client's configured value, else the cloud default for a remote endpoint, else unbounded (0).
inline int effectiveInferenceTimeoutMs(int requestedMs, int configuredMs, bool cloud,
                                       bool streaming) {
    if (requestedMs > 0)
        return requestedMs;
    if (configuredMs > 0)
        return configuredMs;
    if (cloud)
        return streaming ? kDefaultCloudStreamTimeoutMs : kDefaultCloudRequestTimeoutMs;
    return 0;
}

enum class LocalInferenceStatus : std::uint8_t {
    NotRequested,
    Busy,
    Refused,
    Blocked,
    InvalidRequest,
    ModelUnavailable,
    Succeeded,
    Error,
};

QString localInferenceStatusName(LocalInferenceStatus status);

enum class LocalInferenceError : std::uint8_t {
    None,
    ClientUnavailable,
    OllamaNotRunning,
    EndpointUnreachable,
    BlankPrompt,
    MissingModel,
    EndpointBlocked,
    ModelUnavailable,
    PermissionDenied,
    SafetyBlocked,
    BusyRequest,
    RequestFailed,
    Timeout,
    InvalidResponse,
    StreamInterrupted,
    Offline,
};

QString localInferenceErrorName(LocalInferenceError error);

struct LocalInferenceOptions {
    struct NoPrevalidation {};
    InferenceTimeoutOptions inferenceTimeout;
    QString model;
    std::variant<NoPrevalidation, OllamaModelDiscoveryResult> modelValidation = NoPrevalidation{};
    const OllamaModelDiscoveryResult* discoverySnapshot() const {
        return std::get_if<OllamaModelDiscoveryResult>(&modelValidation);
    }
    // Zero means no client-side timeout. Cancellation remains available.
    int timeoutMs = 0;
    double temperature = 0.7;
    double topP = 0.9;
    // OpenAI-compatible bodies carry temperature/top_p only when a caller set them explicitly
    // (the user's settings); otherwise the server's own defaults apply.
    bool samplingRequested = false;
    int maxTokens = 2048;
    bool streamingRequested = false;
    bool cancellationRequested = false;
    std::shared_ptr<std::atomic_bool> cancellationToken;
    std::shared_ptr<const OperationDeadline> operationDeadline;
    // Explicit bounded requirement. When set, this streaming request must resolve
    // to a positive deadline; the transport refuses instead of waiting unbounded.
    bool requireBoundedStreaming = false;
    // Reasoning/thinking intent. The transport translates it into the field its
    // own protocol documents (`think` for Ollama, `chat_template_kwargs` /
    // `reasoning_effort` for OpenAI-compatible local servers).
    ReasoningControl reasoning = ReasoningControl::Default;
    // Which wire dialect `reasoning` should be expressed in. Set by the provider
    // adapter from the active ModelBinding; a generic or unknown dialect emits no
    // reasoning field rather than borrowing another protocol's field name.
    ProviderEndpoint reasoningEndpoint = ProviderEndpoint::FixedLocal;
    // The context the running server configured for the loaded model, when the
    // caller knows it. Never a model's published maximum: `num_ctx` selects the
    // server's load-time context and must describe the runtime being addressed.
    std::optional<int> loadedContextTokens;
};

struct LocalInferenceRequest {
    QString id = QStringLiteral("local-inference-request-1");
    QString prompt;
    LocalInferenceOptions options;
    QList<ChatImage> images;
    // Optional structured conversation (OpenAI-compatible endpoints): a system message and
    // earlier turns placed before the user message `prompt`.
    QString systemPrompt;
    QList<ChatTurn> history;
};

struct LocalInferenceTrace {
    int sequence = 0;
    QString stage;
    QString status;
    QString summary;
};

struct LocalInferenceResponse {
    LocalInferenceStatus status = LocalInferenceStatus::NotRequested;
    LocalInferenceError error = LocalInferenceError::None;
    QString model;
    QString endpoint;
    QString text;
    QString summary = QStringLiteral("No local inference request yet.");
    qint64 latencyMs = -1;
    qint64 firstTokenLatencyMs = -1;
    int approximateOutputTokens = 0;
    double approximateTokensPerSecond = 0.0;
    QList<LocalInferenceTrace> traces;
    int timeoutMs = 0;
    int httpStatus = 0;
    int attempts = 1;
    QString retrySummary;
    QString requestId;
    int providerErrorCategory = 0;
    QJsonObject diagnostics;
};

enum class LocalInferenceStreamStatus : std::uint8_t {
    Disabled,
    NotStarted,
    Refused,
    Streaming,
    Completed,
    Cancelled,
    Error,
};

QString localInferenceStreamStatusName(LocalInferenceStreamStatus status);

struct LocalInferenceStreamChunk {
    int sequence = 0;
    QString text;
    bool finalChunk = false;
    bool malformed = false;
    QString summary;
};

struct LocalInferenceStreamResult {
    LocalInferenceStreamStatus status = LocalInferenceStreamStatus::Disabled;
    LocalInferenceError error = LocalInferenceError::None;
    QString summary = QStringLiteral("Local inference streaming is disabled.");
    QString model;
    QString endpoint;
    QString accumulatedText;
    bool cancelled = false;
    bool outputLimitReached = false;
    int malformedChunkCount = 0;
    qint64 latencyMs = -1;
    qint64 firstTokenLatencyMs = -1;
    int approximateOutputTokens = 0;
    double approximateTokensPerSecond = 0.0;
    QList<LocalInferenceStreamChunk> chunks;
    QList<LocalInferenceTrace> traces;
    int timeoutMs = 0;
    int httpStatus = 0;
    int providerErrorCategory = 0;
    QString requestId;
    int attempts = 1;
    QString retrySummary;
    ChatRequestLifecycle lifecycle = ChatRequestLifecycle::Pending;
    // Allowlisted normalized completion metadata: stop reason, truncation flag
    // and provider-reported token usage. Never prompts or reasoning text.
    QJsonObject diagnostics;
};

QString localInferenceTraceSummary(const LocalInferenceTrace& trace);
QStringList localInferenceTraceSummaries(const QList<LocalInferenceTrace>& traces);
QString safeLocalInferenceSummary(const LocalInferenceResponse& response);
QString safeLocalInferenceResponseSummary(const LocalInferenceResponse& response);

class ILocalInferenceClient {
public:
    virtual ~ILocalInferenceClient() = default;

    virtual LocalInferenceResponse infer(const LocalInferenceRequest& request) = 0;
    virtual QString statusSummary() const = 0;
};

class ILocalInferenceStreamClient {
public:
    virtual ~ILocalInferenceStreamClient() = default;

    virtual LocalInferenceStreamResult
    startStream(const LocalInferenceRequest& request,
                const std::function<void(const LocalInferenceStreamChunk&)>& onChunk) = 0;
    virtual QString statusSummary() const = 0;
    virtual bool isAvailable() const = 0;
};

using LocalInferenceFinishedCallback =
    std::function<void(const QString&, const LocalInferenceResponse&)>;
using LocalInferenceStreamChunkCallback =
    std::function<void(const QString&, const LocalInferenceStreamChunk&)>;
using LocalInferenceStreamFinishedCallback =
    std::function<void(const QString&, const LocalInferenceStreamResult&)>;

class ILocalInferenceWorker {
public:
    virtual ~ILocalInferenceWorker() = default;

    virtual bool startInference(const LocalInferenceRequest& request,
                                LocalInferenceFinishedCallback onFinished) = 0;
    virtual bool startStream(const LocalInferenceRequest& request,
                             LocalInferenceStreamChunkCallback onChunk,
                             LocalInferenceStreamFinishedCallback onFinished) = 0;
    virtual void cancel(const QString& requestId) = 0;
    virtual QString statusSummary() const = 0;
    virtual QString streamStatusSummary() const = 0;
    virtual bool streamingAvailable() const = 0;
    // True while a request (or its terminal callback) is still owned by this worker. A busy
    // worker must not be destroyed: its destructor waits for the request to end.
    virtual bool busy() const {
        return false;
    }
};

class NullLocalInferenceStreamClient final : public ILocalInferenceStreamClient {
public:
    LocalInferenceStreamResult
    startStream(const LocalInferenceRequest& request,
                const std::function<void(const LocalInferenceStreamChunk&)>& onChunk) override;
    QString statusSummary() const override;
    bool isAvailable() const override;
};

class NullLocalInferenceClient final : public ILocalInferenceClient {
public:
    LocalInferenceResponse infer(const LocalInferenceRequest& request) override;
    QString statusSummary() const override;
};

class LocalInferenceWorker final : public ILocalInferenceWorker {
public:
    LocalInferenceWorker(std::unique_ptr<ILocalInferenceClient> inferenceClient,
                         std::unique_ptr<ILocalInferenceStreamClient> streamClient,
                         QObject* callbackContext, bool threadedInference, bool threadedStream);
    ~LocalInferenceWorker() override;

    bool startInference(const LocalInferenceRequest& request,
                        LocalInferenceFinishedCallback onFinished) override;
    bool startStream(const LocalInferenceRequest& request,
                     LocalInferenceStreamChunkCallback onChunk,
                     LocalInferenceStreamFinishedCallback onFinished) override;
    void cancel(const QString& requestId) override;
    QString statusSummary() const override;
    QString streamStatusSummary() const override;
    bool streamingAvailable() const override;
    bool busy() const override {
        return hasActiveThread();
    }

private:
    bool hasActiveThread() const;
    bool requestCancelled(const LocalInferenceRequest& request) const;

    std::unique_ptr<ILocalInferenceClient> inferenceClient_;
    std::unique_ptr<ILocalInferenceStreamClient> streamClient_;
    QObject* callbackContext_ = nullptr;
    QThread* activeThread_ = nullptr;
    std::shared_ptr<std::atomic_bool> activeCancellationToken_;
    bool threadedInference_ = false;
    bool threadedStream_ = false;
};

class OllamaLocalInferenceClient final : public ILocalInferenceClient {
public:
    explicit OllamaLocalInferenceClient(OllamaConfig config = OllamaConfig{}, int timeoutMs = 0);

    LocalInferenceResponse infer(const LocalInferenceRequest& request) override;
    QString statusSummary() const override;

    // One JSON request to Ollama's native API ("/api/chat", "/api/show"), loopback only.
    struct NativeResult {
        bool ok = false;
        QJsonObject body;
        QString error;
        int httpStatus = 0;
        int attempts = 1;
        QString retrySummary;
        QString requestId;
        ChatProviderErrorCategory category = ChatProviderErrorCategory::None;
    };
    NativeResult postNative(const QString& path, const QJsonObject& body,
                            const std::shared_ptr<std::atomic_bool>& cancellationToken = {},
                            const std::shared_ptr<const OperationDeadline>& operation = {}) const;

private:
    QUrl endpointUrl(const QString& path) const;
    bool endpointAllowed() const;
    OllamaConfig config_;
    int timeoutMs_ = 0;
};

class OllamaLocalInferenceStreamClient final : public ILocalInferenceStreamClient {
public:
    explicit OllamaLocalInferenceStreamClient(OllamaConfig config = OllamaConfig{},
                                              int timeoutMs = 0);

    LocalInferenceStreamResult
    startStream(const LocalInferenceRequest& request,
                const std::function<void(const LocalInferenceStreamChunk&)>& onChunk) override;
    QString statusSummary() const override;
    bool isAvailable() const override;

private:
    QUrl endpointUrl(const QString& path) const;
    bool endpointAllowed() const;

    OllamaConfig config_;
    int timeoutMs_ = 0;
};

struct LMStudioConfig {
    QUrl endpoint = QUrl(QStringLiteral("http://127.0.0.1:1234"));
    int timeoutMs = 0;
    QString apiKey;
    // Safely constrained transport seam. Empty in production; a deterministic
    // fixture may inject a factory so the real request builders run against a
    // synthetic transport without contacting the network. See
    // LocalInferenceTransport.h.
    std::shared_ptr<ILocalInferenceNetworkFactory> networkFactory;

    static bool isLoopbackHttp(const QUrl& url) {
        QHostAddress address;
        return url.scheme() == QLatin1String("http") &&
               (url.host().compare(QLatin1String("localhost"), Qt::CaseInsensitive) == 0 ||
                (address.setAddress(url.host()) && address.isLoopback()));
    }

    static bool isSecureTransportEndpoint(const QUrl& url) {
        return url.isValid() && !url.host().isEmpty() && url.userInfo().isEmpty() &&
               !url.authority().contains(QLatin1Char('@')) &&
               (url.scheme() == QLatin1String("https") || isLoopbackHttp(url));
    }

    bool isAllowedEndpoint() const {
        return isSecureTransportEndpoint(endpoint) &&
               (isLoopbackHttp() || !apiKey.trimmed().isEmpty());
    }

    bool isLoopbackHttp() const {
        return isLoopbackHttp(endpoint);
    }

    bool isCloud() const {
        return !isLoopbackHttp();
    }

    QString providerDisplayName() const {
        const auto host = endpoint.host().toLower();
        if (host == QLatin1String("generativelanguage.googleapis.com"))
            return QStringLiteral("Google Gemini API");
        if (host == QLatin1String("api.anthropic.com"))
            return QStringLiteral("Anthropic Claude API");
        if (host == QLatin1String("api.openai.com"))
            return QStringLiteral("OpenAI API");
        if (host == QLatin1String("api.deepseek.com"))
            return QStringLiteral("DeepSeek API");
        if (host == QLatin1String("api.groq.com"))
            return QStringLiteral("Groq Cloud API");
        if (host == QLatin1String("api.mistral.ai"))
            return QStringLiteral("Mistral AI API");
        if (isLoopbackHttp())
            return QStringLiteral("LM Studio / Local Server");
        return QStringLiteral("Cloud API");
    }

    QString toString() const {
        return endpoint.toString(QUrl::RemoveUserInfo | QUrl::RemoveQuery | QUrl::RemoveFragment);
    }

    static LMStudioConfig defaultConfig() {
        return {};
    }
};

class LMStudioLocalInferenceClient final : public ILocalInferenceClient {
public:
    enum class NativeProtocol { Claude, Gemini };
    struct OpenAiCompletionResult {
        bool ok = false;
        QJsonObject body;
        QString error;
        int httpStatus = 0;
        QString retryAfter;
        QNetworkReply::NetworkError networkError = QNetworkReply::NoError;
        bool timedOut = false;
        bool malformed = false;
        bool cancelled = false;
        int attempts = 1;
        QString retrySummary;
        QString requestId;
        int providerErrorCategory = 0;
        QJsonArray transportDiagnostics;
    };
    explicit LMStudioLocalInferenceClient(LMStudioConfig config = LMStudioConfig{},
                                          int timeoutMs = 0);

    LocalInferenceResponse infer(const LocalInferenceRequest& request) override;
    OpenAiCompletionResult
    completeOpenAiChat(const QJsonObject& body,
                       const std::shared_ptr<std::atomic_bool>& cancellationToken = {},
                       const std::shared_ptr<const OperationDeadline>& operation = {}) const;
    OpenAiCompletionResult
    completeNativeChat(NativeProtocol protocol, const QJsonObject& body,
                       const std::shared_ptr<std::atomic_bool>& cancellationToken = {},
                       const std::shared_ptr<const OperationDeadline>& operation = {}) const;
    QString statusSummary() const override;

private:
    QUrl endpointUrl(const QString& path) const;
    bool endpointAllowed() const;

    LMStudioConfig config_;
    int timeoutMs_ = 0;
};

class LMStudioLocalInferenceStreamClient final : public ILocalInferenceStreamClient {
public:
    explicit LMStudioLocalInferenceStreamClient(LMStudioConfig config = LMStudioConfig{},
                                                int timeoutMs = 0);

    LocalInferenceStreamResult
    startStream(const LocalInferenceRequest& request,
                const std::function<void(const LocalInferenceStreamChunk&)>& onChunk) override;
    QString statusSummary() const override;
    bool isAvailable() const override;

private:
    QUrl endpointUrl(const QString& path) const;
    bool endpointAllowed() const;

    LMStudioConfig config_;
    int timeoutMs_ = 0;
};

} // namespace sentinel::core
