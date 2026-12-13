// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/security/StaticSandboxPolicy.h"

#include <algorithm>
#include <array>
#include <utility>

namespace sentinel::core {

namespace {

CapabilityDescriptor metadataCapability() {
    return {
        QStringLiteral("tool.metadata.read"),
        QStringLiteral("Read metadata-only planned tool invocation details."),
    };
}

constexpr std::array kDomains{
    SecurityDomain::FileSystem, SecurityDomain::Process,      SecurityDomain::Network,
    SecurityDomain::Clipboard,  SecurityDomain::Application,  SecurityDomain::System,
    SecurityDomain::Memory,     SecurityDomain::Conversation, SecurityDomain::Audio,
    SecurityDomain::Browser,    SecurityDomain::Agent,        SecurityDomain::ExternalService};
constexpr std::array kAccessModes{AccessMode::Read,    AccessMode::Write,   AccessMode::Delete,
                                  AccessMode::Execute, AccessMode::Control, AccessMode::Invoke};

// A capability nothing grants: an executable tool that declares no requirements cannot be
// matched against any profile, so it is denied instead of passing as metadata.
CapabilityDescriptor undeclaredCapability() {
    return {
        QStringLiteral("tool.undeclared"),
        QStringLiteral("Executable tool without declared authorization requirements."),
    };
}

QList<CapabilityDescriptor> capabilitiesForInvocation(const PlannedToolInvocation& invocation) {
    if (!invocation.requiredCapabilities.isEmpty())
        return invocation.requiredCapabilities;
    if (invocation.descriptorSnapshot) {
        auto derived = StaticSandboxPolicy::capabilitiesFor(*invocation.descriptorSnapshot);
        if (!derived.isEmpty())
            return derived;
    }
    const auto mode = invocation.descriptorSnapshot ? invocation.descriptorSnapshot->executionMode
                                                    : invocation.executionMode;
    if (mode == ToolExecutionMode::MetadataOnly)
        return {metadataCapability()};
    return {undeclaredCapability()};
}

} // namespace

StaticSandboxPolicy::StaticSandboxPolicy() : StaticSandboxPolicy(SandboxProfile::Standard) {}

StaticSandboxPolicy::StaticSandboxPolicy(QSet<QString> allowedCapabilityIds)
    : allowedCapabilityIds_(std::move(allowedCapabilityIds)) {}

StaticSandboxPolicy::StaticSandboxPolicy(SandboxProfile profile)
    : allowedCapabilityIds_(profileCapabilities(profile)) {}

QString StaticSandboxPolicy::capabilityId(SecurityDomain domain, AccessMode access) {
    QString name;
    switch (domain) {
    case SecurityDomain::FileSystem:
        name = QStringLiteral("filesystem");
        break;
    case SecurityDomain::Process:
        name = QStringLiteral("process");
        break;
    case SecurityDomain::Network:
        name = QStringLiteral("network");
        break;
    case SecurityDomain::Clipboard:
        name = QStringLiteral("clipboard");
        break;
    case SecurityDomain::Application:
        name = QStringLiteral("application");
        break;
    case SecurityDomain::System:
        name = QStringLiteral("system");
        break;
    case SecurityDomain::Memory:
        name = QStringLiteral("memory");
        break;
    case SecurityDomain::Conversation:
        name = QStringLiteral("conversation");
        break;
    case SecurityDomain::Audio:
        name = QStringLiteral("audio");
        break;
    case SecurityDomain::Browser:
        name = QStringLiteral("browser");
        break;
    case SecurityDomain::Agent:
        name = QStringLiteral("agent");
        break;
    case SecurityDomain::ExternalService:
        name = QStringLiteral("external-service");
        break;
    }
    switch (access) {
    case AccessMode::Read:
        return name + QStringLiteral(".read");
    case AccessMode::Write:
        return name + QStringLiteral(".write");
    case AccessMode::Delete:
        return name + QStringLiteral(".delete");
    case AccessMode::Execute:
        return name + QStringLiteral(".execute");
    case AccessMode::Control:
        return name + QStringLiteral(".control");
    case AccessMode::Invoke:
        return name + QStringLiteral(".invoke");
    }
    return name;
}

QList<CapabilityDescriptor> StaticSandboxPolicy::capabilitiesFor(const ToolDescriptor& descriptor) {
    QList<CapabilityDescriptor> capabilities;
    QSet<QString> seen;
    for (const auto& requirement : descriptor.authorizationRequirements) {
        const auto id = capabilityId(requirement.domain, requirement.access);
        if (seen.contains(id))
            continue;
        seen.insert(id);
        capabilities.append({id, QStringLiteral("Declared by %1.").arg(descriptor.id)});
    }
    return capabilities;
}

QSet<QString> StaticSandboxPolicy::profileCapabilities(SandboxProfile profile) {
    QSet<QString> allowed{metadataCapability().id};
    for (const auto domain : kDomains)
        for (const auto access : kAccessModes)
            if (profile == SandboxProfile::Standard || access == AccessMode::Read)
                allowed.insert(capabilityId(domain, access));
    return allowed;
}

SandboxEvaluationResult StaticSandboxPolicy::evaluate(const ToolInvocationPlan& plan,
                                                      const ApprovalDecision& approval) const {
    if (plan.status != ToolInvocationPlanStatus::Planned || plan.invocations.isEmpty()) {
        return {
            SandboxStatus::NotEvaluated,
            QStringLiteral("No planned tool invocation to evaluate for sandbox capabilities."),
            {},
        };
    }

    if (approval.status == ApprovalStatus::Denied ||
        approval.status == ApprovalStatus::RequiresApproval) {
        return {
            SandboxStatus::BlockedByApproval,
            QStringLiteral("Sandbox capability evaluation is blocked by approval metadata."),
            {},
        };
    }

    QList<SandboxCapabilityDecision> capabilityDecisions;
    auto allAllowed = true;

    for (const auto& invocation : plan.invocations) {
        const auto capabilities = capabilitiesForInvocation(invocation);
        for (const auto& capability : capabilities) {
            const auto allowed = allowedCapabilityIds_.contains(capability.id);
            allAllowed = allAllowed && allowed;
            capabilityDecisions.append(SandboxCapabilityDecision{
                invocation.toolId,
                capability,
                allowed,
                allowed ? QStringLiteral("Capability is allowed by sandbox metadata policy.")
                        : QStringLiteral("Capability is not allowed by sandbox metadata policy."),
            });
        }
    }

    if (!allAllowed) {
        return {
            SandboxStatus::Denied,
            QStringLiteral("One or more planned capabilities are outside sandbox metadata policy."),
            capabilityDecisions,
        };
    }

    SandboxEvaluationResult allowed{
        SandboxStatus::Allowed,
        QStringLiteral("Planned capabilities are allowed; process confinement is enforced at launch."),
        capabilityDecisions,
    };
    allowed.processTreeRequired = std::any_of(
        plan.invocations.cbegin(), plan.invocations.cend(),
        [](const PlannedToolInvocation& invocation) {
            return invocation.toolId == QLatin1String("run-command");
        });
    return allowed;
}

} // namespace sentinel::core
