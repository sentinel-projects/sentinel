// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/resource/ResourceBudget.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QTemporaryDir>
#include <QtTest>

using namespace sentinel::core;

namespace {

void put(const QString& path, const QByteArray& text) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(text);
}

// A fake /sys and /proc for one machine.
struct Machine {
    QTemporaryDir sys;
    QTemporaryDir proc;

    Machine() {
        put(proc.filePath("stat"), "cpu  100 0 100 800 0 0 0 0\n");
        put(proc.filePath("meminfo"),
            "MemTotal: 16777216 kB\nMemFree: 1000 kB\nMemAvailable: 8388608 kB\n");
    }
    QString card(int index, const QByteArray& vendor, const QByteArray& driver,
                 const QByteArray& address) {
        const QString device = sys.filePath(QStringLiteral("class/drm/card%1/device/").arg(index));
        put(device + "vendor", vendor + "\n");
        put(device + "uevent", "DRIVER=" + driver + "\nPCI_SLOT_NAME=" + address + "\n");
        return device;
    }
    void hwmon(int index, const QByteArray& name, const QByteArray& label,
               const QByteArray& milli) {
        const QString dir = sys.filePath(QStringLiteral("class/hwmon/hwmon%1/").arg(index));
        put(dir + "name", name + "\n");
        put(dir + "temp1_input", milli + "\n");
        if (!label.isEmpty())
            put(dir + "temp1_label", label + "\n");
    }
    void supply(const QString& name, const QList<QPair<QByteArray, QByteArray>>& values) {
        for (const auto& [key, value] : values)
            put(sys.filePath("class/power_supply/" + name + "/" + key), value + "\n");
    }
    ResourceBudgetSampler::Roots roots() const {
        return {sys.path(), proc.path(), sys.path()};
    }
};

class FakeNvidia final : public INvidiaManagement {
public:
    int reads = 0;
    std::optional<Reading> read(const QString& pciAddress) override {
        ++reads;
        lastAddress = pciAddress;
        Reading reading;
        reading.name = QStringLiteral("GeForce RTX 4060 Laptop GPU");
        reading.busyPercent = 42.0;
        reading.vramUsedBytes = qint64(6) << 30;
        reading.vramTotalBytes = qint64(8) << 30;
        reading.temperatureC = 66.0;
        return reading;
    }
    QString lastAddress;
};

} // namespace

class TestResourceBudget : public QObject {
    Q_OBJECT

private slots:
    void procStatGivesBusyShare() {
        const auto before = budget::parseProcStat("cpu  100 0 100 800 0 0 0 0 0 0\ncpu0 1 2 3 4\n");
        const auto after = budget::parseProcStat("cpu  200 0 200 900 100 0 0 0 0 0\n");
        QVERIFY(before && after);
        // 400 jiffies passed, 200 of them idle or waiting on I/O.
        QCOMPARE(*budget::cpuPercent(*before, *after), 50.0);
        QVERIFY(!budget::cpuPercent(*after, *after));
        QVERIFY(!budget::parseProcStat("intr 1 2 3\n"));
    }

    void memInfoUsesAvailableNotFree() {
        const auto memory = budget::parseMemInfo("MemTotal:       16000000 kB\nMemFree:          "
                                                 "500000 kB\nMemAvailable:    6000000 kB\n");
        QVERIFY(memory);
        QCOMPARE(memory->totalBytes, qint64(16000000) * 1024);
        QCOMPARE(memory->availableBytes, qint64(6000000) * 1024);
        QVERIFY(!budget::parseMemInfo("MemTotal: 1 kB\n"));
    }

    void processorTemperatureIsThePackageSensor() {
        Machine amd;
        amd.hwmon(0, "acpitz", "", "30000");
        amd.hwmon(1, "k10temp", "Tctl", "61500");
        QCOMPARE(*budget::cpuTemperature(amd.sys.path()), 61.5);

        Machine intel;
        intel.hwmon(0, "coretemp", "Package id 0", "48000");
        QCOMPARE(*budget::cpuTemperature(intel.sys.path()), 48.0);

        // A board sensor alone is not the processor.
        Machine board;
        board.hwmon(0, "acpitz", "", "30000");
        QVERIFY(!budget::cpuTemperature(board.sys.path()));
    }

    void powerFollowsTheMainsAdapter() {
        Machine laptop;
        laptop.supply(
            "BAT1",
            {{"type", "Battery"}, {"present", "1"}, {"capacity", "64"}, {"status", "Charging"}});
        laptop.supply("ACAD", {{"type", "Mains"}, {"online", "1"}});
        laptop.supply("hidpp_battery_0",
                      {{"type", "Battery"}, {"scope", "Device"}, {"capacity", "5"}});
        auto power = budget::powerState(laptop.sys.path());
        QVERIFY(power.batteryPresent);
        QCOMPARE(*power.onBattery, false);
        QCOMPARE(*power.batteryPercent, 64.0); // not the mouse

        laptop.supply("ACAD", {{"online", "0"}});
        QCOMPARE(*budget::powerState(laptop.sys.path()).onBattery, true);

        Machine desktop;
        power = budget::powerState(desktop.sys.path());
        QVERIFY(!power.batteryPresent);
        QCOMPARE(*power.onBattery, false);
        QVERIFY(!power.batteryPercent);
    }

    // Hybrid laptop: AMD integrated GPU plus an NVIDIA GPU that the kernel has powered down.
    void sleepingNvidiaIsNotWoken() {
        Machine laptop;
        const QString amd = laptop.card(1, "0x1002", "amdgpu", "0000:65:00.0");
        put(amd + "mem_info_vram_total", "536870912\n");
        put(amd + "mem_info_vram_used", "268435456\n");
        put(amd + "gpu_busy_percent", "3\n");
        const QString nvidia = laptop.card(2, "0x10de", "nvidia", "0000:01:00.0");
        put(nvidia + "power/runtime_status", "suspended\n");

        auto fake = std::make_unique<FakeNvidia>();
        auto* nvml = fake.get();
        ResourceBudgetSampler sampler(laptop.roots(), std::move(fake));
        sampler.setMinimumIntervalMs(0);

        auto result = sampler.sample();
        QCOMPARE(nvml->reads, 0);
        QCOMPARE(result.gpus.size(), 2);
        const auto& asleep = result.gpus.at(result.computeGpuIndex());
        QCOMPARE(asleep.pciAddress, QStringLiteral("0000:01:00.0"));
        QVERIFY(asleep.asleep);
        QCOMPARE(*asleep.busyPercent, 0.0);
        QVERIFY(!asleep.vramUsedBytes);

        // Awake: read once, then its total is remembered while it sleeps again.
        put(nvidia + "power/runtime_status", "active\n");
        result = sampler.sample();
        QCOMPARE(nvml->reads, 1);
        QCOMPARE(nvml->lastAddress, QStringLiteral("0000:01:00.0"));
        const auto& awake = result.gpus.at(result.computeGpuIndex());
        QCOMPARE(awake.name, QStringLiteral("GeForce RTX 4060 Laptop GPU"));
        QCOMPARE(*awake.vramUsedBytes, qint64(6) << 30);
        QCOMPARE(*awake.temperatureC, 66.0);

        put(nvidia + "power/runtime_status", "suspended\n");
        result = sampler.sample();
        QCOMPARE(nvml->reads, 1);
        const auto& again = result.gpus.at(result.computeGpuIndex());
        QCOMPARE(*again.vramTotalBytes, qint64(8) << 30);
        QVERIFY(!again.vramUsedBytes);
        QVERIFY(!again.temperatureC);
    }

    void amdDesktopReportsItsOwnMemory() {
        Machine desktop;
        const QString gpu = desktop.card(0, "0x1002", "amdgpu", "0000:03:00.0");
        put(gpu + "mem_info_vram_total", "17179869184\n");
        put(gpu + "mem_info_vram_used", "4294967296\n");
        put(gpu + "gpu_busy_percent", "37\n");
        put(gpu + "hwmon/hwmon4/temp1_input", "55000\n");
        put(desktop.sys.filePath("class/drm/card0-DP-1/status"), "connected\n");

        ResourceBudgetSampler sampler(desktop.roots(), nullptr);
        const auto result = sampler.sample();
        QCOMPARE(result.gpus.size(), 1);
        const auto& amd = result.gpus.first();
        QCOMPARE(amd.driver, QStringLiteral("amdgpu"));
        QVERIFY(!amd.sharedMemory);
        QCOMPARE(*amd.vramTotalBytes, qint64(16) << 30);
        QCOMPARE(*amd.vramUsedBytes, qint64(4) << 30);
        QCOMPARE(*amd.busyPercent, 37.0);
        QCOMPARE(*amd.temperatureC, 55.0);
    }

    // Thin laptop: Intel integrated graphics share system memory; an Intel Arc card does not.
    void intelIntegratedSharesSystemMemory() {
        Machine laptop;
        laptop.card(0, "0x8086", "i915", "0000:00:02.0");
        laptop.card(1, "0x8086", "xe", "0000:03:00.0");
        ResourceBudgetSampler sampler(laptop.roots(), nullptr);
        const auto result = sampler.sample();
        QCOMPARE(result.gpus.size(), 2);
        QVERIFY(result.gpus.at(0).sharedMemory);
        QVERIFY(!result.gpus.at(0).vramTotalBytes);
        QVERIFY(!result.gpus.at(1).sharedMemory);
        QCOMPARE(result.computeGpuIndex(), 1);
    }

    void processorOnlyMachineHasNoGpu() {
        Machine server;
        ResourceBudgetSampler sampler(server.roots(), nullptr);
        sampler.setMinimumIntervalMs(0);
        auto result = sampler.sample();
        QVERIFY(result.gpus.isEmpty());
        QCOMPARE(result.computeGpuIndex(), -1);
        QCOMPARE(*result.ramTotalBytes, qint64(16) << 30);
        QCOMPARE(*result.ramAvailableBytes, qint64(8) << 30);
        // One reading cannot give a processor share.
        QVERIFY(!result.cpuPercent);

        put(server.proc.filePath("stat"), "cpu  200 0 200 900 100 0 0 0\n");
        result = sampler.sample();
        QCOMPARE(*result.cpuPercent, 50.0);

        const auto json = resourceBudgetJson(result);
        QCOMPARE(json.value("compute_gpu").toInt(), -1);
        QCOMPARE(json.value("cpu").toObject().value("percent").toDouble(), 50.0);
        QVERIFY(json.value("cpu").toObject().value("temperature_c").isNull());
        QCOMPARE(json.value("gpus").toArray().size(), 0);
    }

    void readingsAreSharedWithinTheInterval() {
        Machine machine;
        ResourceBudgetSampler sampler(machine.roots(), nullptr);
        sampler.setMinimumIntervalMs(60000);
        const auto first = sampler.sample();
        put(machine.proc.filePath("meminfo"), "MemTotal: 1048576 kB\nMemAvailable: 1024 kB\n");
        QCOMPARE(*sampler.sample().ramTotalBytes, *first.ramTotalBytes);
    }
};

QTEST_GUILESS_MAIN(TestResourceBudget)
#include "test_resource_budget.moc"
