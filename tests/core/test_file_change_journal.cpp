// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/runtime/FileChangeJournal.h"

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

using namespace sentinel::core;

class TestFileChangeJournal final : public QObject {
    Q_OBJECT

    QTemporaryDir dir_;
    QtFileSystemService files_;
    FileChangeJournal journal_;

    QString at(const QString& name) const {
        return QFileInfo(dir_.path()).canonicalFilePath() + QLatin1Char('/') + name;
    }
    void put(const QString& name, const QByteArray& text) {
        QDir().mkpath(QFileInfo(at(name)).absolutePath());
        QFile file(at(name));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(text);
    }
    QByteArray get(const QString& name) const {
        QFile file(at(name));
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("<absent>");
    }
    AuthorizedPath path(const QString& name) const {
        const auto result = files_.resolve(at(name), at({}), FileSystemAccess::Write);
        return result.value.value_or(AuthorizedPath{});
    }

private slots:
    void init() {
        files_.setChangeJournal(&journal_);
        QDir(dir_.path()).removeRecursively();
        QDir().mkpath(dir_.path());
    }

    void everyKindOfChangeIsTakenBack() {
        put("edit.py", "iyi\n");
        put("sil.txt", "kalsın\n");
        put("eski.txt", "taşınan\n");
        journal_.begin("c1");
        QVERIFY(files_.writeFile(path("edit.py"), "bozuk\n").ok());
        QVERIFY(files_.writeFile(path("edit.py"), "daha bozuk\n").ok());
        QVERIFY(files_.writeFile(path("yeni/ic/a.py"), "x\n", true).ok());
        QVERIFY(files_.deleteFile(path("sil.txt")).ok());
        QVERIFY(files_.moveFile(path("eski.txt"), path("tasindi.txt")).ok());
        QVERIFY(journal_.owner().isEmpty()); // not undoable while the run goes on
        QVERIFY(!journal_.undo(files_).any());
        journal_.finish(files_);
        QCOMPARE(journal_.owner(), QStringLiteral("c1"));
        QCOMPARE(journal_.changedFiles().size(), 5);

        const auto result = journal_.undo(files_);
        QVERIFY(result.failed.isEmpty());
        QVERIFY(result.changedSince.isEmpty());
        QCOMPARE(get("edit.py"), QByteArray("iyi\n")); // before the first change, not the last
        QCOMPARE(get("sil.txt"), QByteArray("kalsın\n"));
        QCOMPARE(get("eski.txt"), QByteArray("taşınan\n"));
        QVERIFY(!QFile::exists(at("tasindi.txt")));
        QVERIFY(!QFile::exists(at("yeni/ic/a.py")));
        QVERIFY(journal_.changedFiles().isEmpty());
        QVERIFY(!journal_.undo(files_).any()); // once
    }

    void aFileTheUserChangedAfterwardsIsLeftAlone() {
        put("a.py", "1\n");
        put("b.py", "1\n");
        journal_.begin("c1");
        QVERIFY(files_.writeFile(path("a.py"), "2\n").ok());
        QVERIFY(files_.writeFile(path("b.py"), "2\n").ok());
        QVERIFY(files_.writeFile(path("c.py"), "2\n").ok());
        journal_.finish(files_);
        put("a.py", "kullanıcının düzeltmesi\n");
        QVERIFY(QFile::remove(at("c.py")));
        const auto result = journal_.undo(files_);
        QCOMPARE(result.changedSince, QStringList({at("a.py"), at("c.py")}));
        QCOMPARE(result.restored, QStringList{at("b.py")});
        QCOMPARE(get("a.py"), QByteArray("kullanıcının düzeltmesi\n"));
        QCOMPARE(get("b.py"), QByteArray("1\n"));
    }

    void unchangedFilesAndProjectMemoryAreNotListed() {
        put("a.py", "1\n");
        put(".sentinel/ozet.md", "özet\n");
        journal_.begin("c1");
        QVERIFY(files_.writeFile(path("a.py"), "2\n").ok());
        QVERIFY(files_.writeFile(path("a.py"), "1\n").ok());
        QVERIFY(files_.writeFile(path(".sentinel/ozet.md"), "yeni\n").ok());
        journal_.finish(files_);
        QVERIFY(journal_.changedFiles().isEmpty());
        QVERIFY(journal_.owner().isEmpty());
    }

    void tooLargeToKeepIsReportedNotTruncated() {
        put("buyuk.bin", QByteArray(FileChangeJournal::kMaxFileBytes + 1, 'x'));
        journal_.begin("c1");
        QVERIFY(files_.writeFile(path("buyuk.bin"), "kısa").ok());
        journal_.finish(files_);
        const auto result = journal_.undo(files_);
        QCOMPARE(result.failed, QStringList{at("buyuk.bin")});
        QCOMPARE(get("buyuk.bin"), QByteArray("kısa"));
    }

    void aNewRunReplacesTheOldOne() {
        put("a.py", "1\n");
        journal_.begin("c1");
        QVERIFY(files_.writeFile(path("a.py"), "2\n").ok());
        journal_.finish(files_);
        journal_.begin("c2");
        journal_.finish(files_);
        QVERIFY(!journal_.undo(files_).any());
        QCOMPARE(get("a.py"), QByteArray("2\n"));
        // Changes outside a run are not recorded.
        QVERIFY(files_.writeFile(path("a.py"), "3\n").ok());
        QVERIFY(journal_.changedFiles().isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestFileChangeJournal)
#include "test_file_change_journal.moc"
