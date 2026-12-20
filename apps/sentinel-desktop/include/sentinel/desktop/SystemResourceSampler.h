// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QVariantMap>
#include <memory>
#include <optional>

namespace sentinel::desktop {

namespace resources {

struct CpuTimes {
    quint64 total = 0;
    quint64 idle = 0;
};

// The aggregate "cpu " line of /proc/stat.
std::optional<CpuTimes> parseProcStat(const QByteArray& text);
// Busy share between two readings in percent; empty when no time passed.
std::optional<double> cpuPercent(const CpuTimes& before, const CpuTimes& now);

struct MemoryInfo {
    qint64 totalBytes = 0;
    qint64 availableBytes = 0;
};

// MemTotal and MemAvailable of /proc/meminfo.
std::optional<MemoryInfo> parseMemInfo(const QByteArray& text);

// Package temperature of the processor from <root>/class/hwmon: k10temp (AMD) or
// coretemp (Intel). The ACPI zone is not used: it is the board, not the processor.
std::optional<double> cpuTemperature(const QString& sysRoot);

struct GpuReading {
    QString name;
    // The discrete GPU is powered down; nothing else was read so it stays asleep.
    bool asleep = false;
    std::optional<double> percent;
    std::optional<qint64> vramUsedBytes;
    std::optional<qint64> vramTotalBytes;
    std::optional<double> temperatureC;
};

// AMD GPUs through <root>/class/drm/card*/device; the one with the most video memory.
std::optional<GpuReading> amdGpu(const QString& sysRoot);
// True when every NVIDIA display device under <root>/bus/pci/devices is runtime-suspended.
bool nvidiaGpuAsleep(const QString& sysRoot);
// True when an NVIDIA display device exists under <root>/bus/pci/devices.
bool nvidiaGpuPresent(const QString& sysRoot);

} // namespace resources

// What the machine spends on the model, for the resources panel. Samples only while
// `active`, every two seconds, on the GUI thread: every read is a small kernel file or
// one NVML call. Missing values are left out of `metrics`, never reported as zero.
class SystemResourceSampler : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool active READ active WRITE setActive NOTIFY activeChanged)
    Q_PROPERTY(QVariantMap metrics READ metrics NOTIFY metricsChanged)

public:
    explicit SystemResourceSampler(QObject* parent = nullptr, QString sysRoot = QStringLiteral("/sys"),
                                   QString procRoot = QStringLiteral("/proc"));
    ~SystemResourceSampler() override;

    bool active() const { return m_timer.isActive(); }
    void setActive(bool active);
    QVariantMap metrics() const { return m_metrics; }

    Q_INVOKABLE void sampleNow();

signals:
    void activeChanged();
    void metricsChanged();

private:
    struct Nvml;
    std::optional<resources::GpuReading> nvidiaGpu();

    QString m_sysRoot;
    QString m_procRoot;
    QTimer m_timer;
    QVariantMap m_metrics;
    std::optional<resources::CpuTimes> m_lastCpu;
    std::unique_ptr<Nvml> m_nvml;
    bool m_nvmlTried = false;
    std::optional<bool> m_nvidiaPresent;
    QString m_nvidiaName;
};

} // namespace sentinel::desktop
