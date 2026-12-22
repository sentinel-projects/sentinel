// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/chat/RepetitionDetector.h"

#include <QtTest>

using namespace sentinel::core;

class TestRepetitionDetector final : public QObject {
    Q_OBJECT

    // Feeds the text in small pieces, as a stream does; the length consumed when stuck, or -1.
    static qsizetype feed(RepetitionDetector& detector, const QString& text) {
        for (qsizetype at = 0; at < text.size(); at += 7)
            if (detector.append(text.mid(at, 7)))
                return at;
        return -1;
    }

private slots:
    void stuckAnswerStopsEarlyAndKeepsOneBlock_data() {
        QTest::addColumn<QString>("block");
        QTest::newRow("sentence") << QStringLiteral(
            "Bu dosya projenin ana dosyasıdır ve selam verir. ");
        QTest::newRow("words") << QStringLiteral("evet ");
        QTest::newRow("paragraph")
            << QStringLiteral("Önce dosyayı aç, sonra düzenle ve kaydet; ").repeated(3) +
                   QStringLiteral("bitti.\n\n");
    }
    void stuckAnswerStopsEarlyAndKeepsOneBlock() {
        QFETCH(QString, block);
        const auto intro = QStringLiteral("Tabii, açıklayayım: ");
        RepetitionDetector detector;
        const auto stopped = feed(detector, intro + block.repeated(400));
        QVERIFY(stopped > 0);
        QVERIFY2(stopped < 1500, qPrintable(QString::number(stopped)));
        const auto kept = detector.trimmed();
        QVERIFY(kept.startsWith(intro.trimmed()));
        QVERIFY(kept.size() <= intro.size() + block.size());
        QVERIFY(kept.contains(block.trimmed().left(4)));
    }

    void ordinaryAnswersPass_data() {
        QTest::addColumn<QString>("text");
        QString list, table, code;
        for (int i = 0; i < 60; ++i) {
            list += QStringLiteral("- Madde %1: bir şey yap ve sonucu yaz\n").arg(i);
            table += QStringLiteral("| dosya%1.py | %2 | tamam |\n").arg(i).arg(i * 3);
            code += QStringLiteral("    values.append(%1)\n").arg(i);
        }
        QTest::newRow("list") << list;
        QTest::newRow("table") << table;
        QTest::newRow("code") << code;
        QTest::newRow("separator") << QString(3000, QLatin1Char('-'));
        QTest::newRow("spaces") << QString(3000, QLatin1Char(' '));
        QTest::newRow("numbers") << QStringLiteral("0, ").repeated(800);
        QTest::newRow("said-three-times")
            << QStringLiteral("Dikkat: önce yedek al, sonra dosyayı düzenle. ").repeated(3);
    }
    void ordinaryAnswersPass() {
        QFETCH(QString, text);
        RepetitionDetector detector;
        QCOMPARE(feed(detector, text), qsizetype(-1));
        QCOMPARE(detector.trimmed(), text);
    }
};

QTEST_GUILESS_MAIN(TestRepetitionDetector)
#include "test_repetition_detector.moc"
