// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/provider/protocols/openai_compatible/OpenAiCompatibleProtocol.h"
#include "sentinel/core/provider/protocols/openai_compatible/StreamedChatCollector.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QtTest>

using namespace sentinel::core::provider;

namespace {
QByteArray sse(const QJsonObject& delta, const QString& finish = {}) {
    QJsonObject choice{{"index", 0}, {"delta", delta}};
    choice.insert("finish_reason", finish.isEmpty() ? QJsonValue() : QJsonValue(finish));
    return "data: " +
           QJsonDocument(QJsonObject{{"choices", QJsonArray{choice}}})
               .toJson(QJsonDocument::Compact) +
           "\n\n";
}
QByteArray callPart(int index, const char* id, const char* name, const char* arguments) {
    QJsonObject function{{"arguments", QString::fromUtf8(arguments)}};
    QJsonObject call{{"index", index}, {"function", function}};
    if (*id) {
        function.insert("name", QString::fromUtf8(name));
        call.insert("function", function);
        call.insert("id", QString::fromUtf8(id));
    }
    return sse({{"tool_calls", QJsonArray{call}}});
}
} // namespace

class TestStreamedChatCollector final : public QObject {
    Q_OBJECT

private slots:
    // Cut at every possible byte, the pieces add up to the unstreamed body.
    void toolCallsAreReassembledFromAnyPieces() {
        const auto stream =
            sse({{"role", "assistant"}, {"content", "Bakıyorum. "}}) +
            callPart(0, "a1", "read-file", "{\"path\":") + callPart(0, "", "", "\"/w/ş.py\"}") +
            callPart(1, "a2", "run-command", "{\"command\":\"ls\"}") + sse({}, "tool_calls") +
            "data: {\"choices\":[],\"usage\":{\"completion_tokens\":7}}\n\ndata: [DONE]\n\n";
        for (const int step : {1, 3, 7, 4096}) {
            StreamedChatCollector collector;
            for (qsizetype at = 0; at < stream.size(); at += step)
                collector.feed(stream.mid(at, step));
            const auto parsed = normalizeOpenAiCompatibleNativeResponse(collector.body());
            QVERIFY(parsed.hasChoices);
            QCOMPARE(parsed.text, QStringLiteral("Bakıyorum. "));
            QCOMPARE(parsed.toolCalls.size(), 2);
            QCOMPARE(parsed.toolCalls.at(0).callId, QStringLiteral("a1"));
            QCOMPARE(parsed.toolCalls.at(0).name, QStringLiteral("read-file"));
            QCOMPARE(parsed.toolCalls.at(0).arguments.toString(),
                     QStringLiteral("{\"path\":\"/w/ş.py\"}"));
            QCOMPARE(parsed.toolCalls.at(1).name, QStringLiteral("run-command"));
            QCOMPARE(collector.body().value("usage").toObject().value("completion_tokens").toInt(),
                     7);
        }
    }

    void loopEndsAsAnOutputLimit() {
        for (const auto* field : {"content", "reasoning_content"}) {
            StreamedChatCollector collector;
            int sent = 0;
            while (!collector.looping() && sent < 1000) {
                collector.feed(sse({{QLatin1String(field),
                                     QStringLiteral("Dosyayı inceleyelim ve düzeltelim. ")}}));
                ++sent;
            }
            QVERIFY2(sent < 60, field);
            const auto parsed = normalizeOpenAiCompatibleNativeResponse(collector.body());
            QVERIFY(parsed.outputLimit);
            QVERIFY(parsed.toolCalls.isEmpty());
        }
    }

    void brokenStreamGivesNothing() {
        StreamedChatCollector cut; // connection lost inside a tool call
        cut.feed(callPart(0, "a1", "write-file", "{\"path\":\"/w/a.py\",\"content\":\"yar"));
        QVERIFY(cut.body().isEmpty());
        StreamedChatCollector failed;
        failed.feed(sse({{"content", "x"}}) +
                    "data: {\"error\":{\"message\":\"boom\"}}\n\ndata: [DONE]\n\n");
        QVERIFY(failed.body().isEmpty());
        StreamedChatCollector nothing;
        QVERIFY(nothing.body().isEmpty());
    }

    void plainJsonAnswerStillWorks() {
        StreamedChatCollector collector;
        const QByteArray body =
            "{\n\"choices\":[{\"message\":{\"content\":\"tamam\"},\n\"finish_reason\":\"stop\"}]}";
        collector.feed(body.left(20));
        collector.feed(body.mid(20));
        QCOMPARE(normalizeOpenAiCompatibleNativeResponse(collector.body()).text,
                 QStringLiteral("tamam"));
    }
};

QTEST_GUILESS_MAIN(TestStreamedChatCollector)
#include "test_streamed_chat_collector.moc"
