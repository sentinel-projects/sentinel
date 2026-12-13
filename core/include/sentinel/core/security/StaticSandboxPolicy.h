// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "sentinel/core/security/ISandboxPolicy.h"

#include "sentinel/core/runtime/ToolDescriptor.h"

#include <QSet>

namespace sentinel::core {

// Named capability allow-lists. Standard leaves every declared capability to the approval
// and permission gates; ReadOnly confines the agent to observation (used by safe mode).
enum class SandboxProfile { Standard, ReadOnly };

class StaticSandboxPolicy final : public ISandboxPolicy {
public:
    // The Standard profile.
    StaticSandboxPolicy();
    explicit StaticSandboxPolicy(QSet<QString> allowedCapabilityIds);
    explicit StaticSandboxPolicy(SandboxProfile profile);

    // "<domain>.<access>", e.g. "filesystem.write" or "process.execute".
    static QString capabilityId(SecurityDomain domain, AccessMode access);
    // Capabilities a tool needs, derived from its declared authorization requirements.
    static QList<CapabilityDescriptor> capabilitiesFor(const ToolDescriptor& descriptor);
    static QSet<QString> profileCapabilities(SandboxProfile profile);

    SandboxEvaluationResult evaluate(const ToolInvocationPlan& plan,
                                     const ApprovalDecision& approval) const override;

private:
    QSet<QString> allowedCapabilityIds_;
};

} // namespace sentinel::core
