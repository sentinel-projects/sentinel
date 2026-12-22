// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/provider/protocols/ollama_chat/OllamaChatProtocol.h"

#include "sentinel/core/provider/ProviderCapabilityNormalizer.h"
#include "sentinel/core/provider/protocols/openai_compatible/OpenAiCompatibleProtocol.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>

namespace sentinel::core::provider {

OllamaChatRequest buildOllamaChatRequest(const QString& model, const QString& message,
                                         const ChatRequestOptions& options,
                                         std::optional<int> contextTokens, bool stream) {
    // One place orders the conversation and checks tool results; only the wire shape differs.
    const auto common = buildOpenAiCompatibleNativeRequest(model, message, options);
    if (!common.error.isEmpty())
        return {{}, common.error};

    QJsonArray messages = common.body.value(QStringLiteral("messages")).toArray();
    QHash<QString, QString> toolNames; // call id -> function name
    int userMessage = -1;
    for (int i = 0; i < messages.size(); ++i) {
        auto entry = messages.at(i).toObject();
        const auto role = entry.value(QStringLiteral("role")).toString();
        if (role == QLatin1String("user") && userMessage < 0 &&
            entry.value(QStringLiteral("content")).toString() == message)
            userMessage = i;
        if (role == QLatin1String("assistant") && entry.contains(QStringLiteral("tool_calls"))) {
            QJsonArray calls;
            for (const auto& value : entry.value(QStringLiteral("tool_calls")).toArray()) {
                const auto call = value.toObject();
                const auto function = call.value(QStringLiteral("function")).toObject();
                const auto name = function.value(QStringLiteral("name")).toString();
                toolNames.insert(call.value(QStringLiteral("id")).toString(), name);
                calls.append(QJsonObject{
                    {QStringLiteral("function"),
                     QJsonObject{
                         {QStringLiteral("name"), name},
                         {QStringLiteral("arguments"),
                          QJsonDocument::fromJson(
                              function.value(QStringLiteral("arguments")).toString().toUtf8())
                              .object()}}}});
            }
            entry.insert(QStringLiteral("tool_calls"), calls);
            if (!entry.contains(QStringLiteral("content")))
                entry.insert(QStringLiteral("content"), QString{});
        } else if (role == QLatin1String("tool")) {
            entry.insert(QStringLiteral("tool_name"),
                         toolNames.value(entry.take(QStringLiteral("tool_call_id")).toString()));
        }
        messages.replace(i, entry);
    }
    if (!options.images.isEmpty() && userMessage >= 0) {
        QJsonArray images;
        for (const auto& image : options.images)
            images.append(QString::fromLatin1(image.bytes.toBase64()));
        auto entry = messages.at(userMessage).toObject();
        entry.insert(QStringLiteral("images"), images);
        messages.replace(userMessage, entry);
    }

    QJsonObject body{{QStringLiteral("model"), model},
                     {QStringLiteral("messages"), messages},
                     {QStringLiteral("stream"), stream}};
    if (common.body.contains(QStringLiteral("tools")))
        body.insert(QStringLiteral("tools"), common.body.value(QStringLiteral("tools")));
    // Only the off switch is sent: turning thinking on is an error for a model without it.
    if (options.reasoning == ReasoningControl::Disabled)
        body.insert(QStringLiteral("think"), false);
    auto settings =
        ollamaOptionFields(ReasoningControl::Default, options.maxOutputTokens, contextTokens);
    if (options.temperature)
        settings.insert(QStringLiteral("temperature"), *options.temperature);
    if (options.topP)
        settings.insert(QStringLiteral("top_p"), *options.topP);
    if (!settings.isEmpty())
        body.insert(QStringLiteral("options"), settings);
    return {body, {}};
}

OllamaChatResponse parseOllamaChatResponse(const QJsonObject& body,
                                           const QList<ToolDescriptor>& tools) {
    OllamaChatResponse parsed;
    if (!body.value(QStringLiteral("message")).isObject())
        return parsed;
    parsed.valid = true;
    const auto message = body.value(QStringLiteral("message")).toObject();
    parsed.text = message.value(QStringLiteral("content")).toString();
    parsed.outputLimit = normalizeOllamaOutcome(body).truncated;
    const auto calls = message.value(QStringLiteral("tool_calls")).toArray();
    for (int i = 0; i < calls.size(); ++i) {
        const auto function = calls.at(i).toObject().value(QStringLiteral("function")).toObject();
        const auto name = function.value(QStringLiteral("name")).toString();
        QString toolId;
        for (const auto& tool : tools)
            if (openAiCompatibleFunctionName(tool.id) == name)
                toolId = tool.id;
        const auto arguments = function.value(QStringLiteral("arguments"));
        if (toolId.isEmpty() || !arguments.isObject()) {
            parsed.error = QStringLiteral("Invalid or unregistered native tool call.");
            return parsed;
        }
        // Ollama gives calls no id; the position is unique within the reply.
        parsed.toolCalls.append(
            {QStringLiteral("ollama-call-%1").arg(i), toolId, arguments.toObject(), {}});
    }
    return parsed;
}

ModelCapabilities ollamaModelCapabilities(const QJsonObject& show) {
    ModelCapabilities result;
    const auto reported = show.value(QStringLiteral("capabilities"));
    if (reported.isArray()) {
        const auto list = reported.toArray();
        const auto has = [&](const char* name) {
            return list.contains(QLatin1String(name)) ? CapabilitySupport::Supported
                                                      : CapabilitySupport::Unsupported;
        };
        result.nativeToolCalling = has("tools");
        result.visionInput = has("vision");
    }
    const auto info = show.value(QStringLiteral("model_info")).toObject();
    const auto architecture = info.value(QStringLiteral("general.architecture")).toString();
    const int trained = info.value(architecture + QStringLiteral(".context_length")).toInt();
    if (!architecture.isEmpty() && trained > 0)
        result.contextWindow = qMin(trained, kOllamaDefaultContextTokens);
    return result;
}

} // namespace sentinel::core::provider
