// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "sentinel/core/model/HardwareCapabilityService.h"
#include "sentinel/core/runtime/IFileSystemService.h"
#include "sentinel/core/voice/PiperTts.h"
#include "sentinel/core/voice/ResidentSpeech.h"
#include "sentinel/core/voice/SpeechPlanner.h"
#include "sentinel/core/voice/Voice.h"
#include "sentinel/core/voice/WhisperTranscription.h"
#include <QAudioDevice>
#include <QAudioFormat>
#include <QAudioOutput>
#include <QAudioSource>
#include <QByteArray>
#include <QMediaDevices>
#include <QMediaPlayer>
#include <QObject>
#include <QQueue>
#include <QStringList>
#include <QTimer>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>

namespace sentinel::core {

enum class AudioFailure {
    None, MicrophonePermissionDenied, AudioDeviceUnavailable, CaptureFailure,
    ModelUnavailable, RuntimeUnavailable, UnsupportedFormat, TranscriptionFailure,
    SynthesisFailure, PlaybackFailure, Cancelled, Timeout, ProviderFailure,
    PermissionDenied, NoSpeechDetected
};
enum class AudioRuntimeReadiness {
    Installed, ModelAvailable, ModelUnavailable, RuntimeAvailable, DependencyMissing,
    UnsupportedPlatform, Ready
};
enum class SpeechHardwareSuitability { Unknown, CpuFriendly, ResourceConstrained };
enum class VoiceInteractionMode { Dictation, VoiceChat, VoiceAgent, ReadAloud, AudioTranscription };
enum class VoiceInteractionState {
    Idle, Listening, Transcribing, Thinking, WaitingForApproval, ToolActivity,
    Synthesizing, Speaking,
    Completed, Failed, Cancelled
};
QString audioFailureName(AudioFailure failure);
QString audioRuntimeReadinessName(AudioRuntimeReadiness readiness);
QString voiceInteractionStateName(VoiceInteractionState state);
struct AudioPrivacyState {
    bool localOnly{true};
    bool cloudProviderActive{false};
    bool processingRawAudio{false};
    bool retainRawRecordings{false};
};
struct SpeechProviderInfo {
    QString id;
    QString runtimeId;
    QString modelId;
    QStringList languages;
    QStringList voices;
    AudioRuntimeReadiness readiness{AudioRuntimeReadiness::DependencyMissing};
    bool installed{false};
    bool modelAvailable{false};
    bool runtimeAvailable{false};
    bool externalDependencyMissing{true};
    bool unsupportedPlatform{false};
    bool local{true};
    bool streaming{false};
    bool cancellable{false};
    bool cpuFriendly{false};
    SpeechHardwareSuitability suitability{SpeechHardwareSuitability::Unknown};
};
struct SpeechTranscript {
    struct Segment {
        QString text;
        qint64 startMs{-1};
        qint64 endMs{-1};
        std::optional<double> confidence;
    };
    QString providerId;
    QString modelId;
    QString language;
    QString detectedLanguage;
    QString partialText;
    QString finalText;
    QList<Segment> segments; // Empty until a runtime supplies authoritative timing.
    AudioFailure failure{AudioFailure::None};
    QString detail;
};
struct SpeechAudio {
    QString providerId;
    QString runtimeId;
    QString modelId;
    QString artifactId;
    QString voiceId;
    QString language;
    QString filePath;
    qint64 durationMs{-1};
    int sampleRate{0};
    int channels{0};
    AudioFailure failure{AudioFailure::None};
    QString detail;
};
struct SpeechSynthesisRequest {
    QString text;
    QString voiceId;
    QString language;
    double speed{1.0};
};
struct AudioDeviceDescriptor {
    QString id;
    QString name;
    bool isDefault{false};
};

// Adapters own runtime/model execution. No UI or permission decision occurs here.
class ISpeechToTextRuntime {
public:
    virtual ~ISpeechToTextRuntime() = default;
    virtual SpeechProviderInfo info() const = 0;
    virtual SpeechTranscript transcribeFile(const QString& authorizedPath,
                                            const QString& language,
                                            std::shared_ptr<std::atomic_bool> cancellation) = 0;
};
class ITextToSpeechRuntime {
public:
    virtual ~ITextToSpeechRuntime() = default;
    virtual SpeechProviderInfo info() const = 0;
    virtual SpeechAudio synthesize(const SpeechSynthesisRequest& request,
                                   std::shared_ptr<std::atomic_bool> cancellation) = 0;
};

// How one transcription runs: whisper.cpp threads and whether it may use the GPU.
struct WhisperPlacement {
    int threads = 0; // 0: whisper.cpp's default
    bool useGpu = true;
};
// "small" from ".../ggml-small-q5_1.bin"; empty when the file name names no known size.
QString whisperModelSizeFromPath(const QString& path);
// Length of a PCM WAV file's audio in milliseconds, from its header; 0 when unreadable.
qint64 wavDurationMs(const QString& path);

class WhisperSttRuntime final : public ISpeechToTextRuntime {
public:
    explicit WhisperSttRuntime(WhisperTranscriptionConfig config) : config_(std::move(config)) {}
    SpeechProviderInfo info() const override;
    SpeechTranscript transcribeFile(const QString& authorizedPath, const QString& language,
                                    std::shared_ptr<std::atomic_bool> cancellation) override;
    // Asked before every transcription, so the placement follows what is free right now.
    // May be called on a worker thread.
    void setPlacement(std::function<WhisperPlacement()> placement) {
        placement_ = std::move(placement);
    }
    // Told how fast each successful transcription ran; may be called on a worker thread.
    void setMeasurementSink(std::function<void(const SpeechMeasurement&)> sink) {
        sink_ = std::move(sink);
    }
    // A resident whisper-server to use while it is ready; the one-shot process otherwise.
    void setResidentEndpoint(std::shared_ptr<ResidentWhisperEndpoint> endpoint) {
        resident_ = std::move(endpoint);
    }
    const WhisperTranscriptionConfig& config() const {
        return config_;
    }
    // The arguments a transcription runs with (exposed for tests).
    QStringList arguments(const QString& path, const QString& language,
                          const WhisperPlacement& placement) const;

private:
    WhisperTranscriptionConfig config_;
    std::function<WhisperPlacement()> placement_;
    std::function<void(const SpeechMeasurement&)> sink_;
    std::shared_ptr<ResidentWhisperEndpoint> resident_;
};
class PiperTtsRuntime final : public ITextToSpeechRuntime {
public:
    explicit PiperTtsRuntime(PiperTtsConfig config) : config_(std::move(config)) {}
    SpeechProviderInfo info() const override;
    SpeechAudio synthesize(const SpeechSynthesisRequest& request,
                           std::shared_ptr<std::atomic_bool> cancellation) override;
private:
    PiperTtsConfig config_;
};
class KokoroTtsRuntime final : public ITextToSpeechRuntime {
public:
    KokoroTtsRuntime(QString modelPath, QString voice)
        : modelPath_(std::move(modelPath)), voice_(std::move(voice)) {}
    SpeechProviderInfo info() const override;
    SpeechAudio synthesize(const SpeechSynthesisRequest& request,
                           std::shared_ptr<std::atomic_bool> cancellation) override;
private:
    QString modelPath_;
    QString voice_;
};

// Capture is in memory. The only temporary WAV is scoped to STT execution and deleted afterward.
class AudioDeviceService final : public QObject {
    Q_OBJECT
public:
    explicit AudioDeviceService(QObject* parent = nullptr);
    QStringList inputDeviceIds() const;
    QStringList outputDeviceIds() const;
    QList<AudioDeviceDescriptor> inputDevices() const;
    QList<AudioDeviceDescriptor> outputDevices() const;
    bool selectInput(const QString& id);
    bool selectOutput(const QString& id);
    QString selectedInputId() const { return inputId_; }
    QString selectedOutputId() const { return outputId_; }
    bool startCapture();
    void requestMicrophonePermission();
    QByteArray stopCapture(); // normalized mono 16 kHz signed 16-bit PCM
    void cancelCapture();
    bool isCapturing() const { return source_ != nullptr; }
    AudioFailure lastFailure() const { return failure_; }
    qreal inputLevel() const { return inputLevel_; }
    bool speechDetected() const { return hadSpeech_; }
    void setVadEnabled(bool enabled) { vadEnabled_ = enabled; }
    bool vadEnabled() const { return vadEnabled_; }
    void setSilenceLimitMs(int ms) { silenceLimitMs_ = qBound(250, ms, 3000); }
    // Open-ended listening (live conversation): no two-minute limit, and between
    // utterances only the last second is kept for the next one's pre-roll.
    void setContinuous(bool continuous) {
        continuous_ = continuous;
    }

signals:
    void inputDevicesChanged();
    void outputDevicesChanged();
    void inputLevelChanged(qreal level);
    void speechStarted();
    void speechEnded();
    void speechSegmentReady(const QByteArray& pcm);
    void captureFailed(AudioFailure failure);
    void microphonePermissionChanged(Qt::PermissionStatus status);

private:
    void readCapture();
    QByteArray normalizedPcm(qsizetype fromByte = 0) const;
    QMediaDevices devices_;
    QString inputId_;
    QString outputId_;
    std::unique_ptr<QAudioSource> source_;
    QIODevice* stream_{nullptr};
    QAudioFormat captureFormat_;
    QByteArray captured_;
    qreal inputLevel_{0};
    bool speechDetected_{false};
    bool hadSpeech_{false};
    qsizetype segmentStartByte_{0};
    bool vadEnabled_{true};
    int silenceMs_{0};
    int voicedMs_{0};
    int silenceLimitMs_{800};
    bool continuous_{false};
    AudioFailure failure_{AudioFailure::None};
};

class AudioPlaybackService final : public QObject {
    Q_OBJECT
public:
    explicit AudioPlaybackService(AudioDeviceService* devices, QObject* parent = nullptr);
    bool playFile(const QString& path, bool replace = true);
    void pause();
    void stop();
    bool isPlaying() const;
    bool isPaused() const;
    qint64 positionMs() const;
    AudioFailure lastFailure() const { return failure_; }

signals:
    void playbackChanged();
    void playbackProgress(qint64 positionMs, qint64 durationMs);
    void playbackFailed(AudioFailure failure);

private:
    QMediaPlayer player_;
    QAudioOutput output_;
    AudioDeviceService* devices_;
    AudioFailure failure_{AudioFailure::None};
};

// Chat and Agent bridges accept only final transcripts. The Agent bridge must enter AgentRuntime.
class VoiceSessionService final : public QObject {
    Q_OBJECT
public:
    explicit VoiceSessionService(QObject* parent = nullptr);
    ~VoiceSessionService() override;
    AudioDeviceService* devices() { return &devices_; }
    AudioPlaybackService* playback() { return &playback_; }
    void setSttRuntime(std::shared_ptr<ISpeechToTextRuntime> runtime);
    void setTtsRuntime(std::shared_ptr<ITextToSpeechRuntime> runtime);
    void setHardwareFacts(HardwareFacts facts) { hardwareFacts_ = std::move(facts); emit providersChanged(); }
    void setChatBridge(std::function<void(const QString&, std::function<void(QString)>)> bridge);
    void setAgentBridge(std::function<void(const QString&, std::function<void(QString, bool)>)> bridge);
    void setBridgeCancellation(std::function<void()> cancelChat,
                               std::function<void()> cancelAgent);
    // The product boundary must grant Read and return its identity-bound path.
    void setFileAuthorization(std::function<std::optional<AuthorizedPath>(const QString&)> authorization,
                              QString workingDirectory);
    void setFileSystemService(const IFileSystemService* service) { fileSystemService_ = service; }
    bool startPushToTalk(VoiceInteractionMode mode, bool speakAnswer = false);
    void stopPushToTalk();
    // GUI-owned, permission-checked mono 16 kHz signed 16-bit capture. No file ingress.
    // `live`: one turn of a spoken conversation. The transcript goes to chat, the answer
    // is spoken sentence by sentence, and the session returns to Listening instead of
    // Completed; silence and noise go back to Listening instead of failing.
    bool transcribeCapturedPcm(const QByteArray& pcm, bool speechDetected, bool live = false);
    bool live() const {
        return live_;
    }
    // Starts a spoken conversation: loads the resident engines (whisper-server, Piper) so
    // every turn skips their start-up, and listens. False when speech is not ready.
    bool beginLive();
    // Ends a spoken conversation: stops whatever is in flight, frees the resident engines
    // (their memory, the GPU's included) and returns to Idle.
    void endLive();
    // Engines a live conversation keeps loaded; empty paths leave the one-shot ones.
    struct ResidentSpeechConfig {
        QString whisperCli;
        QString whisperModel;
        QString piperBinary;
        QString piperModel;
        QString piperSpeaker;
    };
    void setResidentSpeech(ResidentSpeechConfig config,
                           std::function<WhisperPlacement()> placement);
    // A piece of the chat answer as it streams in; complete sentences start sounding now.
    void acceptAnswerDelta(const QString& delta);
    // The sentence being spoken now, for captions.
    QString spokenText() const {
        return spokenText_;
    }
    // Speakable sentences of a chat answer: markdown, code and links removed; very short
    // pieces joined so each synthesis is worth its start-up.
    static QStringList spokenSentences(const QString& text);
    // Whisper writes "[Müzik]", "(gülüşmeler)" or subtitle credits for noise; these are
    // not something the user said.
    static bool isNonSpeechTranscript(const QString& text);
    void transcribeAudioFile(const QString& path, const QString& language = {});
    void readAloud(const QString& text, const QString& voice = {});
    void updateAgentActivity(VoiceInteractionState state);
    void cancel();
    VoiceInteractionState state() const { return state_; }
    VoiceInteractionMode mode() const { return mode_; }
    SpeechTranscript transcript() const { return transcript_; }
    SpeechProviderInfo sttInfo() const;
    quint64 sttRevision() const { return sttRevision_; }
    SpeechProviderInfo ttsInfo() const;
    AudioPrivacyState privacy() const { return privacy_; }
    AudioFailure failure() const { return failure_; }

signals:
    void providersChanged();
    // A spoken conversation started (true) or ended (false).
    void liveChanged(bool live);
    void stateChanged(VoiceInteractionState state);
    void privacyChanged(AudioPrivacyState state);
    void partialTranscriptChanged(const QString& text);
    void finalTranscriptChanged(const QString& text);
    void answerReady(const QString& text);
    void approvalRequired();
    void failed(AudioFailure failure, const QString& detail);

private:
    void setState(VoiceInteractionState state);
    void processFile(const AuthorizedPath& path, const QString& language);
    void processNextSegment(quint64 generation);
    void deliverTranscript(quint64 generation);
    void speak(const QString& text, const QString& voice, quint64 generation);
    void synthesizeNextSentence(quint64 generation);
    void playNextSentence(quint64 generation);
    void finishSpeaking();
    void discardSpeechQueue();
    void sayCompleteSentences(bool final);
    bool residentSpeaking() const {
        return live_ && residentPiper_.running();
    }
    void fail(AudioFailure failure, const QString& detail);
    AudioDeviceService devices_;
    AudioPlaybackService playback_;
    std::shared_ptr<ISpeechToTextRuntime> stt_;
    std::shared_ptr<ITextToSpeechRuntime> tts_;
    HardwareFacts hardwareFacts_;
    std::function<void(const QString&, std::function<void(QString)>)> chatBridge_;
    std::function<void(const QString&, std::function<void(QString, bool)>)> agentBridge_;
    std::function<void()> cancelChatBridge_;
    std::function<void()> cancelAgentBridge_;
    std::function<std::optional<AuthorizedPath>(const QString&)> fileAuthorization_;
    QString fileAuthorizationCwd_;
    const IFileSystemService* fileSystemService_{nullptr};
    VoiceInteractionState state_{VoiceInteractionState::Idle};
    VoiceInteractionMode mode_{VoiceInteractionMode::Dictation};
    SpeechTranscript transcript_;
    QQueue<QByteArray> pendingSegments_;
    QStringList segmentTexts_;
    bool segmentActive_{false};
    bool finalSegmentsRequested_{false};
    AudioPrivacyState privacy_;
    AudioFailure failure_{AudioFailure::None};
    quint64 generation_{0};
    quint64 sttRevision_{0};
    bool speakAnswer_{false};
    QString generatedAudioPath_;
    bool bridgeActive_{false};
    bool live_{false};
    // Sentences still to synthesize, and synthesized ones waiting to play (path, text).
    QStringList sentenceQueue_;
    QQueue<QPair<QString, QString>> readyAudio_;
    bool synthesizing_{false};
    QString speechVoice_;
    QString spokenText_;
    ResidentWhisper residentWhisper_;
    ResidentPiper residentPiper_;
    ResidentSpeechConfig residentConfig_;
    std::function<WhisperPlacement()> residentPlacement_;
    // The streamed answer not yet spoken, and whether the whole answer has arrived.
    QString answerBuffer_;
    bool answerStreamed_ = false;
    bool answerComplete_ = false;
    bool answerSaidAny_ = false;
    std::shared_ptr<std::atomic_bool> operationCancellation_;
};

} // namespace sentinel::core
