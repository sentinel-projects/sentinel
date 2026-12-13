// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/runtime/ToolExecutionGateway.h"
#include "sentinel/core/runtime/BuiltInToolProvider.h"
#include "sentinel/core/runtime/IToolHookService.h"
#include "sentinel/core/runtime/IToolRegistry.h"
#include "sentinel/core/runtime/ToolArgumentValidator.h"
#include "sentinel/core/security/AuthorizationResolver.h"
#include "sentinel/core/security/ExternalDirectoryGate.h"
#include "sentinel/core/security/ResourceAuthorizationResolver.h"
#include "sentinel/core/security/PathGuard.h"
#include <QDir>
#include <QSet>
#include <QTimer>
#include <algorithm>

namespace sentinel::core {

namespace {

bool sameAuthorizationSnapshot(const ToolDescriptor& captured, const ToolDescriptor& current) {
    return captured.id == current.id && captured.providerId == current.providerId &&
           captured.version == current.version && captured.source == current.source &&
           captured.riskLevel == current.riskLevel &&
           captured.executionMode == current.executionMode && captured.enabled == current.enabled &&
           captured.exposedToModel == current.exposedToModel &&
           captured.platforms.macOS == current.platforms.macOS &&
           captured.platforms.linux == current.platforms.linux &&
           captured.platforms.windows == current.platforms.windows &&
           captured.inputSchema == current.inputSchema &&
           captured.authorizationRequirements == current.authorizationRequirements &&
           captured.parallelSafe == current.parallelSafe;
}

bool sameResources(const ResourceAuthorizationSnapshot& captured,
                   const ResourceAuthorizationSnapshot& expected) {
    if (captured.normalizedArguments != expected.normalizedArguments ||
        captured.workingDirectory != expected.workingDirectory ||
        captured.requests.size() != expected.requests.size() ||
        captured.files.size() != expected.files.size()) return false;
    for (int i = 0; i < captured.requests.size(); ++i) {
        const auto& a = captured.requests.at(i);
        const auto& b = expected.requests.at(i);
        if (a.domain != b.domain || a.access != b.access || a.resource != b.resource ||
            a.providerId != b.providerId || a.toolId != b.toolId || a.risk != b.risk)
            return false;
    }
    for (int i = 0; i < captured.files.size(); ++i) {
        const auto& a = captured.files.at(i);
        const auto& b = expected.files.at(i);
        if (a.argument != b.argument || a.patchAction != b.patchAction || a.access != b.access ||
            a.path.canonicalPath != b.path.canonicalPath ||
            a.path.access != b.path.access || a.path.displayPath != b.path.displayPath)
            return false;
    }
    return true;
}

bool usesLocalProcess(const QString& id) {
    static const QSet<QString> ids{
        QStringLiteral("git-status"),         QStringLiteral("git-diff"),
        QStringLiteral("run-command"),        QStringLiteral("process-list"),
        QStringLiteral("app-quit"),           QStringLiteral("app-launch"),
        QStringLiteral("open-url"),           QStringLiteral("system-notify"),
        QStringLiteral("browser-screenshot"), QStringLiteral("browser-pdf"),
        QStringLiteral("voice-transcribe"),   QStringLiteral("voice-speak")};
    return ids.contains(id);
}

bool unsupportedHere(const ToolDescriptor& descriptor) {
    return !toolSupportedOnCurrentPlatform(descriptor);
}

QString permissionPostureForDomain(const QString& domainId, const QString& defaultPermissionState,
                                   const PermissionPolicyService& permissionPolicy) {
    for (const auto& summary : permissionPolicy.permissionSummaries(defaultPermissionState)) {
        if (summary.domainId == domainId) {
            return summary.state;
        }
    }
    return permissionPolicy.normalizedState(defaultPermissionState);
}

QString toolSummaryLine(const ToolGatewaySummary& summary) {
    return QStringLiteral("%1 / %2 / %3 / %4")
        .arg(summary.displayName, summary.availability, summary.permissionPosture,
             summary.requiredPermissionDomain);
}

} // namespace

QList<ToolCompleteness> ToolExecutionGateway::toolCompleteness() const {
    if (!registry_)
        return {};
    QList<ToolCompleteness> result;
    for (const auto& descriptor : registry_->listTools()) {
        const auto registration = registry_->findRegistration(descriptor.id);
        ToolCompleteness item;
        item.toolId = descriptor.id;
        item.source = descriptor.source;
        item.maturity = descriptor.maturity;
        item.maturityReason = descriptor.maturityReason;
        item.handlerAvailable = registration && registration->handler != nullptr;
        item.modelVisible = descriptor.enabled && descriptor.exposedToModel &&
                            item.handlerAvailable && !unsupportedHere(descriptor) &&
                            registration->handler->unavailableReason().isEmpty();
        if (descriptor.inputSchema.isEmpty())
            item.schemaQuality = ToolSchemaQuality::Missing;
        else if (!ToolArgumentValidator::validateSchema(descriptor.inputSchema).isEmpty())
            item.schemaQuality = ToolSchemaQuality::Invalid;
        else if (descriptor.inputSchema.value(QStringLiteral("additionalProperties")) == false)
            item.schemaQuality = ToolSchemaQuality::Strict;
        else
            item.schemaQuality = ToolSchemaQuality::Permissive;
        item.argumentsValidated = item.handlerAvailable &&
            item.schemaQuality != ToolSchemaQuality::Invalid &&
            item.schemaQuality != ToolSchemaQuality::Missing;
        item.authorizationRequirements = descriptor.authorizationRequirements;
        for (const auto& requirement : descriptor.authorizationRequirements) {
            item.mutating |= requirement.access == AccessMode::Write ||
                             requirement.access == AccessMode::Delete ||
                             requirement.access == AccessMode::Execute ||
                             requirement.access == AccessMode::Control;
            item.resourceAuthorization |= requirement.domain == SecurityDomain::FileSystem &&
                requirement.resourceKind == AuthorizationResourceKind::FileSystemPath;
        }
        if (descriptor.id == QLatin1String("apply-patch"))
            item.resourceAuthorization = true;
        item.sandboxRequired = descriptor.source == ToolSource::BuiltIn &&
                               usesLocalProcess(descriptor.id);
        item.cancellation = descriptor.cancellationSupport;
        item.structuredObservation =
            descriptor.structuredObservationKind != StructuredObservationKind::None;
        item.evidenceProduced = !descriptor.evidenceProduced.isEmpty();
        item.platforms = descriptor.platforms;
        item.errorSemantics = descriptor.errorSemantics;
        result.append(std::move(item));
    }
    std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
        return a.toolId < b.toolId;
    });
    return result;
}

QList<ToolGatewayMetadata> ToolExecutionGateway::toolMetadata() const {
    const auto descriptors =
        registry_ ? registry_->listTools() : BuiltInToolProvider::descriptors();
    QList<ToolGatewayMetadata> metadata;
    for (const auto& descriptor : descriptors) {
        ToolGatewayRiskLevel risk = ToolGatewayRiskLevel::Low;
        if (descriptor.riskLevel == ToolRiskLevel::Medium)
            risk = ToolGatewayRiskLevel::Medium;
        else if (descriptor.riskLevel == ToolRiskLevel::High)
            risk = ToolGatewayRiskLevel::High;
        ToolGatewayScope scope = ToolGatewayScope::Local;
        if (descriptor.scope == ToolScope::Cloud)
            scope = ToolGatewayScope::Cloud;
        else if (descriptor.scope == ToolScope::LocalAndCloud)
            scope = ToolGatewayScope::LocalAndCloud;
        QString refusal;
        if (!descriptor.enabled || !descriptor.exposedToModel)
            refusal = QStringLiteral("Tool is disabled or internal.");
        else if (unsupportedHere(descriptor))
            refusal = QStringLiteral("Tool is unsupported on this platform.");
        else if (registry_) {
            const auto registration = registry_->findRegistration(descriptor.id);
            refusal = !registration || !registration->handler
                          ? QStringLiteral("Tool has no execution handler.")
                          : registration->handler->unavailableReason();
        }
        metadata.append({descriptor.id, descriptor.name, descriptor.category,
                         descriptor.description, descriptor.requiredPermissionDomain, risk, scope,
                         refusal.isEmpty() ? ToolExecutionAvailability::Available
                                           : ToolExecutionAvailability::Refused,
                         refusal});
    }
    return metadata;
}

QList<ToolGatewaySummary>
ToolExecutionGateway::toolSummaries(const QString& defaultPermissionState,
                                    const PermissionPolicyService& permissionPolicy) const {
    QList<ToolGatewaySummary> summaries;
    for (const auto& tool : toolMetadata()) {
        const auto permissionPosture = permissionPostureForDomain(
            tool.requiredPermissionDomain, defaultPermissionState, permissionPolicy);
        const auto risk = toolGatewayRiskLevelName(tool.riskLevel);
        const auto scope = toolGatewayScopeName(tool.scope);
        const auto availability = toolExecutionAvailabilityName(tool.availability);
        const auto summary =
            QStringLiteral("%1 requires %2 permission, risk %3, scope %4, availability %5.")
                .arg(tool.displayName, permissionPosture, risk, scope, availability);

        summaries.append({
            tool.toolId,
            tool.displayName,
            tool.category,
            tool.requiredPermissionDomain,
            permissionPosture,
            risk,
            scope,
            availability,
            tool.refusalReason,
            summary,
            {
                QStringLiteral("Tool id: %1").arg(tool.toolId),
                QStringLiteral("Category: %1").arg(tool.category),
                QStringLiteral("Permission domain: %1").arg(tool.requiredPermissionDomain),
                QStringLiteral("Permission posture: %1").arg(permissionPosture),
                QStringLiteral("Risk: %1").arg(risk),
                QStringLiteral("Scope: %1").arg(scope),
                QStringLiteral("Execution availability: %1").arg(availability),
                tool.refusalReason,
                QStringLiteral("Gateway execution grant: allowed"),
            },
        });
    }
    return summaries;
}

ToolGatewayRegistrySummary
ToolExecutionGateway::registrySummary(const QString& defaultPermissionState,
                                      const PermissionPolicyService& permissionPolicy) const {
    const auto permissionPosture = permissionPolicy.normalizedState(defaultPermissionState);
    ToolGatewayRegistrySummary registry{
        QStringLiteral("Operational"),
        QStringLiteral("Tool Execution Gateway is fully operational and processes local system and "
                       "cloud tools safely."),
        permissionPosture,
        0,
        0,
        0,
        0,
        {},
        {},
    };

    const auto summaries = toolSummaries(defaultPermissionState, permissionPolicy);
    registry.toolCount = summaries.size();
    for (const auto& summary : summaries) {
        if (summary.availability ==
                toolExecutionAvailabilityName(ToolExecutionAvailability::MetadataSafe) ||
            summary.availability ==
                toolExecutionAvailabilityName(ToolExecutionAvailability::Available)) {
            ++registry.metadataSafeCount;
        } else if (summary.availability ==
                   toolExecutionAvailabilityName(ToolExecutionAvailability::Unavailable)) {
            ++registry.unavailableCount;
        } else {
            ++registry.refusedCount;
        }
        registry.toolSummaries.append(toolSummaryLine(summary));
        registry.developerDiagnostics.append(summary.diagnostics.join(QStringLiteral(" / ")));
    }

    return registry;
}

ToolExecutionResult ToolExecutionGateway::validatePlan(ToolInvocationPlan& plan) const {
    if (!registry_)
        return {ToolExecutionStatus::Succeeded,
                QStringLiteral("Compatibility executor has no registry contract.")};
    if (plan.status != ToolInvocationPlanStatus::Planned || plan.invocations.isEmpty())
        return {ToolExecutionStatus::EmptyPlan, QStringLiteral("No tool invocation to validate.")};
    for (auto& invocation : plan.invocations) {
        // findRegistration returns a value snapshot; no registry lock is held during validation.
        const auto registration = registry_->findRegistration(invocation.toolId);
        if (!registration || !registration->handler || !registration->descriptor.enabled)
            return {ToolExecutionStatus::UnknownTool,
                    QStringLiteral("Tool unavailable: %1").arg(invocation.toolId)};
        if (!registration->handler->unavailableReason().isEmpty()) {
            ToolExecutionResult unavailable{ToolExecutionStatus::Failed,
                                            registration->handler->unavailableReason()};
            unavailable.failureCategory = ToolFailureCategory::RuntimeUnavailable;
            return unavailable;
        }
        if (unsupportedHere(registration->descriptor)) {
            ToolExecutionResult unsupported{ToolExecutionStatus::Failed,
                QStringLiteral("Tool is unsupported on this platform: %1").arg(invocation.toolId)};
            unsupported.failureCategory = ToolFailureCategory::Unsupported;
            return unsupported;
        }
        if (invocation.descriptorSnapshot &&
            !sameAuthorizationSnapshot(*invocation.descriptorSnapshot, registration->descriptor))
            return {ToolExecutionStatus::InvalidToolContract,
                    QStringLiteral("Tool authorization metadata changed; request a new plan for %1.")
                        .arg(invocation.toolId)};
        const auto contractErrors =
            ToolArgumentValidator::validateSchema(registration->descriptor.inputSchema);
        if (!contractErrors.isEmpty() ||
            !AuthorizationResolver::validDescriptor(registration->descriptor))
            return {ToolExecutionStatus::InvalidToolContract,
                    QStringLiteral("Tool or authorization contract is invalid for %1.")
                        .arg(invocation.toolId)};
        const auto validation =
            ToolArgumentValidator::validate(registration->descriptor, invocation.arguments);
        if (!validation.valid) {
            QStringList lines{QStringLiteral("Tool call rejected: invalid arguments for %1.")
                                  .arg(invocation.toolId)};
            for (const auto& error : validation.errors.mid(0, 8))
                lines.append(
                    QStringLiteral("%1 [%2]: %3").arg(error.path, error.keyword, error.message));
            return {ToolExecutionStatus::InvalidArguments, lines.join(QLatin1Char('\n'))};
        }
        invocation.arguments =
            ToolArgumentValidator::toInvocationArguments(validation.normalizedArguments);
        if (invocation.resourceSnapshot &&
            invocation.resourceSnapshot->normalizedArguments != invocation.arguments)
            return {ToolExecutionStatus::InvalidToolContract,
                    QStringLiteral("Normalized arguments changed after resource authorization.")};
        invocation.riskLevel = registration->descriptor.riskLevel;
        invocation.executionMode = registration->descriptor.executionMode;
        invocation.descriptorSnapshot =
            std::make_shared<const ToolDescriptor>(registration->descriptor);
    }
    return {ToolExecutionStatus::Succeeded, QStringLiteral("Arguments validated.")};
}

ToolExecutionResult ToolExecutionGateway::execute(const ToolExecutionRequest& request,
                                                  const IToolExecutor& executor) const {
    if (registry_) {
        struct State {
            ToolExecutionResult result;
            bool completed = false;
        };
        auto state = std::make_shared<State>();
        auto cancel =
            executeAsync(request, executor, {}, {}, {}, [state](ToolExecutionResult value) {
                state->result = std::move(value);
                state->completed = true;
            });
        if (!state->completed) {
            if (cancel)
                cancel();
            return {ToolExecutionStatus::Blocked,
                    QStringLiteral("Asynchronous tool requires the AgentLoop continuation path.")};
        }
        return state->result;
    }
    QStringList knownToolIds;
    for (const ToolGatewayMetadata& metadata : toolMetadata()) {
        knownToolIds.append(metadata.toolId);
    }

    ToolExecutionRequest gatedRequest = request;
    if (gatedRequest.knownToolIds.isEmpty()) {
        gatedRequest.knownToolIds = knownToolIds;
    }
    if (gatedRequest.plan.status != ToolInvocationPlanStatus::Planned ||
        gatedRequest.plan.invocations.isEmpty()) {
        return executor.execute(gatedRequest);
    }
    if (gatedRequest.approval.status != ApprovalStatus::Approved &&
        gatedRequest.approval.status != ApprovalStatus::NotRequired) {
        return {
            ToolExecutionStatus::Blocked,
            QStringLiteral("Tool gateway blocked execution until explicit approval is granted.")};
    }
    return executor.execute(gatedRequest);
}

IToolExecutor::Cancel
ToolExecutionGateway::executeAsync(const ToolExecutionRequest& originalRequest,
                                   const IToolExecutor& executor, const QString& sessionId,
                                   const QString& toolCallId, IToolExecutor::Output output,
                                   IToolExecutor::Completion completion) const {
    ToolExecutionRequest normalizedRequest = originalRequest;
    if (registry_ && normalizedRequest.plan.status == ToolInvocationPlanStatus::Planned &&
        !normalizedRequest.plan.invocations.isEmpty()) {
        const auto validation = validatePlan(normalizedRequest.plan);
        if (validation.status != ToolExecutionStatus::Succeeded) {
            completion(validation);
            return {};
        }
    }
    const auto& request = normalizedRequest;
    if (registry_) {
        if (request.plan.status != ToolInvocationPlanStatus::Planned ||
            request.plan.invocations.isEmpty()) {
            completion(
                {ToolExecutionStatus::EmptyPlan,
                 QStringLiteral("No planned tool invocation reached the execution boundary.")});
            return {};
        }
        if (request.approval.status != ApprovalStatus::Approved &&
            request.approval.status != ApprovalStatus::NotRequired) {
            completion({ToolExecutionStatus::Blocked,
                        QStringLiteral(
                            "Tool gateway blocked execution until explicit approval is granted.")});
            return {};
        }
        if (request.sandbox.status == SandboxStatus::Denied ||
            request.sandbox.status == SandboxStatus::BlockedByApproval) {
            completion(
                {ToolExecutionStatus::Blocked,
                 QStringLiteral("Execution boundary blocked by sandbox capability metadata.")});
            return {};
        }
        if (request.plan.invocations.size() > 1) {
            struct Batch {
                ToolExecutionRequest request;
                IToolExecutor::Output output;
                IToolExecutor::Completion completion;
                IToolExecutor::Cancel cancel;
                QStringList summaries;
                std::function<void()> next;
                int index = 0;
                bool active = false;
                bool finished = false;
                bool cancelled = false;
            };
            auto batch = std::make_shared<Batch>();
            batch->request = request;
            batch->output = std::move(output);
            batch->completion = std::move(completion);
            std::weak_ptr<Batch> weak = batch;
            const auto* registry = registry_;
            const auto* execution = &executor;
            auto* hooks = hooks_;
            const auto* permissionPolicy = permissionPolicy_;
            const auto* resourceGate = resourceGate_;
            const auto* permissionService = permissionService_;
            const auto defaultPermissionState = defaultPermissionState_;
            batch->next = [weak, registry, execution, hooks, permissionPolicy, resourceGate,
                           permissionService,
                           defaultPermissionState, sessionId, toolCallId] {
                auto state = weak.lock();
                if (!state || state->finished)
                    return;
                if (state->cancelled || state->index >= state->request.plan.invocations.size()) {
                    state->finished = true;
                    state->completion({state->cancelled ? ToolExecutionStatus::Blocked
                                                        : ToolExecutionStatus::Succeeded,
                                       state->cancelled
                                           ? QStringLiteral("Tool execution cancelled.")
                                           : state->summaries.join(QStringLiteral("\n\n"))});
                    state->next = {};
                    return;
                }
                ToolExecutionRequest one = state->request;
                one.plan.invocations = {state->request.plan.invocations.at(state->index++)};
                state->active = true;
                ToolExecutionGateway gateway(registry);
                gateway.setHookService(hooks);
                gateway.setResourceGate(resourceGate);
                gateway.setPermissionService(permissionService);
                gateway.setPermissionPolicy(permissionPolicy, defaultPermissionState);
                state->cancel = gateway.executeAsync(
                    one, *execution, sessionId, toolCallId, state->output,
                    [weak](ToolExecutionResult result) {
                        auto current = weak.lock();
                        if (!current || current->finished)
                            return;
                        current->active = false;
                        current->cancel = {};
                        if (current->cancelled ||
                            (result.status != ToolExecutionStatus::Succeeded &&
                             result.status != ToolExecutionStatus::PlaceholderSucceeded)) {
                            current->finished = true;
                            current->completion(
                                current->cancelled
                                    ? ToolExecutionResult{ToolExecutionStatus::Blocked,
                                                          QStringLiteral(
                                                              "Tool execution cancelled.")}
                                    : std::move(result));
                            current->next = {};
                            return;
                        }
                        current->summaries.append(std::move(result.summary));
                        QTimer::singleShot(0, [weak] {
                            if (auto next = weak.lock(); next && next->next)
                                next->next();
                        });
                    });
                if (!state->active)
                    state->cancel = {};
            };
            batch->next();
            return [batch] {
                if (batch->finished)
                    return;
                batch->cancelled = true;
                if (batch->active && batch->cancel) {
                    // The in-flight completion clears batch->cancel while this
                    // functor runs, so take ownership before invoking it.
                    auto cancel = std::move(batch->cancel);
                    batch->cancel = {};
                    cancel();
                } else if (batch->next)
                    batch->next();
            };
        }
        const auto registration =
            registry_->findRegistration(request.plan.invocations.first().toolId);
        if (!registration || !registration->handler) {
            completion({ToolExecutionStatus::UnknownTool,
                        QStringLiteral("Execution boundary rejected unknown tool metadata: %1")
                            .arg(request.plan.invocations.first().toolId)});
            return {};
        }
        if (!registration->handler->unavailableReason().isEmpty()) {
            ToolExecutionResult unavailable{ToolExecutionStatus::Failed,
                                            registration->handler->unavailableReason()};
            unavailable.failureCategory = ToolFailureCategory::RuntimeUnavailable;
            completion(std::move(unavailable));
            return {};
        }
        if (unsupportedHere(registration->descriptor)) {
            ToolExecutionResult unsupported{ToolExecutionStatus::Failed,
                QStringLiteral("Tool is unsupported on this platform: %1")
                    .arg(registration->descriptor.id)};
            unsupported.failureCategory = ToolFailureCategory::Unsupported;
            completion(std::move(unsupported));
            return {};
        }
        {
            ToolExecutionRequest resolved = request;
            if (!resolved.plan.invocations.first().descriptorSnapshot ||
                !sameAuthorizationSnapshot(
                    *resolved.plan.invocations.first().descriptorSnapshot,
                    registration->descriptor)) {
                completion({ToolExecutionStatus::InvalidToolContract,
                            QStringLiteral("Tool authorization metadata changed before execution.")});
                return {};
            }
            if (!ToolArgumentValidator::validateSchema(registration->descriptor.inputSchema)
                     .isEmpty() ||
                !AuthorizationResolver::validDescriptor(registration->descriptor)) {
                completion({ToolExecutionStatus::InvalidToolContract,
                            QStringLiteral("Tool contract is invalid for %1.")
                                .arg(registration->descriptor.id)});
                return {};
            }
            const auto snapshotValidation = ToolArgumentValidator::validate(
                registration->descriptor, resolved.plan.invocations.first().arguments);
            if (!snapshotValidation.valid) {
                QStringList lines{QStringLiteral("Tool call rejected: invalid arguments for %1.")
                                      .arg(registration->descriptor.id)};
                for (const auto& issue : snapshotValidation.errors.mid(0, 8))
                    lines.append(QStringLiteral("%1 [%2]: %3")
                                     .arg(issue.path, issue.keyword, issue.message));
                completion({ToolExecutionStatus::InvalidArguments, lines.join(QLatin1Char('\n'))});
                return {};
            }
            resolved.plan.invocations.first().arguments =
                ToolArgumentValidator::toInvocationArguments(
                    snapshotValidation.normalizedArguments);
            resolved.plan.invocations.first().runtimeToolCallId = toolCallId;
            resolved.plan.invocations.first().runtimeSessionId = sessionId;
            const auto& invocation = resolved.plan.invocations.first();
            const bool usesFileSystem = std::any_of(
                registration->descriptor.authorizationRequirements.cbegin(),
                registration->descriptor.authorizationRequirements.cend(),
                [](const auto& item) { return item.domain == SecurityDomain::FileSystem; }) ||
                (registration->descriptor.source == ToolSource::BuiltIn &&
                 registration->descriptor.id == QLatin1String("apply-patch"));
            const bool usesPluginBrokerResources = registration->descriptor.source == ToolSource::Plugin &&
                std::any_of(registration->descriptor.authorizationRequirements.cbegin(),
                            registration->descriptor.authorizationRequirements.cend(),
                            [](const auto& item) {
                                return item.domain == SecurityDomain::Network ||
                                       item.domain == SecurityDomain::Process;
                            });
            if (usesFileSystem || usesPluginBrokerResources) {
                if (!invocation.resourceSnapshot || !invocation.resourceSnapshot->authorized ||
                    invocation.resourceSnapshot->normalizedArguments != invocation.arguments) {
                    completion({ToolExecutionStatus::Blocked,
                                QStringLiteral("Filesystem resource authorization is missing.")});
                    return {};
                }
                const auto expected = ResourceAuthorizationResolver::resolve(
                    registration->descriptor, invocation,
                    invocation.resourceSnapshot->workingDirectory, resourceGate_);
                if (!expected.ok() ||
                    !sameResources(*invocation.resourceSnapshot, expected.snapshot) ||
                    !ResourceAuthorizationResolver::authorize(
                         *invocation.resourceSnapshot, resourceGate_, permissionService_,
                         sessionId).ok()) {
                    completion({ToolExecutionStatus::Blocked,
                                QStringLiteral("Filesystem resource authorization changed.")});
                    return {};
                }
            }
            if (!registration->descriptor.enabled) {
                completion(
                    {ToolExecutionStatus::Blocked, QStringLiteral("Registered tool is disabled.")});
                return {};
            }
            if (request.approval.status != ApprovalStatus::Approved &&
                request.approval.status != ApprovalStatus::NotRequired) {
                completion(
                    {ToolExecutionStatus::Blocked,
                     QStringLiteral(
                         "Tool gateway blocked execution until explicit approval is granted.")});
                return {};
            }
            if (permissionPolicy_) {
                for (const auto& authorization : AuthorizationResolver::resolve(
                         registration->descriptor, resolved.plan.invocations.first())) {
                    if (!permissionPolicy_->allowsAuthorization(
                            authorization, defaultPermissionState_,
                            request.approval.status == ApprovalStatus::Approved)) {
                        completion({ToolExecutionStatus::Blocked,
                                    QStringLiteral("Authorization policy denied %1 / %2.")
                                        .arg(securityDomainName(authorization.domain),
                                             accessModeName(authorization.access))});
                        return {};
                    }
                }
            }
            if (request.sandbox.status == SandboxStatus::Denied ||
                request.sandbox.status == SandboxStatus::BlockedByApproval) {
                completion({ToolExecutionStatus::Blocked,
                            QStringLiteral("Tool gateway blocked execution by sandbox policy.")});
                return {};
            }
            if (usesLocalProcess(registration->descriptor.id)) {
                if (request.sandbox.status != SandboxStatus::Allowed ||
                    !invocation.resourceSnapshot || !invocation.resourceSnapshot->authorized ||
                    invocation.resourceSnapshot->normalizedArguments != invocation.arguments) {
                    completion({ToolExecutionStatus::Blocked,
                                QStringLiteral("Process sandbox requires authorized resources and an allowed policy.")});
                    return {};
                }
                const auto expected = ResourceAuthorizationResolver::resolve(
                    registration->descriptor, invocation,
                    invocation.resourceSnapshot->workingDirectory, resourceGate_);
                qWarning() << "DBG95" << expected.ok() << expected.reason << sessionId
                           << (expected.ok() &&
                               sameResources(*invocation.resourceSnapshot, expected.snapshot))
                           << ResourceAuthorizationResolver::authorize(
                                  *invocation.resourceSnapshot, resourceGate_, permissionService_,
                                  sessionId)
                                  .reason;
                if (!expected.ok() ||
                    !sameResources(*invocation.resourceSnapshot, expected.snapshot) ||
                    !ResourceAuthorizationResolver::authorize(
                        *invocation.resourceSnapshot, resourceGate_, permissionService_,
                        sessionId).ok()) {
                    completion({ToolExecutionStatus::Blocked,
                                QStringLiteral("Process resource authorization changed.")});
                    return {};
                }
                SandboxExecutionPlan sandboxPlan;
                sandboxPlan.workingDirectory = invocation.resourceSnapshot->workingDirectory;
                sandboxPlan.readablePaths.append(sandboxPlan.workingDirectory);
                sandboxPlan.requireEnforcement = request.sandbox.processConfinementRequired;
                sandboxPlan.restrictedEnvironment = request.sandbox.processEnvironmentRestricted;
                sandboxPlan.forbidDetachedChildren = request.sandbox.processTreeRequired;
                sandboxPlan.networkAllowed = request.sandbox.processNetworkAllowed;
                if (sandboxPlan.networkAllowed && !std::any_of(
                        invocation.resourceSnapshot->requests.cbegin(),
                        invocation.resourceSnapshot->requests.cend(),
                        [](const AuthorizationRequest& item) {
                            return item.domain == SecurityDomain::Network;
                        })) {
                    completion({ToolExecutionStatus::Blocked,
                                QStringLiteral("Process network access lacks authorization.")});
                    return {};
                }
                for (const auto& file : invocation.resourceSnapshot->files) {
                    if (file.access == AccessMode::Read)
                        sandboxPlan.readablePaths.append(file.path.canonicalPath);
                    else
                        sandboxPlan.writablePaths.append(file.path.canonicalPath);
                }
                if (PathGuard::canonicalPath(sandboxPlan.workingDirectory) !=
                    sandboxPlan.workingDirectory) {
                    completion({ToolExecutionStatus::Blocked,
                                QStringLiteral("Authorized process working directory changed.")});
                    return {};
                }
                resolved.plan.invocations.first().processSandbox = std::move(sandboxPlan);
            }
            const auto handler = registration->handler;
            resolved.knownToolIds = {registration->descriptor.id};
            const auto toolId = registration->descriptor.id;
            if (hooks_ && hooks_->hasHooks(toolId)) {
                QJsonObject parameters;
                for (const auto& argument : resolved.plan.invocations.first().arguments)
                    parameters.insert(argument.id, argument.value);
                hooks_->beforeToolExecution(toolId, parameters);
            }
            auto* hooks = hooks_;
            // Handlers and their callbacks run on the execution event-loop thread.
            // Close the invocation before notifying observers, including reentrant ones.
            struct Delivery {
                bool finished = false;
                bool cancelled = false;
            };
            auto delivery = std::make_shared<Delivery>();
            auto cancel = handler->execute(
                resolved, sessionId, toolCallId,
                [delivery, output = std::move(output)](const QString& id, ProcessStream stream,
                                                       const QByteArray& bytes) {
                    if (!delivery->finished && !delivery->cancelled && output) {
                        output(id, stream, bytes);
                    }
                },
                [handler, hooks, toolId, delivery,
                 completion = std::move(completion)](ToolExecutionResult result) {
                    if (delivery->finished) {
                        return;
                    }
                    delivery->finished = true;
                    if (delivery->cancelled) {
                        result = {ToolExecutionStatus::Cancelled,
                                  QStringLiteral("Tool execution cancelled.")};
                        result.failureCategory = ToolFailureCategory::Cancelled;
                    }
                    if (hooks && hooks->hasHooks(toolId)) {
                        if (result.status == ToolExecutionStatus::Succeeded) {
                            QJsonObject hookOutput{{QStringLiteral("summary"), result.summary}};
                            hooks->afterToolExecution(toolId, hookOutput);
                        } else {
                            hooks->onToolError(toolId, result.summary);
                        }
                    }
                    completion(std::move(result));
                });
            return [handler, delivery, cancel = std::move(cancel)] {
                if (delivery->finished || delivery->cancelled) {
                    return;
                }
                delivery->cancelled = true;
                // Request cancellation once; ownership and terminal delivery remain
                // with the actual handler completion, even for non-cooperative work.
                if (cancel) {
                    cancel();
                }
            };
        }
    }
    QStringList knownToolIds;
    for (const ToolGatewayMetadata& metadata : toolMetadata())
        knownToolIds.append(metadata.toolId);
    ToolExecutionRequest gated = request;
    if (gated.knownToolIds.isEmpty())
        gated.knownToolIds = knownToolIds;
    if (gated.plan.status == ToolInvocationPlanStatus::Planned &&
        !gated.plan.invocations.isEmpty() && gated.approval.status != ApprovalStatus::Approved &&
        gated.approval.status != ApprovalStatus::NotRequired) {
        completion(
            {ToolExecutionStatus::Blocked,
             QStringLiteral("Tool gateway blocked execution until explicit approval is granted.")});
        return {};
    }
    return executor.executeAsync(gated, sessionId, toolCallId, std::move(output),
                                 std::move(completion));
}

QString toolGatewayRiskLevelName(ToolGatewayRiskLevel riskLevel) {
    switch (riskLevel) {
    case ToolGatewayRiskLevel::Low:
        return QStringLiteral("Low");
    case ToolGatewayRiskLevel::Medium:
        return QStringLiteral("Medium");
    case ToolGatewayRiskLevel::High:
        return QStringLiteral("High");
    case ToolGatewayRiskLevel::Critical:
        return QStringLiteral("Critical");
    }
    return QStringLiteral("Low");
}

QString toolGatewayScopeName(ToolGatewayScope scope) {
    switch (scope) {
    case ToolGatewayScope::Local:
        return QStringLiteral("Local");
    case ToolGatewayScope::Cloud:
        return QStringLiteral("Cloud");
    case ToolGatewayScope::LocalAndCloud:
        return QStringLiteral("Local + Cloud");
    }
    return QStringLiteral("Local");
}

QString toolExecutionAvailabilityName(ToolExecutionAvailability availability) {
    switch (availability) {
    case ToolExecutionAvailability::MetadataSafe:
        return QStringLiteral("Metadata safe");
    case ToolExecutionAvailability::Available:
        return QStringLiteral("Available");
    case ToolExecutionAvailability::Unavailable:
        return QStringLiteral("Unavailable");
    case ToolExecutionAvailability::Refused:
        return QStringLiteral("Refused");
    }
    return QStringLiteral("Refused");
}

} // namespace sentinel::core
