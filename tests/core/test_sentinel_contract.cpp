// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/model/HardwareCapabilityService.h"
#include "sentinel/core/sentinel/SentinelContract.h"

#include <QtTest>

using namespace sentinel::core;

namespace {

SentinelContractInput fullInput(SentinelInteractionMode mode) {
    SentinelContractInput input;
    input.modelId = QStringLiteral("Qwen3-4B-Q4_K_M");
    input.userName = QStringLiteral("Murat");
    input.language = QStringLiteral("Turkish");
    input.timeZone = QStringLiteral("Europe/Istanbul");
    input.now = QDateTime(QDate(2026, 12, 21), QTime(9, 30));
    input.mode = mode;
    input.capabilities = {QStringLiteral("read-file: read a file before editing it"),
                          QStringLiteral("run-command: run tests after changes")};
    input.machineSummary = QStringLiteral("Linux x86_64, 16 CPU threads, 32.0 GB RAM");
    input.projectSummary = QString(600, QLatin1Char('p'));
    return input;
}

} // namespace

class TestSentinelContract final : public QObject {
    Q_OBJECT

private slots:
    void identityIsSentinelAndModelIsADetail() {
        const auto text = SentinelContract::build(fullInput(SentinelInteractionMode::TextChat));
        QVERIFY(text.startsWith(QStringLiteral("You are Sentinel")));
        QVERIFY(text.contains(QStringLiteral("never by another name")));
        QVERIFY(text.contains(QStringLiteral("\"Qwen3-4B-Q4_K_M\"")));
        QVERIFY(text.contains(QStringLiteral("not your identity")));
        QVERIFY(text.contains(QStringLiteral("talking with is named Murat")));
        QVERIFY(text.contains(QStringLiteral("not yours")));
        QVERIFY(text.contains(QStringLiteral("language is Turkish")));
        QVERIFY(text.contains(QStringLiteral("2026-12-21 09:30 (Monday)")));
        QVERIFY(text.contains(QStringLiteral("Europe/Istanbul")));
        QVERIFY(text.contains(QStringLiteral("Mode: written chat")));
        QVERIFY(text.contains(QStringLiteral("32.0 GB RAM")));
        QVERIFY(text.contains(QStringLiteral("read-file: read a file")));
    }

    void eachModeHasItsOwnLine() {
        const auto voice = SentinelContract::build(fullInput(SentinelInteractionMode::Voice));
        QVERIFY(voice.contains(QStringLiteral("Mode: spoken conversation")));
        QVERIFY(voice.contains(QStringLiteral("speech recognition")));
        QVERIFY(voice.contains(QStringLiteral("read aloud")));
        QVERIFY(voice.contains(QStringLiteral("Never say you are only chatting in text")));
        QVERIFY(!voice.contains(QStringLiteral("Mode: written chat")));
        QVERIFY(SentinelContract::build(fullInput(SentinelInteractionMode::Agent))
                    .contains(QStringLiteral("Mode: task")));
        QVERIFY(SentinelContract::build(fullInput(SentinelInteractionMode::Project))
                    .contains(QStringLiteral("Mode: project")));
    }

    void unknownNameAndLanguageAreSaidPlainly() {
        SentinelContractInput input;
        const auto text = SentinelContract::build(input);
        QVERIFY(text.contains(QStringLiteral("You do not know the user's name")));
        QVERIFY(text.contains(QStringLiteral("language the user writes or speaks in")));
        QVERIFY(!text.contains(QStringLiteral("Current date")));
        QVERIFY(!text.contains(QStringLiteral("Tools open")));
    }

    void budgetDropsCapabilityDetailsThenMachineThenProject() {
        const auto input = fullInput(SentinelInteractionMode::Agent);
        const auto full = SentinelContract::build(input);
        const int fullTokens = SentinelContract::estimateTokens(full);

        // Slightly tight: capability rules shrink to names, everything else stays.
        auto text = SentinelContract::build(input, fullTokens - 5);
        QVERIFY(SentinelContract::estimateTokens(text) <= fullTokens - 5);
        QVERIFY(
            text.contains(QStringLiteral("Tools open in this session: read-file, run-command")));
        QVERIFY(!text.contains(QStringLiteral("read a file before editing")));
        QVERIFY(text.contains(QStringLiteral("32.0 GB RAM")));

        // Tighter: the machine line goes too.
        const auto noDetails = SentinelContract::estimateTokens(text);
        text = SentinelContract::build(input, noDetails - 5);
        QVERIFY(!text.contains(QStringLiteral("32.0 GB RAM")));
        QVERIFY(text.contains(QStringLiteral("Project summary")));

        // Very tight: identity, language, time and mode survive whatever happens.
        text = SentinelContract::build(input, 10);
        QVERIFY(text.contains(QStringLiteral("You are Sentinel")));
        QVERIFY(text.contains(QStringLiteral("language is Turkish")));
        QVERIFY(text.contains(QStringLiteral("2026-12-21")));
        QVERIFY(text.contains(QStringLiteral("Mode: task")));
        QVERIFY(!text.contains(QStringLiteral("Tools open")));
        QVERIFY(!text.contains(QStringLiteral("pppp")));
    }

    void projectSummaryIsCutNotDroppedWhenItFits() {
        auto input = fullInput(SentinelInteractionMode::Project);
        input.capabilities.clear();
        input.machineSummary.clear();
        const auto full = SentinelContract::build(input);
        const auto text =
            SentinelContract::build(input, SentinelContract::estimateTokens(full) - 50);
        QVERIFY(text.contains(QStringLiteral("Project summary")));
        QVERIFY(text.contains(QStringLiteral("p...")));
    }

    void machineSummaryFromHardwareFacts() {
        HardwareFacts facts;
        facts.operatingSystem = QStringLiteral("Linux");
        facts.cpuArchitecture = QStringLiteral("x86_64");
        facts.logicalCpuCount = 16;
        facts.systemRamBytes = qint64(32) * 1024 * 1024 * 1024;
        GpuDeviceFacts gpu;
        gpu.name = QStringLiteral("RTX 4060");
        gpu.reportedVramBytes = qint64(8) * 1024 * 1024 * 1024;
        gpu.backend = QStringLiteral("cuda");
        facts.gpus.append(gpu);
        QCOMPARE(SentinelContract::machineSummary(facts),
                 QStringLiteral(
                     "Linux x86_64, 16 CPU threads, 32.0 GB RAM, RTX 4060 (8.0 GB) via cuda"));
        QVERIFY(SentinelContract::machineSummary({}).isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestSentinelContract)
#include "test_sentinel_contract.moc"
