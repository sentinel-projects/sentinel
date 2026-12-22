// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "sentinel/core/runtime/IFileSystemService.h"

#include <QHash>
#include <QMutex>
#include <QStringList>

namespace sentinel::core {

// The files the latest agent run changed, as they were before it, so the user can take the
// run back. Kept in memory only (the contents may be private) and for one run at a time.
//
// It sees every change made through IFileSystemService: write, edit, patch, move, delete.
// Changes a shell command makes are not seen and cannot be undone here.
// Tools run on worker threads; every method is safe to call from any thread.
class FileChangeJournal final {
public:
    static constexpr qint64 kMaxFileBytes = 8 * 1024 * 1024;
    static constexpr qint64 kMaxTotalBytes = 64 * 1024 * 1024;

    struct UndoResult {
        QStringList restored;     // content put back, or a file the run deleted recreated
        QStringList removed;      // files the run created
        QStringList changedSince; // changed after the run: left alone
        QStringList failed;       // too large to keep, or the write was refused
        bool any() const {
            return !restored.isEmpty() || !removed.isEmpty();
        }
    };

    // Starts recording a run; the previous run can no longer be undone.
    void begin(const QString& owner);
    // Ends the run: remembers what each file looks like now, to notice later edits.
    void finish(const IFileSystemService& files);
    // Called right before a change to `path`. Only the first change of a file counts.
    void captureBefore(const IFileSystemService& files, const AuthorizedPath& path);

    // Who the finished run belongs to (its conversation); empty when nothing is recorded.
    QString owner() const;
    // Files the finished run left different from before.
    QStringList changedFiles() const;
    // Puts the files back. A file someone changed after the run is reported, not touched.
    // Undone files leave the journal; the others stay for another try.
    UndoResult undo(const IFileSystemService& files);

private:
    struct State {
        bool exists = false;
        bool known = false; // false: unreadable or over the limits
        QByteArray content;
    };
    struct Entry {
        State before;
        QByteArray afterHash; // of the content at finish(); empty when the file was absent
        bool afterExists = false;
        bool afterKnown = false;
    };
    static State readState(const IFileSystemService& files, const AuthorizedPath& path);

    mutable QMutex mutex_;
    QString owner_;
    bool recording_ = false;
    qint64 bytes_ = 0;
    QHash<QString, Entry> entries_;
};

} // namespace sentinel::core
