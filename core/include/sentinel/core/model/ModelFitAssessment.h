// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "sentinel/core/model/HardwareCapabilityService.h"
#include "sentinel/core/model/ModelLibrary.h"

#include <optional>

namespace sentinel::core {

// Whether a model can run on this computer, from reported facts only (SEN-RT-001).
//
// For a GGUF artifact the weights need at least about the file size in memory; context (KV
// cache) and runtime overhead come on top and are not estimated, so the bound is a lower
// bound. Rules:
//  - Compatible: fits in the reported memory of a GPU that has a usable backend, or in
//    unified memory (Metal), with headroom.
//  - LikelyCompatible: fits in system RAM with headroom (CPU, or partial GPU offload).
//  - ResourceConstrained: only fits when RAM and known GPU memory are combined, or GPU
//    memory needed to decide is not reported.
//  - Incompatible: larger than RAM plus all GPU memory, and every GPU's memory is known.
//  - Unknown: size not reported, sharded, or not a format this assessment covers.
// runtimeReachable adds a reason when the runtime is known to be unavailable; it does not
// change the hardware verdict.
ModelFitInfo assessModelFit(const ModelLibraryEntry& entry, const HardwareFacts& hardware,
                            std::optional<bool> runtimeReachable = std::nullopt);

// Stable identifiers for projections: "compatible", "likely-compatible",
// "resource-constrained", "incompatible", "unknown".
QString modelCompatibilityId(ModelCompatibility state);

} // namespace sentinel::core
