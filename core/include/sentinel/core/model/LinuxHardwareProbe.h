// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "sentinel/core/model/HardwareCapabilityService.h"

#include <QList>
#include <QString>
#include <QStringList>

namespace sentinel::core {

// Where the Linux GPU probe reads from. Only files are read (sysfs, procfs, the PCI ID
// database, Vulkan ICD manifests and library directories), so the probe never wakes a
// sleeping discrete GPU and works the same on every distribution. Tests point the roots at a
// synthetic tree; defaults() covers the common Fedora, Debian/Ubuntu, Arch and openSUSE
// layouts.
class INvidiaManagement;

struct LinuxProbeRoots {
    QString sysRoot = QStringLiteral("/sys");
    QString procRoot = QStringLiteral("/proc");
    QString devRoot = QStringLiteral("/dev");
    QStringList pciIdsFiles;
    QStringList vulkanIcdDirs;
    QStringList libraryDirs;

    static LinuxProbeRoots defaults();
};

// GPUs under <sys>/class/drm/card<N> with their PCI identity, driver, readable name, any
// VRAM size the driver reports and the accelerator backends usable for that GPU. Values the
// system does not expose stay empty/unset; nothing is guessed.
// NVIDIA's driver does not put VRAM in sysfs; `nvidia`, when given, reads it for GPUs that
// are awake (a runtime-suspended GPU is not woken just to be described).
QList<GpuDeviceFacts> probeLinuxGpus(const LinuxProbeRoots& roots,
                                     INvidiaManagement* nvidia = nullptr);

// Union of the per-GPU backends, in a stable order, plus "CPU" which is always available.
QStringList acceleratorBackends(const QList<GpuDeviceFacts>& gpus);

} // namespace sentinel::core
