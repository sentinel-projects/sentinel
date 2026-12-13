// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/runtime/ToolOutputTruncator.h"
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QStandardPaths>
#include <QTextStream>
#include <QUuid>
#if defined(Q_OS_UNIX)
#include <unistd.h>
#endif

namespace sentinel::core {

ToolOutputTruncator::ToolOutputTruncator(const TruncationConfig& config) : m_config(config) {
    if (m_config.outputDir.isEmpty()) {
        // A user-private runtime location, not the shared temp directory: artifacts hold raw
        // tool output and their directory is later authorized for reads (#95).
        auto base = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
        if (base.isEmpty())
            base = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
        m_config.outputDir = base + QStringLiteral("/sentinel-truncation");
    }
}

namespace {
// File-name-safe form of an identifier; never empty and never a path component.
QString safeComponent(const QString& value, const QString& fallback) {
    QString safe;
    for (const QChar c : value.left(64))
        safe += (c.isLetterOrNumber() && c.unicode() < 128) || c == QLatin1Char('-') ||
                        c == QLatin1Char('_')
                    ? c
                    : QLatin1Char('_');
    return safe.isEmpty() ? fallback : safe;
}
} // namespace

// Creates (owner-only) or accepts an existing directory only when it is a real directory owned
// by this user: a symlink or a directory planted by someone else is refused.
bool ToolOutputTruncator::privateDirectory(const QString& path) {
    if (!QDir().mkpath(path))
        return false;
    const QFileInfo info(path);
    if (info.isSymLink() || !info.isDir())
        return false;
#if defined(Q_OS_UNIX)
    if (info.ownerId() != ::getuid())
        return false;
#endif
    return QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                           QFileDevice::ExeOwner);
}

QString ToolOutputTruncator::artifactDirectory(const QString& runScope) const {
    return runScope.isEmpty()
               ? m_config.outputDir
               : m_config.outputDir + QLatin1Char('/') + safeComponent(runScope, "run");
}

TruncationResult ToolOutputTruncator::truncate(const QByteArray& output, const QString& toolName,
                                               const QString& runScope) const {
    TruncationResult result;
    result.totalBytes = output.size();
    result.totalLines = output.count('\n');

    bool needsTruncation =
        (result.totalLines > m_config.maxLines) || (result.totalBytes > m_config.maxBytes);

    if (!needsTruncation) {
        result.preview = QString::fromUtf8(output);
        return result;
    }

    result.truncated = true;

    const QStringList lines = QString::fromUtf8(output).split('\n');
    const int requestedLines = qMax(2, m_config.previewLines);
    const int lineCount = qMin(lines.size(), requestedLines);
    const int headCount = qMax(1, lineCount / 2);
    const int tailCount = qMax(1, lineCount - headCount);
    const QStringList head = lines.mid(0, headCount);
    const QStringList tail = lines.mid(qMax(0, lines.size() - tailCount), tailCount);
    result.preview = head.join('\n');
    result.preview += QStringLiteral("\n\n... [%1 lines omitted, %2 bytes total]...\n\n")
                          .arg(qMax(0, lines.size() - head.size() - tail.size()))
                          .arg(result.totalBytes);
    result.preview += tail.join('\n');

    // Keep both ends within the byte budget, cutting only at UTF-8 boundaries.
    const QByteArray bytes = result.preview.toUtf8();
    const qsizetype limit = qMax<qsizetype>(0, m_config.maxBytes);
    if (bytes.size() > limit) {
        const QByteArray marker("\n... [middle omitted; byte limit] ...\n");
        if (limit <= marker.size()) {
            result.preview = QString::fromLatin1(marker.left(limit));
        } else {
            const qsizetype available = limit - marker.size();
            qsizetype headEnd = available / 2;
            qsizetype tailStart = bytes.size() - (available - headEnd);
            const auto continuation = [](char byte) {
                return (static_cast<unsigned char>(byte) & 0xc0) == 0x80;
            };
            while (headEnd > 0 && continuation(bytes.at(headEnd))) {
                --headEnd;
            }
            while (tailStart < bytes.size() && continuation(bytes.at(tailStart))) {
                ++tailStart;
            }
            result.preview = QString::fromUtf8(bytes.left(headEnd) + marker + bytes.mid(tailStart));
        }
    }

    // Every artifact gets a new, exclusively created file; the path is published only after
    // the complete output was written and flushed (#94).
    const QString directory = artifactDirectory(runScope);
    if (!privateDirectory(m_config.outputDir) ||
        (directory != m_config.outputDir && !privateDirectory(directory))) {
        result.artifactError = QStringLiteral("artifact directory unavailable or not private");
        return result;
    }
    const QString path = directory + QLatin1Char('/') +
                         QStringLiteral("%1_%2.txt")
                             .arg(safeComponent(toolName, QStringLiteral("output")),
                                  QUuid::createUuid().toString(QUuid::WithoutBraces));
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly,
                   QFileDevice::ReadOwner | QFileDevice::WriteOwner)) {
        result.artifactError = file.errorString();
        return result;
    }
    const bool complete = file.write(output) == output.size() && file.flush();
    file.close();
    if (!complete || file.error() != QFileDevice::NoError) {
        result.artifactError = QStringLiteral("artifact write incomplete");
        QFile::remove(path);
        return result;
    }
    result.fullOutputPath = path;
    return result;
}

QByteArray ToolOutputTruncator::readFullOutput(const QString& path) const {
    QFile file(path);
    if (file.open(QIODevice::ReadOnly)) {
        return file.readAll();
    }
    return {};
}

void ToolOutputTruncator::cleanupOldFiles() const {
    QDir dir(m_config.outputDir);
    if (!dir.exists())
        return;

    QDateTime cutoff = QDateTime::currentDateTime().addDays(-m_config.retentionDays);
    for (const auto& entry : dir.entryInfoList(QDir::Files)) {
        if (entry.lastModified() < cutoff) {
            QFile::remove(entry.absoluteFilePath());
        }
    }
}

} // namespace sentinel::core
