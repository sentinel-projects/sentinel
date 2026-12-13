// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/runtime/ChatProviderInferenceClient.h"

#include "sentinel/core/provider/ProviderRegistry.h"

#include <QElapsedTimer>

namespace sentinel::core {
namespace {

ChatRequestOptions requestOptions(const LocalInferenceRequest& request) {
    ChatRequestOptions options;
    options.cancellationToken = request.options.cancellationToken;
    options.operationDeadline = request.options.operationDeadline;
    options.deadlineMs = qMax(0, request.options.timeoutMs);
    options.maxOutputTokens = qMax(0, request.options.maxTokens);
    options.images = request.images;
    options.reasoning = request.options.reasoning;
    options.inferenceTimeout = request.options.inferenceTimeout;
    options.temperature = request.options.temperature;
    options.topP = request.options.topP;
    return options;
}

LocalInferenceError errorFor(ChatProviderErrorCategory category) {
    switch (category) {
    case ChatProviderErrorCategory::Timeout:
        return LocalInferenceError::Timeout;
    case ChatProviderErrorCategory::ModelNotFound:
        return LocalInferenceError::ModelUnavailable;
    case ChatProviderErrorCategory::ConnectionFailed:
    case ChatProviderErrorCategory::ProviderUnavailable:
        return LocalInferenceError::EndpointUnreachable;
    case ChatProviderErrorCategory::Offline:
        return LocalInferenceError::Offline;
    case ChatProviderErrorCategory::MalformedResponse:
        return LocalInferenceError::InvalidResponse;
    case ChatProviderErrorCategory::AuthenticationRequired:
    case ChatProviderErrorCategory::CapabilityUnsupported:
        return LocalInferenceError::EndpointBlocked;
    default:
        return LocalInferenceError::RequestFailed;
    }
}

// The deadline the transport actually applies: the provider's reported value, else the same
// resolution the transport uses (request value, else the cloud default for a remote provider).
int appliedTimeoutMs(const ChatProviderReply& reply, const LocalInferenceRequest& request,
                     const ModelBinding& binding, bool streaming) {
    const int reported = reply.diagnostics.value(QStringLiteral("deadline_ms")).toInt();
    if (reported > 0)
        return reported;
    const auto* descriptor = ProviderRegistry::builtins().find(binding.providerId);
    const bool cloud = descriptor && descriptor->kind == ProviderKind::Cloud;
    return effectiveInferenceTimeoutMs(request.options.timeoutMs, 0, cloud, streaming);
}

QString providerLabel(const ModelBinding& binding) {
    return binding.providerId.isEmpty() ? QStringLiteral("provider") : binding.providerId;
}

} // namespace

ChatProviderInferenceClient::ChatProviderInferenceClient(std::shared_ptr<IChatProvider> provider,
                                                         ModelBinding binding)
    : provider_(std::move(provider)), binding_(std::move(binding)) {}

LocalInferenceResponse ChatProviderInferenceClient::infer(const LocalInferenceRequest& request) {
    LocalInferenceResponse response;
    response.model = binding_.modelId;
    response.endpoint = providerLabel(binding_);
    if (!provider_) {
        response.status = LocalInferenceStatus::Blocked;
        response.error = LocalInferenceError::ClientUnavailable;
        response.summary = QStringLiteral("No provider is available for this model.");
        return response;
    }
    QElapsedTimer elapsed;
    elapsed.start();
    const auto reply = provider_->sendRequest(request.prompt, requestOptions(request));
    response.latencyMs = elapsed.elapsed();
    response.httpStatus = reply.httpStatus;
    response.attempts = reply.attempts;
    response.retrySummary = reply.retrySummary;
    response.requestId = reply.requestId;
    response.diagnostics = reply.diagnostics;
    response.timeoutMs = appliedTimeoutMs(reply, request, binding_, false);
    if (reply.success) {
        response.status = LocalInferenceStatus::Succeeded;
        response.text = reply.message;
        response.summary =
            QStringLiteral("Request completed through %1.").arg(providerLabel(binding_));
        return response;
    }
    response.status = LocalInferenceStatus::Error;
    response.error = errorFor(reply.category);
    response.providerErrorCategory = static_cast<int>(reply.category);
    response.summary = reply.errorMessage.isEmpty()
                           ? QStringLiteral("%1 request failed.").arg(providerLabel(binding_))
                           : reply.errorMessage;
    return response;
}

QString ChatProviderInferenceClient::statusSummary() const {
    return provider_ ? QStringLiteral("Requests run through the %1 provider.")
                           .arg(providerLabel(binding_))
                     : QStringLiteral("No provider is available for this model.");
}

ChatProviderInferenceStreamClient::ChatProviderInferenceStreamClient(
    std::shared_ptr<IChatProvider> provider, ModelBinding binding)
    : provider_(std::move(provider)), binding_(std::move(binding)) {}

LocalInferenceStreamResult ChatProviderInferenceStreamClient::startStream(
    const LocalInferenceRequest& request,
    const std::function<void(const LocalInferenceStreamChunk&)>& onChunk) {
    LocalInferenceStreamResult result;
    result.model = binding_.modelId;
    result.endpoint = providerLabel(binding_);
    if (!isAvailable()) {
        result.status = LocalInferenceStreamStatus::Refused;
        result.error = LocalInferenceError::ClientUnavailable;
        result.summary = QStringLiteral("Streaming is unavailable for this provider.");
        result.lifecycle = ChatRequestLifecycle::Failed;
        return result;
    }
    auto options = requestOptions(request);
    options.requireBoundedStreaming = request.options.requireBoundedStreaming;
    int sequence = 0;
    QElapsedTimer elapsed;
    elapsed.start();
    const auto reply = provider_->sendMessageStreaming(
        request.prompt,
        [&](const QString& delta) {
            if (delta.isEmpty())
                return;
            if (result.firstTokenLatencyMs < 0)
                result.firstTokenLatencyMs = elapsed.elapsed();
            LocalInferenceStreamChunk chunk;
            chunk.sequence = ++sequence;
            chunk.text = delta;
            result.accumulatedText += delta;
            result.chunks.append(chunk);
            if (onChunk)
                onChunk(chunk);
        },
        request.options.cancellationToken, options);
    result.latencyMs = elapsed.elapsed();
    result.httpStatus = reply.httpStatus;
    result.attempts = reply.attempts;
    result.retrySummary = reply.retrySummary;
    result.requestId = reply.requestId;
    result.diagnostics = reply.diagnostics;
    result.timeoutMs = appliedTimeoutMs(reply, request, binding_, true);
    result.lifecycle = reply.lifecycle;
    result.outputLimitReached =
        reply.diagnostics.value(QStringLiteral("output_limit_reached")).toBool();
    if (reply.success) {
        result.status = LocalInferenceStreamStatus::Completed;
        result.accumulatedText = reply.message.isEmpty() ? result.accumulatedText : reply.message;
        result.summary =
            QStringLiteral("Stream completed through %1.").arg(providerLabel(binding_));
        return result;
    }
    result.cancelled = reply.category == ChatProviderErrorCategory::Cancelled;
    result.status = result.cancelled ? LocalInferenceStreamStatus::Cancelled
                                     : LocalInferenceStreamStatus::Error;
    result.error = errorFor(reply.category);
    result.providerErrorCategory = static_cast<int>(reply.category);
    result.summary = reply.errorMessage.isEmpty()
                         ? QStringLiteral("%1 stream failed.").arg(providerLabel(binding_))
                         : reply.errorMessage;
    return result;
}

QString ChatProviderInferenceStreamClient::statusSummary() const {
    return isAvailable()
               ? QStringLiteral("Streams run through the %1 provider.").arg(providerLabel(binding_))
               : QStringLiteral("Streaming is unavailable for this provider.");
}

bool ChatProviderInferenceStreamClient::isAvailable() const {
    return provider_ && provider_->supportsStreaming();
}

} // namespace sentinel::core
