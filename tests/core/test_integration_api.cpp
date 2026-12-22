// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/integration/IntegrationApi.h"
#include "sentinel/core/project/ProjectSpace.h"

#include <QFileInfo>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QtTest>

using namespace sentinel::core;

namespace {
IntegrationApi::Sources sources(const QString& root) {
    IntegrationApi::Sources s;
    s.providerId = [] { return QStringLiteral("llama-cpp-server"); };
    s.modelId = [] { return QStringLiteral("Qwen3-4B"); };
    s.liveVoice = [] { return true; };
    s.busy = [] { return false; };
    s.projectRoot = [root] { return root; };
    return s;
}
} // namespace

class TestIntegrationApi final : public QObject {
    Q_OBJECT

private slots:
    void statusIsReadOnlyFactsWithoutPaths() {
        QTemporaryDir root;
        QVERIFY(ProjectSpace(root.path()).ensure());
        const auto status = IntegrationApi(sources(root.path())).status();
        QCOMPARE(status.value("model_id").toString(), QStringLiteral("Qwen3-4B"));
        QVERIFY(status.value("live_voice").toBool());
        QVERIFY(!status.value("busy").toBool());
        QVERIFY(status.value("project_memory").toBool());
        QCOMPARE(status.value("project").toString(), QFileInfo(root.path()).fileName());
        QVERIFY(!QString::fromUtf8(QJsonDocument(status).toJson()).contains(root.path()));
        QVERIFY(!status.value("version").toString().isEmpty());
        // No sources at all: still a valid, empty status.
        QVERIFY(!IntegrationApi({}).status().value("project_memory").toBool());
    }

    void noteGoesToTheOpenProjectCreditedToTheCaller() {
        QTemporaryDir root;
        ProjectSpace space(root.path());
        QVERIFY(space.ensure());
        const IntegrationApi api(sources(root.path()));
        const auto result = api.addProjectNote(QStringLiteral("  Paket adı ro-store olacak. "),
                                               QStringLiteral("Ro-Store"));
        QVERIFY(result.ok);
        QVERIFY(space.read("Notlar.md")
                    .contains(QStringLiteral("Ro-Store) Paket adı ro-store olacak.")));
        QVERIFY(space.read("Notlar.md").startsWith(QStringLiteral("# Notlar")));
    }

    void noteIsRefusedWithoutAProjectOrWithBadText() {
        QTemporaryDir root;
        const IntegrationApi none(sources(root.path()));
        QCOMPARE(none.addProjectNote(QStringLiteral("x"), QStringLiteral("app")).error,
                 QStringLiteral("no-project"));
        // Never creates a project memory the user has not started.
        QVERIFY(!ProjectSpace::present(root.path()));
        QCOMPARE(IntegrationApi({}).addProjectNote(QStringLiteral("x"), {}).error,
                 QStringLiteral("no-project"));
        QVERIFY(ProjectSpace(root.path()).ensure());
        const IntegrationApi api(sources(root.path()));
        QCOMPARE(api.addProjectNote(QStringLiteral("   "), {}).error, QStringLiteral("empty"));
        QCOMPARE(api.addProjectNote(QString(IntegrationApi::kMaxNoteChars + 1, 'a'), {}).error,
                 QStringLiteral("too-long"));
        QVERIFY(api.addProjectNote(QStringLiteral("not"), {}).ok);
        QVERIFY(
            ProjectSpace(root.path()).read("Notlar.md").contains(QStringLiteral("uygulama) not")));
    }
};

QTEST_GUILESS_MAIN(TestIntegrationApi)
#include "test_integration_api.moc"
