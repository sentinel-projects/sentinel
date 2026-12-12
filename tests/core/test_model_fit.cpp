// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

// SEN-RT-001: the model fit verdict comes from reported hardware facts and never claims
// "incompatible" while a GPU's memory is unknown.

#include "sentinel/core/model/ModelFitAssessment.h"

#include <QtTest>

using namespace sentinel::core;

namespace {

constexpr qint64 GiB = 1024LL * 1024 * 1024;

GpuDeviceFacts gpu(const QString& name, std::optional<qint64> vram, QStringList backends) {
    GpuDeviceFacts facts;
    facts.name = name;
    facts.reportedVramBytes = vram;
    facts.backends = std::move(backends);
    facts.backend = facts.backends.value(0);
    return facts;
}

HardwareFacts machine(qint64 ram, QList<GpuDeviceFacts> gpus, QStringList backends = {}) {
    HardwareFacts facts;
    facts.systemRamBytes = ram;
    facts.gpus = std::move(gpus);
    facts.availableBackends = std::move(backends);
    return facts;
}

ModelLibraryEntry gguf(std::optional<qint64> size) {
    ModelLibraryEntry entry;
    entry.format = QStringLiteral("GGUF");
    entry.sizeBytes = size;
    return entry;
}

} // namespace

class ModelFitTest final : public QObject {
    Q_OBJECT

private slots:
    void verdicts_data() {
        QTest::addColumn<qint64>("ram");
        QTest::addColumn<QList<GpuDeviceFacts>>("gpus");
        QTest::addColumn<QStringList>("backends");
        QTest::addColumn<qint64>("size");
        QTest::addColumn<QString>("expected");
        QTest::addColumn<QString>("suitability");

        const QList<GpuDeviceFacts> hybrid{
            gpu("AMD Radeon 780M", 512LL * 1024 * 1024, {"ROCm", "Vulkan"}),
            gpu("NVIDIA RTX 4060", std::nullopt, {"CUDA", "Vulkan"})};
        QTest::newRow("hybrid-small") << 32 * GiB << hybrid << QStringList{} << 4 * GiB
                                      << "likely-compatible" << "not reported";
        QTest::newRow("hybrid-larger-than-ram-gpu-unknown")
            << 32 * GiB << hybrid << QStringList{} << 40 * GiB << "resource-constrained"
            << "not reported";
        const QList<GpuDeviceFacts> discrete{gpu("NVIDIA RTX 3090", 24 * GiB, {"CUDA"})};
        QTest::newRow("fits-gpu") << 32 * GiB << discrete << QStringList{} << 8 * GiB
                                  << "compatible" << "NVIDIA RTX 3090";
        QTest::newRow("too-big-everything-known")
            << 16 * GiB << QList<GpuDeviceFacts>{gpu("GPU", 8 * GiB, {"Vulkan"})} << QStringList{}
            << 100 * GiB << "incompatible" << "combined";
        QTest::newRow("ram-only-tight") << 16 * GiB << QList<GpuDeviceFacts>{} << QStringList{}
                                        << 13 * GiB << "resource-constrained" << "combining";
        QTest::newRow("ram-only-fits") << 16 * GiB << QList<GpuDeviceFacts>{} << QStringList{}
                                       << 4 * GiB << "likely-compatible" << "system memory";
        // A GPU without a usable backend cannot run the model, whatever its memory.
        QTest::newRow("gpu-without-backend")
            << 16 * GiB << QList<GpuDeviceFacts>{gpu("Old GPU", 32 * GiB, {})} << QStringList{}
            << 20 * GiB << "incompatible" << "combined";
        QTest::newRow("unified-memory") << 32 * GiB << QList<GpuDeviceFacts>{}
                                        << QStringList{"Metal", "CPU"} << 16 * GiB << "compatible"
                                        << "unified";
    }

    void verdicts() {
        QFETCH(qint64, ram);
        QFETCH(QList<GpuDeviceFacts>, gpus);
        QFETCH(QStringList, backends);
        QFETCH(qint64, size);
        QFETCH(QString, expected);
        QFETCH(QString, suitability);
        const auto fit = assessModelFit(gguf(size), machine(ram, gpus, backends));
        QCOMPARE(modelCompatibilityId(fit.state), expected);
        QVERIFY2(fit.executionSuitability.contains(suitability),
                 qPrintable(fit.executionSuitability));
        QCOMPARE(fit.estimatedMemoryLowerBoundBytes.value_or(-1), size);
        QCOMPARE(fit.memoryEvidence, ModelResourceEvidence::Estimated);
    }

    void unknownInputsStayUnknown() {
        const auto hardware = machine(32 * GiB, {});
        QCOMPARE(assessModelFit(gguf(std::nullopt), hardware).state, ModelCompatibility::Unknown);
        auto sharded = gguf(4 * GiB);
        sharded.shardGroup = QStringLiteral("model-00001-of-00002");
        QCOMPARE(assessModelFit(sharded, hardware).state, ModelCompatibility::Unknown);
        auto safetensors = gguf(4 * GiB);
        safetensors.format = QStringLiteral("safetensors");
        QCOMPARE(assessModelFit(safetensors, hardware).state, ModelCompatibility::Unknown);
        HardwareFacts noRam;
        QCOMPARE(assessModelFit(gguf(4 * GiB), noRam).state, ModelCompatibility::Unknown);
    }

    void unreachableRuntimeAddsAReasonOnly() {
        const auto fit = assessModelFit(gguf(4 * GiB), machine(32 * GiB, {}), false);
        QCOMPARE(fit.state, ModelCompatibility::LikelyCompatible);
        QVERIFY(fit.reasons.join(' ').contains("not reachable"));
    }
};

QTEST_GUILESS_MAIN(ModelFitTest)
#include "test_model_fit.moc"
