// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/platform/ExecutableSearchPath.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QSet>

namespace sentinel::core {

QStringList ExecutableSearchPath::knownFolders() {
    QStringList folders;
    if (QCoreApplication::instance())
        folders << QCoreApplication::applicationDirPath();
#if defined(Q_OS_MACOS)
    folders << QStringLiteral("/opt/homebrew/bin") << QStringLiteral("/opt/homebrew/sbin")
            << QStringLiteral("/usr/local/bin") << QStringLiteral("/opt/local/bin");
#elif defined(Q_OS_UNIX)
    folders << QStringLiteral("/usr/local/bin") << QStringLiteral("/home/linuxbrew/.linuxbrew/bin");
#endif
#if defined(Q_OS_UNIX)
    folders << QDir::home().filePath(QStringLiteral(".local/bin"));
#endif
    return folders;
}

QString ExecutableSearchPath::augmented(const QString& current, const QStringList& candidates,
                                        const std::function<bool(const QString&)>& folderExists) {
    const QChar separator = QDir::listSeparator();
    QStringList entries = current.split(separator, Qt::SkipEmptyParts);
    QSet<QString> present;
    for (const auto& entry : entries)
        present.insert(QDir::cleanPath(entry));
    for (const auto& candidate : candidates) {
        const auto clean = QDir::cleanPath(candidate);
        if (clean.isEmpty() || present.contains(clean) || !folderExists(clean))
            continue;
        entries << clean;
        present.insert(clean);
    }
    return entries.join(separator);
}

QStringList ExecutableSearchPath::augmentProcessPath() {
    const auto current = qEnvironmentVariable("PATH");
    const auto next = augmented(current, knownFolders(),
                                [](const QString& path) { return QFileInfo(path).isDir(); });
    if (next == current)
        return {};
    qputenv("PATH", next.toLocal8Bit());
    const auto before = current.split(QDir::listSeparator(), Qt::SkipEmptyParts);
    QStringList added = next.split(QDir::listSeparator(), Qt::SkipEmptyParts);
    added.erase(added.begin(), added.begin() + before.size());
    return added;
}

} // namespace sentinel::core
