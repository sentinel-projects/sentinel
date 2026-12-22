// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/runtime/ProcessSandbox.h"
#include "sentinel/core/voice/ResidentSpeech.h"
#include "sentinel/core/voice/SpeechPlanner.h"
#include "sentinel/core/voice/UnifiedAudioService.h"

#include <QLocalServer>
#include <QLocalSocket>
#include <QThread>
#include <QtConcurrent>

#include <QTemporaryDir>
#include <QtEndian>

#include <QJsonArray>
#include <QtTest>

using namespace sentinel::core;

namespace {

constexpr qint64 kGiB = 1024LL * 1024 * 1024;

GpuDeviceFacts nvidiaFacts() {
    GpuDeviceFacts gpu;
    gpu.pciAddress = QStringLiteral("0000:01:00.0");
    gpu.vendorId = QStringLiteral("0x10de");
    gpu.backends = {QStringLiteral("CUDA")};
    return gpu;
}

GpuBudget nvidia(qint64 used) {
    GpuBudget gpu;
    gpu.pciAddress = QStringLiteral("0000:01:00.0");
    gpu.vendorId = QStringLiteral("0x10de");
    gpu.name = QStringLiteral("RTX 4060");
    gpu.vramTotalBytes = 8 * kGiB;
    gpu.vramUsedBytes = used;
    return gpu;
}

// Laptop: 8 cores, 8 GB GPU of which `used` is taken, plugged in.
SpeechPlanInput laptop(qint64 used) {
    SpeechPlanInput input;
    input.hardware.physicalCpuCount = 8;
    input.hardware.logicalCpuCount = 16;
    input.hardware.gpus = {nvidiaFacts()};
    ResourceBudget budget;
    budget.batteryPresent = true;
    budget.onBattery = false;
    budget.batteryPercent = 90;
    budget.gpus = {nvidia(used)};
    input.budget = budget;
    return input;
}

SpeechPlanInput processorOnly(int cores) {
    SpeechPlanInput input;
    input.hardware.physicalCpuCount = cores;
    input.budget = ResourceBudget{};
    return input;
}

} // namespace

class TestSpeechPlanner : public QObject {
    Q_OBJECT

private slots:
    // macOS: an empty budget and a Metal GPU without PCI facts still give a usable plan.
    void appleSiliconWithEmptyBudgetStillPlans() {
        SpeechPlanInput input;
        input.hardware.operatingSystem = QStringLiteral("macOS");
        input.hardware.physicalCpuCount = 8;
        input.hardware.logicalCpuCount = 8;
        input.hardware.systemRamBytes = 16 * kGiB;
        GpuDeviceFacts metal;
        metal.backend = QStringLiteral("Metal");
        metal.backends = {QStringLiteral("Metal")};
        input.hardware.gpus = {metal};
        input.budget = ResourceBudget{};
        auto plan = planSpeech(input);
        QVERIFY(!plan.whisperModel.isEmpty());
        QVERIFY(plan.whisperThreads > 0);
        input.budget.reset();
        plan = planSpeech(input);
        QVERIFY(!plan.whisperModel.isEmpty());
        input.hardware = {};
        plan = planSpeech(input);
        QVERIFY(!plan.whisperModel.isEmpty());
        QVERIFY(plan.whisperThreads > 0);
    }

    void roomyGpuGetsTheTurboModel() {
        const auto plan = planSpeech(laptop(2 * kGiB));
        QCOMPARE(plan.tier, SpeechTier::A);
        QCOMPARE(plan.whisperModel, QStringLiteral("large-v3-turbo"));
        QVERIFY(plan.whisperOnGpu);
        // Turkish: Kokoro has no Turkish voice.
        QCOMPARE(plan.ttsEngine, QStringLiteral("piper"));
        QVERIFY(plan.reasons.join(' ').contains(QStringLiteral("Kokoro does not")));
    }

    // The language model already holds 6.3 GB: 1.4 GB left is room for "small" only.
    void languageModelLeavesRoomForSmall() {
        const auto plan = planSpeech(laptop(qint64(6.3 * kGiB)));
        QCOMPARE(plan.tier, SpeechTier::B);
        QCOMPARE(plan.whisperModel, QStringLiteral("small"));
        QVERIFY(plan.whisperOnGpu);
    }

    void fullGpuFallsBackToTheProcessor() {
        const auto plan = planSpeech(laptop(qint64(7.8 * kGiB)));
        QCOMPARE(plan.whisperModel, QStringLiteral("small"));
        QVERIFY(!plan.whisperOnGpu);
        QCOMPARE(plan.whisperThreads, 7);
    }

    void englishGetsKokoroWhenThereIsRoom() {
        auto input = laptop(2 * kGiB);
        input.language = QStringLiteral("en");
        QCOMPARE(planSpeech(input).ttsEngine, QStringLiteral("kokoro"));
    }

    void processorTiersFollowTheCores() {
        QCOMPARE(planSpeech(processorOnly(12)).whisperModel, QStringLiteral("small"));
        QCOMPARE(planSpeech(processorOnly(4)).whisperModel, QStringLiteral("base"));
        const auto weak = planSpeech(processorOnly(2));
        QCOMPARE(weak.whisperModel, QStringLiteral("tiny"));
        QCOMPARE(weak.tier, SpeechTier::D);
        QCOMPARE(weak.piperQuality, QStringLiteral("low"));
        QCOMPARE(weak.whisperThreads, 1);
    }

    // On battery a sleeping GPU stays asleep and the processor uses a lighter model.
    void batteryKeepsTheGpuAsleep() {
        auto input = laptop(0);
        input.budget->onBattery = true;
        input.budget->batteryPercent = 70;
        input.budget->gpus[0].asleep = true;
        input.budget->gpus[0].vramUsedBytes.reset();
        const auto plan = planSpeech(input);
        QVERIFY(!plan.whisperOnGpu);
        QCOMPARE(plan.whisperModel, QStringLiteral("base")); // 8 cores, one step lighter
        QVERIFY(plan.reasons.join(' ').contains(QStringLiteral("left asleep")));
    }

    void lowBatteryTakesTheLightestModelAndPushToTalk() {
        auto input = laptop(2 * kGiB);
        input.budget->onBattery = true;
        input.budget->batteryPercent = 12;
        const auto plan = planSpeech(input);
        QCOMPARE(plan.whisperModel, QStringLiteral("tiny"));
        QCOMPARE(planLiveMode(plan, AudioSetup{true, true}, input.budget).mode,
                 LiveModePlan::Mode::PushToTalk);
    }

    // A measurement that is too slow steps the plan down; a fast one keeps it.
    void slowMeasurementStepsDown() {
        auto input = processorOnly(8);
        input.measurement = SpeechMeasurement{QStringLiteral("small"), false, 2000, 1800};
        auto plan = planSpeech(input);
        QCOMPARE(plan.whisperModel, QStringLiteral("base"));
        QVERIFY(plan.reasons.join(' ').contains(QStringLiteral("Measured")));

        input.measurement = SpeechMeasurement{QStringLiteral("small"), false, 2000, 400};
        QCOMPARE(planSpeech(input).whisperModel, QStringLiteral("small"));

        // A short clip dominated by start-up (2.6 s of speech in 1.2 s) is not slow.
        input.measurement = SpeechMeasurement{QStringLiteral("small"), false, 2000, 1200};
        QCOMPARE(planSpeech(input).whisperModel, QStringLiteral("small"));

        // A measurement of another model says nothing about this one.
        input.measurement = SpeechMeasurement{QStringLiteral("tiny"), false, 2000, 1800};
        QCOMPARE(planSpeech(input).whisperModel, QStringLiteral("small"));
    }

    void sharedMemoryGpuIsNotUsed() {
        SpeechPlanInput input = processorOnly(8);
        GpuDeviceFacts facts;
        facts.pciAddress = QStringLiteral("0000:00:02.0");
        facts.backends = {QStringLiteral("Vulkan")};
        input.hardware.gpus = {facts};
        GpuBudget intel;
        intel.pciAddress = facts.pciAddress;
        intel.vendorId = QStringLiteral("0x8086");
        intel.sharedMemory = true;
        input.budget->gpus = {intel};
        const auto plan = planSpeech(input);
        QVERIFY(!plan.whisperOnGpu);
        QCOMPARE(plan.whisperModel, QStringLiteral("small"));
    }

    void liveModeFollowsTheAudioSetup() {
        const auto plan = planSpeech(laptop(2 * kGiB));
        QCOMPARE(planLiveMode(plan, AudioSetup{true, false}, std::nullopt).mode,
                 LiveModePlan::Mode::Full);
        QCOMPARE(planLiveMode(plan, AudioSetup{false, true}, std::nullopt).mode,
                 LiveModePlan::Mode::Full);
        QCOMPARE(planLiveMode(plan, AudioSetup{false, false}, std::nullopt).mode,
                 LiveModePlan::Mode::Half);
        QCOMPARE(
            planLiveMode(planSpeech(processorOnly(2)), AudioSetup{true, true}, std::nullopt).mode,
            LiveModePlan::Mode::PushToTalk);

        const auto json = speechPlanJson(plan, planLiveMode(plan, AudioSetup{}, std::nullopt));
        QCOMPARE(json.value("tier").toString(), QStringLiteral("A"));
        QCOMPARE(json.value("live_mode").toString(), QStringLiteral("half"));
        QVERIFY(!json.value("reasons").toArray().isEmpty());
    }

    void whisperRunsWhereThePlanSays() {
        WhisperSttRuntime runtime(WhisperTranscriptionConfig{});
        auto arguments = runtime.arguments(QStringLiteral("/a.wav"), QStringLiteral("tr"),
                                           WhisperPlacement{7, false});
        QVERIFY(arguments.contains(QStringLiteral("-ng")));
        QCOMPARE(arguments.at(arguments.indexOf(QStringLiteral("-t")) + 1), QStringLiteral("7"));
        arguments = runtime.arguments(QStringLiteral("/a.wav"), {}, WhisperPlacement{});
        QVERIFY(!arguments.contains(QStringLiteral("-ng")));
        QVERIFY(!arguments.contains(QStringLiteral("-t")));
        // No language: detect it; whisper-cli would otherwise assume English and translate.
        QCOMPARE(arguments.at(arguments.indexOf(QStringLiteral("-l")) + 1), QStringLiteral("auto"));
    }

    void whisperModelSizeComesFromTheFileName() {
        QCOMPARE(whisperModelSizeFromPath(QStringLiteral("/m/ggml-large-v3-turbo-q5_0.bin")),
                 QStringLiteral("large-v3-turbo"));
        QCOMPARE(whisperModelSizeFromPath(QStringLiteral("/m/ggml-small.bin")),
                 QStringLiteral("small"));
        QCOMPARE(whisperModelSizeFromPath(QStringLiteral("/m/whisper.bin")), QString());
    }

    // 16 kHz mono 16-bit: 32000 bytes a second.
    void wavDurationFromTheHeader() {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("a.wav"));
        QByteArray wav("RIFF");
        const QByteArray pcm(48000, '\0'); // 1.5 s
        auto le32 = [](quint32 v) {
            QByteArray b(4, '\0');
            qToLittleEndian(v, b.data());
            return b;
        };
        auto le16 = [](quint16 v) {
            QByteArray b(2, '\0');
            qToLittleEndian(v, b.data());
            return b;
        };
        wav += le32(36 + pcm.size()) + "WAVE" + "fmt " + le32(16) + le16(1) + le16(1) +
               le32(16000) + le32(32000) + le16(2) + le16(16) + "data" + le32(pcm.size()) + pcm;
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(wav);
        file.close();
        QCOMPARE(wavDurationMs(path), qint64(1500));
        QCOMPARE(wavDurationMs(dir.filePath(QStringLiteral("missing.wav"))), qint64(0));
    }

    // A GPU run sees the GPU's device nodes and sysfs read-only; any other run sees neither.
    void gpuSandboxSeesTheHardwareOnlyWhenAsked() {
#if !defined(Q_OS_LINUX)
        QSKIP("bubblewrap sandbox is Linux only");
#else
        PlatformProcessSandbox sandbox;
        QTemporaryDir workdir;
        QTemporaryDir scratch;
        SandboxExecutionPlan plan;
        plan.workingDirectory = workdir.path();
        plan.temporaryDirectory = scratch.path();
        auto launch =
            sandbox.prepare(plan, QStringLiteral("/usr/bin/true"), {}, QProcessEnvironment());
        if (launch.result.failureCategory == QLatin1String("BackendUnavailable"))
            QSKIP("bubblewrap is not installed");
        QVERIFY2(launch.permitted, qPrintable(launch.result.failureCategory));
        QVERIFY(!launch.arguments.contains(QStringLiteral("/sys/module")));
        QVERIFY(!launch.arguments.contains(QStringLiteral("--dev-bind")));

        plan.gpuDeviceAccess = true;
        launch = sandbox.prepare(plan, QStringLiteral("/usr/bin/true"), {}, QProcessEnvironment());
        if (QFileInfo(QStringLiteral("/sys/module")).isDir()) {
            const int at = launch.arguments.indexOf(QStringLiteral("/sys/module"));
            QVERIFY(at > 0);
            QCOMPARE(launch.arguments.at(at - 1), QStringLiteral("--ro-bind"));
        }
        if (QFileInfo::exists(QStringLiteral("/dev/nvidiactl")))
            QVERIFY(launch.arguments.contains(QStringLiteral("/dev/nvidiactl")));
#endif
    }

    // A chat answer becomes speakable sentences: no markdown, code, links or emoji, and
    // very short pieces ride along with their neighbour.
    void answersAreSpokenSentenceBySentence() {
        const auto sentences = VoiceSessionService::spokenSentences(
            QStringLiteral("**Merhaba!** Bugün hava 3.5 derece, oldukça soğuk. 😊\n\n"
                           "- Kalın giyin.\n- Şemsiye al.\n\n```bash\nls -la\n```\n"
                           "Ayrıntı için [buraya](https://example.com) bakabilirsin. Tamam."));
        QCOMPARE(sentences.size(), 3);
        QCOMPARE(sentences.at(0), QStringLiteral("Merhaba! Bugün hava 3.5 derece, oldukça soğuk."));
        QCOMPARE(sentences.at(1), QStringLiteral("Kalın giyin. Şemsiye al."));
        QCOMPARE(sentences.at(2), QStringLiteral("Ayrıntı için buraya bakabilirsin. Tamam."));
        QVERIFY(VoiceSessionService::spokenSentences(QStringLiteral("```\ncode\n```")).isEmpty());
    }

    // Whisper's captions for noise are not something the user said.
    void noiseTranscriptsAreNotSpeech() {
        QVERIFY(VoiceSessionService::isNonSpeechTranscript(QStringLiteral("[Müzik]")));
        QVERIFY(VoiceSessionService::isNonSpeechTranscript(QStringLiteral("(gülüşmeler) ...")));
        QVERIFY(VoiceSessionService::isNonSpeechTranscript(QStringLiteral("Altyazı M.K.")));
        QVERIFY(VoiceSessionService::isNonSpeechTranscript(QString()));
        QVERIFY(!VoiceSessionService::isNonSpeechTranscript(
            QStringLiteral("Naber abi ne yapıyorsun?")));
    }

    // The resident whisper-server is spoken to over its Unix socket: a multipart upload
    // with the language (auto when none), a JSON answer back.
    void residentWhisperAnswersOverItsSocket() {
        QTemporaryDir dir;
        const QString socketPath = dir.filePath(QStringLiteral("whisper.sock"));
        QLocalServer server;
        QVERIFY(server.listen(socketPath));
        QByteArray received;
        connect(&server, &QLocalServer::newConnection, this, [&] {
            auto* client = server.nextPendingConnection();
            connect(client, &QLocalSocket::readyRead, client, [&, client] {
                received += client->readAll();
                if (!received.contains("--\r\n") || !received.endsWith("--\r\n"))
                    return;
                const QByteArray body = R"({"text":" Merhaba Sentinel.\n"})";
                client->write(
                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                    QByteArray::number(body.size()) + "\r\n\r\n" + body);
                client->flush();
                client->disconnectFromServer();
            });
        });
        const QString wav = dir.filePath(QStringLiteral("a.wav"));
        QFile file(wav);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("RIFF....WAVEdata");
        file.close();
        auto future =
            QtConcurrent::run([&] { return transcribeThroughSocket(socketPath, wav, {}, 5000); });
        QTRY_VERIFY_WITH_TIMEOUT(future.isFinished(), 5000);
        const auto result = future.result();
        QVERIFY2(result.error.isEmpty(), qPrintable(result.error));
        QCOMPARE(result.text, QStringLiteral("Merhaba Sentinel."));
        QVERIFY(received.startsWith("POST /inference HTTP/1.1"));
        QVERIFY(received.contains("name=\"language\"\r\n\r\nauto"));
        QVERIFY(received.contains("name=\"file\"; filename=\"speech.wav\""));

        const auto unreachable =
            transcribeThroughSocket(dir.filePath(QStringLiteral("none.sock")), wav, {}, 500);
        QVERIFY(!unreachable.error.isEmpty());
        QVERIFY(unreachable.text.isEmpty());
    }

    void piperVoiceSampleRateComesFromItsConfig() {
        QTemporaryDir dir;
        const QString model = dir.filePath(QStringLiteral("tr_TR-dfki-medium.onnx"));
        QFile config(model + QStringLiteral(".json"));
        QVERIFY(config.open(QIODevice::WriteOnly));
        config.write(R"({"audio":{"sample_rate":22050,"quality":"medium"}})");
        config.close();
        QCOMPARE(ResidentPiper::voiceSampleRate(model), 22050);
        QCOMPARE(ResidentPiper::voiceSampleRate(dir.filePath(QStringLiteral("missing.onnx"))), 0);
    }
};

QTEST_GUILESS_MAIN(TestSpeechPlanner)
#include "test_speech_planner.moc"
