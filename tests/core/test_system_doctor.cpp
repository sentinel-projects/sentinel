// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/diagnostics/SystemDoctor.h"

#include <QJsonArray>
#include <QtTest>

using namespace sentinel::core;

namespace {

SystemDoctorInput healthy() {
    SystemDoctorInput input;
    input.findExecutable = [](const QString& program) { return "/usr/bin/" + program; };
    input.prepareSandboxProbe = [] {
        SandboxLaunch launch;
        launch.permitted = true;
        launch.result.backend = QStringLiteral("bubblewrap");
        launch.result.enforcement = SandboxEnforcement::Enforced;
        return launch;
    };
    input.runSandboxProbe = [](const SandboxLaunch&, QString*) { return true; };
    input.providerId = QStringLiteral("llama-cpp-server");
    input.modelId = QStringLiteral("Qwen3-4B");
    input.nativeToolCalling = true;
    input.structuredConversation = true;
    return input;
}

QStringList problems(const QJsonObject& report) {
    QStringList out;
    for (const auto& value : report.value("problems").toArray())
        out << value.toString();
    return out;
}

} // namespace

class TestSystemDoctor final : public QObject {
    Q_OBJECT

private slots:
    void healthyMachineHasNoProblems() {
        const auto report = SystemDoctor::report(healthy());
        QVERIFY(report.value("healthy").toBool());
        QVERIFY(problems(report).isEmpty());
        QCOMPARE(report.value("programs").toArray().size(),
                 SystemDoctor::expectedPrograms().size());
        QCOMPARE(report.value("provider").toObject().value("agent_path").toString(),
                 QStringLiteral("model-led (native tool calls)"));
        QVERIFY(!report.value("system").toObject().value("architecture").toString().isEmpty());
    }

    void missingProgramIsNamedWithInstallHint() {
        auto input = healthy();
        input.findExecutable = [](const QString& program) {
            return program == QLatin1String("llama-server") ? QString{} : "/usr/bin/" + program;
        };
        const auto report = SystemDoctor::report(input);
        QVERIFY(!report.value("healthy").toBool());
        const auto list = problems(report);
        QCOMPARE(list.size(), 1);
        QVERIFY(list.first().startsWith("llama-server not found."));
        QVERIFY(list.first().contains("brew install llama.cpp"));
    }

    void missingOllamaIsNotAProblem() {
        auto input = healthy();
        input.findExecutable = [](const QString& program) {
            return program == QLatin1String("ollama") ? QString{} : "/usr/bin/" + program;
        };
        QVERIFY(SystemDoctor::report(input).value("healthy").toBool());
    }

    void sandboxRefusalAndProbeFailureAreReported() {
        auto input = healthy();
        input.prepareSandboxProbe = [] {
            SandboxLaunch launch;
            launch.result.enforcement = SandboxEnforcement::Unsupported;
            launch.result.failureCategory = QStringLiteral("sandbox-launcher-missing");
            return launch;
        };
        auto list = problems(SystemDoctor::report(input));
        QCOMPARE(list.size(), 1);
        QVERIFY(list.first().contains("sandbox-launcher-missing"));

        input = healthy();
        input.runSandboxProbe = [](const SandboxLaunch&, QString* detail) {
            *detail = QStringLiteral("exit 1: bwrap: setting up uid map: Permission denied");
            return false;
        };
        list = problems(SystemDoctor::report(input));
        QCOMPARE(list.size(), 1);
        QVERIFY(list.first().contains("Permission denied"));
    }

    void legacyAgentPathAndMissingProviderAreVisible() {
        auto input = healthy();
        input.providerId.clear();
        input.nativeToolCalling = false;
        const auto report = SystemDoctor::report(input);
        QCOMPARE(report.value("provider").toObject().value("agent_path").toString(),
                 QStringLiteral("legacy (structured JSON plan)"));
        QVERIFY(problems(report).contains("No model provider is selected."));
    }

    void recentErrorsAreCappedAtFifty() {
        auto input = healthy();
        for (int i = 0; i < 80; ++i)
            input.recentErrors << QString::number(i);
        const auto errors = SystemDoctor::report(input).value("recent_errors").toArray();
        QCOMPARE(errors.size(), 50);
        QCOMPARE(errors.first().toString(), QStringLiteral("30"));
    }

    void errorLogKeepsTheLastFiftyWarnings() {
        RecentErrorLog::install();
        for (int i = 0; i < 60; ++i)
            qWarning("doctor-test %d", i);
        const auto lines = RecentErrorLog::instance().lines();
        QCOMPARE(lines.size(), 50);
        QVERIFY(lines.last().endsWith("doctor-test 59"));
        QVERIFY(lines.last().contains("warning"));
    }

    void bwrapHintNamesDistributionPackages() {
        const auto hint = SystemDoctor::installHint("bwrap");
        QVERIFY(hint.contains("dnf install bubblewrap"));
        QVERIFY(hint.contains("apt install bubblewrap"));
        QVERIFY(hint.contains("pacman -S bubblewrap"));
    }
};

QTEST_GUILESS_MAIN(TestSystemDoctor)
#include "test_system_doctor.moc"
