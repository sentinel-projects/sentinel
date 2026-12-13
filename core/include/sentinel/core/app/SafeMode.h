// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>

namespace sentinel::core {

// Process-wide recovery mode (#73), set once at startup before any service is built.
// While enabled, extensions (plugins, MCP servers, skills) are not discovered or started and
// agent tools run under the read-only sandbox profile.
class SafeMode final {
public:
    static bool enabled() {
        return flag().load(std::memory_order_acquire);
    }
    static void setEnabled(bool enabled) {
        flag().store(enabled, std::memory_order_release);
    }

private:
    static std::atomic_bool& flag() {
        static std::atomic_bool value{false};
        return value;
    }
};

} // namespace sentinel::core
