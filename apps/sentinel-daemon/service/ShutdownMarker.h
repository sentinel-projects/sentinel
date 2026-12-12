// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QString>

namespace sentinel::daemon {

// Records that a shutdown is in progress. The marker is written when shutdown starts and
// removed only after a clean drain, so a marker found at the next start means the previous
// daemon was force-stopped (deadline escalation, crash or SIGKILL) during shutdown.
class ShutdownMarker final {
public:
    explicit ShutdownMarker(QString path = {}) : m_path(std::move(path)) {}

    void setPath(const QString& path) {
        m_path = path;
    }
    QString path() const {
        return m_path;
    }

    // Returns the previous marker's contents (empty when the last stop was clean) and
    // removes it so the detection is reported once.
    QString takePreviousUncleanStop() {
        if (m_path.isEmpty() || !QFileInfo::exists(m_path))
            return {};
        QFile previous(m_path);
        QString detail = QStringLiteral("unreadable marker");
        if (previous.open(QIODevice::ReadOnly))
            detail = QString::fromUtf8(previous.read(512)).trimmed();
        previous.close();
        QFile::remove(m_path);
        return detail.isEmpty() ? QStringLiteral("empty marker") : detail;
    }

    bool arm() const {
        if (m_path.isEmpty())
            return false;
        QSaveFile file(m_path);
        if (!file.open(QIODevice::WriteOnly))
            return false;
        file.write(QStringLiteral("shutdown-started pid=%1 at=%2\n")
                       .arg(QCoreApplication::applicationPid())
                       .arg(QDateTime::currentDateTimeUtc().toString(Qt::ISODate))
                       .toUtf8());
        return file.commit();
    }

    void clear() const {
        if (!m_path.isEmpty())
            QFile::remove(m_path);
    }

private:
    QString m_path;
};

} // namespace sentinel::daemon
