// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/resource/ResourceBudget.h"
#include "sentinel/desktop/SystemResourceSampler.h"

#include <QJsonArray>
#include <QtTest>

using namespace sentinel::desktop;

class TestSystemResourceSampler : public QObject {
    Q_OBJECT

private slots:
    // The panel shows the GPU the daemon picked, in GiB, and leaves unknown values out.
    void mapsTheDaemonBudgetToPanelKeys() {
        sentinel::core::ResourceBudget budget;
        budget.cpuPercent = 25.0;
        budget.ramTotalBytes = qint64(16) << 30;
        budget.ramAvailableBytes = qint64(6) << 30;
        budget.diskTotalBytes = qint64(500) << 30;
        budget.diskAvailableBytes = qint64(100) << 30;
        budget.batteryPresent = true;
        budget.onBattery = true;
        budget.batteryPercent = 40.0;
        sentinel::core::GpuBudget integrated;
        integrated.vendorId = QStringLiteral("0x1002");
        integrated.name = QStringLiteral("AMD");
        integrated.vramTotalBytes = qint64(512) << 20;
        sentinel::core::GpuBudget discrete;
        discrete.vendorId = QStringLiteral("0x10de");
        discrete.name = QStringLiteral("GeForce RTX 4060 Laptop GPU");
        discrete.busyPercent = 30.0;
        discrete.vramUsedBytes = qint64(2) << 30;
        discrete.vramTotalBytes = qint64(8) << 30;
        budget.gpus = {integrated, discrete};

        const auto metrics =
            SystemResourceSampler::metricsFromBudget(sentinel::core::resourceBudgetJson(budget));
        QCOMPARE(metrics.value("cpuPercent").toDouble(), 25.0);
        QVERIFY(!metrics.contains("cpuTemperatureC"));
        QCOMPARE(metrics.value("ramTotalGb").toDouble(), 16.0);
        QCOMPARE(metrics.value("ramUsedGb").toDouble(), 10.0);
        QCOMPARE(metrics.value("diskUsedGb").toDouble(), 400.0);
        QCOMPARE(metrics.value("onBattery").toBool(), true);
        QCOMPARE(metrics.value("batteryPercent").toDouble(), 40.0);
        QCOMPARE(metrics.value("gpuName").toString(),
                 QStringLiteral("GeForce RTX 4060 Laptop GPU"));
        QCOMPARE(metrics.value("gpuPercent").toDouble(), 30.0);
        QCOMPARE(metrics.value("vramUsedGb").toDouble(), 2.0);
        QCOMPARE(metrics.value("vramTotalGb").toDouble(), 8.0);
        QVERIFY(!metrics.contains("gpuTemperatureC"));
    }

    void machineWithoutGpuHasNoGpuKeys() {
        sentinel::core::ResourceBudget budget;
        budget.ramTotalBytes = qint64(8) << 30;
        budget.ramAvailableBytes = qint64(4) << 30;
        const auto metrics =
            SystemResourceSampler::metricsFromBudget(sentinel::core::resourceBudgetJson(budget));
        QVERIFY(!metrics.contains("gpuName"));
        QVERIFY(!metrics.contains("gpuPercent"));
        QVERIFY(!metrics.contains("vramTotalGb"));
        QVERIFY(!metrics.contains("cpuPercent"));
        QCOMPARE(metrics.value("ramUsedGb").toDouble(), 4.0);
    }

    void withoutDaemonNothingIsMeasured() {
        SystemResourceSampler sampler(nullptr);
        sampler.setActive(true);
        QVERIFY(sampler.active());
        QVERIFY(sampler.metrics().isEmpty());
        sampler.setActive(false);
        QVERIFY(!sampler.active());
    }
};

QTEST_GUILESS_MAIN(TestSystemResourceSampler)
#include "test_system_resource_sampler.moc"
