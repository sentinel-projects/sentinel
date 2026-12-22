// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QJsonObject>
#include <QString>
#include <QStringList>

namespace sentinel::core {

// The project's memory: `<root>/.sentinel/`. The user and the model both keep it; the model
// reads it before work and updates it after, so even a small model knows where it left off.
//
//   Notlar.md        user's notes and constraints; the model may append, never remove
//   ozet.md          what the project is, how to build/test it, current state (model)
//   yapilacaklar.md  open work as "- [ ] item" / "- [x] item" (both)
//   kararlar.md      "## date — decision" + reason (both)
//   harita.md        file tree summary and important symbols (generated)
//   proje.json       language, build and test commands (generated, machine-read)
//
// Every write keeps the previous version in `.sentinel/.yedek/`. Missing, binary or
// oversized files read as empty instead of failing the run.
class ProjectSpace final {
public:
    static constexpr auto kFolder = ".sentinel";
    static constexpr auto kNotes = "Notlar.md";
    static constexpr auto kSummary = "ozet.md";
    static constexpr auto kTodo = "yapilacaklar.md";
    static constexpr auto kDecisions = "kararlar.md";
    static constexpr auto kMap = "harita.md";
    static constexpr auto kProject = "proje.json";
    static constexpr auto kLog = "gunluk.md";
    static constexpr qint64 kMaxFileBytes = 256 * 1024;

    explicit ProjectSpace(QString root);
    // True when `root` has a `.sentinel/` folder.
    static bool present(const QString& root);
    QString folder() const;
    QString filePath(const QString& name) const;
    // Creates the folder and any missing file from a short template; never overwrites.
    bool ensure() const;

    QString read(const QString& name) const;
    QStringList openTodos() const;
    QStringList recentDecisions(int count) const;
    // What the model sees each turn in project mode, at most `maxChars`: summary, open todos,
    // recent decisions and the head of the user's notes. The map is read with a tool.
    QString contextSummary(int maxChars) const;

    // `author` names who added it ("Sentinel", or the application that asked).
    // Relative paths of the project's files when there are at most `max`; empty when there
    // are more (use the map then). Build output, .git and .sentinel are left out.
    static QStringList smallFileList(const QString& root, int max);
    bool appendNote(const QString& text, const QString& author = QStringLiteral("Sentinel")) const;
    bool writeSummary(const QString& text) const;
    // False while ozet.md is the empty template or Sentinel's automatic text.
    bool hasWrittenSummary() const;
    bool addTodo(const QString& text) const;
    // Marks the first open item containing `text` done (or open again).
    bool markTodo(const QString& text, bool done) const;
    bool addDecision(const QString& decision, const QString& reason) const;
    // After an agent run in project mode, Sentinel itself (not the model) records it: the
    // run's checklist items go to yapilacaklar.md (completed ones ticked) and one dated line
    // to gunluk.md: what was asked, which files changed, the answer. Keeps the last 200 runs.
    struct ChecklistItem {
        QString content;
        QString status; // pending | in_progress | completed | cancelled
    };
    // `verified`: the answer rests on a tool result of this run. Unverified answers are
    // logged as such, and no answer ever enters ozet.md: the summary is fed back to the
    // model every turn, and a made-up answer there came back as a "fact".
    bool recordRun(const QString& goal, const QStringList& changedFiles,
                   const QList<ChecklistItem>& checklist, const QString& answer,
                   bool verified = false) const;
    // Writes harita.md and proje.json from the folder tree; returns the map text.
    QString regenerateMap() const;

    // The user's notes file: the model may only append to it.
    static bool isUserNotesPath(const QString& path);
    static bool notesChangeAllowed(const QString& before, const QString& after);
    // Build and test commands guessed from the files in `root`.
    static QJsonObject detectProject(const QString& root);

private:
    bool writeWithBackup(const QString& name, const QByteArray& content) const;
    QString root_;
};

} // namespace sentinel::core
