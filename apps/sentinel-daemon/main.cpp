// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/diagnostics/SystemDoctor.h"
#include "sentinel/core/platform/ExecutableSearchPath.h"
#include "service/DaemonService.h"

#include "sentinel/core/app/AppMetadata.h"
#include "sentinel/core/app/SafeMode.h"
#include "sentinel/core/app/StorageMigration.h"

#include <QCommandLineParser>
#include <QDir>
#include <QTimer>
#ifdef Q_OS_MACOS
#include <QSslSocket>
#endif
#include <csignal>

namespace {
volatile std::sig_atomic_t shutdownRequested = 0;
void requestShutdown(int) {
    shutdownRequested = 1;
}
} // namespace
#include <QCoreApplication>
#include <QDebug>

int main(int argc, char* argv[]) {
    QCoreApplication app(argc, argv);
#ifdef Q_OS_MACOS
    // Select the native TLS implementation before workers open any sockets.
    // Homebrew's OpenSSL backend can load a different libcrypto major at runtime.
    // Certificate and hostname verification remain enabled by Qt.
    if (QSslSocket::availableBackends().contains(QStringLiteral("securetransport")) &&
        !QSslSocket::setActiveBackend(QStringLiteral("securetransport"))) {
        qCritical() << "Could not initialize the macOS native TLS backend.";
        return 1;
    }
#endif
    QCoreApplication::setApplicationName(sentinel::core::AppMetadata::displayName() +
                                         QStringLiteral(" Daemon"));
    QCoreApplication::setOrganizationName(sentinel::core::AppMetadata::organizationName());
    QCoreApplication::setApplicationVersion(sentinel::core::AppMetadata::version());
    // The doctor report carries the last warnings and errors of this process.
    sentinel::core::RecentErrorLog::install();
    // Started from Finder or a launcher, the daemon lacks the shell's PATH (Homebrew).
    for (const auto& folder : sentinel::core::ExecutableSearchPath::augmentProcessPath())
        qInfo().noquote() << "Added to PATH:" << folder;

    QCommandLineParser parser;
    parser.addHelpOption();
    parser.addVersionOption();
    parser.addOption(
        {"portable", "Store state beside the daemon executable (disposable profiles)."});
    parser.addOption({"socket", "Owner-only local socket path.", "path"});
    parser.addOption({"profile-name", "Isolated QStandardPaths identity for testing.", "name"});
    parser.addOption(
        {"safe-mode",
         "Recovery mode: factory defaults in a temporary profile, no plugins, MCP "
         "servers or skills, read-only agent tools. The normal profile is untouched."});
    parser.process(app);
    if (parser.isSet("safe-mode")) {
        sentinel::core::SafeMode::setEnabled(true);
        // A separate identity keeps every QStandardPaths location away from the normal profile.
        if (!parser.isSet("profile-name"))
            QCoreApplication::setApplicationName(QCoreApplication::applicationName() +
                                                 QStringLiteral(" Safe Mode"));
    }
    if (parser.isSet("profile-name")) {
        QCoreApplication::setApplicationName(parser.value("profile-name"));
    } else if (!parser.isSet("safe-mode")) {
        // The daemon inherits its storage roots from the renamed display name;
        // move data written under the pre-rename daemon identity first.
        sentinel::core::StorageMigration::migrateLegacyApplicationStorage(
            sentinel::core::AppMetadata::legacyDisplayName() + QStringLiteral(" Daemon"),
            QCoreApplication::applicationName());
    }
    sentinel::daemon::DaemonService service;
    QString socket = parser.value("socket");
#if !defined(Q_OS_WIN)
    // A safe-mode daemon never takes the normal daemon's default endpoint (#73); this matches
    // DaemonClient::safeModeSocketPath().
    if (socket.isEmpty() && parser.isSet("safe-mode"))
        socket = QDir::homePath() + QStringLiteral("/.sentinel/run/daemon-safe-mode.sock");
#endif
    if (!service.initialize(socket)) {
        qCritical().noquote() << "Failed to start Sentinel Daemon Service.";
        return 1;
    }

    std::signal(SIGINT, requestShutdown);
    std::signal(SIGTERM, requestShutdown);
    QTimer signalTimer;
    QObject::connect(&signalTimer, &QTimer::timeout, &app, [&service] {
        if (shutdownRequested) {
            service.requestShutdown();
        }
    });
    signalTimer.start(50);
    qInfo().noquote() << "Sentinel Daemon running in background.";
    return QCoreApplication::exec();
}
