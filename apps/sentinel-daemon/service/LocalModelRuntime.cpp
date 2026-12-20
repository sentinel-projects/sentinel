// SPDX-License-Identifier: GPL-3.0-or-later
#include "LocalModelRuntime.h"
#include "sentinel/core/model/LanguageModelPlanner.h"
#include "sentinel/core/app/ApplicationController.h"
#include "sentinel/core/model/ModelLibrary.h"
#include "sentinel/core/network/NetworkPolicyService.h"
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QStandardPaths>
#include <QUrlQuery>
namespace sentinel::daemon {
namespace {
LocalModelRuntime::Dependencies controllerDependencies(core::ApplicationController& controller) {
    LocalModelRuntime::Dependencies dependencies;
    dependencies.selection = [&controller] {
        return LocalModelRuntime::Selection{
            controller.selectedRuntimeProvider(), controller.llamaCppEndpoint(),
            controller.selectedLocalModel(),
            controller.agentLoopActive() || controller.chatModeService()->busy()};
    };
    dependencies.entries = [&controller] { return controller.modelLibrary()->entries(); };
    dependencies.publishStatus = [&controller](const QString& status) {
        controller.setProperty("localLlamaRuntimeStatus", status);
    };
    dependencies.refreshDiscovery = [&controller] { controller.refreshModelDiscovery(); };
    dependencies.hardware = [&controller] { return controller.modelLibrary()->hardwareFacts(); };
    dependencies.budget = [&controller]() -> std::optional<core::ResourceBudget> {
        return controller.modelLibrary()->resourceBudget().sampleForLaunch();
    };
    dependencies.publishRuntime = [&controller](const core::ModelRuntimeStatus& status) {
        controller.modelLibrary()->setRuntimeStatus(status);
    };
    dependencies.contextWindow = [&controller](const QString& model) -> std::optional<int> {
        return controller.modelService()
            ->capabilityOverrides(QStringLiteral("llama-cpp-server"), model)
            .contextWindow;
    };
    return dependencies;
}
} // namespace
LocalModelRuntime::LocalModelRuntime(core::ApplicationController& controller, QObject* parent)
    : LocalModelRuntime(controllerDependencies(controller), parent) {
    const auto changed = [this] {
        attemptedKey_.clear();
        missingSelection_.clear();
        observeSelection();
        scheduleReconcile();
    };
    connect(&controller, &core::ApplicationController::localModelSelectionChanged, this, changed);
    connect(&controller, &core::ApplicationController::modelLibraryChanged, this, changed);
    // Endpoint changes emit this existing signal, not localModelSelectionChanged.
    // Observe even A -> B -> A changes before a queued health callback runs.
    connect(&controller, &core::ApplicationController::ollamaStatusChanged, this, [this] {
        const auto revision = selectionRevision_;
        observeSelection();
        if (revision != selectionRevision_) {
            scheduleReconcile();
        }
    });
}
LocalModelRuntime::LocalModelRuntime(Dependencies dependencies, QObject* parent)
    : QObject(parent), dependencies_(std::move(dependencies)), processes_(this), network_(this) {
    // Omitted IO adapters preserve the existing production implementation and permissions.
    if (!dependencies_.get) {
        dependencies_.get = [this](const QNetworkRequest& request) {
            return network_.get(request);
        };
    }
    if (!dependencies_.findExecutable) {
        dependencies_.findExecutable = [] {
            auto binary = QStandardPaths::findExecutable("llama-server");
            if (binary.isEmpty()) {
                binary = QStandardPaths::findExecutable(
                    "llama-server",
                    {QCoreApplication::applicationDirPath(), "/opt/homebrew/bin", "/usr/local/bin",
                     QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation))
                         .filePath("runtimes/llama.cpp/build/bin"),
                     QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation))
                         .filePath("runtimes/llama.cpp/build/bin/Release")});
            }
            return binary;
        };
    }
    if (!dependencies_.start) {
        dependencies_.start = [this](const core::ProcessRequest& request,
                                     core::ProcessExecutor::StateCallback callback) {
            return processes_.start(request, std::move(callback));
        };
    }
    if (!dependencies_.record) {
        dependencies_.record = [this](const QString& id) { return processes_.record(id); };
    }
    if (!dependencies_.terminate) {
        dependencies_.terminate = [this](const QString& id) { return processes_.terminate(id); };
    }
    timer_.setInterval(3000);
    connect(&timer_, &QTimer::timeout, this, &LocalModelRuntime::ensureRunning);
    if (dependencies_.automaticPolling) {
        timer_.start();
        scheduleReconcile();
    }
}
void LocalModelRuntime::scheduleReconcile(int delayMs) {
    if (dependencies_.automaticPolling) {
        QTimer::singleShot(delayMs, this, &LocalModelRuntime::ensureRunning);
    }
}
LocalModelRuntime::~LocalModelRuntime() {
    shuttingDown_ = true;
    timer_.stop();
    ++selectionRevision_;
    // Destruction must not publish through a borrowed controller/test callback.
    // Disconnect before abort; reply adapters may emit finished synchronously.
    const auto reply = probeReply_;
    probeReply_.clear();
    if (reply) {
        QObject::disconnect(reply, nullptr, this, nullptr);
        reply->abort();
        reply->deleteLater();
    }
    processes_.shutdown();
}
void LocalModelRuntime::beginShutdown() {
    shuttingDown_ = true;
    timer_.stop();
    invalidateProbe();
}
void LocalModelRuntime::setStatus(const QString& status) {
    status_ = status;
    dependencies_.publishStatus(status);
}
LocalModelRuntime::LaunchPlan LocalModelRuntime::planLaunch(
    const core::ModelLibraryEntry& entry, const core::HardwareFacts& hardware,
    std::optional<int> contextOverride, const std::optional<core::GgufModelShape>& shape,
    const std::optional<core::ResourceBudget>& budget) {
    core::LanguageModelPlanInput input;
    input.weightsBytes = entry.sizeBytes ? entry.sizeBytes : entry.diskBytes;
    input.fit = entry.fit.state;
    input.hardware = hardware;
    input.budget = budget;
    input.shape = shape;
    input.contextOverride = contextOverride;
    const auto decided = core::planLanguageModel(input);
    LaunchPlan plan;
    plan.gpuLayers = decided.gpuLayers;
    plan.gpuOffload = decided.gpuLayers != 0;
    plan.contextSize = decided.contextSize;
    plan.summary = core::languageModelPlanSummary(decided, shape);
    plan.reasons = decided.reasons;
    return plan;
}
void LocalModelRuntime::setReadiness(core::RuntimeReadinessState state, const QString& status) {
    readiness_ = state;
    if (state == core::RuntimeReadinessState::Ready)
        readySinceLaunch_ = true;
    if (state == core::RuntimeReadinessState::InvalidEndpoint ||
        state == core::RuntimeReadinessState::Unavailable)
        loadedModelId_.clear();
    if (state != core::RuntimeReadinessState::Ready &&
        state != core::RuntimeReadinessState::Unknown) {
        identityConfirmed_ = false;
    }
    setStatus(status);
    publishRuntime();
}
void LocalModelRuntime::publishRuntime() {
    if (!dependencies_.publishRuntime)
        return;
    core::ModelRuntimeStatus runtime;
    runtime.runtimeId = QStringLiteral("llama-cpp-server");
    runtime.ownership = !processId_.isEmpty() ? core::RuntimeOwnership::SentinelOwned
                        : externalListener_   ? core::RuntimeOwnership::External
                                              : core::RuntimeOwnership::Unknown;
    runtime.loadedModelId = loadedModelId_;
    if (!loadedModelId_.isEmpty())
        runtime.activeModelId = loadedModelId_;
    dependencies_.publishRuntime(runtime);
}
void LocalModelRuntime::invalidateProbe() {
    ++selectionRevision_;
    identityConfirmed_ = false;
    probing_ = false;
    // Clear/fence before abort: Qt may emit finished synchronously from abort().
    const auto reply = probeReply_;
    probeReply_.clear();
    if (reply) {
        reply->abort();
        reply->deleteLater();
    }
    setReadiness(core::RuntimeReadinessState::Unknown, "llama.cpp model readiness is unverified.");
}
void LocalModelRuntime::observeSelection() {
    const auto current = dependencies_.selection();
    const bool changed = selectionObserved_ && (current.provider != observedSelection_.provider ||
                                                current.model != observedSelection_.model ||
                                                current.endpoint != observedSelection_.endpoint);
    observedSelection_ = current;
    selectionObserved_ = true;
    if (changed) {
        invalidateProbe();
    }
}
bool LocalModelRuntime::acceptsObservation(quint64 revision) {
    if (shuttingDown_) {
        return false;
    }
    observeSelection();
    return revision == selectionRevision_;
}
void LocalModelRuntime::verifyIdentity(const QUrl& endpoint, const QString& model,
                                       quint64 revision) {
    // Read-only llama.cpp runtime metadata, never catalog membership or an inferred filename.
    // No model query: routers without a selected runtime remain unverified. Disable autoload.
    QUrl props = endpoint;
    props.setPath("/props");
    props.setFragment({});
    QUrlQuery query;
    query.addQueryItem("autoload", "false");
    props.setQuery(query);
    if (core::NetworkPolicyService::instance().check(props) != core::NetworkDecision::Allowed) {
        probing_ = false;
        setReadiness(core::RuntimeReadinessState::Unauthorized,
                     "llama.cpp identity probe is blocked by network policy.");
        return;
    }
    QNetworkRequest request(props);
    request.setTransferTimeout(1500);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::ManualRedirectPolicy);
    auto* reply = dependencies_.get(request);
    probeReply_ = reply;
    connect(reply, &QNetworkReply::finished, this, [this, reply, model, revision] {
        const auto code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto error = reply->error();
        const auto body = reply->readAll();
        reply->deleteLater();
        if (!acceptsObservation(revision) || probeReply_ != reply) {
            return;
        }
        probeReply_.clear();
        probing_ = false;
        const bool previouslyConfirmed = identityConfirmed_;
        identityConfirmed_ = false;
        QJsonParseError parseError;
        const auto document = QJsonDocument::fromJson(body, &parseError);
        const auto props = document.object();
        const auto alias = props.value("model_alias");
        const auto sleeping = props.value("is_sleeping");
        if (code != 200 || error != QNetworkReply::NoError ||
            parseError.error != QJsonParseError::NoError || !document.isObject() ||
            !alias.isString() || alias.toString().isEmpty() || !sleeping.isBool()) {
            loadedModelId_.clear(); // no authoritative identity
            setReadiness(core::RuntimeReadinessState::Unknown,
                         "llama.cpp is reachable; selected model identity is unverified.");
            return;
        }
        loadedModelId_ = alias.toString(); // authoritative: reported by the runtime itself
        if (alias.toString() != model) {
            setReadiness(core::RuntimeReadinessState::MissingModel,
                         "llama.cpp is reachable; the selected model is not loaded.");
            return;
        }
        if (sleeping.toBool()) {
            setReadiness(core::RuntimeReadinessState::Unavailable,
                         "llama.cpp selected model is sleeping; readiness is unavailable.");
            return;
        }
        identityConfirmed_ = true;
        setReadiness(core::RuntimeReadinessState::Ready, "llama.cpp is ready.");
        if (!previouslyConfirmed) {
            dependencies_.refreshDiscovery();
        }
    });
}
void LocalModelRuntime::ensureRunning() {
    if (shuttingDown_) {
        return;
    }
    observeSelection();
    if (probing_) {
        return;
    }
    const auto selected = dependencies_.selection();
    if (selected.provider != "llama-cpp-server") {
        return;
    }
    if (selected.model.trimmed().isEmpty()) {
        setReadiness(core::RuntimeReadinessState::MissingModel,
                     "Select a GGUF model explicitly to start llama.cpp.");
        return;
    }
    const QUrl endpoint(selected.endpoint);
    if (endpoint.scheme() != "http" ||
        (endpoint.host() != "127.0.0.1" && endpoint.host() != "localhost" &&
         endpoint.host() != "::1") ||
        !endpoint.userInfo().isEmpty() ||
        core::NetworkPolicyService::instance().check(endpoint) != core::NetworkDecision::Allowed) {
        setReadiness(core::RuntimeReadinessState::InvalidEndpoint,
                     "llama.cpp endpoint is unavailable or not allowed.");
        return;
    }
    const auto selection = selected.model;
    const auto key = endpoint.toString() + "|" + selection;
    if (!processId_.isEmpty() && modelId_ != selection && !selected.busy) {
        dependencies_.terminate(processId_);
        processId_.clear();
        attemptedKey_.clear();
        missingSelection_.clear();
        scheduleReconcile(1000);
        return;
    }
    QUrl health = endpoint;
    health.setPath("/health");
    health.setQuery(QString{});
    QNetworkRequest request(health);
    request.setTransferTimeout(1500);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::ManualRedirectPolicy);
    const auto revision = ++selectionRevision_;
    if (missingSelection_ != key)
        setReadiness(core::RuntimeReadinessState::Unknown, "Checking llama.cpp model readiness…");
    probing_ = true;
    auto* reply = dependencies_.get(request);
    probeReply_ = reply;
    connect(
        reply, &QNetworkReply::finished, this, [this, reply, endpoint, selection, key, revision] {
            const auto code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const auto error = reply->error();
            reply->deleteLater();
            if (!acceptsObservation(revision) || probeReply_ != reply) {
                return;
            }
            probeReply_.clear();
            externalListener_ = code != 0 && processId_.isEmpty();
            if (code == 200 && error == QNetworkReply::NoError) {
                // llama-server answers /health with 503 while loading: a 200 from our own
                // process means the model loaded, even when /props cannot confirm identity.
                if (!processId_.isEmpty())
                    readySinceLaunch_ = true;
                setReadiness(core::RuntimeReadinessState::Unknown,
                             "llama.cpp is reachable; selected model identity is unverified.");
                verifyIdentity(endpoint, selection, revision);
                return;
            }
            probing_ = false;
            // A selection already known to have no file keeps saying so instead of being
            // overwritten by a generic probe failure on every poll.
            if (missingSelection_ == key && code == 0 &&
                error == QNetworkReply::ConnectionRefusedError && processId_.isEmpty())
                return;
            setReadiness(core::RuntimeReadinessState::Unavailable,
                         "llama.cpp health probe failed; readiness is unavailable.");
            // A loading/other existing listener owns this port. Do not start a competing server.
            if (code != 0 || error != QNetworkReply::ConnectionRefusedError ||
                !processId_.isEmpty() || attemptedKey_ == key) {
                return;
            }
            attemptedKey_ = key;
            QString file, alias;
            core::ModelLibraryEntry chosen;
            // Selections are stored trimmed; published file names may carry stray whitespace
            // (some Hugging Face uploads start with a space), so names are compared trimmed.
            const auto wanted = selection.trimmed();
            for (const auto& entry : dependencies_.entries()) {
                if (entry.format != "GGUF" || entry.localFile.isEmpty() ||
                    !QFileInfo::exists(entry.localFile)) {
                    continue;
                }
                if (entry.nativeModelId.trimmed() == wanted ||
                    entry.displayName.trimmed() == wanted) {
                    file = entry.localFile;
                    alias = wanted;
                    chosen = entry;
                    break;
                }
            }
            if (file.isEmpty()) {
                missingSelection_ = key;
                setReadiness(core::RuntimeReadinessState::MissingModel,
                             QStringLiteral("The selected model \"%1\" is not a downloaded GGUF "
                                            "file. Download or choose a model to start "
                                            "llama.cpp.")
                                 .arg(wanted));
                return;
            }
            const auto plan = planLaunch(
                chosen, dependencies_.hardware ? dependencies_.hardware() : core::HardwareFacts{},
                dependencies_.contextWindow ? dependencies_.contextWindow(selection) : std::nullopt,
                core::readGgufModelShape(chosen.localFile),
                dependencies_.budget ? dependencies_.budget() : std::nullopt);
            qInfo().noquote() << "llama.cpp plan for" << alias << ":" << plan.summary << "—"
                              << plan.reasons.join(QLatin1Char(' '));
            launch(endpoint, file, alias, plan.gpuLayers, plan.contextSize, plan.summary);
        });
}
void LocalModelRuntime::launch(const QUrl& endpoint, const QString& file, const QString& alias,
                               int gpuLayers, int contextSize, const QString& summary) {
    const bool gpuOffload = gpuLayers != 0;
    const auto binary = dependencies_.findExecutable();
    if (binary.isEmpty()) {
        setStatus("llama-server is not installed or not on PATH.");
        return;
    }
    core::ProcessRequest request;
    request.program = binary;
    // --n-gpu-layers is always explicit: llama.cpp's own default differs between versions.
    request.arguments = {"--model",        file,
                         "--alias",        alias,
                         "--host",         endpoint.host(),
                         "--port",         QString::number(endpoint.port(8080)),
                         "--ctx-size",     QString::number(contextSize),
                         "--n-gpu-layers", gpuLayers < 0 ? QStringLiteral("999") : QString::number(gpuLayers),
                         "--parallel",     "1",
                         // An 8-bit key/value cache holds twice the context in the same
                         // memory with no visible quality loss; it needs flash attention.
                         "--flash-attn",   "on",
                         "--cache-type-k", "q8_0",
                         "--cache-type-v", "q8_0",
                         "--jinja"};
    request.timeoutMs = 0;
    // Explicit provider activation authorizes this fixed local runtime command, never a
    // model tool.
    request.unconfinedPermitted = true;
    request.environment = QProcessEnvironment::systemEnvironment();
    modelId_ = alias;
    launchedWithGpu_ = gpuOffload;
    readySinceLaunch_ = false;
    fallbackScheduled_ = false;
    launchFile_ = file;
    launchAlias_ = alias;
    launchEndpoint_ = endpoint;
    launchContextSize_ = contextSize;
    setReadiness(core::RuntimeReadinessState::Unknown,
                 summary.isEmpty()
                     ? (gpuOffload ? QStringLiteral("Starting llama.cpp with GPU offload; loading the selected model…")
                                   : QStringLiteral("Starting llama.cpp; loading the selected model…"))
                     : QStringLiteral("Starting llama.cpp %1; loading the selected model…").arg(summary));
    const auto generation = ++launchGeneration_;
    processId_ = dependencies_.start(request, [this,
                                               generation](const core::ProcessRecord& record) {
        if (shuttingDown_ || generation != launchGeneration_) {
            return; // a previous process (already replaced) exited
        }
        if (record.state == core::ProcessState::Failed ||
            record.state == core::ProcessState::Exited ||
            record.state == core::ProcessState::Cancelled) {
            processId_.clear();
            // A GPU launch that dies before the model is ready (typically out of GPU memory)
            // is retried once on the CPU. Any other exit keeps the no-implicit-restart rule.
            if (launchedWithGpu_ && !readySinceLaunch_ &&
                record.state != core::ProcessState::Cancelled && cpuFallbackKey_ != attemptedKey_) {
                cpuFallbackKey_ = attemptedKey_;
                fallbackScheduled_ = true;
                setReadiness(core::RuntimeReadinessState::Unknown,
                             "GPU offload did not start; retrying llama.cpp on the CPU…");
                // Deferred: the callback may run inside start() before processId_ is set.
                QTimer::singleShot(0, this, [this] {
                    if (!shuttingDown_ && processId_.isEmpty())
                        launch(launchEndpoint_, launchFile_, launchAlias_, 0,
                               launchContextSize_);
                });
                return;
            }
            setReadiness(core::RuntimeReadinessState::Unavailable,
                         record.error.isEmpty() ? "llama.cpp stopped." : record.error);
            dependencies_.refreshDiscovery();
        }
    });
    if (fallbackScheduled_) {
        processId_.clear(); // the failed GPU process; the CPU retry is already queued
        publishRuntime();
        return;
    }
    publishRuntime(); // now Sentinel-owned
    if (dependencies_.record(processId_).state == core::ProcessState::Failed) {
        processId_.clear();
        if (readiness_ != core::RuntimeReadinessState::Unavailable) {
            setReadiness(core::RuntimeReadinessState::Unavailable,
                         "llama.cpp process failed to start.");
        }
    }
}
} // namespace sentinel::daemon
