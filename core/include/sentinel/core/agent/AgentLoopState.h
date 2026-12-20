// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "sentinel/core/agent/IAgentStepPlanner.h"
#include "sentinel/core/runtime/ToolInvocationPlan.h"

#include <QList>
#include <QString>
#include <QStringList>

#include <optional>

namespace sentinel::core {

enum class AgentLoopPhase {
    Idle,
    Running,
    Cancelling,
    AwaitingApproval,
    Completed,
    Cancelled,
    Failed,
    Stuck,
};

enum class AgentTerminalReason {
    None,
    Completed,
    Cancelled,
    ApprovalDenied,
    ProviderFailure,
    ToolFailure,
    CapabilityUnavailable,
    SecurityDenied,
    IterationLimit,
    UnableToComplete,
    // Observation classification could not produce a usable intent, so no
    // grounded step could be planned. Distinct from a provider outage so the
    // user is told to check the model rather than the network.
    ObservationIndeterminate,
    // Required instructions, execution evidence or continuation cannot fit in
    // the effective context window and no safe compaction remained.
    ContextBudgetExhausted,
    // A required post-mutation or final verification could not be observed.
    VerificationFailed,
    // Every remaining action is blocked, denied or out of scope.
    Blocked,
    CompletionIndeterminate,
};

inline QString agentTerminalReasonName(AgentTerminalReason reason) {
    switch (reason) {
    case AgentTerminalReason::None:
        return QStringLiteral("None");
    case AgentTerminalReason::Completed:
        return QStringLiteral("Completed");
    case AgentTerminalReason::Cancelled:
        return QStringLiteral("Cancelled");
    case AgentTerminalReason::ApprovalDenied:
        return QStringLiteral("ApprovalDenied");
    case AgentTerminalReason::ProviderFailure:
        return QStringLiteral("ProviderFailure");
    case AgentTerminalReason::ToolFailure:
        return QStringLiteral("ToolFailure");
    case AgentTerminalReason::CapabilityUnavailable:
        return QStringLiteral("CapabilityUnavailable");
    case AgentTerminalReason::SecurityDenied:
        return QStringLiteral("SecurityDenied");
    case AgentTerminalReason::IterationLimit:
        return QStringLiteral("IterationLimit");
    case AgentTerminalReason::UnableToComplete:
        return QStringLiteral("UnableToComplete");
    case AgentTerminalReason::ObservationIndeterminate:
        return QStringLiteral("ObservationIndeterminate");
    case AgentTerminalReason::ContextBudgetExhausted:
        return QStringLiteral("ContextBudgetExhausted");
    case AgentTerminalReason::VerificationFailed:
        return QStringLiteral("VerificationFailed");
    case AgentTerminalReason::CompletionIndeterminate:
        return QStringLiteral("CompletionIndeterminate");
    case AgentTerminalReason::Blocked:
        return QStringLiteral("Blocked");
    }
    return QStringLiteral("None");
}

// Maps a typed planner stop onto the run's terminal reason. Unknown values stay
// `UnableToComplete` rather than `None`: a run that stopped has a reason.
inline AgentTerminalReason agentTerminalReasonFor(AgentStepFailure failure) {
    switch (failure) {
    case AgentStepFailure::ObservationIndeterminate:
        return AgentTerminalReason::ObservationIndeterminate;
    case AgentStepFailure::ContextBudgetExhausted:
        return AgentTerminalReason::ContextBudgetExhausted;
    case AgentStepFailure::VerificationFailed:
        return AgentTerminalReason::VerificationFailed;
    case AgentStepFailure::ProviderFailure:
        return AgentTerminalReason::ProviderFailure;
    case AgentStepFailure::Blocked:
        return AgentTerminalReason::Blocked;
    case AgentStepFailure::IterationLimit:
        return AgentTerminalReason::IterationLimit;
    case AgentStepFailure::CompletionIndeterminate:
        return AgentTerminalReason::CompletionIndeterminate;
    case AgentStepFailure::None:
        break;
    }
    return AgentTerminalReason::UnableToComplete;
}

inline QString agentLoopPhaseName(AgentLoopPhase phase) {
    switch (phase) {
    case AgentLoopPhase::Idle:
        return QStringLiteral("Idle");
    case AgentLoopPhase::Running:
        return QStringLiteral("Running");
    case AgentLoopPhase::Cancelling:
        return QStringLiteral("Cancelling");
    case AgentLoopPhase::AwaitingApproval:
        return QStringLiteral("Awaiting Approval");
    case AgentLoopPhase::Completed:
        return QStringLiteral("Completed");
    case AgentLoopPhase::Cancelled:
        return QStringLiteral("Cancelled");
    case AgentLoopPhase::Failed:
        return QStringLiteral("Failed");
    case AgentLoopPhase::Stuck:
        return QStringLiteral("Stuck");
    }

    return QStringLiteral("Idle");
}

// Completion is a projection over the existing execution phase/reason. Keep wire
// phases and stored run states stable; never turn uncertainty into success.
inline QString agentCompletionStatusName(const QString& phase, const QString& reason) {
    if (phase == QLatin1String("Completed"))
        return QStringLiteral("Completed");
    if (reason == QLatin1String("VerificationFailed"))
        return QStringLiteral("Verification Failed");
    if (reason == QLatin1String("CompletionIndeterminate") ||
        reason == QLatin1String("ContextBudgetExhausted") ||
        reason == QLatin1String("ObservationIndeterminate"))
        return QStringLiteral("Completion Indeterminate");
    if (reason == QLatin1String("Blocked") || reason == QLatin1String("ApprovalDenied") ||
        reason == QLatin1String("SecurityDenied") ||
        reason == QLatin1String("CapabilityUnavailable"))
        return QStringLiteral("Blocked");
    return phase;
}

struct AgentLoopState {
    QString sessionId;
    QString goal;
    AgentLoopPhase phase = AgentLoopPhase::Idle;
    AgentTerminalReason terminalReason = AgentTerminalReason::None;
    QList<AgentStepRecord> steps;
    ObservationIntent observationIntent;
    QList<EvidenceRecord> evidence;
    FinalAnswerGrounding finalGrounding;
    QList<ClaimAssertion> finalClaims;
    int rejectedFinalAnswers = 0;
    // Typed reason the most recent final answer was rejected. `None` means the
    // rejection came from the general evidence gate and keeps the generic
    // terminal reason; verification-specific rejections stay distinguishable.
    AgentStepFailure lastFinalRejection = AgentStepFailure::None;
    int blockedSteps = 0;
    int consecutiveBlockedSteps = 0;
    int repeatedReadRepairs = 0;
    int repeatedActionRepairs = 0;
    int repeatedFailureRepairs = 0;
    bool repeatedActionRecoveryPending = false;
    int finalVerificationRecoveries = 0;
    // Normalized resources of mutations already verified by an automatic
    // read-back in this run. A mutation is never read back twice and never
    // re-executed by the recovery path.
    QStringList mutationReadBacks;
    // A final rejected only for want of a read-back of its mutation. When the loop's own
    // read-back then confirms the change, this answer is offered to the gate again
    // instead of asking the model to restate it (models otherwise re-plan the task).
    std::optional<AgentStepDecision> rejectedFinalAwaitingReadBack;
    int providerRecoveryAttempts = 0;
    QString finalAnswer;
    QString abortReason;
    std::optional<ProviderFailureMetadata> providerFailure;
    ToolInvocationPlan pendingApprovalPlan;
    QString pendingApprovalThought;
    QList<AuthorizationRequest> pendingAuthorizationRequests;
};

} // namespace sentinel::core
