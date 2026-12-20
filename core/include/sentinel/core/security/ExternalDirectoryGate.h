// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QHash>
#include <QSet>
#include <QString>
#include <QStringList>
#include <functional>
#include <mutex>

namespace sentinel::core {

struct ExternalDirectoryPolicy {
    bool enabled{true};
    bool allowExplicitGrant{true};
    int maxDepth{3};
};

// Validates concrete external filesystem resources and delegates grant checks.
class ExternalDirectoryGate {
public:
    explicit ExternalDirectoryGate(const ExternalDirectoryPolicy& policy = {});
    QString resolvePath(const QString& path, const QString& workingDir) const;
    bool isAccessAllowed(const QString& path, const QString& workingDir, bool write = false) const;
    bool isPathSafe(const QString& path, const QString& workingDir) const;
    bool canRequestPermission(const QString& path, const QString& workingDir) const;
    // True for a non-sensitive path inside the bound workspace root. Reading there needs
    // no extra directory approval: the workspace is what the user gave the agent. A root
    // equal to the home directory never counts, so binding ~ does not open all of it.
    bool isInsideWorkspace(const QString& path, const QString& workspaceRoot) const;
    void setWorkingDirectory(const QString& dir);
    void setAuthorizationCheck(std::function<bool(const QString&, bool, const QString&)> check) {
        m_authorizationCheck = std::move(check);
    }
    void setSecuritySessionId(QString sessionId) {
        std::lock_guard lock(m_mutex);
        m_sessionId = std::move(sessionId);
    }
    // Lets the given security session read (never write) files under directory: the run's
    // own truncated-output artifacts (#95). Other sessions keep no access.
    void allowArtifactReads(const QString& sessionId, const QString& directory);
    // True for a file under the current security session's artifact directory.
    bool isOwnArtifact(const QString& canonicalPath) const;

private:
    bool isWithinDirectory(const QString& path, const QString& directory) const;
    bool isSensitive(const QString& canonicalPath) const;
    ExternalDirectoryPolicy m_policy;
    QString m_workingDir;
    std::function<bool(const QString&, bool, const QString&)> m_authorizationCheck;
    QString m_sessionId;
    // Tools run on worker threads while the loop thread updates these.
    mutable std::mutex m_mutex;
    QHash<QString, QString> m_artifactRoots;
};

} // namespace sentinel::core
