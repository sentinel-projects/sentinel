// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/model/ModelFitAssessment.h"

namespace sentinel::core {
namespace {

// Headroom: the OS, the desktop and the runtime itself need memory too.
constexpr double kRamUsable = 0.75;
constexpr double kVramUsable = 0.90;
constexpr double kUnifiedUsable = 0.65; // macOS caps the GPU working set below total RAM

QString gib(qint64 bytes) {
    return QStringLiteral("%1 GiB").arg(double(bytes) / (1024.0 * 1024.0 * 1024.0), 0, 'f', 1);
}

} // namespace

QString modelCompatibilityId(ModelCompatibility state) {
    switch (state) {
    case ModelCompatibility::Compatible:
        return QStringLiteral("compatible");
    case ModelCompatibility::LikelyCompatible:
        return QStringLiteral("likely-compatible");
    case ModelCompatibility::ResourceConstrained:
        return QStringLiteral("resource-constrained");
    case ModelCompatibility::Incompatible:
        return QStringLiteral("incompatible");
    case ModelCompatibility::Unknown:
        return QStringLiteral("unknown");
    }
    return QStringLiteral("unknown");
}

ModelFitInfo assessModelFit(const ModelLibraryEntry& entry, const HardwareFacts& hardware,
                            std::optional<bool> runtimeReachable) {
    ModelFitInfo fit;
    if (entry.diskBytes) {
        fit.requiredDiskBytes = entry.diskBytes;
        fit.diskEvidence = ModelResourceEvidence::Reported;
    } else if (entry.sizeBytes) {
        fit.requiredDiskBytes = entry.sizeBytes;
        fit.diskEvidence = ModelResourceEvidence::Reported;
    }
    if (entry.format.compare(QStringLiteral("GGUF"), Qt::CaseInsensitive) != 0) {
        fit.reasons << QStringLiteral("Memory needs are only assessed for GGUF models.");
        return fit;
    }
    if (!entry.shardGroup.isEmpty()) {
        fit.reasons << QStringLiteral("Sharded GGUF loading is not verified.");
        return fit;
    }
    if (runtimeReachable == false)
        fit.reasons << QStringLiteral("llama.cpp runtime is not reachable.");
    const auto size = entry.sizeBytes ? entry.sizeBytes : entry.diskBytes;
    if (!size || *size <= 0) {
        fit.reasons << QStringLiteral("Model size is not reported.");
        return fit;
    }
    const qint64 bound = *size;
    fit.estimatedMemoryLowerBoundBytes = bound;
    fit.memoryEvidence = ModelResourceEvidence::Estimated;
    fit.reasons << QStringLiteral("Needs at least %1 of memory for the weights; context memory "
                                  "comes on top.")
                       .arg(gib(bound));

    const auto ram = hardware.systemRamBytes;
    const bool unified = hardware.availableBackends.contains(QStringLiteral("Metal"));
    if (unified && ram && bound <= qint64(*ram * kUnifiedUsable)) {
        fit.state = ModelCompatibility::Compatible;
        fit.executionSuitability = QStringLiteral("Fits in unified memory (Metal).");
        return fit;
    }

    qint64 knownVram = 0;
    bool unreportedGpu = false;
    const GpuDeviceFacts* bestGpu = nullptr;
    for (const auto& gpu : hardware.gpus) {
        if (gpu.backends.isEmpty())
            continue;
        if (!gpu.reportedVramBytes) {
            unreportedGpu = true;
            continue;
        }
        knownVram += *gpu.reportedVramBytes;
        if (bound <= qint64(*gpu.reportedVramBytes * kVramUsable) &&
            (!bestGpu || *gpu.reportedVramBytes < *bestGpu->reportedVramBytes))
            bestGpu = &gpu;
    }
    if (bestGpu) {
        fit.state = ModelCompatibility::Compatible;
        fit.executionSuitability =
            QStringLiteral("Fits in %1 memory (%2).").arg(bestGpu->name, bestGpu->backend);
        return fit;
    }
    if (!ram) {
        fit.reasons << QStringLiteral("System memory is not reported.");
        return fit;
    }
    if (bound <= qint64(*ram * kRamUsable)) {
        fit.state = ModelCompatibility::LikelyCompatible;
        fit.executionSuitability =
            unreportedGpu
                ? QStringLiteral("Fits in system memory; a GPU is available but its memory is "
                                 "not reported, so offload is not assessed.")
                : QStringLiteral("Fits in system memory (CPU or partial GPU offload).");
        return fit;
    }
    if (bound <= *ram + knownVram || unreportedGpu) {
        fit.state = ModelCompatibility::ResourceConstrained;
        fit.executionSuitability =
            unreportedGpu && bound > *ram + knownVram
                ? QStringLiteral("Larger than system memory; whether it fits depends on GPU "
                                 "memory that is not reported.")
                : QStringLiteral("Only fits by combining system and GPU memory; expect slow "
                                 "loading or paging.");
        return fit;
    }
    fit.state = ModelCompatibility::Incompatible;
    fit.executionSuitability =
        QStringLiteral("Larger than system memory (%1) and GPU memory combined.").arg(gib(*ram));
    return fit;
}

} // namespace sentinel::core
