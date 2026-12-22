// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/desktop/SystemResourceSampler.h"

#include "sentinel/desktop/DaemonClient.h"

#include <QJsonArray>

namespace sentinel::desktop {

namespace {

constexpr double kGib = 1024.0 * 1024.0 * 1024.0;

void insertNumber(QVariantMap& map, const QString& key, const QJsonValue& value,
                  double scale = 1.0) {
    if (value.isDouble())
        map.insert(key, value.toDouble() / scale);
}

} // namespace

SystemResourceSampler::SystemResourceSampler(DaemonClient* client, QObject* parent)
    : QObject(parent), m_client(client) {
    m_timer.setInterval(2000);
    connect(&m_timer, &QTimer::timeout, this, &SystemResourceSampler::sampleNow);
    if (!m_client)
        return;
    connect(m_client, &DaemonClient::responseReceived, this,
            [this](const QString& id, const QString&, const QJsonObject& payload) {
                if (id != m_pending)
                    return;
                m_pending.clear();
                setMetrics(metricsFromBudget(payload));
            });
    connect(m_client, &DaemonClient::requestFailed, this,
            [this](const QString& id, DaemonClient::Error, const QString&) {
                if (id == m_pending)
                    m_pending.clear();
            });
    connect(m_client, &DaemonClient::daemonReachableChanged, this, [this] {
        if (!m_client->daemonReachable()) {
            m_pending.clear();
            setMetrics({});
        } else if (active()) {
            sampleNow();
        }
    });
}

void SystemResourceSampler::setActive(bool active) {
    if (active == m_timer.isActive())
        return;
    if (active) {
        m_timer.start();
        sampleNow();
    } else {
        m_timer.stop();
    }
    emit activeChanged();
}

void SystemResourceSampler::sampleNow() {
    // One request at a time: a slow daemon is not queued up with samples.
    if (!m_client || !m_client->daemonReachable() || !m_pending.isEmpty())
        return;
    m_pending = m_client->request(DaemonClient::Command::resources_sample);
}

void SystemResourceSampler::setMetrics(const QVariantMap& metrics) {
    if (metrics == m_metrics)
        return;
    m_metrics = metrics;
    emit metricsChanged();
}

QVariantMap SystemResourceSampler::metricsFromBudget(const QJsonObject& budget) {
    QVariantMap metrics;
    const auto cpu = budget.value(QStringLiteral("cpu")).toObject();
    insertNumber(metrics, QStringLiteral("cpuPercent"), cpu.value(QStringLiteral("percent")));
    insertNumber(metrics, QStringLiteral("cpuTemperatureC"),
                 cpu.value(QStringLiteral("temperature_c")));

    const auto memory = budget.value(QStringLiteral("memory")).toObject();
    const auto ramTotal = memory.value(QStringLiteral("total_bytes"));
    const auto ramAvailable = memory.value(QStringLiteral("available_bytes"));
    if (ramTotal.isDouble() && ramAvailable.isDouble()) {
        metrics.insert(QStringLiteral("ramTotalGb"), ramTotal.toDouble() / kGib);
        metrics.insert(QStringLiteral("ramUsedGb"),
                       (ramTotal.toDouble() - ramAvailable.toDouble()) / kGib);
    }

    const auto disk = budget.value(QStringLiteral("disk")).toObject();
    const auto diskTotal = disk.value(QStringLiteral("total_bytes"));
    const auto diskAvailable = disk.value(QStringLiteral("available_bytes"));
    if (diskTotal.isDouble() && diskAvailable.isDouble()) {
        metrics.insert(QStringLiteral("diskTotalGb"), diskTotal.toDouble() / kGib);
        metrics.insert(QStringLiteral("diskUsedGb"),
                       (diskTotal.toDouble() - diskAvailable.toDouble()) / kGib);
    }

    const auto power = budget.value(QStringLiteral("power")).toObject();
    if (power.value(QStringLiteral("on_battery")).isBool())
        metrics.insert(QStringLiteral("onBattery"),
                       power.value(QStringLiteral("on_battery")).toBool());
    insertNumber(metrics, QStringLiteral("batteryPercent"),
                 power.value(QStringLiteral("battery_percent")));

    // The GPU a model would run on, as the daemon chose it.
    const auto gpus = budget.value(QStringLiteral("gpus")).toArray();
    const int index = budget.value(QStringLiteral("compute_gpu")).toInt(-1);
    if (index >= 0 && index < gpus.size()) {
        const auto gpu = gpus.at(index).toObject();
        const QString name = gpu.value(QStringLiteral("name")).toString();
        if (!name.isEmpty())
            metrics.insert(QStringLiteral("gpuName"), name);
        metrics.insert(QStringLiteral("gpuAsleep"), gpu.value(QStringLiteral("asleep")).toBool());
        metrics.insert(QStringLiteral("gpuSharedMemory"),
                       gpu.value(QStringLiteral("shared_memory")).toBool());
        insertNumber(metrics, QStringLiteral("gpuPercent"),
                     gpu.value(QStringLiteral("busy_percent")));
        insertNumber(metrics, QStringLiteral("vramUsedGb"),
                     gpu.value(QStringLiteral("vram_used_bytes")), kGib);
        insertNumber(metrics, QStringLiteral("vramTotalGb"),
                     gpu.value(QStringLiteral("vram_total_bytes")), kGib);
        insertNumber(metrics, QStringLiteral("gpuTemperatureC"),
                     gpu.value(QStringLiteral("temperature_c")));
    }
    return metrics;
}

} // namespace sentinel::desktop
