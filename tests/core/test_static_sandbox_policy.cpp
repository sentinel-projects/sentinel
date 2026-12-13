// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/runtime/BuiltInToolProvider.h"
#include "sentinel/core/security/StaticSandboxPolicy.h"

#include <QtTest>

#include <utility>

using sentinel::core::AccessMode;
using sentinel::core::ApprovalDecision;
using sentinel::core::ApprovalStatus;
using sentinel::core::BuiltInToolProvider;
using sentinel::core::CapabilityDescriptor;
using sentinel::core::PlannedToolInvocation;
using sentinel::core::SandboxProfile;
using sentinel::core::SandboxStatus;
using sentinel::core::sandboxStatusName;
using sentinel::core::SecurityDomain;
using sentinel::core::StaticSandboxPolicy;
using sentinel::core::ToolDescriptor;
using sentinel::core::ToolExecutionMode;
using sentinel::core::ToolInvocationPlan;
using sentinel::core::ToolInvocationPlanStatus;
using sentinel::core::ToolRiskLevel;

class StaticSandboxPolicyTest final : public QObject {
    Q_OBJECT

private slots:
    void reportsEmptyPlanAsNotEvaluated();
    void allowsMetadataOnlyCapability();
    void deniesUnknownCapability();
    void blocksWhenApprovalIsRequired();
    void approvedButNotCapableRemainsDenied();
    void preservesDeterministicCapabilityOrdering();
    // #20: the sandbox is an independent boundary for real tools.
    void everyBuiltInToolDeclaresCapabilities();
    void profileDecidesToolsWithoutPlannerCapabilities_data();
    void profileDecidesToolsWithoutPlannerCapabilities();
    void undeclaredExecutableToolIsDenied();
};

static PlannedToolInvocation
makeInvocation(const QString& toolId, ToolRiskLevel riskLevel,
               QList<CapabilityDescriptor> capabilities = QList<CapabilityDescriptor>{}) {
    return PlannedToolInvocation{
        toolId,
        QStringLiteral("Tool %1").arg(toolId),
        QStringLiteral("Plan for %1").arg(toolId),
        QStringLiteral("metadata-only"),
        riskLevel,
        ToolExecutionMode::MetadataOnly,
        {},
        std::move(capabilities),
    };
}

static ToolInvocationPlan makePlan(QList<PlannedToolInvocation> invocations) {
    return ToolInvocationPlan{
        ToolInvocationPlanStatus::Planned,
        QStringLiteral("Metadata-only tool plan prepared."),
        std::move(invocations),
    };
}

static ApprovalDecision approved() {
    return {
        ApprovalStatus::Approved,
        QStringLiteral("Approved metadata."),
        {},
    };
}

void StaticSandboxPolicyTest::reportsEmptyPlanAsNotEvaluated() {
    StaticSandboxPolicy policy;

    const auto decision = policy.evaluate(ToolInvocationPlan{}, approved());

    QCOMPARE(decision.status, SandboxStatus::NotEvaluated);
    QCOMPARE(sandboxStatusName(decision.status), QStringLiteral("Not Evaluated"));
    QCOMPARE(decision.summary,
             QStringLiteral("No planned tool invocation to evaluate for sandbox capabilities."));
    QVERIFY(decision.capabilityDecisions.isEmpty());
}

void StaticSandboxPolicyTest::allowsMetadataOnlyCapability() {
    StaticSandboxPolicy policy;

    const auto decision = policy.evaluate(
        makePlan({makeInvocation(QStringLiteral("safe-tool"), ToolRiskLevel::Low)}), approved());

    QCOMPARE(decision.status, SandboxStatus::Allowed);
    QCOMPARE(decision.summary,
             QStringLiteral("Planned capabilities are allowed; process confinement is enforced at launch."));
    QCOMPARE(decision.capabilityDecisions.size(), 1);
    QCOMPARE(decision.capabilityDecisions.first().toolId, QStringLiteral("safe-tool"));
    QCOMPARE(decision.capabilityDecisions.first().capability.id,
             QStringLiteral("tool.metadata.read"));
    QVERIFY(decision.capabilityDecisions.first().allowed);
}

void StaticSandboxPolicyTest::deniesUnknownCapability() {
    StaticSandboxPolicy policy;

    const auto decision = policy.evaluate(
        makePlan({makeInvocation(
            QStringLiteral("unknown-tool"), ToolRiskLevel::Low,
            {CapabilityDescriptor{QStringLiteral("tool.unknown.future"),
                                  QStringLiteral("Future unsupported capability.")}})}),
        approved());

    QCOMPARE(decision.status, SandboxStatus::Denied);
    QCOMPARE(
        decision.summary,
        QStringLiteral("One or more planned capabilities are outside sandbox metadata policy."));
    QCOMPARE(decision.capabilityDecisions.size(), 1);
    QCOMPARE(decision.capabilityDecisions.first().capability.id,
             QStringLiteral("tool.unknown.future"));
    QVERIFY(!decision.capabilityDecisions.first().allowed);
}

void StaticSandboxPolicyTest::blocksWhenApprovalIsRequired() {
    StaticSandboxPolicy policy;

    const auto decision = policy.evaluate(
        makePlan({makeInvocation(QStringLiteral("risky-tool"), ToolRiskLevel::High)}),
        ApprovalDecision{
            ApprovalStatus::RequiresApproval,
            QStringLiteral("Requires approval."),
            {},
        });

    QCOMPARE(decision.status, SandboxStatus::BlockedByApproval);
    QCOMPARE(decision.summary,
             QStringLiteral("Sandbox capability evaluation is blocked by approval metadata."));
    QVERIFY(decision.capabilityDecisions.isEmpty());
}

void StaticSandboxPolicyTest::approvedButNotCapableRemainsDenied() {
    StaticSandboxPolicy policy;

    const auto decision = policy.evaluate(
        makePlan({makeInvocation(
            QStringLiteral("risky-tool"), ToolRiskLevel::High,
            {CapabilityDescriptor{QStringLiteral("tool.risk.high"),
                                  QStringLiteral("High risk capability.")}})}), approved());

    QCOMPARE(decision.status, SandboxStatus::Denied);
    QVERIFY(!decision.capabilityDecisions.isEmpty());
    QCOMPARE(decision.capabilityDecisions.last().capability.id, QStringLiteral("tool.risk.high"));
    QVERIFY(!decision.capabilityDecisions.last().allowed);
}

void StaticSandboxPolicyTest::preservesDeterministicCapabilityOrdering() {
    StaticSandboxPolicy policy(QSet<QString>{
        QStringLiteral("tool.metadata.read"),
        QStringLiteral("tool.alpha"),
    });

    const auto decision = policy.evaluate(
        makePlan({makeInvocation(
            QStringLiteral("ordered-tool"), ToolRiskLevel::Low,
            {
                CapabilityDescriptor{QStringLiteral("tool.alpha"), QStringLiteral("Alpha")},
                CapabilityDescriptor{QStringLiteral("tool.beta"), QStringLiteral("Beta")},
            })}),
        approved());

    QCOMPARE(decision.status, SandboxStatus::Denied);
    QCOMPARE(decision.capabilityDecisions.size(), 2);
    QCOMPARE(decision.capabilityDecisions.at(0).capability.id, QStringLiteral("tool.alpha"));
    QCOMPARE(decision.capabilityDecisions.at(1).capability.id, QStringLiteral("tool.beta"));
    QVERIFY(decision.capabilityDecisions.at(0).allowed);
    QVERIFY(!decision.capabilityDecisions.at(1).allowed);
}

static PlannedToolInvocation invocationFor(const ToolDescriptor& descriptor) {
    PlannedToolInvocation invocation;
    invocation.toolId = descriptor.id;
    invocation.toolName = descriptor.name;
    invocation.riskLevel = descriptor.riskLevel;
    invocation.executionMode = descriptor.executionMode;
    invocation.descriptorSnapshot = std::make_shared<const ToolDescriptor>(descriptor);
    return invocation;
}

static ToolDescriptor builtIn(const QString& id) {
    for (const auto& descriptor : BuiltInToolProvider::descriptors())
        if (descriptor.id == id)
            return descriptor;
    return {};
}

void StaticSandboxPolicyTest::everyBuiltInToolDeclaresCapabilities() {
    const auto descriptors = BuiltInToolProvider::descriptors();
    QVERIFY(!descriptors.isEmpty());
    for (const auto& descriptor : descriptors)
        QVERIFY2(!StaticSandboxPolicy::capabilitiesFor(descriptor).isEmpty(),
                 qPrintable(descriptor.id));
}

void StaticSandboxPolicyTest::profileDecidesToolsWithoutPlannerCapabilities_data() {
    QTest::addColumn<QString>("toolId");
    QTest::addColumn<int>("profile");
    QTest::addColumn<int>("expected");
    const int standard = int(SandboxProfile::Standard);
    const int readOnly = int(SandboxProfile::ReadOnly);
    QTest::newRow("read-file standard") << "read-file" << standard << int(SandboxStatus::Allowed);
    QTest::newRow("read-file read-only") << "read-file" << readOnly << int(SandboxStatus::Allowed);
    QTest::newRow("write-file standard") << "write-file" << standard << int(SandboxStatus::Allowed);
    QTest::newRow("write-file read-only") << "write-file" << readOnly << int(SandboxStatus::Denied);
    QTest::newRow("delete-file read-only")
        << "delete-file" << readOnly << int(SandboxStatus::Denied);
    QTest::newRow("run-command read-only")
        << "run-command" << readOnly << int(SandboxStatus::Denied);
    QTest::newRow("edit-file read-only") << "edit-file" << readOnly << int(SandboxStatus::Denied);
}

void StaticSandboxPolicyTest::profileDecidesToolsWithoutPlannerCapabilities() {
    QFETCH(QString, toolId);
    QFETCH(int, profile);
    QFETCH(int, expected);
    const auto descriptor = builtIn(toolId);
    QCOMPARE(descriptor.id, toolId);
    const StaticSandboxPolicy policy(static_cast<SandboxProfile>(profile));
    // Approval granted: the profile alone must still deny a mutation or process tool.
    const auto result = policy.evaluate(makePlan({invocationFor(descriptor)}), approved());
    QCOMPARE(int(result.status), expected);
    QVERIFY(!result.capabilityDecisions.isEmpty());
    for (const auto& decision : result.capabilityDecisions)
        QVERIFY(decision.capability.id != QStringLiteral("tool.metadata.read"));
}

void StaticSandboxPolicyTest::undeclaredExecutableToolIsDenied() {
    ToolDescriptor descriptor;
    descriptor.id = QStringLiteral("opaque-local-tool");
    descriptor.executionMode = ToolExecutionMode::Local;
    const StaticSandboxPolicy policy(SandboxProfile::Standard);
    const auto result = policy.evaluate(makePlan({invocationFor(descriptor)}), approved());
    QCOMPARE(result.status, SandboxStatus::Denied);
    QCOMPARE(result.capabilityDecisions.first().capability.id, QStringLiteral("tool.undeclared"));
    QCOMPARE(StaticSandboxPolicy::capabilityId(SecurityDomain::FileSystem, AccessMode::Write),
             QStringLiteral("filesystem.write"));
}

QTEST_MAIN(StaticSandboxPolicyTest)

#include "test_static_sandbox_policy.moc"
