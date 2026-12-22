// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>
#include <QVariantMap>

namespace sentinel::desktop {

class DaemonClient;

// The resources panel's view of the daemon's resource budget (resources.sample). Asks
// every two seconds while `active`; the daemon does the measuring, so the desktop and any
// other client see the same numbers. Missing values are left out of `metrics`, never zero.
class SystemResourceSampler : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool active READ active WRITE setActive NOTIFY activeChanged)
    Q_PROPERTY(QVariantMap metrics READ metrics NOTIFY metricsChanged)

public:
    explicit SystemResourceSampler(DaemonClient* client, QObject* parent = nullptr);

    bool active() const {
        return m_timer.isActive();
    }
    void setActive(bool active);
    QVariantMap metrics() const {
        return m_metrics;
    }

    Q_INVOKABLE void sampleNow();

    // Panel keys (see ResourcesPanel.qml) from a resources.sample payload; sizes in GiB.
    static QVariantMap metricsFromBudget(const QJsonObject& budget);

signals:
    void activeChanged();
    void metricsChanged();

private:
    void setMetrics(const QVariantMap& metrics);

    QPointer<DaemonClient> m_client;
    QTimer m_timer;
    QVariantMap m_metrics;
    QString m_pending;
};

} // namespace sentinel::desktop
