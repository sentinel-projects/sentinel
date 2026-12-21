// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "sentinel/core/integration/IntegrationApi.h"

#include <QObject>

namespace sentinel::daemon {

// org.roasd.Sentinel1 on the session bus (Linux): the desktop's own way for other Ro-ASD
// applications to reach Sentinel. A thin adaptor over IntegrationApi; see
// docs/concepts/DESKTOP_INTEGRATION.md.
class DbusIntegration final : public QObject {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.roasd.Sentinel1")
public:
    explicit DbusIntegration(core::IntegrationApi api, QObject* parent = nullptr);
    // Registers the service and object; false (logged) when the bus or name is unavailable.
    bool registerOnSessionBus();

public slots:
    // JSON object: version, provider_id, model_id, live_voice, busy, project, project_memory.
    Q_SCRIPTABLE QString Status() const;
    // Appends to the open project's notes; returns "" on success or an error code.
    Q_SCRIPTABLE QString AddNote(const QString& text, const QString& caller);

private:
    core::IntegrationApi api_;
};

} // namespace sentinel::daemon
