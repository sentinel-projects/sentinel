// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/model/LanguageModelPlanner.h"

#include <QtTest>

using namespace sentinel::core;

namespace {

constexpr qint64 kGiB = 1024LL * 1024 * 1024;

// A Qwen3-4B-like header: 36 layers, 8 KV heads of 128, 32K trained window.
// f16 cache: 2 * 36 * 8 * 128 * 2 = 147456 bytes per token; q8_0: 78336.
GgufModelShape fourBillion() {
    GgufModelShape shape;
    shape.trainedContextLength = 262144;
    shape.blockCount = 36;
    shape.headCount = 32;
    shape.headCountKv = 8;
    shape.embeddingLength = 2560;
    shape.keyLength = 128;
    shape.valueLength = 128;
    return shape;
}

GpuDeviceFacts gpuFacts(const QString& address, const QString& vendor,
                        const QStringList& backends) {
    GpuDeviceFacts gpu;
    gpu.pciAddress = address;
    gpu.vendorId = vendor;
    gpu.backends = backends;
    return gpu;
}

GpuBudget gpuBudget(const QString& address, const QString& vendor, qint64 total, qint64 used) {
    GpuBudget gpu;
    gpu.pciAddress = address;
    gpu.vendorId = vendor;
    gpu.name = vendor == QLatin1String("0x10de") ? QStringLiteral("RTX") : QStringLiteral("GPU");
    gpu.vramTotalBytes = total;
    gpu.vramUsedBytes = used;
    return gpu;
}

LanguageModelPlanInput laptop(qint64 vramUsed, qint64 weights) {
    LanguageModelPlanInput input;
    input.weightsBytes = weights;
    input.shape = fourBillion();
    input.hardware.systemRamBytes = 16 * kGiB;
    input.hardware.gpus = {gpuFacts("0000:65:00.0", "0x1002", {"Vulkan"}),
                           gpuFacts("0000:01:00.0", "0x10de", {"CUDA", "Vulkan"})};
    ResourceBudget budget;
    budget.ramTotalBytes = 16 * kGiB;
    budget.ramAvailableBytes = 8 * kGiB;
    budget.gpus = {gpuBudget("0000:65:00.0", "0x1002", kGiB / 2, kGiB / 8),
                   gpuBudget("0000:01:00.0", "0x10de", 8 * kGiB, vramUsed)};
    input.budget = budget;
    return input;
}

} // namespace

class TestLanguageModelPlanner : public QObject {
    Q_OBJECT

private slots:
    // 8 GB GPU, nearly empty: a 2.5 GB model and a 32K cache (2.4 GB) fit whole.
    void smallModelGoesWholeOnTheGpuWithTheFullWindow() {
        const auto plan = planLanguageModel(laptop(kGiB / 4, qint64(2.5 * kGiB)));
        QCOMPARE(plan.placement, LanguageModelPlan::Placement::Gpu);
        QCOMPARE(plan.gpuLayers, -1);
        QCOMPARE(plan.contextSize, 32768);
        QVERIFY(plan.gpuBytes);
        QVERIFY(!plan.reasons.isEmpty());
    }

    // Another program holds 3 GB (4.25 GB left after the reserve): 32K needs 4.9 GB, so the
    // window shrinks to 16K (3.7 GB) before the model leaves the GPU.
    void busyGpuShrinksTheWindowFirst() {
        const auto plan = planLanguageModel(laptop(3 * kGiB, qint64(2.5 * kGiB)));
        QCOMPARE(plan.placement, LanguageModelPlan::Placement::Gpu);
        QCOMPARE(plan.contextSize, 16384);
    }

    // A 9 GB model on an 8 GB GPU: as many layers as fit, the rest on the processor.
    void largeModelIsSplit() {
        auto input = laptop(kGiB / 4, 9 * kGiB);
        input.budget->ramAvailableBytes = 12 * kGiB;
        const auto plan = planLanguageModel(input);
        QCOMPARE(plan.placement, LanguageModelPlan::Placement::Split);
        QVERIFY(plan.gpuLayers > 20 && plan.gpuLayers < 36);
        QCOMPARE(plan.contextSize, 16384);
        QVERIFY(*plan.gpuBytes <= 8 * kGiB - kGiB / 4 - kLanguageModelGpuReserveBytes);
        QCOMPARE(languageModelPlanSummary(plan, input.shape),
                 QStringLiteral("%1 of 36 layers on the GPU, 16K context").arg(plan.gpuLayers));
    }

    // Too little memory left for the processor's share: the window drops to 8K and it says so.
    void splitShortOfMemoryDropsToEightK() {
        auto input = laptop(kGiB / 4, 14 * kGiB);
        input.budget->ramAvailableBytes = 4 * kGiB;
        const auto plan = planLanguageModel(input);
        QCOMPARE(plan.placement, LanguageModelPlan::Placement::Split);
        QCOMPARE(plan.contextSize, 8192);
        QVERIFY(plan.reasons.join(' ').contains(QStringLiteral("slow")));
    }

    // The GPU is full: the processor runs the model.
    void fullGpuFallsBackToTheProcessor() {
        const auto plan = planLanguageModel(laptop(8 * kGiB - kGiB / 8, qint64(2.5 * kGiB)));
        QCOMPARE(plan.placement, LanguageModelPlan::Placement::Cpu);
        QCOMPARE(plan.gpuLayers, 0);
    }

    // A sleeping GPU holds nothing: all of it is free.
    void sleepingGpuCountsAsFree() {
        auto input = laptop(6 * kGiB, qint64(2.5 * kGiB));
        input.budget->gpus[1].asleep = true;
        input.budget->gpus[1].vramUsedBytes.reset();
        const auto plan = planLanguageModel(input);
        QCOMPARE(plan.placement, LanguageModelPlan::Placement::Gpu);
        QCOMPARE(plan.contextSize, 32768);
    }

    // Machine without a GPU, 8 GB free: the cache gets half of what the weights leave.
    void processorOnlyMachine() {
        LanguageModelPlanInput input;
        input.weightsBytes = qint64(2.5 * kGiB);
        input.shape = fourBillion();
        ResourceBudget budget;
        budget.ramAvailableBytes = 4 * kGiB; // (4 - 2.5) / 2 = 0.75 GB: 8K (0.6 GB) fits, 16K not
        input.budget = budget;
        const auto plan = planLanguageModel(input);
        QCOMPARE(plan.placement, LanguageModelPlan::Placement::Cpu);
        QCOMPARE(plan.contextSize, 8192);
        QVERIFY(plan.reasons.first().contains(QStringLiteral("no GPU")));
    }

    // Intel integrated graphics share system memory: the processor plans it.
    void sharedMemoryGpuIsNotOffloaded() {
        LanguageModelPlanInput input;
        input.weightsBytes = qint64(2.5 * kGiB);
        input.shape = fourBillion();
        input.hardware.gpus = {gpuFacts("0000:00:02.0", "0x8086", {"Vulkan"})};
        ResourceBudget budget;
        budget.ramAvailableBytes = 12 * kGiB;
        GpuBudget intel;
        intel.pciAddress = "0000:00:02.0";
        intel.vendorId = "0x8086";
        intel.sharedMemory = true;
        budget.gpus = {intel};
        input.budget = budget;
        const auto plan = planLanguageModel(input);
        QCOMPARE(plan.placement, LanguageModelPlan::Placement::Cpu);
        QVERIFY(plan.reasons.first().contains(QStringLiteral("shares system memory")));
    }

    // A GPU without an installed runtime cannot run the model.
    void gpuWithoutRuntimeIsNotUsed() {
        auto input = laptop(kGiB / 4, qint64(2.5 * kGiB));
        input.hardware.gpus[1].backends.clear();
        const auto plan = planLanguageModel(input);
        QCOMPARE(plan.placement, LanguageModelPlan::Placement::Cpu);
    }

    // The user's window wins and decides how much of the model fits.
    void userContextWins() {
        auto input = laptop(kGiB / 4, qint64(2.5 * kGiB));
        input.contextOverride = 65536; // 4.8 GB of cache: no longer fits whole
        const auto plan = planLanguageModel(input);
        QCOMPARE(plan.contextSize, 65536);
        QCOMPARE(plan.placement, LanguageModelPlan::Placement::Split);
    }

    // Without a budget, or with a GPU whose memory is unknown, the static plan stands.
    void unknownMemoryKeepsTheStaticPlan() {
        auto input = laptop(kGiB / 4, qint64(2.5 * kGiB));
        input.budget.reset();
        input.fit = ModelCompatibility::Unknown;
        input.hardware.gpus[1].reportedVramBytes.reset();
        auto plan = planLanguageModel(input);
        QCOMPARE(plan.gpuLayers, -1); // unknown GPU memory: try the GPU

        input = laptop(kGiB / 4, qint64(2.5 * kGiB));
        input.budget->gpus[1].vramTotalBytes.reset();
        input.hardware.gpus[1].reportedVramBytes.reset();
        plan = planLanguageModel(input);
        QCOMPARE(plan.gpuLayers, -1);
    }

    // macOS: the budget sampler reads nothing (no /proc, no sysfs) and Apple Silicon's Metal
    // GPU has no PCI address or dedicated memory. The planner must not trip on the empty
    // budget and keeps the static plan: the whole model on Metal.
    void appleSiliconWithEmptyBudgetKeepsTheStaticPlan() {
        LanguageModelPlanInput input;
        input.weightsBytes = qint64(2.5 * kGiB);
        input.shape = fourBillion();
        input.hardware.operatingSystem = QStringLiteral("macOS");
        input.hardware.cpuArchitecture = QStringLiteral("arm64");
        input.hardware.systemRamBytes = 16 * kGiB;
        GpuDeviceFacts metal;
        metal.name = QStringLiteral("Apple M1");
        metal.backend = QStringLiteral("Metal");
        metal.backends = {QStringLiteral("Metal")};
        input.hardware.gpus = {metal};
        input.budget = ResourceBudget{};
        const auto plan = planLanguageModel(input);
        QCOMPARE(plan.gpuLayers, -1);
        input.budget.reset();
        QCOMPARE(planLanguageModel(input).gpuLayers, -1);
        // The macOS probe may list no GPU device, only the Metal backend.
        input.hardware.gpus.clear();
        input.hardware.availableBackends = {QStringLiteral("Metal")};
        input.budget = ResourceBudget{};
        QCOMPARE(planLanguageModel(input).gpuLayers, -1);
        input.hardware = {};
        planLanguageModel(input); // nothing known at all: still a plan, no crash
    }
};

QTEST_GUILESS_MAIN(TestLanguageModelPlanner)
#include "test_language_model_planner.moc"
