// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "sentinel/core/interfaces/IChatProvider.h"
#include "sentinel/core/model/ModelRouting.h"

#include <QJsonObject>

namespace sentinel::core::provider {

// Ollama's own /api/chat, not its OpenAI-compatible /v1: only this endpoint takes the
// context size (num_ctx) per request. Through /v1 the server keeps its small default and
// silently cuts a long agent prompt.
struct OllamaChatRequest {
    QJsonObject body;
    QString error;
};
// The conversation in `options` (system prompt, history, tool rounds) followed by `message`.
OllamaChatRequest buildOllamaChatRequest(const QString& model, const QString& message,
                                         const ChatRequestOptions& options,
                                         std::optional<int> contextTokens, bool stream);

struct OllamaChatResponse {
    bool valid = false; // the body carries an assistant message
    QString text;
    QList<ChatProviderReply::ToolCall> toolCalls;
    QString error; // a tool call that names no offered tool
    bool outputLimit = false;
};
OllamaChatResponse parseOllamaChatResponse(const QJsonObject& body,
                                           const QList<ToolDescriptor>& tools);

// The largest context Sentinel asks Ollama for by default: what the agent needs, without
// filling a small GPU with an unused 128K cache. A user override may be larger.
inline constexpr int kOllamaDefaultContextTokens = 16384;
// What /api/show says about a model: tools, vision and context size. Fields an older server
// does not report stay Unknown.
ModelCapabilities ollamaModelCapabilities(const QJsonObject& show);

} // namespace sentinel::core::provider
