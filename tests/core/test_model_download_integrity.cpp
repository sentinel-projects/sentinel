// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

// #22: a managed Hugging Face artifact is only accepted when its source published a
// SHA-256 checksum and a size; an unverifiable artifact must never count as verified.

#include "sentinel/core/model/HuggingFaceModelSource.h"
#include "sentinel/core/model/ModelLibrary.h"
#include "sentinel/core/model/ModelOperationService.h"
#include "sentinel/core/model/ModelService.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtEndian>
#include <QtTest>

using namespace sentinel::core;

namespace {

QByteArray ggufBytes() {
    QByteArray bytes("GGUF");
    bytes.resize(32, '\0');
    qToLittleEndian<quint32>(3, reinterpret_cast<uchar*>(bytes.data()) + 4);
    qToLittleEndian<quint64>(1, reinterpret_cast<uchar*>(bytes.data()) + 8);
    return bytes;
}

ModelLibraryEntry artifactEntry() {
    ModelLibraryEntry entry;
    entry.source.id = QStringLiteral("hugging-face");
    entry.repositoryId = QStringLiteral("test/model");
    entry.artifactFilename = QStringLiteral("model-Q4_K_M.gguf");
    entry.revision = QString(40, QLatin1Char('1'));
    entry.format = QStringLiteral("GGUF");
    entry.installed = ModelLibraryInstalledState::NotInstalled;
    return entry;
}

// Places an artifact and its provenance sidecar where a previous download would have.
QString placeArtifact(ModelOperationService& operations, const ModelLibraryEntry& entry,
                      const QString& sidecarHash, std::optional<bool> verified = std::nullopt) {
    const auto destination = operations.huggingFaceSource()->destinationPath(entry);
    if (destination.isEmpty() || !QDir().mkpath(QFileInfo(destination).absolutePath()))
        return {};
    QFile file(destination);
    if (!file.open(QIODevice::WriteOnly) || file.write(ggufBytes()) != 32)
        return {};
    file.close();
    QFile sidecar(destination + QStringLiteral(".source.json"));
    if (!sidecar.open(QIODevice::WriteOnly))
        return {};
    QJsonObject provenance{{QStringLiteral("repositoryId"), entry.repositoryId},
                           {QStringLiteral("filename"), entry.artifactFilename},
                           {QStringLiteral("revision"), entry.revision},
                           {QStringLiteral("sha256"), sidecarHash}};
    if (verified)
        provenance.insert(QStringLiteral("verified"), *verified);
    sidecar.write(QJsonDocument(provenance).toJson(QJsonDocument::Compact));
    return destination;
}

int registeredLocalFiles(const ModelLibraryService& library) {
    int count = 0;
    for (const auto& entry : library.entries())
        if (entry.source.id == QLatin1String("local-file"))
            ++count;
    return count;
}

} // namespace

class ModelDownloadIntegrityTest final : public QObject {
    Q_OBJECT

private slots:
    // HOME/XDG_* do not isolate QStandardPaths on Windows or macOS; test mode gives every
    // platform a private location that init() empties, so no case sees a previous one's models.
    void initTestCase() {
        QStandardPaths::setTestModeEnabled(true);
        QCoreApplication::setOrganizationName(QStringLiteral("SentinelModelIntegrityTests"));
    }

    void cleanupTestCase() {
        QStandardPaths::setTestModeEnabled(false);
    }

    void init() {
        home_ = std::make_unique<QTemporaryDir>();
        QVERIFY(home_->isValid());
        qputenv("HOME", home_->path().toUtf8());
        qputenv("XDG_DATA_HOME", home_->filePath(QStringLiteral("data")).toUtf8());
        qputenv("XDG_CONFIG_HOME", home_->filePath(QStringLiteral("config")).toUtf8());
        qputenv("XDG_CACHE_HOME", home_->filePath(QStringLiteral("cache")).toUtf8());
        for (const auto location :
             {QStandardPaths::AppDataLocation, QStandardPaths::AppConfigLocation,
              QStandardPaths::CacheLocation})
            QDir(QStandardPaths::writableLocation(location)).removeRecursively();
    }

    void missingHashIsRejectedAndNothingIsRegistered() {
        ModelService models;
        ModelLibraryService library(models);
        ModelOperationService operations(models, library);
        auto entry = artifactEntry(); // no published SHA-256 or size
        QVERIFY(!placeArtifact(operations, entry, QString{}).isEmpty());
        // A legacy sidecar with an empty sha256 must not make the artifact look installed.
        QVERIFY(!operations.huggingFaceSource()->isDownloaded(entry));
        const auto id = operations.start(ModelLibraryAction::DownloadAndRegister, entry);
        const auto record = operations.operation(id);
        QCOMPARE(record.state, ModelOperationState::Failed);
        QCOMPARE(record.error, ModelOperationError::IntegrityFailure);
        QVERIFY(record.statusText.contains(QStringLiteral("cannot be verified")));
        QCOMPARE(registeredLocalFiles(library), 0);
    }

    void missingSizeIsRejected() {
        ModelService models;
        ModelLibraryService library(models);
        ModelOperationService operations(models, library);
        auto entry = artifactEntry();
        entry.artifactHash = QString::fromLatin1(
            QCryptographicHash::hash(ggufBytes(), QCryptographicHash::Sha256).toHex());
        QVERIFY(!placeArtifact(operations, entry, entry.artifactHash).isEmpty());
        const auto record =
            operations.operation(operations.start(ModelLibraryAction::DownloadAndRegister, entry));
        QCOMPARE(record.error, ModelOperationError::IntegrityFailure);
        QCOMPARE(registeredLocalFiles(library), 0);
    }

    void malformedHashIsRejected() {
        ModelService models;
        ModelLibraryService library(models);
        ModelOperationService operations(models, library);
        auto entry = artifactEntry();
        entry.artifactHash = QStringLiteral("not-a-digest");
        entry.sizeBytes = 32;
        const auto record =
            operations.operation(operations.start(ModelLibraryAction::Download, entry));
        QCOMPARE(record.state, ModelOperationState::Failed);
        QCOMPARE(record.error, ModelOperationError::IntegrityFailure);
    }

    void publishedHashAndSizeAreAccepted() {
        ModelService models;
        ModelLibraryService library(models);
        ModelOperationService operations(models, library);
        auto entry = artifactEntry();
        entry.artifactHash = QString::fromLatin1(
            QCryptographicHash::hash(ggufBytes(), QCryptographicHash::Sha256).toHex());
        entry.sizeBytes = 32;
        const auto path = placeArtifact(operations, entry, entry.artifactHash);
        QVERIFY(!path.isEmpty());
        // The file is re-hashed in the background before it is registered.
        const auto id = operations.start(ModelLibraryAction::DownloadAndRegister, entry);
        QTRY_COMPARE(operations.operation(id).state, ModelOperationState::Succeeded);
        QCOMPARE(registeredLocalFiles(library), 1);
    }

    // The sidecar only records that the file once matched. Bytes changed afterwards (same
    // size, so the size check passes) must not be registered.
    void tamperedDownloadedFileIsNotRegistered() {
        ModelService models;
        ModelLibraryService library(models);
        ModelOperationService operations(models, library);
        auto entry = artifactEntry();
        entry.artifactHash = QString::fromLatin1(
            QCryptographicHash::hash(ggufBytes(), QCryptographicHash::Sha256).toHex());
        entry.sizeBytes = 32;
        const auto path = placeArtifact(operations, entry, entry.artifactHash);
        QVERIFY(!path.isEmpty());
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadWrite));
        QVERIFY(file.seek(31));
        QCOMPARE(file.write("X"), 1);
        file.close();
        QVERIFY(operations.huggingFaceSource()->isDownloaded(entry));
        const auto id = operations.start(ModelLibraryAction::DownloadAndRegister, entry);
        QTRY_VERIFY(operations.operation(id).state != ModelOperationState::Running &&
                    operations.operation(id).state != ModelOperationState::Queued);
        QCOMPARE(operations.operation(id).state, ModelOperationState::Failed);
        QCOMPARE(operations.operation(id).error, ModelOperationError::IntegrityFailure);
        QCOMPARE(registeredLocalFiles(library), 0);
    }

    void verificationCanBeCancelled() {
        ModelService models;
        ModelLibraryService library(models);
        ModelOperationService operations(models, library);
        auto entry = artifactEntry();
        entry.artifactHash = QString::fromLatin1(
            QCryptographicHash::hash(ggufBytes(), QCryptographicHash::Sha256).toHex());
        entry.sizeBytes = 32;
        QVERIFY(!placeArtifact(operations, entry, entry.artifactHash).isEmpty());
        const auto id = operations.start(ModelLibraryAction::DownloadAndRegister, entry);
        QCOMPARE(operations.operation(id).state, ModelOperationState::Running);
        QVERIFY(operations.cancel(id));
        QTRY_COMPARE(operations.operation(id).state, ModelOperationState::Cancelled);
        QCOMPARE(registeredLocalFiles(library), 0);
        std::atomic_bool cancelled{true};
        QVERIFY(ModelOperationService::sha256OfFile(
                    operations.huggingFaceSource()->existingPath(entry), cancelled)
                    .isEmpty());
    }

    // The user may explicitly accept an unverified download (#22 decision). A file kept from
    // such a confirmed download is recognised and registered only with that consent.
    void confirmedUnverifiedDownloadIsAccepted() {
        ModelService models;
        ModelLibraryService library(models);
        ModelOperationService operations(models, library);
        auto entry = artifactEntry(); // no published SHA-256 or size
        QVERIFY(!placeArtifact(operations, entry, QString{}, false).isEmpty());
        QVERIFY(operations.huggingFaceSource()->isDownloaded(entry));

        const auto refused =
            operations.operation(operations.start(ModelLibraryAction::DownloadAndRegister, entry));
        QCOMPARE(refused.error, ModelOperationError::IntegrityFailure);
        QCOMPARE(registeredLocalFiles(library), 0);

        const auto confirmed = operations.operation(
            operations.start(ModelLibraryAction::DownloadAndRegister, entry, true));
        QCOMPARE(confirmed.state, ModelOperationState::Succeeded);
        QCOMPARE(registeredLocalFiles(library), 1);
    }

    // Consent is scoped to downloads and never makes a verified sidecar match a different
    // checksum.
    void consentDoesNotBypassChecksumMismatch() {
        ModelService models;
        ModelLibraryService library(models);
        ModelOperationService operations(models, library);
        auto entry = artifactEntry();
        entry.artifactHash = QString(64, QLatin1Char('b'));
        entry.sizeBytes = 32;
        QVERIFY(!placeArtifact(operations, entry, QString(64, QLatin1Char('c')), true).isEmpty());
        QVERIFY(!operations.huggingFaceSource()->isDownloaded(entry));
    }

private:
    std::unique_ptr<QTemporaryDir> home_;
};

QTEST_GUILESS_MAIN(ModelDownloadIntegrityTest)
#include "test_model_download_integrity.moc"
