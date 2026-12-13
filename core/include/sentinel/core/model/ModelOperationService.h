// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "sentinel/core/model/ModelLibrary.h"
#include "sentinel/core/model/HuggingFaceModelSource.h"
#include "sentinel/core/model/ModelStorageManager.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QFutureWatcher>
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QQueue>
#include <QSaveFile>
#include <QUrl>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>

class QNetworkAccessManager;
class QNetworkReply;
class QTimer;

namespace sentinel::core {

enum class ModelOperationKind {
    Pull, Remove, Import, RemoveRegistration, Refresh, OpenExternalManager,
    Download, DownloadAndRegister, RemoveManagedArtifact, RevealLocalFile
};
enum class ModelOperationState { Queued, Running, Succeeded, Failed, Cancelled, Interrupted };
enum class ModelOperationError {
    None, RuntimeUnavailable, AuthenticationOrConfiguration, ModelNotFound,
    NetworkFailure, DiskOrStorageFailure, OperationRejected, Cancelled,
    UnsupportedAction, MalformedRuntimeResponse, RateLimited, IntegrityFailure,
    AuthenticationRequired, AccessDenied, GatedModel, Offline
};

struct ModelOperationRecord {
    QString id;
    ModelOperationKind kind = ModelOperationKind::Refresh;
    ModelOperationState state = ModelOperationState::Queued;
    ModelOperationError error = ModelOperationError::None;
    QString libraryId;
    QString providerId;
    QString runtimeId;
    QString sourceId;
    QString nativeModelId;
    QString localFile;
    QString managedStorageRoot;
    QString targetUrl;
    QString repositoryId;
    QString artifactFilename;
    QString revision;
    QString artifactHash;
    QString artifactEtag;
    std::optional<qint64> expectedBytes;
    // The user explicitly accepted downloading an artifact whose source published no
    // SHA-256 or size (#22). Never set implicitly.
    bool allowUnverified = false;
    std::optional<double> progress;
    std::optional<qint64> bytesTransferred;
    std::optional<qint64> bytesTotal;
    QString statusText;
    QDateTime startedAt;
    QDateTime endedAt;
    bool cancellable = false;
    bool managedDownloadStarted = false;
};

class ModelOperationService final : public QObject {
    Q_OBJECT
public:
    ModelOperationService(ModelService& models, ModelLibraryService& library,
                          QObject* parent = nullptr);
    ~ModelOperationService() override;
    // Streaming SHA-256 (lower-case hex) of a file; empty when unreadable or cancelled.
    static QString sha256OfFile(const QString& path, const std::atomic_bool& cancel);
    void setOllamaEndpoint(const QString& endpoint);
    void setLmStudioEndpoint(const QString& endpoint);
    HuggingFaceModelSource* huggingFaceSource() { return &huggingFaceSource_; }
    ModelStorageManager& storageManager() { return storageManager_; }
    ModelStorageSnapshot storageSnapshot() const;
    bool setHuggingFaceStorageRoot(const QString& path);
    void setHuggingFaceTokenProvider(std::function<QString()> provider);
    // allowUnverified: the user confirmed downloading an artifact that cannot be verified.
    QString start(ModelLibraryAction action, const ModelLibraryEntry& entry,
                  bool allowUnverified = false);
    QString pullOllama(const QString& modelId);
    QString importGguf(const QString& filePath, const QString& runtimeModelId = {});
    QString refresh(const QString& providerId);
    bool cancel(const QString& operationId);
    ModelOperationRecord operation(const QString& operationId) const;
    QList<ModelOperationRecord> operations() const;
    QJsonObject clearOwnedCache(int olderThanDays = 0);
    bool resolveInterrupted(const QString& operationId);
    int pruneOperationHistory(int olderThanDays);

signals:
    void operationChanged(const sentinel::core::ModelOperationRecord& record);
    void catalogChanged(const QString& providerId);

private:
    void loadRecoveryJournal();
    bool saveRecoveryJournal();
    int cleanupInterruptedDownload(const ModelOperationRecord& record);
    QString enqueue(ModelOperationRecord record);
    void startNext();
    void beginNetwork(const ModelOperationRecord& record);
    void beginDownload(const ModelOperationRecord& record);
    void issueDownloadRequest(const QUrl& url, const QString& id, const QString& destination,
                              const ModelLibraryEntry& artifact, bool verifiable);
    void consumeDownloadData(const QByteArray& data);
    void registerExistingAfterVerification(const ModelOperationRecord& record,
                                           const ModelLibraryEntry& artifact, const QString& path);
    void processPullLines(bool finalChunk);
    void finish(ModelOperationState state, ModelOperationError error, const QString& status);
    void update(const ModelOperationRecord& record);
    void refreshAfterMutation(const QString& providerId);
    void refreshOllamaTelemetry();
    QUrl endpointFor(const QString& providerId) const;

    ModelService& models_;
    ModelLibraryService& library_;
    LMStudioNativeCatalogAdapter lmStudioCatalog_;
    HuggingFaceModelSource huggingFaceSource_;
    ModelStorageManager storageManager_;
    QNetworkAccessManager* network_ = nullptr;
    QNetworkReply* activeReply_ = nullptr;
    std::unique_ptr<QSaveFile> downloadFile_;
    std::unique_ptr<QCryptographicHash> downloadHash_;
    QByteArray downloadPrefix_;
    qint64 downloadedBytes_ = 0;
    bool downloadStorageFailed_ = false;
    int downloadRedirects_ = 0;
    QUrl activeEndpoint_;
    QTimer* timeout_ = nullptr;
    QHash<QString, ModelOperationRecord> records_;
    QQueue<QString> queue_;
    QString activeId_;
    QByteArray pullBuffer_;
    bool pullSucceeded_ = false;
    bool pullFailed_ = false;
    ModelOperationError pullError_ = ModelOperationError::None;
    bool cancelRequested_ = false;
    // Background re-hash of an already-downloaded artifact before it is registered.
    std::shared_ptr<std::atomic_bool> hashCancel_;
    QFutureWatcher<QString>* hashWatcher_ = nullptr;
    QString ollamaEndpoint_ = QStringLiteral("http://127.0.0.1:11434");
    QString lmStudioEndpoint_ = QStringLiteral("http://127.0.0.1:1234");
    ModelRuntimeStatus ollamaRuntimeStatus_;
};

} // namespace sentinel::core

Q_DECLARE_METATYPE(sentinel::core::ModelOperationRecord)
