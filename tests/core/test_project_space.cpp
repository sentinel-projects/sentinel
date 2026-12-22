// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/project/ProjectSpace.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QTemporaryDir>
#include <QtTest>

using namespace sentinel::core;

namespace {
void put(const QString& path, const QByteArray& text) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(text);
}
int backups(const ProjectSpace& space, const QString& name) {
    return int(QDir(space.folder() + "/.yedek").entryList({name + ".*"}, QDir::Files).size());
}
} // namespace

class TestProjectSpace final : public QObject {
    Q_OBJECT

private slots:
    void ensureCreatesTemplatesAndNeverOverwrites() {
        QTemporaryDir root;
        ProjectSpace space(root.path());
        QVERIFY(!ProjectSpace::present(root.path()));
        put(root.filePath(".sentinel/Notlar.md"), "# Benim notlarım\nPython yok.\n");
        QVERIFY(space.ensure());
        QVERIFY(ProjectSpace::present(root.path()));
        QCOMPARE(space.read("Notlar.md"), QStringLiteral("# Benim notlarım\nPython yok.\n"));
        QVERIFY(space.read("ozet.md").startsWith("# Proje özeti"));
        QVERIFY(QFileInfo::exists(space.filePath("yapilacaklar.md")));
        QVERIFY(QFileInfo::exists(space.filePath("kararlar.md")));
    }

    void todosDecisionsAndSummaryRoundTrip() {
        QTemporaryDir root;
        ProjectSpace space(root.path());
        QVERIFY(space.addTodo("Testleri yaz"));
        QVERIFY(space.addTodo("Belgeleri güncelle"));
        QVERIFY(space.addTodo("Testleri yaz")); // no duplicate
        QCOMPARE(space.openTodos(), QStringList({"Testleri yaz", "Belgeleri güncelle"}));
        QVERIFY(space.markTodo("testleri", true));
        QCOMPARE(space.openTodos(), QStringList({"Belgeleri güncelle"}));
        QVERIFY(space.read("yapilacaklar.md").contains("- [x] Testleri yaz"));
        QVERIFY(!space.markTodo("olmayan iş", true));
        QVERIFY(space.addDecision("SQLite kullan", "Tek dosya, kurulum yok."));
        QVERIFY(space.addDecision("Qt SQL", "Zaten bağımlılık."));
        const auto decisions = space.recentDecisions(1);
        QCOMPARE(decisions.size(), 1);
        QVERIFY(decisions.first().contains("Qt SQL"));
        QVERIFY(space.writeSummary("Hesap makinesi. `make test` ile test edilir."));
        QVERIFY(space.writeSummary("Hesap makinesi v2."));
        QCOMPARE(space.read("ozet.md"), QStringLiteral("Hesap makinesi v2.\n"));
        QVERIFY(backups(space, "ozet.md") >= 2); // template and the first summary
    }

    void contextSummaryIsBudgetedAndCarriesEveryPart() {
        QTemporaryDir root;
        ProjectSpace space(root.path());
        QVERIFY(space.writeSummary(QString(3000, 'o')));
        QVERIFY(space.addTodo("Açık iş"));
        QVERIFY(space.addDecision("Karar", "Gerekçe"));
        const auto text = space.contextSummary(1200);
        QVERIFY(text.size() <= 1200);
        QVERIFY(text.contains("[.sentinel/ozet.md]"));
        QVERIFY(text.contains("Açık iş"));
        QVERIFY(text.contains("Karar"));
        QVERIFY(text.contains("Notlar.md"));
        QVERIFY(
            ProjectSpace(QDir::tempPath() + "/no-such-project-xyz").contextSummary(500).isEmpty());
    }

    void corruptOrHugeFilesReadAsEmpty() {
        QTemporaryDir root;
        ProjectSpace space(root.path());
        put(space.filePath("ozet.md"), QByteArray("bin\0ary", 7));
        QVERIFY(space.read("ozet.md").isEmpty());
        put(space.filePath("yapilacaklar.md"), QByteArray(ProjectSpace::kMaxFileBytes + 10, 'x'));
        QVERIFY(space.openTodos().isEmpty());
        QVERIFY(!space.contextSummary(800).contains("bin"));
        QVERIFY(!space.writeSummary(QString(ProjectSpace::kMaxFileBytes + 1, 'y')));
    }

    void userNotesOnlyGrow() {
        QTemporaryDir root;
        ProjectSpace space(root.path());
        put(space.filePath("Notlar.md"), "# Notlar\nTestler pytest ile.\n\n");
        QVERIFY(space.appendNote("Model: derleme komutu make."));
        const auto notes = space.read("Notlar.md");
        QVERIFY(notes.startsWith("# Notlar\nTestler pytest ile."));
        QVERIFY(notes.contains("Sentinel) Model: derleme komutu make."));
        QCOMPARE(backups(space, "Notlar.md"), 1);

        QVERIFY(ProjectSpace::isUserNotesPath(root.filePath(".sentinel/Notlar.md")));
        QVERIFY(ProjectSpace::isUserNotesPath(root.filePath(".sentinel/notlar.md")));
        QVERIFY(!ProjectSpace::isUserNotesPath(root.filePath("Notlar.md")));
        QVERIFY(!ProjectSpace::isUserNotesPath(root.filePath(".sentinel/ozet.md")));
        QVERIFY(ProjectSpace::notesChangeAllowed("a\nb\n\n", "a\nb\nc\n"));
        QVERIFY(ProjectSpace::notesChangeAllowed("a\n", "a\n"));
        QVERIFY(!ProjectSpace::notesChangeAllowed("a\nb\n", "a\n"));
        QVERIFY(!ProjectSpace::notesChangeAllowed("a\nb\n", "x\na\nb\n"));
        QVERIFY(!ProjectSpace::notesChangeAllowed("a\nb\n", ""));
    }

    void mapListsFoldersSymbolsAndCommands() {
        QTemporaryDir root;
        put(root.filePath("CMakeLists.txt"), "project(x)\n");
        put(root.filePath("src/main.cpp"), "int main() {}\n");
        put(root.filePath("src/engine.h"),
            "namespace app {\nstruct Part {\n};\nclass Engine final {\n};\n}\n");
        put(root.filePath("tools/run.py"), "def go():\n    pass\nclass Runner:\n    pass\n");
        put(root.filePath("build/generated.cpp"), "class Skipped {};\n");
        put(root.filePath(".git/HEAD"), "ref\n");
        ProjectSpace space(root.path());
        const auto map = space.regenerateMap();
        QVERIFY(map.contains("# Proje haritası"));
        QVERIFY(map.contains("- src/ — 2 dosya"));
        QVERIFY(map.contains("`src/engine.h`: Engine, Part"));
        QVERIFY(map.contains("`tools/run.py`: go, Runner"));
        QVERIFY(!map.contains("Skipped"));
        QVERIFY(!map.contains(".git"));
        QVERIFY(map.contains("ctest"));
        QVERIFY(map.contains("Giriş noktaları: src/main.cpp"));
        QCOMPARE(space.read("harita.md"), map);
        const auto project = ProjectSpace::detectProject(root.path());
        QCOMPARE(project.value("languages").toArray().first().toString(), QStringLiteral("C++"));
        QVERIFY(QFileInfo::exists(space.filePath("proje.json")));
    }

    void recordRunKeepsAnAutomaticSummaryUntilOneIsWritten() {
        QTemporaryDir root;
        put(root.filePath("test_calc.py"), "print(1)\n");
        ProjectSpace space(root.path());
        QVERIFY(space.ensure());
        QVERIFY(space.recordRun(
            "calc düzelt", {root.filePath("calc.py")},
            {{"Düzelt", "completed"}, {"Belge", "pending"}, {"Vazgeç", "cancelled"}},
            "Düzeltildi."));
        auto summary = space.read("ozet.md");
        QVERIFY(summary.contains("otomatik özeti"));
        QVERIFY(summary.contains("python3 test_calc.py"));
        QVERIFY(summary.contains("Açık işler: 1"));
        QVERIFY(summary.contains("Son istek"));
        QVERIFY(summary.contains("calc düzelt (değişen: calc.py)"));
        // The answer never enters the summary the model reads back every turn.
        QVERIFY(!summary.contains("Düzeltildi."));
        QVERIFY(space.read("gunluk.md").contains("Cevap (araçla doğrulanmadı): Düzeltildi."));
        QCOMPARE(space.openTodos(), QStringList({"Belge"}));
        QVERIFY(!space.read("yapilacaklar.md").contains("Vazgeç"));
        QVERIFY(space.read("gunluk.md").contains("Değişen: calc.py"));
        QVERIFY(space.writeSummary("Gerçek özet."));
        QVERIFY(space.recordRun("ikinci iş", {}, {}, "Tamam.", true));
        QVERIFY(space.read("gunluk.md").contains("Sonuç: Tamam."));
        QCOMPARE(space.read("ozet.md"), QStringLiteral("Gerçek özet.\n"));
        QCOMPARE(space.read("gunluk.md").count("\n- "), 2);
    }

    void smallFoldersAreListedLargeOnesAreNot() {
        QTemporaryDir root;
        put(root.filePath("README.md"), "x");
        put(root.filePath("src/a.py"), "x");
        put(root.filePath("build/out.o"), "x");
        put(root.filePath(".git/HEAD"), "x");
        put(root.filePath(".sentinel/ozet.md"), "x");
        QCOMPARE(ProjectSpace::smallFileList(root.path(), 10),
                 QStringList({"README.md", "src/a.py"}));
        QVERIFY(ProjectSpace::smallFileList(root.path(), 1).isEmpty());
        QVERIFY(ProjectSpace::smallFileList({}, 10).isEmpty());
        // Files without symbols are in the map too.
        QVERIFY(ProjectSpace(root.path()).regenerateMap().contains("- README.md"));
    }

    void looseScriptsAreDetected() {
        QTemporaryDir root;
        put(root.filePath("selam.py"), "def selam(ad):\n    return ad\n");
        put(root.filePath("test_selam.py"), "from selam import selam\n");
        put(root.filePath("main.rs"), "fn main() {}\n");
        const auto project = ProjectSpace::detectProject(root.path());
        QVERIFY(project.value("languages").toArray().contains(QStringLiteral("Python")));
        QVERIFY(project.value("test").toArray().contains(QStringLiteral("python3 test_selam.py")));
        QVERIFY(project.value("languages")
                    .toArray()
                    .contains(QStringLiteral("Rust (single files, rustc)")));
    }
};

QTEST_GUILESS_MAIN(TestProjectSpace)
#include "test_project_space.moc"
