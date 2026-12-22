// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/model/LinuxHardwareProbe.h"
#include "sentinel/core/resource/ResourceBudget.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>
#include <QTextStream>

namespace sentinel::core {
namespace {

QString readTrimmed(const QString& path, qint64 limit = 4096) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QString::fromUtf8(file.read(limit)).trimmed();
}

QString shortVendorName(const QString& vendorId) {
    if (vendorId == QLatin1String("0x10de"))
        return QStringLiteral("NVIDIA");
    if (vendorId == QLatin1String("0x1002"))
        return QStringLiteral("AMD");
    if (vendorId == QLatin1String("0x8086"))
        return QStringLiteral("Intel");
    return {};
}

// Looks up vendor and device names in a pci.ids database. Device entries are only searched
// inside the matching vendor block (the same device ID appears under other vendors).
QString pciName(const QStringList& files, const QString& vendorId, const QString& deviceId) {
    const auto vendor = vendorId.mid(2).toLower();
    const auto device = deviceId.mid(2).toLower();
    if (vendor.size() != 4 || device.size() != 4)
        return {};
    for (const auto& path : files) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
            continue;
        QTextStream in(&file);
        QString vendorName;
        bool inVendor = false;
        while (!in.atEnd()) {
            const auto line = in.readLine();
            if (line.isEmpty() || line.startsWith(QLatin1Char('#')))
                continue;
            if (!line.startsWith(QLatin1Char('\t'))) {
                if (inVendor)
                    break; // next vendor block: device not listed
                if (line.startsWith(vendor + QLatin1String("  "))) {
                    inVendor = true;
                    vendorName = line.mid(6).trimmed();
                }
                continue;
            }
            if (inVendor && !line.startsWith(QLatin1String("\t\t")) &&
                line.mid(1).startsWith(device + QLatin1String("  "))) {
                const auto shortName = shortVendorName(vendorId);
                return (shortName.isEmpty() ? vendorName : shortName) + QLatin1Char(' ') +
                       line.mid(7).trimmed();
            }
        }
        if (inVendor)
            return {};
    }
    return {};
}

bool hasLibrary(const QStringList& dirs, const QString& prefix) {
    for (const auto& dir : dirs) {
        if (!QDir(dir)
                 .entryList({prefix + QStringLiteral("*")}, QDir::Files | QDir::System)
                 .isEmpty())
            return true;
    }
    return false;
}

bool hasIcd(const QStringList& dirs, const QStringList& keys) {
    for (const auto& dir : dirs) {
        for (const auto& name : QDir(dir).entryList({QStringLiteral("*.json")}, QDir::Files)) {
            for (const auto& key : keys)
                if (name.startsWith(key))
                    return true;
        }
    }
    return false;
}

QStringList backendsFor(const GpuDeviceFacts& gpu, const LinuxProbeRoots& roots) {
    QStringList result;
    const bool vulkanLoader = hasLibrary(roots.libraryDirs, QStringLiteral("libvulkan.so"));
    QStringList icdKeys;
    if (gpu.driver == QLatin1String("nvidia")) {
        if (hasLibrary(roots.libraryDirs, QStringLiteral("libcuda.so")))
            result << QStringLiteral("CUDA");
        icdKeys << QStringLiteral("nvidia");
    } else if (gpu.driver == QLatin1String("amdgpu")) {
        // A HIP runtime and the KFD compute node only mean ROCm is installed; whether this
        // GPU is a supported ROCm target is not knowable from files and is left to the runtime.
        if (QFileInfo::exists(QDir(roots.devRoot).filePath(QStringLiteral("kfd"))) &&
            hasLibrary(roots.libraryDirs, QStringLiteral("libamdhip64.so")))
            result << QStringLiteral("ROCm");
        icdKeys << QStringLiteral("radeon_icd") << QStringLiteral("amd_icd");
    } else if (gpu.driver == QLatin1String("i915") || gpu.driver == QLatin1String("xe")) {
        icdKeys << QStringLiteral("intel_icd") << QStringLiteral("intel_hasvk_icd");
    } else if (gpu.driver == QLatin1String("nouveau")) {
        icdKeys << QStringLiteral("nouveau_icd");
    }
    // A Vulkan ICD manifest alone proves nothing (Mesa installs all of them); it must match
    // this GPU's driver and the loader must be present.
    if (vulkanLoader && !icdKeys.isEmpty() && hasIcd(roots.vulkanIcdDirs, icdKeys))
        result << QStringLiteral("Vulkan");
    return result;
}

} // namespace

LinuxProbeRoots LinuxProbeRoots::defaults() {
    LinuxProbeRoots roots;
    roots.pciIdsFiles = {
        QStringLiteral("/usr/share/hwdata/pci.ids"), QStringLiteral("/usr/share/misc/pci.ids"),
        QStringLiteral("/usr/share/pci.ids"), QStringLiteral("/usr/local/share/hwdata/pci.ids")};
    roots.vulkanIcdDirs = {QStringLiteral("/usr/share/vulkan/icd.d"),
                           QStringLiteral("/etc/vulkan/icd.d"),
                           QStringLiteral("/usr/local/share/vulkan/icd.d")};
    roots.libraryDirs = {QStringLiteral("/usr/lib64"),
                         QStringLiteral("/usr/lib"),
                         QStringLiteral("/usr/lib/x86_64-linux-gnu"),
                         QStringLiteral("/usr/lib/aarch64-linux-gnu"),
                         QStringLiteral("/lib64"),
                         QStringLiteral("/lib/x86_64-linux-gnu"),
                         QStringLiteral("/opt/rocm/lib"),
                         QStringLiteral("/usr/local/cuda/lib64")};
    return roots;
}

QList<GpuDeviceFacts> probeLinuxGpus(const LinuxProbeRoots& roots, INvidiaManagement* nvidia) {
    QList<GpuDeviceFacts> gpus;
    QSet<QString> seen;
    static const QRegularExpression cardPattern(QStringLiteral("^card\\d+$"));
    const QDir drm(QDir(roots.sysRoot).filePath(QStringLiteral("class/drm")));
    for (const auto& card :
         drm.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::System, QDir::Name)) {
        if (!cardPattern.match(card).hasMatch())
            continue;
        const QDir device(drm.filePath(card + QStringLiteral("/device")));
        GpuDeviceFacts gpu;
        gpu.vendorId = readTrimmed(device.filePath(QStringLiteral("vendor"))).toLower();
        gpu.deviceId = readTrimmed(device.filePath(QStringLiteral("device"))).toLower();
        if (gpu.vendorId.isEmpty())
            continue;
        gpu.pciAddress =
            QFileInfo(device.absolutePath()).canonicalFilePath().section(QLatin1Char('/'), -1);
        if (gpu.pciAddress.isEmpty())
            gpu.pciAddress = card;
        if (seen.contains(gpu.pciAddress))
            continue;
        seen.insert(gpu.pciAddress);
        gpu.driver =
            QFileInfo(QFileInfo(device.filePath(QStringLiteral("driver"))).canonicalFilePath())
                .fileName();
        gpu.primaryDisplay =
            readTrimmed(device.filePath(QStringLiteral("boot_vga"))) == QLatin1String("1");
        bool ok = false;
        const auto vram =
            readTrimmed(device.filePath(QStringLiteral("mem_info_vram_total"))).toLongLong(&ok);
        if (ok && vram > 0)
            gpu.reportedVramBytes = vram;
        if (gpu.driver == QLatin1String("nvidia")) {
            const auto info = readTrimmed(
                QDir(roots.procRoot)
                    .filePath(
                        QStringLiteral("driver/nvidia/gpus/%1/information").arg(gpu.pciAddress)));
            for (const auto& line : info.split(QLatin1Char('\n')))
                if (line.startsWith(QLatin1String("Model:")))
                    gpu.name = line.mid(6).trimmed();
            const bool asleep =
                readTrimmed(device.filePath(QStringLiteral("power/runtime_status"))) ==
                QLatin1String("suspended");
            if (nvidia && !asleep) {
                if (const auto reading = nvidia->read(gpu.pciAddress);
                    reading && reading->vramTotalBytes)
                    gpu.reportedVramBytes = reading->vramTotalBytes;
            }
        }
        if (gpu.name.isEmpty())
            gpu.name = pciName(roots.pciIdsFiles, gpu.vendorId, gpu.deviceId);
        if (gpu.name.isEmpty())
            gpu.name = QStringLiteral("PCI GPU %1:%2").arg(gpu.vendorId, gpu.deviceId);
        gpu.backends = backendsFor(gpu, roots);
        gpu.backend = gpu.backends.value(0);
        gpus.append(gpu);
    }
    return gpus;
}

QStringList acceleratorBackends(const QList<GpuDeviceFacts>& gpus) {
    QStringList result;
    for (const auto* name : {"CUDA", "ROCm", "Metal", "Vulkan"}) {
        for (const auto& gpu : gpus) {
            if (gpu.backends.contains(QLatin1String(name))) {
                result << QString::fromLatin1(name);
                break;
            }
        }
    }
    result << QStringLiteral("CPU");
    return result;
}

} // namespace sentinel::core
