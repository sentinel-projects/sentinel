// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QByteArray>
#include <QString>

namespace sentinel::core {

struct TruncationConfig {
    bool enabled{true};
    int maxLines{2000};
    qint64 maxBytes{51200};
    QString outputDir;
    int retentionDays{7};
    int previewLines{50};
};

struct TruncationResult {
    bool truncated{false};
    QString preview;
    // Set only when the complete output was written to a new file of its own.
    QString fullOutputPath;
    QString artifactError;
    int totalLines{0};
    qint64 totalBytes{0};
};

class ToolOutputTruncator {
public:
    explicit ToolOutputTruncator(const TruncationConfig& config = {});

    // runScope names a subdirectory (one per run) so artifacts of different runs never share
    // a directory that could be authorized together.
    TruncationResult truncate(const QByteArray& output, const QString& toolName = {},
                              const QString& runScope = {}) const;
    // Directory that holds the artifacts of runScope.
    QString artifactDirectory(const QString& runScope) const;
    QByteArray readFullOutput(const QString& path) const;
    void cleanupOldFiles() const;

private:
    static bool privateDirectory(const QString& path);
    TruncationConfig m_config;
};

} // namespace sentinel::core
