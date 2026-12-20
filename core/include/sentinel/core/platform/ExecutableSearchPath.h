// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QString>
#include <QStringList>
#include <functional>

namespace sentinel::core {

// An app started from Finder, the Dock or a desktop launcher does not get the login shell's
// PATH: on macOS it is /usr/bin:/bin:/usr/sbin:/sbin, so Homebrew's llama-server, whisper-cli
// and piper look "not installed". Sentinel appends the usual install folders that exist,
// after the inherited entries, so a user's own PATH still wins.
class ExecutableSearchPath final {
public:
    // Folders where package managers put programs on this platform.
    static QStringList knownFolders();
    // `current` with each existing, missing folder of `candidates` appended.
    static QString augmented(const QString& current, const QStringList& candidates,
                             const std::function<bool(const QString&)>& folderExists);
    // Applies augmented() to this process's PATH; children inherit it. Returns the folders
    // added.
    static QStringList augmentProcessPath();
};

} // namespace sentinel::core
