// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>
#include <memory>
#include <optional>

namespace sentinel::core {

struct GpuDeviceFacts {
    QString name;
    // Preferred accelerator backend for this GPU (first of `backends`), empty if none.
    QString backend;
    // Dedicated memory as reported by the driver; unset when the driver does not expose it
    // (e.g. the NVIDIA proprietary driver in sysfs) rather than guessed.
    std::optional<qint64> reportedVramBytes;
    QString vendorId;   // PCI vendor, e.g. "0x10de"
    QString deviceId;   // PCI device, e.g. "0x28e0"
    QString pciAddress; // e.g. "0000:01:00.0"
    QString driver;     // kernel driver, e.g. "amdgpu", "nvidia", "i915"
    bool primaryDisplay = false;
    // Backends usable for this GPU given the installed driver and runtime libraries, in
    // preference order ("CUDA", "ROCm", "Vulkan", "Metal").
    QStringList backends;
};

struct HardwareFacts {
    QString operatingSystem;
    QString cpuArchitecture;
    int logicalCpuCount = 0;
    std::optional<int> physicalCpuCount;
    std::optional<qint64> systemRamBytes;
    QList<GpuDeviceFacts> gpus;
    QStringList availableBackends;
};

// IPC projection (daemon.status "hardware"): sizes in bytes; values the system does not
// report are null, never guessed.
QJsonObject hardwareFactsJson(const HardwareFacts& facts);

class IHardwarePlatformAdapter {
public:
    virtual ~IHardwarePlatformAdapter() = default;
    virtual HardwareFacts collect() const = 0;
};

class HardwareCapabilityService final {
public:
    explicit HardwareCapabilityService(std::unique_ptr<IHardwarePlatformAdapter> adapter = {});
    const HardwareFacts& facts() const;
    void refresh();

private:
    std::unique_ptr<IHardwarePlatformAdapter> adapter_;
    HardwareFacts facts_;
};

} // namespace sentinel::core
