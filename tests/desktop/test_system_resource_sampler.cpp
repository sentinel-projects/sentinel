// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/desktop/SystemResourceSampler.h"

#include <QDir>
#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

using namespace sentinel::desktop;

namespace {

void writeFile(const QString& path, const QByteArray& text) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(text);
}

} // namespace

class TestSystemResourceSampler : public QObject {
    Q_OBJECT

private slots:
    void procStatGivesBusyShare() {
        const auto before = resources::parseProcStat("cpu  100 0 100 800 0 0 0 0 0 0\ncpu0 1 2 3 4\n");
        const auto after = resources::parseProcStat("cpu  200 0 200 900 100 0 0 0 0 0\n");
        QVERIFY(before && after);
        // 400 jiffies passed, 200 of them idle or waiting on I/O.
        QCOMPARE(*resources::cpuPercent(*before, *after), 50.0);
        QVERIFY(!resources::cpuPercent(*after, *after));
        QVERIFY(!resources::parseProcStat("intr 1 2 3\n"));
    }

    void memInfoUsesAvailableNotFree() {
        const auto memory = resources::parseMemInfo(
            "MemTotal:       16000000 kB\nMemFree:          500000 kB\nMemAvailable:    6000000 kB\n");
        QVERIFY(memory);
        QCOMPARE(memory->totalBytes, qint64(16000000) * 1024);
        QCOMPARE(memory->availableBytes, qint64(6000000) * 1024);
        QVERIFY(!resources::parseMemInfo("MemTotal: 1 kB\n"));
    }

    void processorTemperatureIsThePackageSensor() {
        QTemporaryDir root;
        writeFile(root.filePath("class/hwmon/hwmon0/name"), "acpitz\n");
        writeFile(root.filePath("class/hwmon/hwmon0/temp1_input"), "30000\n");
        writeFile(root.filePath("class/hwmon/hwmon1/name"), "k10temp\n");
        writeFile(root.filePath("class/hwmon/hwmon1/temp1_input"), "61500\n");
        writeFile(root.filePath("class/hwmon/hwmon1/temp1_label"), "Tctl\n");
        writeFile(root.filePath("class/hwmon/hwmon1/temp3_input"), "40000\n");
        writeFile(root.filePath("class/hwmon/hwmon1/temp3_label"), "Tccd1\n");
        QCOMPARE(*resources::cpuTemperature(root.path()), 61.5);

        QTemporaryDir empty;
        QVERIFY(!resources::cpuTemperature(empty.path()));
    }

    void amdGpuPicksTheCardWithMostVideoMemory() {
        QTemporaryDir root;
        const QString small = root.filePath("class/drm/card0/device/");
        writeFile(small + "vendor", "0x1002\n");
        writeFile(small + "mem_info_vram_total", "536870912\n");
        writeFile(small + "mem_info_vram_used", "1000\n");
        const QString big = root.filePath("class/drm/card1/device/");
        writeFile(big + "vendor", "0x1002\n");
        writeFile(big + "mem_info_vram_total", "8589934592\n");
        writeFile(big + "mem_info_vram_used", "2147483648\n");
        writeFile(big + "gpu_busy_percent", "37\n");
        writeFile(big + "hwmon/hwmon5/temp1_input", "55000\n");
        writeFile(root.filePath("class/drm/card1-eDP-1/status"), "connected\n");

        const auto gpu = resources::amdGpu(root.path());
        QVERIFY(gpu);
        QCOMPARE(*gpu->vramTotalBytes, qint64(8589934592));
        QCOMPARE(*gpu->vramUsedBytes, qint64(2147483648));
        QCOMPARE(*gpu->percent, 37.0);
        QCOMPARE(*gpu->temperatureC, 55.0);
    }

    void suspendedNvidiaGpuIsAsleep() {
        QTemporaryDir root;
        const QString display = root.filePath("bus/pci/devices/0000:01:00.0/");
        writeFile(display + "vendor", "0x10de\n");
        writeFile(display + "class", "0x030000\n");
        writeFile(display + "power/runtime_status", "suspended\n");
        const QString audio = root.filePath("bus/pci/devices/0000:01:00.1/");
        writeFile(audio + "vendor", "0x10de\n");
        writeFile(audio + "class", "0x040300\n");
        writeFile(audio + "power/runtime_status", "active\n");
        QVERIFY(resources::nvidiaGpuAsleep(root.path()));

        writeFile(display + "power/runtime_status", "active\n");
        QVERIFY(!resources::nvidiaGpuAsleep(root.path()));

        QTemporaryDir none;
        QVERIFY(!resources::nvidiaGpuAsleep(none.path()));
    }

    void samplesOnlyWhileActiveAndLeavesMissingValuesOut() {
        QTemporaryDir proc;
        QTemporaryDir sys;
        writeFile(proc.filePath("stat"), "cpu  100 0 100 800 0 0 0 0\n");
        writeFile(proc.filePath("meminfo"), "MemTotal: 2097152 kB\nMemAvailable: 1048576 kB\n");

        SystemResourceSampler sampler(nullptr, sys.path(), proc.path());
        QVERIFY(sampler.metrics().isEmpty());
        QSignalSpy changed(&sampler, &SystemResourceSampler::metricsChanged);
        sampler.setActive(true);
        QVERIFY(sampler.active());
        QCOMPARE(changed.count(), 1);

        auto metrics = sampler.metrics();
        QCOMPARE(metrics.value("ramTotalGb").toDouble(), 2.0);
        QCOMPARE(metrics.value("ramUsedGb").toDouble(), 1.0);
        // One reading cannot give a processor share; no sensor, no temperature.
        QVERIFY(!metrics.contains("cpuPercent"));
        QVERIFY(!metrics.contains("cpuTemperatureC"));

        writeFile(proc.filePath("stat"), "cpu  200 0 200 900 100 0 0 0\n");
        sampler.sampleNow();
        QCOMPARE(sampler.metrics().value("cpuPercent").toDouble(), 50.0);

        sampler.setActive(false);
        QVERIFY(!sampler.active());
    }
};

QTEST_GUILESS_MAIN(TestSystemResourceSampler)
#include "test_system_resource_sampler.moc"
