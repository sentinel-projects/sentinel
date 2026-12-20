// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "sentinel/core/model/GgufMetadata.h"
#include "sentinel/core/model/ModelLibrary.h"
#include "sentinel/core/resource/ResourceBudget.h"
#include "sentinel/core/runtime/ProcessExecutor.h"
#include "sentinel/core/runtime/RuntimeProvider.h"
#include <QNetworkAccessManager>
#include <QPointer>
#include <QTimer>
#include <optional>
namespace sentinel::core {
class ApplicationController;
}
namespace sentinel::daemon {
// Owns only processes started by Sentinel. Existing servers are never terminated.
class LocalModelRuntime final : public QObject {
public:
    // In-process adapter seam for deterministic fixtures. Production composition uses
    // ApplicationController and the private Qt network/ProcessExecutor instances.
    // No PID adoption, IPC/settings hook, or additional process authority is exposed.
    struct Selection {
        QString provider, endpoint, model;
        bool busy = false;
    };
    struct Dependencies {
        std::function<Selection()> selection;
        std::function<QList<core::ModelLibraryEntry>()> entries;
        std::function<void(const QString&)> publishStatus;
        std::function<void()> refreshDiscovery;
        std::function<QNetworkReply*(const QNetworkRequest&)> get;
        std::function<QString()> findExecutable;
        std::function<QString(const core::ProcessRequest&, core::ProcessExecutor::StateCallback)>
            start;
        std::function<core::ProcessRecord(const QString&)> record;
        std::function<bool(const QString&)> terminate;
        // Machine facts and the user's per-model context window override (SEN-RT-001).
        // Omitted: no GPU offload and the default context size.
        std::function<core::HardwareFacts()> hardware;
        std::function<std::optional<int>(const QString& model)> contextWindow;
        // What is free on the machine right now (H2): enables partial GPU offload and a
        // context sized to the GPU. Omitted: the plan follows the static facts only.
        std::function<std::optional<core::ResourceBudget>()> budget;
        // Ownership and loaded-model identity for the library and run gate (#43).
        std::function<void(const core::ModelRuntimeStatus&)> publishRuntime;
        bool automaticPolling = true;
    };
    static constexpr int kDefaultContextSize = 8192;
    static constexpr int kMaximumAutomaticContextSize = 32768;
    // How llama-server is launched for a model on this machine.
    struct LaunchPlan {
        bool gpuOffload = false;
        // Layers on the GPU: -1 for all, 0 for none (see core::planLanguageModel).
        int gpuLayers = 0;
        int contextSize = kDefaultContextSize;
        QString summary;
        QStringList reasons;
    };
    // Offload all layers when the model fits a GPU, or a usable GPU's memory is unreported,
    // and the model is not known to be too large. The context size is the user's override
    // when set; otherwise it follows the model's header: its trained length, at most 32K,
    // halved until the f16 KV cache takes at most a quarter of system memory.
    static LaunchPlan planLaunch(const core::ModelLibraryEntry& entry,
                                 const core::HardwareFacts& hardware,
                                 std::optional<int> contextOverride,
                                 const std::optional<core::GgufModelShape>& shape = std::nullopt,
                                 const std::optional<core::ResourceBudget>& budget = std::nullopt);

    explicit LocalModelRuntime(core::ApplicationController& controller, QObject* parent = nullptr);
    explicit LocalModelRuntime(Dependencies dependencies, QObject* parent = nullptr);
    ~LocalModelRuntime() override;
    void ensureRunning();
    void beginShutdown();
    core::RuntimeReadinessState readiness() const {
        return readiness_;
    }
    QString status() const {
        return status_;
    }

private:
    void setStatus(const QString& status);
    void setReadiness(core::RuntimeReadinessState state, const QString& status);
    void invalidateProbe();
    void observeSelection();
    bool acceptsObservation(quint64 revision);
    void verifyIdentity(const QUrl& endpoint, const QString& model, quint64 revision);
    void scheduleReconcile(int delayMs = 0);
    void launch(const QUrl& endpoint, const QString& file, const QString& alias, int gpuLayers,
                int contextSize, const QString& summary = {});
    Dependencies dependencies_;
    core::ProcessExecutor processes_;
    QNetworkAccessManager network_;
    QTimer timer_;
    QString processId_, modelId_, attemptedKey_, status_;
    // The selection key last found to have no downloaded file (see ensureRunning).
    QString missingSelection_;
    Selection observedSelection_;
    bool selectionObserved_ = false;
    quint64 selectionRevision_ = 0;
    QPointer<QNetworkReply> probeReply_;
    core::RuntimeReadinessState readiness_ = core::RuntimeReadinessState::Unknown;
    bool identityConfirmed_ = false;
    bool probing_ = false;
    bool shuttingDown_ = false;
    // GPU offload fallback: a GPU launch that exits before the model is ready is retried once
    // on the CPU for the same key; later exits keep the no-implicit-restart rule.
    bool launchedWithGpu_ = false;
    bool readySinceLaunch_ = false;
    bool fallbackScheduled_ = false;
    // Incremented per launch; an exit callback from an older process is ignored.
    quint64 launchGeneration_ = 0;
    // A listener answered on the endpoint while Sentinel owned no process there.
    bool externalListener_ = false;
    QString loadedModelId_;
    void publishRuntime();
    QString cpuFallbackKey_;
    QString launchFile_, launchAlias_;
    QUrl launchEndpoint_;
    int launchContextSize_ = 8192;
};
} // namespace sentinel::daemon
