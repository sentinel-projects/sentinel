// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/project/ProjectSpace.h"

#include <QDate>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMap>
#include <QRegularExpression>
#include <QSaveFile>

namespace sentinel::core {

namespace {

constexpr int kMaxMapFiles = 6000;
// Enough for a codebase the size of Sentinel itself (~600 core files); the file stays
// under kMaxFileBytes and is read with grep, not whole.
constexpr int kMaxMapSymbols = 4000;
constexpr int kMaxSymbolsPerFile = 24;
constexpr qint64 kMaxScannedSourceBytes = 512 * 1024;

const QString autoMarker = QStringLiteral("(Sentinel'in otomatik özeti");

const QStringList& skippedFolders() {
    static const QStringList folders{
        QStringLiteral(".git"),         QStringLiteral(".sentinel"),   QStringLiteral("build"),
        QStringLiteral("node_modules"), QStringLiteral("target"),      QStringLiteral("dist"),
        QStringLiteral("out"),          QStringLiteral("__pycache__"), QStringLiteral(".venv"),
        QStringLiteral("venv"),         QStringLiteral("third_party"), QStringLiteral(".cache")};
    return folders;
}

bool inSkippedFolder(const QStringList& segments) {
    for (int i = 0; i + 1 < segments.size(); ++i)
        if (skippedFolders().contains(segments.at(i)) ||
            (segments.at(i).startsWith(QLatin1Char('.')) && segments.at(i).size() > 1))
            return true;
    return false;
}

QString templateFor(const QString& name) {
    if (name == QLatin1String(ProjectSpace::kNotes))
        return QStringLiteral("# Notlar\n\nBu dosya senin: istekler, kısıtlar, tercihler. "
                              "Sentinel buraya ekleyebilir ama silemez.\n");
    if (name == QLatin1String(ProjectSpace::kSummary))
        return QStringLiteral("# Proje özeti\n\n(Henüz yazılmadı.)\n");
    if (name == QLatin1String(ProjectSpace::kTodo))
        return QStringLiteral("# Yapılacaklar\n\n");
    if (name == QLatin1String(ProjectSpace::kDecisions))
        return QStringLiteral("# Kararlar\n\n");
    return {};
}

// Text a model can use: valid size, no NUL bytes.
QString readText(const QString& path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    const auto bytes = file.read(ProjectSpace::kMaxFileBytes);
    if (bytes.contains('\0'))
        return {};
    return QString::fromUtf8(bytes);
}

QString symbolsLine(const QString& path, const QString& suffix) {
    static const QRegularExpression cpp(
        QStringLiteral(R"(^\s*(?:class|struct)\s+([A-Za-z_]\w*)\s*(?:final\s*)?[:{])"),
        QRegularExpression::MultilineOption);
    static const QRegularExpression python(
        QStringLiteral(R"(^(?:class|def|async def)\s+([A-Za-z_]\w*))"),
        QRegularExpression::MultilineOption);
    static const QRegularExpression rust(
        QStringLiteral(R"(^\s*pub\s+(?:fn|struct|enum|trait|mod)\s+([A-Za-z_]\w*))"),
        QRegularExpression::MultilineOption);
    static const QRegularExpression script(
        QStringLiteral(
            R"(^\s*(?:export\s+)?(?:default\s+)?(?:class|function|interface)\s+([A-Za-z_]\w*))"),
        QRegularExpression::MultilineOption);
    static const QRegularExpression go(
        QStringLiteral(R"(^(?:func|type)\s+(?:\([^)]*\)\s*)?([A-Za-z_]\w*))"),
        QRegularExpression::MultilineOption);
    const QRegularExpression* pattern = nullptr;
    if (QStringList{"h", "hpp", "hh", "cpp", "cc", "cxx"}.contains(suffix))
        pattern = &cpp;
    else if (suffix == QLatin1String("py"))
        pattern = &python;
    else if (suffix == QLatin1String("rs"))
        pattern = &rust;
    else if (QStringList{"js", "ts", "tsx", "jsx", "java", "kt", "cs"}.contains(suffix))
        pattern = &script;
    else if (suffix == QLatin1String("go"))
        pattern = &go;
    if (!pattern)
        return {};
    QFile file(path);
    if (file.size() > kMaxScannedSourceBytes || !file.open(QIODevice::ReadOnly))
        return {};
    const auto text = QString::fromUtf8(file.readAll());
    // Classes first: in a C++ header the service class usually comes after many small
    // structs, and the per-file limit must not cut it off.
    QStringList classes;
    QStringList others;
    for (auto it = pattern->globalMatch(text); it.hasNext();) {
        const auto match = it.next();
        const auto name = match.captured(1);
        auto& list = pattern == &cpp && match.captured(0).contains(QLatin1String("class "))
                         ? classes
                         : others;
        if (!classes.contains(name) && !others.contains(name))
            list << name;
    }
    return (classes + others).mid(0, kMaxSymbolsPerFile).join(QStringLiteral(", "));
}

} // namespace

ProjectSpace::ProjectSpace(QString root) : root_(std::move(root)) {}

bool ProjectSpace::present(const QString& root) {
    return !root.isEmpty() && QFileInfo(QDir(root).filePath(QLatin1String(kFolder))).isDir();
}

QString ProjectSpace::folder() const {
    return QDir(root_).filePath(QLatin1String(kFolder));
}

QString ProjectSpace::filePath(const QString& name) const {
    return QDir(folder()).filePath(name);
}

bool ProjectSpace::ensure() const {
    if (root_.isEmpty() || !QDir().mkpath(folder()))
        return false;
    for (const auto* name : {kNotes, kSummary, kTodo, kDecisions}) {
        const QString file = filePath(QLatin1String(name));
        if (QFileInfo::exists(file))
            continue;
        QSaveFile out(file);
        if (!out.open(QIODevice::WriteOnly))
            return false;
        out.write(templateFor(QLatin1String(name)).toUtf8());
        if (!out.commit())
            return false;
    }
    return true;
}

QString ProjectSpace::read(const QString& name) const {
    return readText(filePath(name));
}

QStringList ProjectSpace::openTodos() const {
    QStringList open;
    static const QRegularExpression item(QStringLiteral(R"(^\s*[-*]\s*\[ \]\s*(.+)$)"));
    for (const auto& line : read(QLatin1String(kTodo)).split(QLatin1Char('\n'))) {
        const auto match = item.match(line);
        if (match.hasMatch())
            open << match.captured(1).trimmed();
    }
    return open;
}

QStringList ProjectSpace::recentDecisions(int count) const {
    const auto text = read(QLatin1String(kDecisions));
    QStringList entries;
    for (const auto& block : text.split(QStringLiteral("\n## "))) {
        if (block.startsWith(QLatin1String("# ")) || block.trimmed().isEmpty())
            continue;
        entries << QStringLiteral("## ") + block.trimmed();
    }
    return entries.mid(std::max<qsizetype>(0, entries.size() - count));
}

QString ProjectSpace::contextSummary(int maxChars) const {
    if (!present(root_) || maxChars <= 0)
        return {};
    const auto clip = [](const QString& text, int chars) {
        const auto trimmed = text.trimmed();
        return trimmed.size() <= chars
                   ? trimmed
                   : trimmed.left(std::max(0, chars - 3)) + QStringLiteral("...");
    };
    // Shares of the budget: summary half, todos a fifth, decisions and notes the rest.
    QStringList parts;
    const auto summary = clip(read(QLatin1String(kSummary)), maxChars / 2);
    if (!summary.isEmpty())
        parts << QStringLiteral("[.sentinel/ozet.md]\n") + summary;
    const auto todos = openTodos();
    if (!todos.isEmpty())
        parts << QStringLiteral("[Open todos, .sentinel/yapilacaklar.md]\n- ") +
                     clip(todos.mid(0, 15).join(QStringLiteral("\n- ")), maxChars / 5);
    const auto decisions = recentDecisions(3);
    if (!decisions.isEmpty())
        parts << QStringLiteral("[Recent decisions, .sentinel/kararlar.md]\n") +
                     clip(decisions.join(QStringLiteral("\n")), maxChars / 7);
    const auto notes = clip(read(QLatin1String(kNotes)), maxChars / 7);
    if (!notes.isEmpty())
        parts << QStringLiteral("[User's notes, .sentinel/Notlar.md: follow them]\n") + notes;
    return clip(parts.join(QStringLiteral("\n\n")), maxChars);
}

bool ProjectSpace::writeWithBackup(const QString& name, const QByteArray& content) const {
    if (content.size() > kMaxFileBytes || !QDir().mkpath(folder()))
        return false;
    const auto target = filePath(name);
    if (QFileInfo::exists(target)) {
        const QString backups = QDir(folder()).filePath(QStringLiteral(".yedek"));
        QDir().mkpath(backups);
        const auto stamp = QDir(backups).filePath(
            name + QLatin1Char('.') +
            QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMddTHHmmsszzz")));
        // Two writes in the same millisecond get numbered copies.
        QString copy = stamp;
        for (int n = 1; QFileInfo::exists(copy); ++n)
            copy = stamp + QLatin1Char('-') + QString::number(n);
        if (!QFile::copy(target, copy))
            return false;
        // Keep the last ten versions of each file.
        auto older =
            QDir(backups).entryList({name + QStringLiteral(".*")}, QDir::Files, QDir::Name);
        while (older.size() > 10)
            QFile::remove(QDir(backups).filePath(older.takeFirst()));
    }
    QSaveFile out(target);
    if (!out.open(QIODevice::WriteOnly))
        return false;
    out.write(content);
    return out.commit();
}

bool ProjectSpace::appendNote(const QString& text, const QString& author) const {
    if (text.trimmed().isEmpty() || !ensure())
        return false;
    auto notes = read(QLatin1String(kNotes));
    if (!notes.endsWith(QLatin1Char('\n')))
        notes += QLatin1Char('\n');
    notes += QStringLiteral("\n- (%1, %2) %3\n")
                 .arg(QDate::currentDate().toString(Qt::ISODate), author, text.trimmed());
    return writeWithBackup(QLatin1String(kNotes), notes.toUtf8());
}

bool ProjectSpace::writeSummary(const QString& text) const {
    if (text.trimmed().isEmpty() || !ensure())
        return false;
    return writeWithBackup(QLatin1String(kSummary), (text.trimmed() + QLatin1Char('\n')).toUtf8());
}

bool ProjectSpace::hasWrittenSummary() const {
    const auto summary = read(QLatin1String(kSummary));
    return !summary.trimmed().isEmpty() &&
           !summary.contains(QStringLiteral("(Henüz yazılmadı.)")) && !summary.contains(autoMarker);
}

bool ProjectSpace::addTodo(const QString& text) const {
    const auto item = text.simplified();
    if (item.isEmpty() || !ensure())
        return false;
    if (openTodos().contains(item))
        return true;
    auto todo = read(QLatin1String(kTodo));
    if (!todo.endsWith(QLatin1Char('\n')))
        todo += QLatin1Char('\n');
    todo += QStringLiteral("- [ ] %1\n").arg(item);
    return writeWithBackup(QLatin1String(kTodo), todo.toUtf8());
}

bool ProjectSpace::markTodo(const QString& text, bool done) const {
    const auto needle = text.simplified();
    if (needle.isEmpty())
        return false;
    auto lines = read(QLatin1String(kTodo)).split(QLatin1Char('\n'));
    const QString from = done ? QStringLiteral("[ ]") : QStringLiteral("[x]");
    const QString to = done ? QStringLiteral("[x]") : QStringLiteral("[ ]");
    for (auto& line : lines) {
        const auto box = line.indexOf(from);
        if (box >= 0 && box < 6 && line.contains(needle, Qt::CaseInsensitive)) {
            line.replace(box, 3, to);
            return writeWithBackup(QLatin1String(kTodo), lines.join(QLatin1Char('\n')).toUtf8());
        }
    }
    return false;
}

bool ProjectSpace::addDecision(const QString& decision, const QString& reason) const {
    if (decision.trimmed().isEmpty() || !ensure())
        return false;
    auto text = read(QLatin1String(kDecisions));
    if (!text.endsWith(QLatin1Char('\n')))
        text += QLatin1Char('\n');
    text += QStringLiteral("\n## %1 — %2\n%3\n")
                .arg(QDate::currentDate().toString(Qt::ISODate), decision.simplified(),
                     reason.trimmed().isEmpty() ? QStringLiteral("(gerekçe yazılmadı)")
                                                : reason.trimmed());
    return writeWithBackup(QLatin1String(kDecisions), text.toUtf8());
}

bool ProjectSpace::recordRun(const QString& goal, const QStringList& changedFiles,
                             const QList<ChecklistItem>& checklist, const QString& answer,
                             bool verified) const {
    if (!present(root_) || !ensure())
        return false;
    bool ok = true;
    for (const auto& item : checklist) {
        const auto content = item.content.simplified().left(300);
        if (content.isEmpty() || item.status == QLatin1String("cancelled"))
            continue;
        ok &= addTodo(content);
        if (item.status == QLatin1String("completed"))
            ok &= markTodo(content, true);
    }
    const auto oneLine = [](const QString& text, int chars) {
        const auto simple = text.simplified();
        return simple.size() <= chars ? simple : simple.left(chars - 3) + QStringLiteral("...");
    };
    QStringList files;
    for (const auto& file : changedFiles)
        files << QDir(root_).relativeFilePath(file);
    files.removeDuplicates();
    const auto line =
        QStringLiteral("- %1 — İstek: %2 | Değişen: %3 | %4: %5")
            .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm")),
                 oneLine(goal, 140),
                 files.isEmpty() ? QStringLiteral("yok")
                                 : files.mid(0, 8).join(QStringLiteral(", ")),
                 verified ? QStringLiteral("Sonuç") : QStringLiteral("Cevap (araçla doğrulanmadı)"),
                 oneLine(answer, 200));
    auto entries = read(QLatin1String(kLog)).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    if (entries.isEmpty() || !entries.first().startsWith(QLatin1String("# ")))
        entries.prepend(QStringLiteral("# Oturum günlüğü"));
    entries.append(line);
    while (entries.size() > 201)
        entries.removeAt(1);
    ok &= writeWithBackup(QLatin1String(kLog),
                          (entries.join(QLatin1Char('\n')) + QLatin1Char('\n')).toUtf8());
    // Small models rarely write the summary. Until someone does, Sentinel keeps an automatic
    // one (marked as such) from the project facts and the latest run; a written summary is
    // never touched.
    if (!hasWrittenSummary()) {
        const auto project = detectProject(root_);
        const auto join = [](const QJsonArray& values) {
            QStringList list;
            for (const auto& value : values)
                list << value.toString();
            return list.isEmpty() ? QStringLiteral("bilinmiyor") : list.join(QStringLiteral("; "));
        };
        const auto text =
            QStringLiteral("# Proje özeti\n\n%1; sen ya da model daha iyisini yazınca kalkar.)\n\n"
                           "- Dil: %2\n- Derleme: %3\n- Test: %4\n- Açık işler: %5\n"
                           "- Son istek (%6): %7%8\n")
                .arg(autoMarker, join(project.value("languages").toArray()),
                     join(project.value("build").toArray()), join(project.value("test").toArray()))
                .arg(openTodos().size())
                .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm")),
                     oneLine(goal, 140),
                     files.isEmpty() ? QString{}
                                     : QStringLiteral(" (değişen: %1)")
                                           .arg(files.mid(0, 5).join(QStringLiteral(", "))));
        ok &= writeWithBackup(QLatin1String(kSummary), text.toUtf8());
    }
    return ok;
}

QJsonObject ProjectSpace::detectProject(const QString& root) {
    const QDir dir(root);
    QJsonArray languages;
    QJsonArray build;
    QJsonArray test;
    QJsonArray entryPoints;
    if (dir.exists(QStringLiteral("CMakeLists.txt"))) {
        languages.append(QStringLiteral("C++"));
        if (dir.exists(QStringLiteral("CMakePresets.json"))) {
            build.append(
                QStringLiteral("cmake --preset <preset> && cmake --build --preset <preset>"));
            test.append(QStringLiteral("ctest --preset <preset> --output-on-failure"));
        } else {
            build.append(QStringLiteral("cmake -S . -B build && cmake --build build"));
            test.append(QStringLiteral("ctest --test-dir build --output-on-failure"));
        }
    }
    if (dir.exists(QStringLiteral("Cargo.toml"))) {
        languages.append(QStringLiteral("Rust"));
        build.append(QStringLiteral("cargo build"));
        test.append(QStringLiteral("cargo test"));
    }
    if (dir.exists(QStringLiteral("package.json"))) {
        languages.append(QStringLiteral("JavaScript/TypeScript"));
        QFile file(dir.filePath(QStringLiteral("package.json")));
        QJsonObject scripts;
        if (file.size() < kMaxFileBytes && file.open(QIODevice::ReadOnly))
            scripts = QJsonDocument::fromJson(file.readAll())
                          .object()
                          .value(QStringLiteral("scripts"))
                          .toObject();
        if (scripts.contains(QStringLiteral("build")))
            build.append(QStringLiteral("npm run build"));
        if (scripts.contains(QStringLiteral("test")))
            test.append(QStringLiteral("npm test"));
    }
    if (dir.exists(QStringLiteral("pyproject.toml")) || dir.exists(QStringLiteral("setup.py")) ||
        dir.exists(QStringLiteral("requirements.txt"))) {
        languages.append(QStringLiteral("Python"));
        test.append(QStringLiteral("python3 -m pytest"));
    }
    if (dir.exists(QStringLiteral("go.mod"))) {
        languages.append(QStringLiteral("Go"));
        build.append(QStringLiteral("go build ./..."));
        test.append(QStringLiteral("go test ./..."));
    }
    // Loose scripts without a project file: the files in the folder tell the language, and
    // test_*.py scripts run on their own.
    if (!languages.contains(QStringLiteral("Python")) &&
        !dir.entryList({QStringLiteral("*.py")}, QDir::Files).isEmpty()) {
        languages.append(QStringLiteral("Python"));
        const auto tests =
            dir.entryList({QStringLiteral("test_*.py"), QStringLiteral("*_test.py")}, QDir::Files);
        for (const auto& file : tests.mid(0, 5))
            test.append(QStringLiteral("python3 %1").arg(file));
    }
    if (!languages.contains(QStringLiteral("Rust")) &&
        !dir.entryList({QStringLiteral("*.rs")}, QDir::Files).isEmpty())
        languages.append(QStringLiteral("Rust (single files, rustc)"));
    if (dir.exists(QStringLiteral("Makefile")) && build.isEmpty()) {
        build.append(QStringLiteral("make"));
        test.append(QStringLiteral("make test"));
    }
    for (const auto* candidate : {"main.py", "main.cpp", "src/main.rs", "src/main.cpp", "index.js",
                                  "src/index.ts", "main.go", "app.py"})
        if (dir.exists(QLatin1String(candidate)))
            entryPoints.append(QLatin1String(candidate));
    return {{"languages", languages},
            {"build", build},
            {"test", test},
            {"entry_points", entryPoints},
            {"generated", QDateTime::currentDateTime().toString(Qt::ISODate)}};
}

QStringList ProjectSpace::smallFileList(const QString& root, int max) {
    QStringList files;
    if (root.isEmpty() || max <= 0)
        return files;
    const QDir base(root);
    QDirIterator it(root, QDir::Files | QDir::NoSymLinks, QDirIterator::Subdirectories);
    // Looking at a bounded number of entries keeps a huge folder cheap.
    for (int seen = 0; it.hasNext(); ++seen) {
        const auto relative = base.relativeFilePath(it.next());
        if (seen > 5000 || files.size() > max)
            return {};
        if (!inSkippedFolder(relative.split(QLatin1Char('/'))))
            files << relative;
    }
    files.sort();
    return files.size() > max ? QStringList{} : files;
}

QString ProjectSpace::regenerateMap() const {
    if (root_.isEmpty() || !QFileInfo(root_).isDir() || !QDir().mkpath(folder()))
        return {};
    const QDir base(root_);
    QMap<QString, int> filesPerFolder;
    QMap<QString, int> filesPerSuffix;
    QStringList symbolLines;
    int files = 0;
    int symbols = 0;
    bool truncated = false;
    QDirIterator it(root_, QDir::Files | QDir::NoSymLinks, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const auto path = it.next();
        const auto relative = base.relativeFilePath(path);
        const auto segments = relative.split(QLatin1Char('/'));
        if (inSkippedFolder(segments))
            continue;
        if (++files > kMaxMapFiles) {
            truncated = true;
            break;
        }
        const auto top =
            segments.size() > 1 ? segments.first() + QLatin1Char('/') : QStringLiteral("(root)");
        ++filesPerFolder[top];
        const auto suffix = QFileInfo(path).suffix().toLower();
        ++filesPerSuffix[suffix.isEmpty() ? QStringLiteral("(none)") : suffix];
        if (symbols < kMaxMapSymbols) {
            const auto line = symbolsLine(path, suffix);
            if (!line.isEmpty()) {
                symbolLines << QStringLiteral("- `%1`: %2").arg(relative, line);
                symbols += int(line.count(QLatin1Char(',')) + 1);
            }
        }
    }
    QStringList out;
    out << QStringLiteral("# Proje haritası")
        << QStringLiteral("Üretildi: %1. %2 dosya%3.")
               .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm")))
               .arg(std::min(files, kMaxMapFiles))
               .arg(truncated ? QStringLiteral(" (sınıra ulaşıldı, kalanı taranmadı)") : QString{})
        << QString{} << QStringLiteral("## Klasörler");
    for (auto it2 = filesPerFolder.cbegin(); it2 != filesPerFolder.cend(); ++it2)
        out << QStringLiteral("- %1 — %2 dosya").arg(it2.key()).arg(it2.value());
    QStringList suffixes;
    for (auto it2 = filesPerSuffix.cbegin(); it2 != filesPerSuffix.cend(); ++it2)
        suffixes << QStringLiteral("%1: %2").arg(it2.key()).arg(it2.value());
    out << QString{} << QStringLiteral("## Dosya türleri") << suffixes.join(QStringLiteral(", "));
    const auto project = detectProject(root_);
    const auto join = [](const QJsonArray& values) {
        QStringList list;
        for (const auto& value : values)
            list << value.toString();
        return list.join(QStringLiteral("; "));
    };
    out << QString{} << QStringLiteral("## Derleme ve test")
        << QStringLiteral("- Dil: %1").arg(join(project.value("languages").toArray()))
        << QStringLiteral("- Derleme: %1").arg(join(project.value("build").toArray()))
        << QStringLiteral("- Test: %1").arg(join(project.value("test").toArray()))
        << QStringLiteral("- Giriş noktaları: %1")
               .arg(join(project.value("entry_points").toArray()));
    // Files without symbols (README.md, scripts) would otherwise look absent.
    const auto names = smallFileList(root_, 300);
    if (!names.isEmpty())
        out << QString{} << QStringLiteral("## Dosyalar")
            << QStringLiteral("- ") + names.join(QStringLiteral("\n- "));
    out << QString{} << QStringLiteral("## Önemli semboller") << symbolLines;
    auto text = out.join(QLatin1Char('\n')) + QLatin1Char('\n');
    if (text.toUtf8().size() > kMaxFileBytes)
        text = QString::fromUtf8(text.toUtf8().left(kMaxFileBytes - 64)) +
               QStringLiteral("\n(harita kısaltıldı)\n");
    if (!writeWithBackup(QLatin1String(kMap), text.toUtf8()) ||
        !writeWithBackup(QLatin1String(kProject), QJsonDocument(project).toJson()))
        return {};
    return text;
}

bool ProjectSpace::isUserNotesPath(const QString& path) {
    const QFileInfo info(path);
    return info.fileName().compare(QLatin1String(kNotes), Qt::CaseInsensitive) == 0 &&
           info.dir().dirName() == QLatin1String(kFolder);
}

bool ProjectSpace::notesChangeAllowed(const QString& before, const QString& after) {
    // Only additions: everything the user wrote stays, in place (trailing blank space aside).
    QString kept = before;
    while (!kept.isEmpty() && kept.back().isSpace())
        kept.chop(1);
    return after.startsWith(kept);
}

} // namespace sentinel::core
