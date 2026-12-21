// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QJsonObject>
#include <QString>
#include <functional>

namespace sentinel::core {

// What other Ro-ASD applications (Ro-Store, System Settings, ro-Control) may ask Sentinel
// over the desktop's own IPC (D-Bus, org.roasd.Sentinel1; see
// docs/concepts/DESKTOP_INTEGRATION.md). Transport-free so it is tested without a bus.
// First methods: a read-only status and adding a note to the open project. Nothing here
// runs a model, a tool or a command.
class IntegrationApi final {
public:
    struct Sources {
        std::function<QString()> providerId;
        std::function<QString()> modelId;
        std::function<bool()> liveVoice;
        std::function<bool()> busy;
        // Root folder of the open project; empty when none.
        std::function<QString()> projectRoot;
    };
    struct NoteResult {
        bool ok = false;
        // "no-project", "empty", "too-long", "write-failed" or empty.
        QString error;
    };
    static constexpr int kMaxNoteChars = 2000;

    explicit IntegrationApi(Sources sources);
    QJsonObject status() const;
    // Appends to the open project's .sentinel/Notlar.md, credited to `caller`. Never creates
    // a project memory that the user has not started.
    NoteResult addProjectNote(const QString& text, const QString& caller) const;

private:
    Sources sources_;
};

} // namespace sentinel::core
