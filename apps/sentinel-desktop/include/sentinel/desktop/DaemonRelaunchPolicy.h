// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef SENTINEL_DESKTOP_DAEMONRELAUNCHPOLICY_H
#define SENTINEL_DESKTOP_DAEMONRELAUNCHPOLICY_H

#include <QtGlobal>

namespace sentinel::desktop {

// Decides when the desktop may start the background daemon again after it could not
// reach it. The first launch is immediate; later ones back off so a daemon that keeps
// crashing on start is not relaunched in a tight loop. A launch is cheap to repeat:
// the daemon holds its own socket lock and a second copy exits on its own.
class DaemonRelaunchPolicy final {
public:
    static constexpr qint64 kInitialDelayMs = 2000;
    static constexpr qint64 kMaximumDelayMs = 60000;

    // Returns true when a launch should happen now and records it.
    bool shouldLaunch(qint64 nowMs) {
        if (m_lastLaunchMs >= 0 && nowMs - m_lastLaunchMs < m_delayMs)
            return false;
        if (m_lastLaunchMs >= 0)
            m_delayMs = qMin(m_delayMs * 2, kMaximumDelayMs);
        m_lastLaunchMs = nowMs;
        return true;
    }

    // A working connection ends the back-off, so the next loss relaunches promptly.
    void connected() {
        m_delayMs = kInitialDelayMs;
    }

    qint64 currentDelayMs() const {
        return m_delayMs;
    }

private:
    qint64 m_lastLaunchMs = -1;
    qint64 m_delayMs = kInitialDelayMs;
};

} // namespace sentinel::desktop

#endif // SENTINEL_DESKTOP_DAEMONRELAUNCHPOLICY_H
