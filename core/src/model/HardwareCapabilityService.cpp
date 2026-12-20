// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/model/HardwareCapabilityService.h"
#include "sentinel/core/model/LinuxHardwareProbe.h"
#include "sentinel/core/resource/ResourceBudget.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QSet>
#include <QSysInfo>
#include <QThread>
#include <climits>

#if defined(Q_OS_MACOS)
#include <sys/sysctl.h>
#elif defined(Q_OS_LINUX)
#include <unistd.h>
#elif defined(Q_OS_WIN)
#include <windows.h>
#endif

namespace sentinel::core {
namespace {

class NativeHardwareAdapter final : public IHardwarePlatformAdapter {
public:
    HardwareFacts collect() const override {
        HardwareFacts facts;
        facts.operatingSystem = QSysInfo::productType();
        facts.cpuArchitecture = QSysInfo::currentCpuArchitecture();
        facts.logicalCpuCount = QThread::idealThreadCount();
#if defined(Q_OS_MACOS)
        uint64_t ram = 0;
        size_t ramSize = sizeof(ram);
        if (sysctlbyname("hw.memsize", &ram, &ramSize, nullptr, 0) == 0)
            facts.systemRamBytes = static_cast<qint64>(ram);
        int physical = 0;
        size_t cpuSize = sizeof(physical);
        if (sysctlbyname("hw.physicalcpu", &physical, &cpuSize, nullptr, 0) == 0)
            facts.physicalCpuCount = physical;
        // Every supported macOS has Metal; GPU enumeration needs a native API and is not done.
        facts.availableBackends = {QStringLiteral("Metal"), QStringLiteral("CPU")};
#elif defined(Q_OS_LINUX)
        const auto pages = sysconf(_SC_PHYS_PAGES);
        const auto pageSize = sysconf(_SC_PAGESIZE);
        if (pages > 0 && pageSize > 0 && pages <= LLONG_MAX / pageSize)
            facts.systemRamBytes = static_cast<qint64>(pages) * pageSize;
        // Physical cores: distinct sibling sets in the CPU topology.
        QSet<QString> cores;
        const QDir cpus(QStringLiteral("/sys/devices/system/cpu"));
        for (const auto& cpu : cpus.entryList({QStringLiteral("cpu[0-9]*")}, QDir::Dirs)) {
            QFile siblings(cpus.filePath(cpu + QStringLiteral("/topology/core_cpus_list")));
            if (!siblings.open(QIODevice::ReadOnly))
                siblings.setFileName(
                    cpus.filePath(cpu + QStringLiteral("/topology/thread_siblings_list")));
            if (siblings.isOpen() || siblings.open(QIODevice::ReadOnly))
                cores.insert(QString::fromLatin1(siblings.readAll()).trimmed());
        }
        if (!cores.isEmpty())
            facts.physicalCpuCount = static_cast<int>(cores.size());
        const auto nvidia = makeNvidiaManagement();
        facts.gpus = probeLinuxGpus(LinuxProbeRoots::defaults(), nvidia.get());
        facts.availableBackends = acceleratorBackends(facts.gpus);
#elif defined(Q_OS_WIN)
        MEMORYSTATUSEX memory{};
        memory.dwLength = sizeof(memory);
        if (GlobalMemoryStatusEx(&memory))
            facts.systemRamBytes = static_cast<qint64>(memory.ullTotalPhys);
        // GPU enumeration on Windows needs DXGI and is not done; only the CPU path is known.
        facts.availableBackends = {QStringLiteral("CPU")};
#endif
        return facts;
    }
};

} // namespace

QJsonObject hardwareFactsJson(const HardwareFacts& facts) {
    const auto optionalBytes = [](const std::optional<qint64>& value) {
        return value ? QJsonValue(double(*value)) : QJsonValue();
    };
    QJsonArray gpus;
    for (const auto& gpu : facts.gpus)
        gpus.append(
            QJsonObject{{QStringLiteral("name"), gpu.name},
                        {QStringLiteral("vendor_id"), gpu.vendorId},
                        {QStringLiteral("device_id"), gpu.deviceId},
                        {QStringLiteral("pci_address"), gpu.pciAddress},
                        {QStringLiteral("driver"), gpu.driver},
                        {QStringLiteral("vram_bytes"), optionalBytes(gpu.reportedVramBytes)},
                        {QStringLiteral("backends"), QJsonArray::fromStringList(gpu.backends)},
                        {QStringLiteral("primary_display"), gpu.primaryDisplay}});
    return {{QStringLiteral("os"), facts.operatingSystem},
            {QStringLiteral("cpu_architecture"), facts.cpuArchitecture},
            {QStringLiteral("logical_cpus"), facts.logicalCpuCount},
            {QStringLiteral("physical_cpus"),
             facts.physicalCpuCount ? QJsonValue(*facts.physicalCpuCount) : QJsonValue()},
            {QStringLiteral("ram_bytes"), optionalBytes(facts.systemRamBytes)},
            {QStringLiteral("backends"), QJsonArray::fromStringList(facts.availableBackends)},
            {QStringLiteral("gpus"), gpus}};
}

HardwareCapabilityService::HardwareCapabilityService(std::unique_ptr<IHardwarePlatformAdapter> adapter)
    : adapter_(adapter ? std::move(adapter) : std::make_unique<NativeHardwareAdapter>()) {
    refresh();
}

const HardwareFacts& HardwareCapabilityService::facts() const { return facts_; }
void HardwareCapabilityService::refresh() { facts_ = adapter_->collect(); }

} // namespace sentinel::core
