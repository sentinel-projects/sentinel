// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "sentinel/core/runtime/ProcessSandbox.h"

#include <QJsonObject>
#include <QMutex>
#include <QStringList>
#include <functional>

namespace sentinel::core {

// The last warning and error lines of this process, for the doctor report.
class RecentErrorLog final {
public:
    static RecentErrorLog& instance();
    void append(const QString& line);
    QStringList lines() const;
    // Chains a Qt message handler that records warnings, criticals and fatals.
    static void install();

private:
    mutable QMutex mutex_;
    QStringList lines_;
};

// `sentinel doctor` / IPC daemon.doctor: what this machine has and lacks, so a report from
// someone else's computer (a MacBook without logs) says exactly what is wrong.
struct SystemDoctorInput {
    std::function<QString(const QString&)> findExecutable;
    // Runs a trivial command through the platform sandbox; empty dependency skips it.
    std::function<SandboxLaunch()> prepareSandboxProbe;
    std::function<bool(const SandboxLaunch&, QString* detail)> runSandboxProbe;
    QString providerId;
    QString modelId;
    bool nativeToolCalling = false;
    bool structuredConversation = false;
    QStringList recentErrors;
    QString pathVariable;
};

class SystemDoctor final {
public:
    // Programs Sentinel looks for on this platform.
    static QStringList expectedPrograms();
    // How to install a missing program here ("" when there is nothing to say).
    static QString installHint(const QString& program);
    static QJsonObject report(const SystemDoctorInput& input);
    // Real dependencies: PATH lookup, the platform sandbox and a `true` command.
    static SystemDoctorInput localInput();
};

} // namespace sentinel::core
