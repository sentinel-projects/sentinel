// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

// SEN-RT-001: the Linux GPU probe reads a synthetic sysfs/procfs tree shaped like a hybrid
// laptop (AMD integrated + NVIDIA discrete) plus an Intel GPU, so it runs on any platform.

#include "sentinel/core/model/LinuxHardwareProbe.h"

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

using namespace sentinel::core;

namespace {

bool write(const QString& path, const QByteArray& content) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(content) == content.size();
}

class Tree {
public:
    Tree() {
        roots.sysRoot = dir.filePath("sys");
        roots.procRoot = dir.filePath("proc");
        roots.devRoot = dir.filePath("dev");
        roots.pciIdsFiles = {dir.filePath("missing/pci.ids"), dir.filePath("hwdata/pci.ids")};
        roots.vulkanIcdDirs = {dir.filePath("icd")};
        roots.libraryDirs = {dir.filePath("lib")};
        QDir().mkpath(roots.devRoot);
        QDir().mkpath(dir.filePath("icd"));
        QDir().mkpath(dir.filePath("lib"));
    }
    // A PCI GPU at `address` bound to `driver`, exposed as /sys/class/drm/<card> through a
    // `device` symlink like the real sysfs, with one connector entry that must be ignored.
    bool gpu(const QString& card, const QString& address, const QByteArray& vendor,
             const QByteArray& device, const QString& driver, bool bootVga,
             const QByteArray& vram = {}) {
        const auto pci = dir.filePath("sys/devices/pci0000:00/" + address);
        const auto drivers = dir.filePath("sys/bus/pci/drivers/" + driver);
        QDir().mkpath(drivers);
        QDir().mkpath(dir.filePath("sys/class/drm/" + card));
        QDir().mkpath(dir.filePath("sys/class/drm/" + card + "-DP-1"));
        bool ok = write(pci + "/vendor", vendor + "\n") && write(pci + "/device", device + "\n") &&
                  write(pci + "/boot_vga", bootVga ? "1\n" : "0\n") &&
                  QFile::link(drivers, pci + "/driver") &&
                  QFile::link(pci, dir.filePath("sys/class/drm/" + card + "/device"));
        if (!vram.isEmpty())
            ok = ok && write(pci + "/mem_info_vram_total", vram + "\n");
        return ok;
    }
    QTemporaryDir dir;
    LinuxProbeRoots roots;
};

const QByteArray pciIds = "# comment\n"
                          "1002  Advanced Micro Devices, Inc. [AMD/ATI]\n"
                          "\t1900  HawkPoint1 [Radeon 760M / 780M Graphics]\n"
                          "\t\t17aa 3cf8  Subsystem entry\n"
                          "10de  NVIDIA Corporation\n"
                          "\t28e0  AD107M [GeForce RTX 4060 Max-Q / Mobile]\n"
                          "10ee  Xilinx Corporation\n"
                          "\t1900  Unrelated device with the same ID\n"
                          "8086  Intel Corporation\n"
                          "\t46a6  Alder Lake-P GT2\n";

} // namespace

class HardwareProbeTest final : public QObject {
    Q_OBJECT

private slots:
    void hybridLaptopIsReportedHonestly() {
        Tree tree;
        QVERIFY(tree.dir.isValid());
        QVERIFY(
            tree.gpu("card1", "0000:65:00.0", "0x1002", "0x1900", "amdgpu", false, "536870912"));
        QVERIFY(tree.gpu("card2", "0000:01:00.0", "0x10de", "0x28e0", "nvidia", true));
        QVERIFY(tree.gpu("card3", "0000:00:02.0", "0x8086", "0xa7a0", "i915", false));
        QVERIFY(write(tree.dir.filePath("hwdata/pci.ids"), pciIds));
        QVERIFY(write(tree.dir.filePath("proc/driver/nvidia/gpus/0000:01:00.0/information"),
                      "Model: \t\t NVIDIA GeForce RTX 4060 Laptop GPU\nIRQ: 117\n"));
        QVERIFY(write(tree.dir.filePath("dev/kfd"), {}));
        for (const auto* lib : {"libcuda.so.1", "libvulkan.so.1", "libamdhip64.so.7"})
            QVERIFY(write(tree.dir.filePath(QStringLiteral("lib/") + lib), {}));
        // Mesa-style: manifests for drivers that are not all in use; Intel has none here.
        for (const auto* icd : {"nvidia_icd.json", "radeon_icd.x86_64.json", "lvp_icd.json"})
            QVERIFY(write(tree.dir.filePath(QStringLiteral("icd/") + icd), "{}"));

        const auto gpus = probeLinuxGpus(tree.roots);
        QCOMPARE(gpus.size(), 3); // connectors are not GPUs

        const auto& amd = gpus.at(0);
        QCOMPARE(amd.pciAddress, QString("0000:65:00.0"));
        QCOMPARE(amd.driver, QString("amdgpu"));
        QCOMPARE(amd.name, QString("AMD HawkPoint1 [Radeon 760M / 780M Graphics]"));
        QCOMPARE(amd.reportedVramBytes.value_or(-1), qint64(536870912));
        QCOMPARE(amd.backends, (QStringList{"ROCm", "Vulkan"}));
        QCOMPARE(amd.backend, QString("ROCm"));
        QVERIFY(!amd.primaryDisplay);

        const auto& nvidia = gpus.at(1);
        QCOMPARE(nvidia.name, QString("NVIDIA GeForce RTX 4060 Laptop GPU"));
        QVERIFY(!nvidia.reportedVramBytes); // not exposed by the proprietary driver: unknown
        QCOMPARE(nvidia.backends, (QStringList{"CUDA", "Vulkan"}));
        QVERIFY(nvidia.primaryDisplay);

        const auto& intel = gpus.at(2);
        QCOMPARE(intel.driver, QString("i915"));
        QCOMPARE(intel.name, QString("PCI GPU 0x8086:0xa7a0")); // not in pci.ids: no guess
        QVERIFY(intel.backends.isEmpty());                      // no matching Vulkan ICD

        QCOMPARE(acceleratorBackends(gpus), (QStringList{"CUDA", "ROCm", "Vulkan", "CPU"}));
    }

    void backendsNeedTheirRuntimeNotJustAManifest() {
        Tree tree;
        QVERIFY(tree.gpu("card0", "0000:03:00.0", "0x1002", "0x1900", "amdgpu", true));
        QVERIFY(tree.gpu("card1", "0000:01:00.0", "0x10de", "0x28e0", "nvidia", false));
        // ICD manifests and a HIP library, but no Vulkan loader, no libcuda and no /dev/kfd.
        QVERIFY(write(tree.dir.filePath("icd/radeon_icd.x86_64.json"), "{}"));
        QVERIFY(write(tree.dir.filePath("icd/nvidia_icd.json"), "{}"));
        QVERIFY(write(tree.dir.filePath("lib/libamdhip64.so"), {}));
        const auto gpus = probeLinuxGpus(tree.roots);
        QCOMPARE(gpus.size(), 2);
        for (const auto& gpu : gpus) {
            QVERIFY2(gpu.backends.isEmpty(), qPrintable(gpu.backends.join(',')));
            QVERIFY(gpu.backend.isEmpty());
        }
        // No pci.ids database at all: the identity is shown, not a guessed name.
        QCOMPARE(gpus.at(0).name, QString("PCI GPU 0x1002:0x1900"));
        QCOMPARE(acceleratorBackends(gpus), QStringList{"CPU"});
    }

    // Real system smoke check: never crashes and every reported GPU has a PCI identity and a
    // name. Facts are logged for manual comparison; nothing machine-specific is asserted.
    void realSystemSmoke() {
#ifndef Q_OS_LINUX
        QSKIP("Linux probe");
#endif
        const auto gpus = probeLinuxGpus(LinuxProbeRoots::defaults());
        for (const auto& gpu : gpus) {
            QVERIFY(gpu.vendorId.startsWith("0x"));
            QVERIFY(!gpu.name.isEmpty());
            qInfo().noquote() << "GPU" << gpu.pciAddress << gpu.driver << gpu.name << "vram"
                              << (gpu.reportedVramBytes ? QString::number(*gpu.reportedVramBytes)
                                                        : QStringLiteral("unknown"))
                              << "backends" << gpu.backends.join(',')
                              << (gpu.primaryDisplay ? "primary" : "");
        }
        qInfo().noquote() << "backends" << acceleratorBackends(gpus).join(',');
    }

    void missingSysfsYieldsNoGpus() {
        LinuxProbeRoots roots;
        QTemporaryDir empty;
        roots.sysRoot = empty.filePath("absent");
        QVERIFY(probeLinuxGpus(roots).isEmpty());
        QCOMPARE(acceleratorBackends({}), QStringList{"CPU"});
    }
};

QTEST_GUILESS_MAIN(HardwareProbeTest)
#include "test_hardware_probe.moc"
