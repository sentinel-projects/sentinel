// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QDateTime>
#include <QString>
#include <QStringList>

namespace sentinel::core {

struct HardwareFacts;

// How the user is talking to Sentinel in this request.
enum class SentinelInteractionMode { TextChat, Agent, Project, Voice };

// Everything the model is told about who it is, who it talks to, when and how. Every
// request path (chat, agent, spoken conversation) builds its system instruction from this
// one contract, so the model never introduces itself differently per path.
struct SentinelContractInput {
    QString modelId;
    QString userName;
    // A language name ("Turkish") or locale ("tr_TR"); empty means "the user's language".
    QString language;
    QString timeZone;
    QDateTime now;
    SentinelInteractionMode mode = SentinelInteractionMode::TextChat;
    // Open tools with a short usage rule each ("read-file: read a file before editing it").
    // Closed tools are never listed.
    QStringList capabilities;
    // One line from the hardware profile.
    QString machineSummary;
    // Project-mode summary of the workspace (.sentinel/), already short.
    QString projectSummary;
};

class SentinelContract final {
public:
    // The system instruction. With tokenBudget > 0 it shrinks to fit: capability details go
    // first, then the machine line, then the project summary is cut. Identity, language,
    // time and the interaction mode are never dropped.
    static QString build(const SentinelContractInput& input, int tokenBudget = 0);
    // Rough token estimate used for the budget (about three characters per token).
    static int estimateTokens(const QString& text);
    static QString machineSummary(const HardwareFacts& facts);
    // The name entered at setup (desktop "Shell/userName"); empty when unset.
    static QString storedUserName();
    // Fills user name, language, time zone and the current time from this machine.
    static SentinelContractInput localDefaults();
};

} // namespace sentinel::core
