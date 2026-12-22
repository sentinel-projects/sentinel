// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Where a local GGUF model runs on this machine and with how much context. A pure function
// of the machine (HardwareFacts), what is free on it right now (ResourceBudget) and the
// model's header, so every kind of machine can be tested without having it. Each plan says
// why it was chosen, in words a user can read.

#include "sentinel/core/model/GgufMetadata.h"
#include "sentinel/core/model/HardwareCapabilityService.h"
#include "sentinel/core/model/ModelLibrary.h"
#include "sentinel/core/resource/ResourceBudget.h"

#include <QStringList>
#include <optional>

namespace sentinel::core {

inline constexpr int kLanguageModelDefaultContext = 8192;
// The agent's instructions and tool list alone take about 10K tokens.
inline constexpr int kLanguageModelAgentContext = 16384;
inline constexpr int kLanguageModelMaximumAutomaticContext = 32768;
// Kept free on the GPU for the runtime itself (CUDA/Vulkan context, compute buffers).
inline constexpr qint64 kLanguageModelGpuReserveBytes = 768LL * 1024 * 1024;

struct LanguageModelPlanInput {
    // Size of the weights on disk; a GGUF file is loaded about as large as it is.
    std::optional<qint64> weightsBytes;
    // The library's fit verdict, used when nothing is known about free memory.
    std::optional<ModelCompatibility> fit;
    HardwareFacts hardware;
    // What is free now; without it the plan follows the static facts only.
    std::optional<ResourceBudget> budget;
    std::optional<GgufModelShape> shape;
    // The user's context window for this model; always wins.
    std::optional<int> contextOverride;
};

struct LanguageModelPlan {
    enum class Placement { Gpu, Split, Cpu };
    Placement placement = Placement::Cpu;
    // Layers on the GPU: -1 for all of them, 0 for none.
    int gpuLayers = 0;
    int contextSize = kLanguageModelDefaultContext;
    // Estimated GPU memory the plan uses, when it was computed from a known budget.
    std::optional<qint64> gpuBytes;
    QStringList reasons;
};

LanguageModelPlan planLanguageModel(const LanguageModelPlanInput& input);

// Short status text, e.g. "28 of 36 layers on the GPU, 16K context".
QString languageModelPlanSummary(const LanguageModelPlan& plan,
                                 const std::optional<GgufModelShape>& shape);

} // namespace sentinel::core
