// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/diagnostics/SystemDoctor.h"

#include "sentinel/core/app/AppMetadata.h"

#include <QDateTime>
#include <cstdio>
#include <QDir>
#include <QJsonArray>
#include <QProcess>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTemporaryDir>
#include <memory>

namespace sentinel::core {

namespace {
constexpr int kMaxErrorLines = 50;
QtMessageHandler previousHandler = nullptr;

void recordMessage(QtMsgType type, const QMessageLogContext& context, const QString& message) {
    if (type == QtWarningMsg || type == QtCriticalMsg || type == QtFatalMsg)
        RecentErrorLog::instance().append(
            QStringLiteral("%1 %2 %3")
                .arg(QDateTime::currentDateTime().toString(Qt::ISODate),
                     type == QtWarningMsg ? QStringLiteral("warning") : QStringLiteral("error"),
                     message.left(500)));
    // Qt reports the built-in handler as null: print as it would, so logs stay on stderr.
    if (previousHandler) {
        previousHandler(type, context, message);
    } else {
        std::fprintf(stderr, "%s\n", qPrintable(qFormatLogMessage(type, context, message)));
        std::fflush(stderr);
    }
}
} // namespace

RecentErrorLog& RecentErrorLog::instance() {
    static RecentErrorLog log;
    return log;
}

void RecentErrorLog::append(const QString& line) {
    QMutexLocker lock(&mutex_);
    lines_.append(line);
    while (lines_.size() > kMaxErrorLines)
        lines_.removeFirst();
}

QStringList RecentErrorLog::lines() const {
    QMutexLocker lock(&mutex_);
    return lines_;
}

void RecentErrorLog::install() {
    static bool installed = false;
    if (installed)
        return;
    installed = true;
    previousHandler = qInstallMessageHandler(recordMessage);
}

QStringList SystemDoctor::expectedPrograms() {
    QStringList programs{QStringLiteral("llama-server"), QStringLiteral("whisper-cli"),
                         QStringLiteral("piper"), QStringLiteral("ollama")};
#if defined(Q_OS_MACOS)
    programs.insert(1, QStringLiteral("sandbox-exec"));
#elif defined(Q_OS_LINUX)
    programs.insert(1, QStringLiteral("bwrap"));
#endif
    return programs;
}

QString SystemDoctor::installHint(const QString& program) {
    if (program == QLatin1String("bwrap"))
        return QStringLiteral(
            "Tools and speech engines run inside bubblewrap; without it they are refused. "
            "Install it: Fedora `sudo dnf install bubblewrap`, Debian/Ubuntu `sudo apt install "
            "bubblewrap`, Arch `sudo pacman -S bubblewrap`.");
    if (program == QLatin1String("sandbox-exec"))
        return QStringLiteral("sandbox-exec ships with macOS in /usr/bin; if it is missing the "
                              "system is damaged or PATH lacks /usr/bin.");
    if (program == QLatin1String("llama-server"))
        return QStringLiteral("Local models need llama.cpp's llama-server: macOS `brew install "
                              "llama.cpp`, Fedora `sudo dnf install llama-cpp`, or let Sentinel "
                              "build it from the model screen.");
    if (program == QLatin1String("whisper-cli"))
        return QStringLiteral("Speech recognition needs whisper.cpp: macOS `brew install "
                              "whisper-cpp`, or build whisper.cpp.");
    if (program == QLatin1String("piper"))
        return QStringLiteral("Spoken answers need Piper (https://github.com/rhasspy/piper).");
    if (program == QLatin1String("ollama"))
        return QStringLiteral("Optional: only needed for the Ollama provider.");
    return {};
}

QJsonObject SystemDoctor::report(const SystemDoctorInput& input) {
    QJsonObject system{{"os", QSysInfo::prettyProductName()},
                       {"kernel", QSysInfo::kernelType() + QLatin1Char(' ') +
                                      QSysInfo::kernelVersion()},
                       {"architecture", QSysInfo::currentCpuArchitecture()},
                       {"sentinel_version", AppMetadata::version()}};
    QJsonArray programs;
    QJsonArray problems;
    for (const auto& program : expectedPrograms()) {
        const auto path = input.findExecutable ? input.findExecutable(program) : QString{};
        QJsonObject entry{{"name", program}, {"found", !path.isEmpty()}};
        if (!path.isEmpty()) {
            entry.insert("path", path);
        } else {
            const auto hint = installHint(program);
            entry.insert("hint", hint);
            if (program != QLatin1String("ollama"))
                problems.append(QStringLiteral("%1 not found. %2").arg(program, hint).trimmed());
        }
        programs.append(entry);
    }
    QJsonObject sandbox{{"checked", false}};
    if (input.prepareSandboxProbe) {
        const auto launch = input.prepareSandboxProbe();
        sandbox = {{"checked", true},
                   {"backend", launch.result.backend},
                   {"enforcement", sandboxEnforcementName(launch.result.enforcement)},
                   {"permitted", launch.permitted}};
        if (!launch.result.failureCategory.isEmpty())
            sandbox.insert("failure", launch.result.failureCategory);
        if (!launch.permitted) {
            problems.append(QStringLiteral("The sandbox refused to start a command (%1): tools "
                                           "and speech engines will not run.")
                                .arg(launch.result.failureCategory.isEmpty()
                                         ? sandboxEnforcementName(launch.result.enforcement)
                                         : launch.result.failureCategory));
        } else if (input.runSandboxProbe) {
            QString detail;
            const bool ran = input.runSandboxProbe(launch, &detail);
            sandbox.insert("probe_ran", ran);
            if (!detail.isEmpty())
                sandbox.insert("probe_detail", detail.left(500));
            if (!ran)
                problems.append(QStringLiteral("A trivial command failed inside the sandbox: %1")
                                    .arg(detail.left(300)));
        }
    }
    QJsonObject provider{{"provider_id", input.providerId},
                         {"model_id", input.modelId},
                         {"native_tool_calling", input.nativeToolCalling},
                         {"structured_conversation", input.structuredConversation},
                         {"agent_path", input.nativeToolCalling && input.structuredConversation
                                            ? QStringLiteral("model-led (native tool calls)")
                                            : QStringLiteral("legacy (structured JSON plan)")}};
    if (input.providerId.isEmpty())
        problems.append(QStringLiteral("No model provider is selected."));
    return {{"system", system},
            {"programs", programs},
            {"sandbox", sandbox},
            {"provider", provider},
            {"path", input.pathVariable},
            {"recent_errors", QJsonArray::fromStringList(input.recentErrors.mid(
                                  std::max<qsizetype>(0, input.recentErrors.size() - kMaxErrorLines)))},
            {"problems", problems},
            {"healthy", problems.isEmpty()}};
}

SystemDoctorInput SystemDoctor::localInput() {
    SystemDoctorInput input;
    input.findExecutable = [](const QString& program) {
        return QStandardPaths::findExecutable(program);
    };
    // The sandbox wants a private temporary folder inside the system one, as tools get.
    auto scratch = std::make_shared<QTemporaryDir>(QDir::tempPath() + QStringLiteral("/sentinel-doctor-XXXXXX"));
    input.prepareSandboxProbe = [scratch] {
        SandboxExecutionPlan plan;
        plan.workingDirectory = scratch->path();
        plan.temporaryDirectory = scratch->path();
        const auto program = QStandardPaths::findExecutable(QStringLiteral("true"));
        return PlatformProcessSandbox{}.prepare(plan, program.isEmpty() ? QStringLiteral("/usr/bin/true") : program,
                                                {}, QProcessEnvironment::systemEnvironment());
    };
    input.runSandboxProbe = [scratch](const SandboxLaunch& launch, QString* detail) {
        QProcess process;
        process.setProgram(launch.program);
        process.setArguments(launch.arguments);
        process.setProcessEnvironment(launch.environment);
        process.start();
        if (!process.waitForFinished(10000)) {
            process.kill();
            process.waitForFinished(1000);
            *detail = process.error() == QProcess::FailedToStart
                          ? QStringLiteral("could not start %1").arg(launch.program)
                          : QStringLiteral("timed out after 10 s");
            return false;
        }
        const bool ok = process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
        if (!ok)
            *detail = QStringLiteral("exit %1: %2")
                          .arg(process.exitCode())
                          .arg(QString::fromLocal8Bit(process.readAllStandardError()).trimmed().left(300));
        return ok;
    };
    input.recentErrors = RecentErrorLog::instance().lines();
    input.pathVariable = qEnvironmentVariable("PATH");
    return input;
}

} // namespace sentinel::core
