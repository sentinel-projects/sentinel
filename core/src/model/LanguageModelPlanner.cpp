// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/model/LanguageModelPlanner.h"

#include <algorithm>

namespace sentinel::core {

namespace {

QString gib(qint64 bytes) {
    return QStringLiteral("%1 GB").arg(double(bytes) / (1024.0 * 1024.0 * 1024.0), 0, 'f', 1);
}

QString contextLabel(int tokens) {
    return tokens >= 1024 && tokens % 1024 == 0 ? QStringLiteral("%1K").arg(tokens / 1024)
                                                : QString::number(tokens);
}

// The runtime is launched with a q8_0 cache: 34 bytes per 32 values instead of 64.
std::optional<qint64> kvBytesPerToken(const std::optional<GgufModelShape>& shape) {
    if (!shape)
        return std::nullopt;
    const auto f16 = shape->kvCacheBytesPerToken();
    return f16 ? std::optional<qint64>(*f16 * 17 / 32) : std::nullopt;
}

// The model's own window, at most 32K; 8K when the header does not say.
int automaticContextCeiling(const std::optional<GgufModelShape>& shape) {
    if (shape && shape->trainedContextLength && *shape->trainedContextLength > 0)
        return int(
            std::min<qint64>(*shape->trainedContextLength, kLanguageModelMaximumAutomaticContext));
    return kLanguageModelDefaultContext;
}

// The plan from static facts alone: all layers on a GPU the model fits, or on a usable GPU
// whose memory is unknown (trying is the only way to know), and a context whose cache takes
// at most a quarter of system memory.
LanguageModelPlan staticPlan(const LanguageModelPlanInput& input) {
    LanguageModelPlan plan;
    const auto& hardware = input.hardware;
    bool unknownGpuMemory = hardware.availableBackends.contains(QStringLiteral("Metal"));
    for (const auto& gpu : hardware.gpus)
        unknownGpuMemory = unknownGpuMemory || (!gpu.backends.isEmpty() && !gpu.reportedVramBytes);
    const auto fit = input.fit.value_or(ModelCompatibility::Unknown);
    const bool offload = fit != ModelCompatibility::Incompatible &&
                         (fit == ModelCompatibility::Compatible || unknownGpuMemory);
    plan.placement =
        offload ? LanguageModelPlan::Placement::Gpu : LanguageModelPlan::Placement::Cpu;
    plan.gpuLayers = offload ? -1 : 0;
    plan.reasons << (offload
                         ? (fit == ModelCompatibility::Compatible
                                ? QStringLiteral("The model fits the GPU.")
                                : QStringLiteral(
                                      "The GPU's free memory is not known; trying the GPU first."))
                         : QStringLiteral("No GPU the model is known to fit."));

    if (input.contextOverride && *input.contextOverride > 0) {
        plan.contextSize = qBound(512, *input.contextOverride, 1048576);
        plan.reasons << QStringLiteral("Context window set by you.");
        return plan;
    }
    if (input.shape && input.shape->trainedContextLength &&
        *input.shape->trainedContextLength > 0) {
        qint64 context = automaticContextCeiling(input.shape);
        const auto perToken = kvBytesPerToken(input.shape);
        if (perToken && hardware.systemRamBytes && *hardware.systemRamBytes > 0) {
            const qint64 budget = *hardware.systemRamBytes / 4;
            while (context > kLanguageModelDefaultContext && context * *perToken > budget)
                context /= 2;
        }
        plan.contextSize = int(std::max<qint64>(512, context));
    }
    return plan;
}

const GpuDeviceFacts* factsFor(const HardwareFacts& hardware, const GpuBudget& gpu) {
    for (const auto& facts : hardware.gpus)
        if (facts.pciAddress == gpu.pciAddress)
            return &facts;
    return nullptr;
}

// Context for a model on the processor: the largest window whose cache takes at most half
// of the memory left after the weights, never below 8K (or the model's own smaller window).
int cpuContext(const LanguageModelPlanInput& input, qint64 weights,
               std::optional<qint64> perToken) {
    int context = automaticContextCeiling(input.shape);
    const int floor = std::min(context, kLanguageModelDefaultContext);
    const auto available = input.budget->ramAvailableBytes;
    if (!perToken || !available)
        return context;
    const qint64 room = std::max<qint64>(0, (*available - weights) / 2);
    while (context > floor && qint64(context) * *perToken > room)
        context /= 2;
    return std::max(context, floor);
}

} // namespace

LanguageModelPlan planLanguageModel(const LanguageModelPlanInput& input) {
    if (!input.budget || !input.weightsBytes || *input.weightsBytes <= 0)
        return staticPlan(input);

    const auto& budget = *input.budget;
    // The sampler sees no GPU, but the hardware profile has a usable one: the budget is
    // blind here (macOS reads no /proc or sysfs; Apple Silicon's Metal GPU has no PCI
    // address), not proof of a GPU-less machine. Keep the static plan instead of forcing
    // the model onto the processor.
    if (budget.gpus.isEmpty()) {
        if (input.hardware.availableBackends.contains(QStringLiteral("Metal")))
            return staticPlan(input);
        for (const auto& gpu : input.hardware.gpus)
            if (!gpu.backends.isEmpty())
                return staticPlan(input);
    }
    const qint64 weights = *input.weightsBytes;
    const auto perToken = kvBytesPerToken(input.shape);
    const bool fixedContext = input.contextOverride && *input.contextOverride > 0;
    const int ceiling = fixedContext ? qBound(512, *input.contextOverride, 1048576)
                                     : automaticContextCeiling(input.shape);
    const auto cacheBytes = [&](int context) { return perToken ? qint64(context) * *perToken : 0; };

    LanguageModelPlan plan;
    const int index = budget.computeGpuIndex();
    const GpuBudget* gpu = index >= 0 ? &budget.gpus.at(index) : nullptr;
    const GpuDeviceFacts* facts = gpu ? factsFor(input.hardware, *gpu) : nullptr;
    const bool usable = gpu && facts && !facts->backends.isEmpty() && !gpu->sharedMemory;

    if (!usable) {
        plan.placement = LanguageModelPlan::Placement::Cpu;
        plan.gpuLayers = 0;
        plan.contextSize = fixedContext ? ceiling : cpuContext(input, weights, perToken);
        plan.reasons
            << (!gpu ? QStringLiteral("This machine has no GPU; the model runs on the processor.")
                : gpu->sharedMemory
                    ? QStringLiteral(
                          "The GPU shares system memory, so the processor runs the model.")
                    : QStringLiteral("No GPU runtime (CUDA, ROCm or Vulkan) is installed for %1.")
                          .arg(gpu->name));
        if (budget.ramAvailableBytes && weights > *budget.ramAvailableBytes)
            plan.reasons
                << QStringLiteral(
                       "The model (%1) is larger than the free memory (%2); it will be slow.")
                       .arg(gib(weights), gib(*budget.ramAvailableBytes));
        return plan;
    }

    // A sleeping GPU holds nothing; its total is all free. Without a total, only trying tells.
    if (!gpu->vramTotalBytes || (!gpu->asleep && !gpu->vramUsedBytes) || !input.shape ||
        !input.shape->blockCount || *input.shape->blockCount <= 0)
        return staticPlan(input);
    const qint64 used = gpu->asleep ? 0 : *gpu->vramUsedBytes;
    const qint64 free = *gpu->vramTotalBytes - used - kLanguageModelGpuReserveBytes;
    const int blocks = int(*input.shape->blockCount);

    // Whole model on the GPU with the largest window down to the agent's 16K.
    const int floor = fixedContext ? ceiling : std::min(ceiling, kLanguageModelAgentContext);
    for (int context = ceiling; context >= floor; context /= 2) {
        const qint64 need = weights + cacheBytes(context);
        if (need <= free) {
            plan.placement = LanguageModelPlan::Placement::Gpu;
            plan.gpuLayers = -1;
            plan.contextSize = context;
            plan.gpuBytes = need;
            plan.reasons << QStringLiteral(
                                "The model and a %1 context fit in %2's free memory (%3 of %4).")
                                .arg(contextLabel(context), gpu->name, gib(need), gib(free));
            if (fixedContext)
                plan.reasons << QStringLiteral("Context window set by you.");
            return plan;
        }
        if (context / 2 < floor)
            break;
    }

    // Split: as many layers on the GPU as fit, the rest on the processor.
    int context = floor;
    for (int attempt = 0; attempt < 2; ++attempt) {
        const qint64 total = weights + cacheBytes(context);
        const double perLayer = double(total) / blocks;
        const int layers = free > 0 ? std::clamp(int(double(free) / perLayer), 0, blocks) : 0;
        const qint64 onCpu = total - qint64(layers * perLayer);
        const bool ramShort =
            budget.ramAvailableBytes && onCpu > qint64(*budget.ramAvailableBytes * 0.9);
        if (ramShort && attempt == 0 && !fixedContext && context > kLanguageModelDefaultContext) {
            context = std::max(kLanguageModelDefaultContext, context / 2);
            continue;
        }
        plan.contextSize = context;
        if (layers <= 0) {
            plan.placement = LanguageModelPlan::Placement::Cpu;
            plan.gpuLayers = 0;
            plan.reasons << QStringLiteral("%1 has %2 free, too little for even one layer; the "
                                           "processor runs the model.")
                                .arg(gpu->name, gib(std::max<qint64>(0, free)));
        } else {
            plan.placement = LanguageModelPlan::Placement::Split;
            plan.gpuLayers = layers;
            plan.gpuBytes = qint64(layers * perLayer);
            plan.reasons << QStringLiteral(
                                "The model (%1) does not fit in %2's free memory (%3); %4 of %5 "
                                "layers run on the GPU, the rest on the processor.")
                                .arg(gib(weights), gpu->name, gib(std::max<qint64>(0, free)))
                                .arg(layers)
                                .arg(blocks);
        }
        if (fixedContext)
            plan.reasons << QStringLiteral("Context window set by you.");
        if (ramShort)
            plan.reasons << QStringLiteral("The part on the processor (%1) is more than the free "
                                           "memory (%2); it will be slow.")
                                .arg(gib(onCpu), gib(*budget.ramAvailableBytes));
        return plan;
    }
    return plan;
}

QString languageModelPlanSummary(const LanguageModelPlan& plan,
                                 const std::optional<GgufModelShape>& shape) {
    const QString context = QStringLiteral("%1 context").arg(contextLabel(plan.contextSize));
    switch (plan.placement) {
    case LanguageModelPlan::Placement::Gpu:
        return QStringLiteral("on the GPU, %1").arg(context);
    case LanguageModelPlan::Placement::Split:
        if (shape && shape->blockCount)
            return QStringLiteral("%1 of %2 layers on the GPU, %3")
                .arg(plan.gpuLayers)
                .arg(*shape->blockCount)
                .arg(context);
        return QStringLiteral("%1 layers on the GPU, %2").arg(plan.gpuLayers).arg(context);
    case LanguageModelPlan::Placement::Cpu:
        break;
    }
    return QStringLiteral("on the processor, %1").arg(context);
}

} // namespace sentinel::core
