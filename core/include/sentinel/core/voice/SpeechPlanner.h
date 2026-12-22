// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Which speech engines suit this machine, and how live conversation should behave on it.
// Pure functions of the machine (HardwareFacts), what is free right now (ResourceBudget),
// the conversation language and, once taken, a real measurement of transcription speed.
// Every plan carries its reasons. See sentinel-yol-haritasi/DONANIM-PROFILI-TASARIM.md (H3).

#include "sentinel/core/model/HardwareCapabilityService.h"
#include "sentinel/core/resource/ResourceBudget.h"

#include <QJsonObject>
#include <QStringList>
#include <optional>

namespace sentinel::core {

// A: GPU with room beside the language model. B: some GPU room or a strong processor.
// C: an ordinary processor. D: a weak processor or a nearly empty battery.
enum class SpeechTier { A, B, C, D };

struct SpeechMeasurement {
    // The Whisper model the measurement was taken with, e.g. "small".
    QString whisperModel;
    bool onGpu = false;
    qint64 audioMs = 0;
    qint64 processingMs = 0;
    // processing / audio; below 1 is faster than real time.
    double realTimeFactor() const {
        return audioMs > 0 ? double(processingMs) / double(audioMs) : 0.0;
    }
};

struct SpeechPlanInput {
    HardwareFacts hardware;
    std::optional<ResourceBudget> budget;
    // ISO 639-1 language of the conversation, e.g. "tr".
    QString language = QStringLiteral("tr");
    std::optional<SpeechMeasurement> measurement;
};

struct SpeechPlan {
    SpeechTier tier = SpeechTier::C;
    // whisper.cpp model: "large-v3-turbo", "small", "base" or "tiny".
    QString whisperModel = QStringLiteral("base");
    bool whisperOnGpu = false;
    int whisperThreads = 4;
    // "kokoro" when it speaks the language and the machine has room, else "piper".
    QString ttsEngine = QStringLiteral("piper");
    // Piper voice quality: "medium" or "low".
    QString piperQuality = QStringLiteral("medium");
    QStringList reasons;
};

SpeechPlan planSpeech(const SpeechPlanInput& input);

struct AudioSetup {
    // Headphones: the microphone does not hear Sentinel speaking.
    bool headset = false;
    // The audio server cancels the speaker's echo (for example PipeWire's echo-cancel).
    bool echoCancellation = false;
};

struct LiveModePlan {
    enum class Mode {
        // Always listening; speaking over Sentinel interrupts it.
        Full,
        // Always listening, but the microphone pauses while Sentinel speaks.
        Half,
        // The user holds the microphone button to speak.
        PushToTalk
    };
    Mode mode = Mode::PushToTalk;
    QStringList reasons;
};

LiveModePlan planLiveMode(const SpeechPlan& speech, const AudioSetup& audio,
                          const std::optional<ResourceBudget>& budget);

QString speechTierName(SpeechTier tier);
QString liveModeName(LiveModePlan::Mode mode);
QJsonObject speechPlanJson(const SpeechPlan& speech, const LiveModePlan& live);

} // namespace sentinel::core
