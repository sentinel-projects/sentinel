// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/runtime/FileChangeJournal.h"

#include <QCryptographicHash>
#include <QFileInfo>
#include <QMutexLocker>

#include <utility>

namespace sentinel::core {

namespace {

QByteArray hashOf(const QByteArray& content) {
    return QCryptographicHash::hash(content, QCryptographicHash::Sha256);
}

// The project's memory records what happened, undone runs included; it is never rolled back.
bool isProjectMemory(const QString& path) {
    return path.contains(QStringLiteral("/.sentinel/"));
}

// The user asked for the undo, so each file is resolved from its own folder; the
// filesystem service still applies its sensitive-path and identity checks.
FileSystemResult<AuthorizedPath> resolveFor(const IFileSystemService& files, const QString& path,
                                            FileSystemAccess access) {
    return files.resolve(path, QFileInfo(path).absolutePath(), access);
}

} // namespace

FileChangeJournal::State FileChangeJournal::readState(const IFileSystemService& files,
                                                      const AuthorizedPath& path) {
    State state;
    const auto stat = files.stat(path);
    if (!stat.ok()) {
        // A new file in a folder that does not exist yet has no parent to verify.
        state.known = stat.failure == FileSystemFailure::NotFound ||
                      (!path.existedAtAuthorization && !QFileInfo::exists(path.canonicalPath) &&
                       !QFileInfo(path.canonicalPath).isSymLink());
        return state;
    }
    state.exists = true;
    if (stat.value->directory || stat.value->size > kMaxFileBytes)
        return state;
    const auto read = files.readFile(path, kMaxFileBytes);
    if (!read.ok() || !read.value->complete)
        return state;
    state.content = read.value->content;
    state.known = true;
    return state;
}

void FileChangeJournal::begin(const QString& owner) {
    QMutexLocker lock(&mutex_);
    entries_.clear();
    bytes_ = 0;
    owner_ = owner;
    recording_ = true;
}

void FileChangeJournal::captureBefore(const IFileSystemService& files, const AuthorizedPath& path) {
    QMutexLocker lock(&mutex_);
    if (!recording_ || isProjectMemory(path.canonicalPath) || entries_.contains(path.canonicalPath))
        return;
    Entry entry;
    entry.before = readState(files, path);
    if (bytes_ + entry.before.content.size() > kMaxTotalBytes) {
        entry.before.content.clear();
        entry.before.known = false;
    }
    bytes_ += entry.before.content.size();
    entries_.insert(path.canonicalPath, entry);
}

void FileChangeJournal::finish(const IFileSystemService& files) {
    QMutexLocker lock(&mutex_);
    if (!recording_)
        return;
    recording_ = false;
    for (auto it = entries_.begin(); it != entries_.end();) {
        const auto path = resolveFor(files, it.key(), FileSystemAccess::Read);
        const auto now = path.ok() ? readState(files, *path.value) : State{};
        it->afterKnown = now.known;
        it->afterExists = now.exists;
        it->afterHash = now.exists && now.known ? hashOf(now.content) : QByteArray{};
        const bool same = it->before.known && now.known && it->before.exists == now.exists &&
                          it->before.content == now.content;
        it = same ? entries_.erase(it) : std::next(it);
    }
}

QString FileChangeJournal::owner() const {
    QMutexLocker lock(&mutex_);
    return entries_.isEmpty() || recording_ ? QString{} : owner_;
}

QStringList FileChangeJournal::changedFiles() const {
    QMutexLocker lock(&mutex_);
    if (recording_)
        return {};
    auto paths = entries_.keys();
    paths.sort();
    return paths;
}

FileChangeJournal::UndoResult FileChangeJournal::undo(const IFileSystemService& files) {
    // Work on a copy without the lock: the writes below call captureBefore() again.
    QHash<QString, Entry> pending;
    {
        QMutexLocker lock(&mutex_);
        if (recording_)
            return {};
        pending = std::exchange(entries_, {});
    }
    UndoResult result;
    auto paths = pending.keys();
    paths.sort();
    for (const auto& path : paths) {
        const auto entry = pending.value(path);
        if (!entry.before.known || !entry.afterKnown) {
            result.failed << path;
            continue;
        }
        const auto target = resolveFor(files, path, FileSystemAccess::Write);
        if (!target.ok()) {
            result.failed << path;
            continue;
        }
        const auto now = readState(files, *target.value);
        if (!now.known || now.exists != entry.afterExists ||
            (now.exists && hashOf(now.content) != entry.afterHash)) {
            result.changedSince << path;
            continue;
        }
        const bool done = entry.before.exists
                              ? files.writeFile(*target.value, entry.before.content, true).ok()
                              : files.deleteFile(*target.value).ok();
        if (!done) {
            result.failed << path;
            continue;
        }
        (entry.before.exists ? result.restored : result.removed) << path;
        pending.remove(path);
    }
    QMutexLocker lock(&mutex_);
    if (!recording_ && entries_.isEmpty())
        entries_ = pending;
    return result;
}

} // namespace sentinel::core
