// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/voice/SpeechPlanner.h"

#include <QJsonArray>
#include <algorithm>

namespace sentinel::core {

namespace {

constexpr qint64 kMiB = 1024LL * 1024;
// GPU memory whisper.cpp needs beside the language model, buffers included.
constexpr qint64 kTurboGpuBytes = 1800 * kMiB;
constexpr qint64 kSmallGpuBytes = 800 * kMiB;
constexpr qint64 kSpeechGpuReserve = 256 * kMiB;
// Live conversation needs transcription well under real time: 1.5 s of speech should be
// text within about half a second. Slower than this, the next lighter model is chosen.
constexpr double kMaximumLiveRealTimeFactor = 0.5;
// Short utterances carry whisper.cpp's fixed start-up (loading the model, ~0.5 s), which
// says nothing about speed: only a wait the user would notice counts as slow.
constexpr qint64 kNoticeableTranscriptionMs = 1500;
constexpr double kLowBatteryPercent = 25.0;

// Lighter step by step: each rung is a whisper model on a device.
struct Rung {
    const char* model;
    bool gpu;
    SpeechTier tier;
};
constexpr Rung kLadder[] = {{"large-v3-turbo", true, SpeechTier::A},
                            {"small", true, SpeechTier::B},
                            {"small", false, SpeechTier::B},
                            {"base", false, SpeechTier::C},
                            {"tiny", false, SpeechTier::D}};
constexpr int kLadderSize = int(sizeof(kLadder) / sizeof(kLadder[0]));

// Kokoro's voices cover these languages; Turkish is not among them.
bool kokoroSpeaks(const QString& language) {
    static const QStringList languages{"en", "es", "fr", "hi", "it", "ja", "pt", "zh"};
    return languages.contains(language.left(2).toLower());
}

int physicalCores(const HardwareFacts& hardware) {
    if (hardware.physicalCpuCount && *hardware.physicalCpuCount > 0)
        return *hardware.physicalCpuCount;
    return std::max(1, hardware.logicalCpuCount / 2);
}

QString gib(qint64 bytes) {
    return QStringLiteral("%1 GB").arg(double(bytes) / double(1024 * kMiB), 0, 'f', 1);
}

} // namespace

QString speechTierName(SpeechTier tier) {
    switch (tier) {
    case SpeechTier::A:
        return QStringLiteral("A");
    case SpeechTier::B:
        return QStringLiteral("B");
    case SpeechTier::C:
        return QStringLiteral("C");
    case SpeechTier::D:
        return QStringLiteral("D");
    }
    return {};
}

QString liveModeName(LiveModePlan::Mode mode) {
    switch (mode) {
    case LiveModePlan::Mode::Full:
        return QStringLiteral("full");
    case LiveModePlan::Mode::Half:
        return QStringLiteral("half");
    case LiveModePlan::Mode::PushToTalk:
        return QStringLiteral("push-to-talk");
    }
    return {};
}

SpeechPlan planSpeech(const SpeechPlanInput& input) {
    SpeechPlan plan;
    const int cores = physicalCores(input.hardware);
    const auto& budget = input.budget;
    const bool onBattery = budget && budget->onBattery.value_or(false);
    const bool lowBattery =
        onBattery && budget->batteryPercent && *budget->batteryPercent < kLowBatteryPercent;

    // GPU room beside whatever already runs there (the language model included).
    std::optional<qint64> gpuFree;
    QString gpuName;
    if (budget) {
        const int index = budget->computeGpuIndex();
        if (index >= 0) {
            const auto& gpu = budget->gpus.at(index);
            bool runtime = false;
            for (const auto& facts : input.hardware.gpus)
                runtime =
                    runtime || (facts.pciAddress == gpu.pciAddress && !facts.backends.isEmpty());
            gpuName = gpu.name;
            if (!runtime) {
                plan.reasons
                    << QStringLiteral("%1 has no GPU runtime installed for speech.").arg(gpu.name);
            } else if (gpu.sharedMemory) {
                plan.reasons << QStringLiteral(
                                    "%1 shares system memory; speech runs on the processor.")
                                    .arg(gpu.name);
            } else if (gpu.asleep && onBattery) {
                plan.reasons << QStringLiteral("On battery, %1 is left asleep.").arg(gpu.name);
            } else if (gpu.vramTotalBytes && (gpu.asleep || gpu.vramUsedBytes)) {
                gpuFree =
                    *gpu.vramTotalBytes - (gpu.asleep ? 0 : *gpu.vramUsedBytes) - kSpeechGpuReserve;
            }
        }
    }

    // Start from the strongest rung the machine allows.
    int rung = 0;
    if (lowBattery) {
        rung = kLadderSize - 1;
        plan.reasons << QStringLiteral("The battery is at %1%; the lightest speech model saves it.")
                            .arg(*budget->batteryPercent, 0, 'f', 0);
    } else if (gpuFree && *gpuFree >= kTurboGpuBytes) {
        rung = 0;
        plan.reasons << QStringLiteral("%1 has %2 free beside the language model.")
                            .arg(gpuName, gib(*gpuFree));
    } else if (gpuFree && *gpuFree >= kSmallGpuBytes) {
        rung = 1;
        plan.reasons << QStringLiteral("%1 has %2 free: room for a small speech model.")
                            .arg(gpuName, gib(*gpuFree));
    } else {
        if (gpuFree)
            plan.reasons << QStringLiteral("%1 has only %2 free; speech runs on the processor.")
                                .arg(gpuName, gib(std::max<qint64>(0, *gpuFree)));
        rung = cores >= 8 ? 2 : cores >= 4 ? 3 : 4;
        plan.reasons << QStringLiteral("The processor has %1 cores.").arg(cores);
        if (onBattery && rung < kLadderSize - 1) {
            ++rung;
            plan.reasons << QStringLiteral("On battery, a lighter model is used.");
        }
    }

    // A real measurement overrides the estimate: too slow for conversation, step down.
    if (input.measurement && input.measurement->audioMs > 0) {
        const auto& measured = *input.measurement;
        const double factor = measured.realTimeFactor();
        if (measured.whisperModel == QLatin1String(kLadder[rung].model) &&
            measured.onGpu == kLadder[rung].gpu && factor > kMaximumLiveRealTimeFactor &&
            measured.processingMs > kNoticeableTranscriptionMs && rung < kLadderSize - 1) {
            ++rung;
            // Skip a GPU rung the machine cannot use.
            while (rung < kLadderSize - 1 && kLadder[rung].gpu && !gpuFree)
                ++rung;
            plan.reasons
                << QStringLiteral(
                       "Measured: %1 took %2 s for %3 s of speech; a lighter model keeps up.")
                       .arg(measured.whisperModel)
                       .arg(double(measured.processingMs) / 1000.0, 0, 'f', 1)
                       .arg(double(measured.audioMs) / 1000.0, 0, 'f', 1);
        }
    }

    plan.tier = kLadder[rung].tier;
    plan.whisperModel = QString::fromLatin1(kLadder[rung].model);
    plan.whisperOnGpu = kLadder[rung].gpu;
    // whisper.cpp scales to about eight threads; one core stays for audio and the interface.
    plan.whisperThreads =
        plan.whisperOnGpu ? std::clamp(cores / 2, 1, 4) : std::clamp(cores - 1, 1, 8);

    if (kokoroSpeaks(input.language) &&
        (plan.tier == SpeechTier::A || plan.tier == SpeechTier::B)) {
        plan.ttsEngine = QStringLiteral("kokoro");
        plan.reasons << QStringLiteral(
            "Kokoro speaks this language and the machine has room for it.");
    } else {
        plan.ttsEngine = QStringLiteral("piper");
        if (!kokoroSpeaks(input.language))
            plan.reasons << QStringLiteral("Piper speaks %1; Kokoro does not.").arg(input.language);
    }
    plan.piperQuality =
        plan.tier == SpeechTier::D ? QStringLiteral("low") : QStringLiteral("medium");
    return plan;
}

LiveModePlan planLiveMode(const SpeechPlan& speech, const AudioSetup& audio,
                          const std::optional<ResourceBudget>& budget) {
    LiveModePlan plan;
    const bool lowBattery = budget && budget->onBattery.value_or(false) && budget->batteryPercent &&
                            *budget->batteryPercent < kLowBatteryPercent;
    if (speech.tier == SpeechTier::D || lowBattery) {
        plan.mode = LiveModePlan::Mode::PushToTalk;
        plan.reasons << (lowBattery
                             ? QStringLiteral("Listening all the time would drain the low battery.")
                             : QStringLiteral(
                                   "This machine transcribes too slowly to listen all the time."));
        return plan;
    }
    if (audio.headset || audio.echoCancellation) {
        plan.mode = LiveModePlan::Mode::Full;
        plan.reasons
            << (audio.headset
                    ? QStringLiteral(
                          "With headphones Sentinel does not hear itself, so you can interrupt it.")
                    : QStringLiteral("Echo cancellation keeps Sentinel from hearing itself, so you "
                                     "can interrupt it."));
        return plan;
    }
    plan.mode = LiveModePlan::Mode::Half;
    plan.reasons << QStringLiteral(
        "Through speakers the microphone would hear Sentinel, so it pauses while Sentinel speaks.");
    return plan;
}

QJsonObject speechPlanJson(const SpeechPlan& speech, const LiveModePlan& live) {
    return {{QStringLiteral("tier"), speechTierName(speech.tier)},
            {QStringLiteral("whisper_model"), speech.whisperModel},
            {QStringLiteral("whisper_on_gpu"), speech.whisperOnGpu},
            {QStringLiteral("whisper_threads"), speech.whisperThreads},
            {QStringLiteral("tts_engine"), speech.ttsEngine},
            {QStringLiteral("piper_quality"), speech.piperQuality},
            {QStringLiteral("live_mode"), liveModeName(live.mode)},
            {QStringLiteral("reasons"), QJsonArray::fromStringList(speech.reasons + live.reasons)}};
}

} // namespace sentinel::core
