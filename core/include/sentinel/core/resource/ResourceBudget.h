// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// What the machine has free right now. HardwareFacts says what a machine can do; this says
// how much of it is available at this moment (another program may hold the GPU, the laptop
// may be on battery). Features choose their tier from both. Values the system does not
// report stay unset; nothing is guessed and nothing is reported as zero instead.

#include <QByteArray>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <memory>
#include <mutex>
#include <optional>

namespace sentinel::core {

struct GpuBudget {
    QString pciAddress;
    QString name;
    QString vendorId; // PCI vendor, e.g. "0x10de"
    QString driver;   // kernel driver, e.g. "nvidia", "amdgpu", "i915", "xe"
    // Runtime-suspended: powered down by the kernel. Only cached totals are reported, so
    // measuring never wakes a laptop's discrete GPU.
    bool asleep = false;
    // Integrated GPU that uses system memory (Intel at 0000:00:02.0); its "VRAM" is RAM.
    bool sharedMemory = false;
    std::optional<double> busyPercent;
    std::optional<qint64> vramUsedBytes;
    std::optional<qint64> vramTotalBytes;
    std::optional<double> temperatureC;
};

struct ResourceBudget {
    std::optional<double> cpuPercent;
    std::optional<double> cpuTemperatureC;
    std::optional<qint64> ramTotalBytes;
    // MemAvailable: what can be had without swapping, not just the free pages.
    std::optional<qint64> ramAvailableBytes;
    bool batteryPresent = false;
    std::optional<bool> onBattery;
    std::optional<double> batteryPercent;
    std::optional<qint64> diskTotalBytes;
    std::optional<qint64> diskAvailableBytes;
    QList<GpuBudget> gpus;

    // The GPU a local model would run on: NVIDIA first (always discrete), then the GPU with
    // the most dedicated memory; shared-memory GPUs last. -1 when there is no GPU.
    int computeGpuIndex() const;
};

// IPC projection (resources.sample): sizes in bytes, unknown values null.
QJsonObject resourceBudgetJson(const ResourceBudget& budget);

namespace budget {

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

// Package temperature of the processor from <sys>/class/hwmon: k10temp (AMD) or coretemp
// (Intel). ACPI zones are not used: they measure the board, not the processor.
std::optional<double> cpuTemperature(const QString& sysRoot);

struct PowerState {
    bool batteryPresent = false;
    std::optional<bool> onBattery;
    std::optional<double> batteryPercent;
};
// <sys>/class/power_supply: on battery when no mains adapter is online, or, without an
// adapter entry, when a battery reports Discharging.
PowerState powerState(const QString& sysRoot);

} // namespace budget

// NVIDIA's management library. The real one is loaded at run time so Sentinel neither links
// to nor requires the NVIDIA driver; tests inject a fake.
class INvidiaManagement {
public:
    struct Reading {
        QString name;
        std::optional<double> busyPercent;
        std::optional<qint64> vramUsedBytes;
        std::optional<qint64> vramTotalBytes;
        std::optional<double> temperatureC;
    };
    virtual ~INvidiaManagement() = default;
    // pciAddress like "0000:01:00.0"; empty when the library or the device is not usable.
    virtual std::optional<Reading> read(const QString& pciAddress) = 0;
};
std::unique_ptr<INvidiaManagement> makeNvidiaManagement();

// Thread-safe: the daemon samples on its main thread, speech transcription on a worker.
class ResourceBudgetSampler final {
public:
    struct Roots {
        QString sysRoot = QStringLiteral("/sys");
        QString procRoot = QStringLiteral("/proc");
        // The filesystem whose space is reported: the user's home, where models live.
        QString diskPath;
    };

    // The real /sys, /proc and home directory, with NVML.
    ResourceBudgetSampler();
    ResourceBudgetSampler(Roots roots, std::unique_ptr<INvidiaManagement> nvidia);
    ~ResourceBudgetSampler();

    // Several clients may ask at once; a reading younger than this is returned as is.
    void setMinimumIntervalMs(int ms) {
        minimumIntervalMs_ = ms;
    }

    ResourceBudget sample();
    // A fresh reading right before a model is loaded. A sleeping GPU is read too: the load
    // wakes it anyway, and its real free memory decides how much of the model it gets.
    ResourceBudget sampleForLaunch();

private:
    struct Card {
        QString devicePath;
        GpuBudget identity;
    };
    void enumerateGpus();
    GpuBudget readGpu(const Card& card, bool wake);
    ResourceBudget measure(bool wake);

    Roots roots_;
    std::unique_ptr<INvidiaManagement> nvidia_;
    std::mutex mutex_;
    int minimumIntervalMs_ = 1000;
    QElapsedTimer sinceSample_;
    QElapsedTimer sinceCpu_;
    std::optional<ResourceBudget> last_;
    std::optional<budget::CpuTimes> lastCpu_;
    std::optional<QList<Card>> cards_;
    // Last values NVML gave per GPU, reported while that GPU sleeps.
    QHash<QString, INvidiaManagement::Reading> nvidiaCache_;
};

} // namespace sentinel::core
