// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/platform/ExecutableSearchPath.h"

#include <QDir>
#include <QtTest>

using namespace sentinel::core;

class TestExecutableSearchPath final : public QObject {
    Q_OBJECT

private slots:
    void appendsExistingMissingFoldersAfterInheritedOnes() {
        const QChar sep = QDir::listSeparator();
        const QString finderPath = QStringList{"/usr/bin", "/bin"}.join(sep);
        const auto exists = [](const QString& path) { return path != "/missing"; };
        const auto result = ExecutableSearchPath::augmented(
            finderPath, {"/opt/homebrew/bin", "/usr/bin", "/missing", "/opt/homebrew/bin/"},
            exists);
        QCOMPARE(result, QStringList({"/usr/bin", "/bin", "/opt/homebrew/bin"}).join(sep));
    }

    void emptyPathGetsCandidates() {
        QCOMPARE(ExecutableSearchPath::augmented({}, {"/usr/local/bin"},
                                                 [](const QString&) { return true; }),
                 QStringLiteral("/usr/local/bin"));
    }

    void processPathIsCompletedOnceAndFindsPrograms() {
        const auto original = qgetenv("PATH");
        qputenv("PATH", "/usr/bin");
        ExecutableSearchPath::augmentProcessPath();
        const auto once = qgetenv("PATH");
        QVERIFY(once.startsWith("/usr/bin"));
        QVERIFY(ExecutableSearchPath::augmentProcessPath().isEmpty());
        QCOMPARE(qgetenv("PATH"), once);
        qputenv("PATH", original);
    }

    void knownFoldersCoverHomebrewOnMac() {
        const auto folders = ExecutableSearchPath::knownFolders();
#if defined(Q_OS_MACOS)
        QVERIFY(folders.contains("/opt/homebrew/bin"));
        QVERIFY(folders.contains("/usr/local/bin"));
#elif defined(Q_OS_UNIX)
        QVERIFY(folders.contains("/usr/local/bin"));
#endif
        QVERIFY(!folders.isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestExecutableSearchPath)
#include "test_executable_search_path.moc"
