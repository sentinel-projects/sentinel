// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Speech engines that stay loaded for a whole spoken conversation. Starting whisper.cpp or
// Piper for every utterance costs about a second each (loading the model); kept resident,
// a transcription takes 0.1-0.3 s and a sentence starts sounding after 0.05-0.15 s.
// Both run in the same sandbox as the one-shot engines: no network, read-only engine
// folder and model, a private writable directory.

#include "sentinel/core/runtime/ProcessExecutor.h"

#include <QAudioDevice>
#include <QByteArray>
#include <QElapsedTimer>
#include <QObject>
#include <QString>
#include <QTemporaryDir>
#include <QTimer>
#include <memory>
#include <mutex>
#include <optional>

class QAudioSink;
class QIODevice;

namespace sentinel::core {

// Where a resident whisper-server listens; shared with worker threads that transcribe.
struct ResidentWhisperEndpoint {
    mutable std::mutex mutex;
    QString socketPath;
    bool ready = false;
    QString modelPath;
    bool onGpu = false;

    std::optional<QString> readySocket() const {
        const std::lock_guard lock(mutex);
        return ready ? std::optional<QString>(socketPath) : std::nullopt;
    }
};

// One transcription through a resident whisper-server's Unix socket (HTTP/1.1, multipart).
// Blocking; meant for worker threads. Empty text and `error` set on failure.
struct ResidentTranscription {
    QString text;
    QString error;
};
ResidentTranscription transcribeThroughSocket(const QString& socketPath, const QString& wavPath,
                                              const QString& language, int timeoutMs);

// whisper.cpp's whisper-server beside the configured whisper-cli, model kept loaded.
class ResidentWhisper final : public QObject {
    Q_OBJECT
public:
    explicit ResidentWhisper(QObject* parent = nullptr);
    ~ResidentWhisper() override;

    // whisper-server next to the given whisper-cli, if the engine folder has one.
    static QString serverBesideCli(const QString& cliPath);

    // Starts (or keeps) the server for this model and placement; restarts it when they
    // changed. Returns false when there is no server binary.
    bool start(const QString& serverBinary, const QString& modelPath, int threads, bool useGpu);
    void stop();
    std::shared_ptr<ResidentWhisperEndpoint> endpoint() const {
        return endpoint_;
    }

private:
    void pollReady();

    ProcessExecutor executor_;
    QString processId_;
    std::unique_ptr<QTemporaryDir> directory_;
    std::shared_ptr<ResidentWhisperEndpoint> endpoint_;
    QTimer readyPoll_;
    QElapsedTimer startedAt_;
    QString binary_;
    int threads_ = 0;
};

// Piper kept running with --output-raw: one sentence per stdin line, 16-bit mono audio
// streamed back and played as it arrives.
class ResidentPiper final : public QObject {
    Q_OBJECT
public:
    explicit ResidentPiper(QObject* parent = nullptr);
    ~ResidentPiper() override;

    // Sample rate from the voice's .onnx.json; 0 when unreadable.
    static int voiceSampleRate(const QString& modelPath);

    bool start(const QString& binary, const QString& modelPath, const QString& speaker,
               const QAudioDevice& output);
    void stop();
    bool running() const {
        return !processId_.isEmpty();
    }
    // Queues one sentence; it sounds as soon as Piper produces it.
    bool say(const QString& sentence);
    // Stops talking now (the user interrupted): drops what is queued and restarts Piper so
    // the next turn is not preceded by the rest of this one.
    void interrupt();
    bool speaking() const {
        return awaiting_ || !backlog_.isEmpty();
    }

signals:
    // The first sound of what was said since the last finished().
    void soundStarted();
    // Everything said has been played.
    void finished();
    void failed(const QString& detail);

private:
    void launch();
    void feed();
    void checkDrained();

    ProcessExecutor executor_;
    QString processId_;
    QString binary_;
    QString modelPath_;
    QString speaker_;
    QAudioDevice output_;
    std::unique_ptr<QTemporaryDir> directory_;
    std::unique_ptr<QAudioSink> sink_;
    QIODevice* sinkDevice_ = nullptr;
    QByteArray backlog_;
    QTimer feedTimer_;
    QElapsedTimer lastAudio_;
    bool awaiting_ = false;
    bool sounding_ = false;
    quint64 launchGeneration_ = 0;
};

} // namespace sentinel::core
