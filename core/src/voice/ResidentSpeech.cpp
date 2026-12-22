// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/voice/ResidentSpeech.h"

#include <QAudioFormat>
#include <QAudioSink>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QProcessEnvironment>
#include <QUuid>

namespace sentinel::core {

namespace {

// The same sandbox the one-shot speech engines get, for a process that keeps running:
// no network, the engine folder and model read-only, one private writable directory.
ProcessRequest residentRequest(const QString& binary, const QStringList& arguments,
                               const QStringList& readable, const QString& privateDirectory,
                               bool gpu) {
    SandboxExecutionPlan sandbox;
    const QString engineDirectory = QFileInfo(QFileInfo(binary).canonicalFilePath()).absolutePath();
    sandbox.workingDirectory = engineDirectory;
    sandbox.readablePaths = readable;
    if (!engineDirectory.isEmpty() && !sandbox.readablePaths.contains(engineDirectory))
        sandbox.readablePaths.append(engineDirectory);
    sandbox.writablePaths = {privateDirectory};
    sandbox.temporaryDirectory = privateDirectory;
    sandbox.networkAllowed = false;
    sandbox.requireEnforcement = true;
    sandbox.forbidDetachedChildren = true;
    sandbox.gpuDeviceAccess = gpu;
    ProcessRequest request;
    request.program = binary;
    request.arguments = arguments;
    request.workingDirectory = engineDirectory;
    request.environment = QProcessEnvironment::systemEnvironment();
    request.timeoutMs = 0; // lives as long as the conversation
    request.sandbox = sandbox;
    return request;
}

} // namespace

ResidentTranscription transcribeThroughSocket(const QString& socketPath, const QString& wavPath,
                                              const QString& language, int timeoutMs) {
    ResidentTranscription result;
    QFile wav(wavPath);
    if (!wav.open(QIODevice::ReadOnly)) {
        result.error = QStringLiteral("audio unreadable");
        return result;
    }
    const QByteArray audio = wav.readAll();
    const QByteArray boundary = "sentinel" + QUuid::createUuid().toByteArray(QUuid::Id128);
    QByteArray body;
    const auto field = [&](const QByteArray& name, const QByteArray& value) {
        body += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + name +
                "\"\r\n\r\n" + value + "\r\n";
    };
    body += "--" + boundary +
            "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"speech.wav\"\r\n"
            "Content-Type: audio/wav\r\n\r\n" +
            audio + "\r\n";
    field("response_format", "json");
    // whisper assumes English without a language and then translates; detect instead.
    field("language",
          language.trimmed().isEmpty() ? QByteArray("auto") : language.trimmed().toLatin1());
    field("temperature", "0.0");
    body += "--" + boundary + "--\r\n";
    QByteArray request = "POST /inference HTTP/1.1\r\nHost: localhost\r\n"
                         "Content-Type: multipart/form-data; boundary=" +
                         boundary + "\r\nContent-Length: " + QByteArray::number(body.size()) +
                         "\r\nConnection: close\r\n\r\n";
    request += body;

    QLocalSocket socket;
    socket.connectToServer(socketPath);
    if (!socket.waitForConnected(1000)) {
        result.error = QStringLiteral("server unreachable");
        return result;
    }
    socket.write(request);
    QElapsedTimer elapsed;
    elapsed.start();
    QByteArray response;
    qsizetype expected = -1;
    while (elapsed.elapsed() < timeoutMs) {
        if (!socket.waitForReadyRead(std::max<qint64>(1, timeoutMs - elapsed.elapsed()))) {
            if (socket.state() != QLocalSocket::ConnectedState)
                break;
            continue;
        }
        response += socket.readAll();
        const auto headerEnd = response.indexOf("\r\n\r\n");
        if (headerEnd >= 0 && expected < 0) {
            for (const QByteArray& line : response.left(headerEnd).split('\n')) {
                if (line.toLower().startsWith("content-length:"))
                    expected = headerEnd + 4 + line.mid(15).trimmed().toLongLong();
            }
        }
        if (expected >= 0 && response.size() >= expected)
            break;
        if (response.size() > 4 * 1024 * 1024)
            break;
    }
    const auto headerEnd = response.indexOf("\r\n\r\n");
    if (headerEnd < 0 || !response.startsWith("HTTP/1.1 200")) {
        result.error = elapsed.elapsed() >= timeoutMs ? QStringLiteral("timeout")
                                                      : QStringLiteral("bad response");
        return result;
    }
    const auto json = QJsonDocument::fromJson(response.mid(headerEnd + 4)).object();
    result.text = json.value(QStringLiteral("text")).toString().simplified();
    if (json.contains(QStringLiteral("error")))
        result.error = json.value(QStringLiteral("error")).toString();
    return result;
}

ResidentWhisper::ResidentWhisper(QObject* parent)
    : QObject(parent), endpoint_(std::make_shared<ResidentWhisperEndpoint>()) {
    readyPoll_.setInterval(100);
    connect(&readyPoll_, &QTimer::timeout, this, &ResidentWhisper::pollReady);
}

ResidentWhisper::~ResidentWhisper() {
    stop();
}

QString ResidentWhisper::serverBesideCli(const QString& cliPath) {
    const QFileInfo cli(QFileInfo(cliPath).canonicalFilePath());
    if (!cli.exists())
        return {};
    const QString server = cli.dir().filePath(QStringLiteral("whisper-server"));
    return QFileInfo(server).isExecutable() ? server : QString();
}

bool ResidentWhisper::start(const QString& serverBinary, const QString& modelPath, int threads,
                            bool useGpu) {
    if (serverBinary.isEmpty() || !QFileInfo(modelPath).isReadable())
        return false;
    {
        const std::lock_guard lock(endpoint_->mutex);
        if (!processId_.isEmpty() && binary_ == serverBinary && endpoint_->modelPath == modelPath &&
            endpoint_->onGpu == useGpu && threads_ == threads)
            return true;
    }
    stop();
    directory_ = std::make_unique<QTemporaryDir>();
    if (!directory_->isValid())
        return false;
    const QString socket = directory_->filePath(QStringLiteral("whisper.sock"));
    QStringList arguments{QStringLiteral("-m"),     modelPath,
                          QStringLiteral("--host"), socket,
                          QStringLiteral("-t"),     QString::number(std::max(1, threads))};
    if (!useGpu)
        arguments << QStringLiteral("-ng");
    binary_ = serverBinary;
    threads_ = threads;
    {
        const std::lock_guard lock(endpoint_->mutex);
        endpoint_->socketPath = socket;
        endpoint_->modelPath = modelPath;
        endpoint_->onGpu = useGpu;
        endpoint_->ready = false;
    }
    processId_ = executor_.start(residentRequest(serverBinary, arguments, {serverBinary, modelPath},
                                                 directory_->path(), useGpu),
                                 [this](const ProcessRecord& record) {
                                     if (record.state == ProcessState::Exited ||
                                         record.state == ProcessState::Failed ||
                                         record.state == ProcessState::Cancelled) {
                                         const std::lock_guard lock(endpoint_->mutex);
                                         endpoint_->ready = false;
                                         if (record.processId == processId_)
                                             processId_.clear();
                                     }
                                 });
    if (processId_.isEmpty())
        return false;
    startedAt_.start();
    readyPoll_.start();
    return true;
}

void ResidentWhisper::pollReady() {
    QString socketPath;
    {
        const std::lock_guard lock(endpoint_->mutex);
        socketPath = endpoint_->socketPath;
    }
    if (processId_.isEmpty() || startedAt_.elapsed() > 60000) {
        readyPoll_.stop();
        return;
    }
    if (!QFileInfo::exists(socketPath))
        return;
    QLocalSocket probe;
    probe.connectToServer(socketPath);
    if (probe.waitForConnected(100)) {
        probe.disconnectFromServer();
        const std::lock_guard lock(endpoint_->mutex);
        endpoint_->ready = true;
        readyPoll_.stop();
    }
}

void ResidentWhisper::stop() {
    readyPoll_.stop();
    {
        const std::lock_guard lock(endpoint_->mutex);
        endpoint_->ready = false;
    }
    if (!processId_.isEmpty()) {
        executor_.kill(processId_);
        processId_.clear();
    }
    directory_.reset();
}

ResidentPiper::ResidentPiper(QObject* parent) : QObject(parent) {
    feedTimer_.setInterval(20);
    connect(&feedTimer_, &QTimer::timeout, this, [this] {
        feed();
        checkDrained();
    });
}

ResidentPiper::~ResidentPiper() {
    stop();
}

int ResidentPiper::voiceSampleRate(const QString& modelPath) {
    QFile config(modelPath + QStringLiteral(".json"));
    if (!config.open(QIODevice::ReadOnly))
        return 0;
    const auto json = QJsonDocument::fromJson(config.read(1024 * 1024)).object();
    return json.value(QStringLiteral("audio"))
        .toObject()
        .value(QStringLiteral("sample_rate"))
        .toInt();
}

bool ResidentPiper::start(const QString& binary, const QString& modelPath, const QString& speaker,
                          const QAudioDevice& output) {
    if (running() && binary == binary_ && modelPath == modelPath_ && speaker == speaker_)
        return true;
    stop();
    if (!QFileInfo(binary).isExecutable() || !QFileInfo(modelPath).isReadable() ||
        voiceSampleRate(modelPath) <= 0 || output.isNull())
        return false;
    binary_ = binary;
    modelPath_ = modelPath;
    speaker_ = speaker;
    output_ = output;
    launch();
    return running();
}

void ResidentPiper::launch() {
    directory_ = std::make_unique<QTemporaryDir>();
    if (!directory_->isValid())
        return;
    QAudioFormat format;
    format.setSampleRate(voiceSampleRate(modelPath_));
    format.setChannelCount(1);
    format.setSampleFormat(QAudioFormat::Int16);
    sink_ = std::make_unique<QAudioSink>(output_, format);
    sink_->setBufferSize(format.bytesForDuration(250000));
    sinkDevice_ = sink_->start();
    QStringList arguments{QStringLiteral("-m"), modelPath_, QStringLiteral("--output-raw")};
    if (!speaker_.trimmed().isEmpty())
        arguments << QStringLiteral("-s") << speaker_.trimmed();
    const auto generation = ++launchGeneration_;
    processId_ = executor_.start(
        residentRequest(binary_, arguments,
                        {binary_, modelPath_, modelPath_ + QStringLiteral(".json")},
                        directory_->path(), false),
        [this, generation](const ProcessRecord& record) {
            if (generation != launchGeneration_)
                return;
            if (record.state == ProcessState::Exited || record.state == ProcessState::Failed ||
                record.state == ProcessState::Cancelled) {
                processId_.clear();
                if (awaiting_) {
                    awaiting_ = false;
                    sounding_ = false;
                    emit failed(record.error.isEmpty() ? QStringLiteral("Piper stopped")
                                                       : record.error);
                }
            }
        },
        [this, generation](const QString&, ProcessStream stream, const QByteArray& bytes) {
            if (generation != launchGeneration_ || stream != ProcessStream::Stdout)
                return;
            backlog_.append(bytes);
            lastAudio_.restart();
            if (!sounding_) {
                sounding_ = true;
                emit soundStarted();
            }
            feed();
        });
    feedTimer_.start();
}

bool ResidentPiper::say(const QString& sentence) {
    const QString line = sentence.simplified();
    if (line.isEmpty() || !running())
        return false;
    awaiting_ = true;
    lastAudio_.restart();
    return executor_.write(processId_, line.toUtf8() + '\n');
}

void ResidentPiper::feed() {
    if (!sinkDevice_ || backlog_.isEmpty())
        return;
    const qsizetype room = sink_->bytesFree();
    if (room <= 0)
        return;
    const qsizetype written =
        sinkDevice_->write(backlog_.constData(), std::min(room, backlog_.size()));
    if (written > 0)
        backlog_.remove(0, written);
}

void ResidentPiper::checkDrained() {
    if (!awaiting_ || !backlog_.isEmpty() || !sink_)
        return;
    // Piper sends a sentence's audio within ~0.15 s; a quiet stdout and an empty device
    // buffer mean everything said has been heard.
    if (lastAudio_.elapsed() < 400 || sink_->bytesFree() < sink_->bufferSize())
        return;
    awaiting_ = false;
    sounding_ = false;
    emit finished();
}

void ResidentPiper::interrupt() {
    backlog_.clear();
    awaiting_ = false;
    sounding_ = false;
    if (!running())
        return;
    // What Piper still holds for this turn would play on the next one: start afresh.
    ++launchGeneration_;
    executor_.kill(processId_);
    processId_.clear();
    if (sink_)
        sink_->stop();
    sinkDevice_ = nullptr;
    launch();
}

void ResidentPiper::stop() {
    feedTimer_.stop();
    ++launchGeneration_;
    backlog_.clear();
    awaiting_ = false;
    sounding_ = false;
    if (!processId_.isEmpty()) {
        executor_.kill(processId_);
        processId_.clear();
    }
    if (sink_)
        sink_->stop();
    sinkDevice_ = nullptr;
    sink_.reset();
    directory_.reset();
}

} // namespace sentinel::core
