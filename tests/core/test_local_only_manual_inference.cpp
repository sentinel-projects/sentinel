// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

// The manual "local inference" path (runLocalInference) must refuse cloud providers in a
// privacy=local-only workspace before starting, like Agent runs do. The process-wide
// NetworkPolicyService already blocks the transport; this covers the controller-level gate
// (defense in depth, clear refusal); the negative case lifts the transport policy so it
// isolates that gate. A loopback HTTP proxy captures any outbound connection, so no request
// ever leaves the machine.

#include "sentinel/core/app/AppSettings.h"
#include "sentinel/core/app/ApplicationController.h"
#include "sentinel/core/app/ApplicationControllerBuilder.h"
#include "sentinel/core/app/WorkspaceService.h"
#include "sentinel/core/chat/InMemoryConversationStore.h"
#include "sentinel/core/memory/InMemorySettingsStore.h"
#include "sentinel/core/memory/InMemoryStore.h"
#include "sentinel/core/model/ModelService.h"
#include "sentinel/core/network/NetworkPolicyService.h"
#include "sentinel/core/runtime/RuntimePermissions.h"
#include "sentinel/core/security/CredentialStore.h"

#include <QElapsedTimer>
#include <QNetworkProxy>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QtTest>

using namespace sentinel::core;

namespace {

// Records the request line of every connection and closes it without forwarding.
class CapturingProxy final : public QObject {
public:
    CapturingProxy() {
        connect(&server, &QTcpServer::newConnection, this, [this] {
            while (auto* socket = server.nextPendingConnection()) {
                connect(socket, &QTcpSocket::readyRead, socket, [this, socket] {
                    if (socket->canReadLine()) {
                        requests.append(QString::fromLatin1(socket->readLine()).trimmed());
                        // hold: answer nothing and keep the connection, like a stalled server.
                        if (!hold)
                            socket->abort();
                        else
                            ++held;
                    }
                });
                connect(socket, &QTcpSocket::disconnected, this, [this] { ++disconnects; });
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            }
        });
    }
    QTcpServer server;
    QStringList requests;
    bool hold = false;
    int held = 0;
    int disconnects = 0;
};

struct Fixture {
    explicit Fixture(const QString& workspacePreset,
                     const QString& provider = QStringLiteral("claude")) {
        settings.setClaudeApiKey(QStringLiteral("sk-ant-test-not-a-real-key"));
        settings.setOpenAiApiKey(QStringLiteral("sk-test-not-a-real-key"));
        settings.setSelectedCloudProvider(QStringLiteral("claude"));
        const WorkspaceService workspaces;
        settings.setWorkspaceProfilesJson(
            workspaces.updateProfile({}, QStringLiteral("personal"), workspacePreset, {}));
        settings.setSelectedWorkspaceId(QStringLiteral("personal"));

        ApplicationControllerBuilder builder;
        builder.withMemoryStore(std::make_unique<InMemoryStore>())
            .withConversationStore(std::make_unique<InMemoryConversationStore>())
            .withModelService(std::make_unique<ModelService>(&settings))
            // Production default (ApplicationControllerBuilder::withStandardDefaults).
            .withRuntimePermissionPolicy(std::make_unique<LocalOnlyRuntimePermissionPolicy>());
        controller = builder.build();
        controller->attachControlledTaskSettings(settings);
        controller->setSelectedRuntimeProvider(provider);
        // Default 0 means "no timeout"; keep the captured (aborted) request short-lived.
        controller->setLocalInferenceTimeoutMs(2000);
    }
    ~Fixture() {
        // The worker thread must finish before the controller is destroyed.
        if (controller && controller->localInferenceBusy()) {
            controller->cancelLocalInference();
            QTRY_VERIFY_WITH_TIMEOUT(!controller->localInferenceBusy(), 60000);
        }
    }
    AppSettings settings{std::make_unique<InMemorySettingsStore>(), inMemoryTestCredentialStore()};
    std::unique_ptr<ApplicationController> controller;
};

bool reachedHost(const QStringList& requests, QLatin1String host) {
    for (const auto& line : requests)
        if (line.contains(host))
            return true;
    return false;
}

bool reachedAnthropic(const QStringList& requests) {
    return reachedHost(requests, QLatin1String("api.anthropic.com"));
}

} // namespace

class LocalOnlyManualInferenceTest final : public QObject {
    Q_OBJECT

    CapturingProxy proxy_;

    // Provider selection triggers asynchronous model discovery to the same host; let it (and
    // any traffic from a previous case) settle so only the inference request is observed.
    void settleBackgroundTraffic() {
        QTest::qWait(1500);
        proxy_.requests.clear();
    }

private slots:
    void initTestCase() {
        QStandardPaths::setTestModeEnabled(true);
        QVERIFY(proxy_.server.listen(QHostAddress::LocalHost));
        QNetworkProxy::setApplicationProxy(QNetworkProxy(
            QNetworkProxy::HttpProxy, QStringLiteral("127.0.0.1"), proxy_.server.serverPort()));
    }
    void init() {
        proxy_.requests.clear();
    }

    void cleanupTestCase() {
        QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
    }

    // Oracle check: outside a local-only workspace the manual path does contact the cloud
    // endpoint (through the capturing proxy). Without this the negative case proves nothing.
    // (openai-compatible has no model discovery, so the router accepts it while the capturing
    // proxy breaks every catalogue request; see routedManualInferenceHonoursTheRouter.)
    void controlCloudRequestIsObservableOutsideLocalOnly() {
        Fixture fixture(QString{}, QStringLiteral("openai-compatible"));
        QVERIFY(!fixture.controller->currentWorkspaceRequiresLocal());
        settleBackgroundTraffic();
        QVERIFY2(fixture.controller->runLocalInference(QStringLiteral("control prompt"),
                                                       QStringLiteral("gpt-test-model")),
                 qPrintable(fixture.controller->localInferenceSummary()));
        QTRY_VERIFY_WITH_TIMEOUT(reachedHost(proxy_.requests, QLatin1String("api.openai.com")),
                                 10000);
    }
    // SEN-RT-001: manual inference resolves through the model router like chat does. A cloud
    // provider whose model catalogue could not be fetched is refused with the router's reason
    // instead of being called directly.
    void routedManualInferenceHonoursTheRouter() {
        Fixture fixture(QString{}); // claude; its catalogue request is broken by the proxy
        settleBackgroundTraffic();
        QVERIFY(!fixture.controller->runLocalInference(QStringLiteral("prompt"),
                                                       QStringLiteral("claude-test-model")));
        QVERIFY2(fixture.controller->localInferenceSummary().contains(
                     QStringLiteral("Local inference blocked:")),
                 qPrintable(fixture.controller->localInferenceSummary()));
    }

    void manualInferenceDoesNotLeaveMachineInLocalOnlyWorkspace() {
        Fixture fixture(QStringLiteral("local-only"));
        QVERIFY(fixture.controller->currentWorkspaceRequiresLocal());
        settleBackgroundTraffic();
        // AppSettings already put the process-wide transport policy into LocalOnly, which
        // would block the request on its own. Lift it so this case isolates the controller
        // gate: without the gate the request would reach the proxy.
        NetworkPolicyService::instance().setMode(NetworkMode::Online);
        const bool started = fixture.controller->runLocalInference(
            QStringLiteral("private local-only prompt"), QStringLiteral("claude-test-model"));
        QTest::qWait(3000);
        QVERIFY2(!reachedAnthropic(proxy_.requests),
                 qPrintable(QStringLiteral("cloud request attempted in local-only workspace: ") +
                            proxy_.requests.join(QStringLiteral(" | "))));
        QVERIFY2(!started, qPrintable(fixture.controller->localInferenceSummary()));
        QVERIFY(fixture.controller->localInferenceSummary().contains(
            QStringLiteral("Local Only requires a local provider")));
        fixture.controller->setLocalChatInferenceEnabled(true);
        QCOMPARE(fixture.controller->localChatInferenceStatus(), QStringLiteral("Blocked"));
        QVERIFY(fixture.controller->localChatInferenceSummary().contains(
            QStringLiteral("Local Only requires a local provider")));
    }

    // Regression guard: the Local Only rule targets cloud providers only. A local LM Studio
    // selection in the same workspace must not be refused by this rule.
    void localProviderIsNotRefusedByLocalOnlyRule() {
        Fixture fixture(QStringLiteral("local-only"), QStringLiteral("lm-studio"));
        QVERIFY(fixture.controller->currentWorkspaceRequiresLocal());
        fixture.controller->runLocalInference(QStringLiteral("local prompt"),
                                              QStringLiteral("local-test-model"));
        QVERIFY2(!fixture.controller->localInferenceSummary().contains(
                     QStringLiteral("Local Only requires a local provider")),
                 qPrintable(fixture.controller->localInferenceSummary()));
        QVERIFY(!reachedAnthropic(proxy_.requests));
    }

    // The cloud "openai-compatible" provider must use the selected-endpoint client, not the
    // Ollama worker, for manual inference.
    void openAiCompatibleCloudUsesSelectedEndpointClient() {
        Fixture fixture(QString{}, QStringLiteral("openai-compatible"));
        QCOMPARE(fixture.controller->selectedRuntimeProvider(),
                 QStringLiteral("openai-compatible"));
        settleBackgroundTraffic();
        QVERIFY2(fixture.controller->runLocalInference(QStringLiteral("control prompt"),
                                                       QStringLiteral("gpt-test-model")),
                 qPrintable(fixture.controller->localInferenceSummary()));
        QTRY_VERIFY_WITH_TIMEOUT(reachedHost(proxy_.requests, QLatin1String("api.openai.com")),
                                 10000);
        QVERIFY(!reachedHost(proxy_.requests, QLatin1String(":11434")));
    }

    // ... and, being a cloud provider, is refused by the Local Only gate.
    void openAiCompatibleCloudIsRefusedInLocalOnlyWorkspace() {
        Fixture fixture(QStringLiteral("local-only"), QStringLiteral("openai-compatible"));
        QVERIFY(fixture.controller->currentWorkspaceRequiresLocal());
        settleBackgroundTraffic();
        NetworkPolicyService::instance().setMode(NetworkMode::Online);
        const bool started = fixture.controller->runLocalInference(
            QStringLiteral("private local-only prompt"), QStringLiteral("gpt-test-model"));
        QTest::qWait(1000);
        QVERIFY2(!started, qPrintable(fixture.controller->localInferenceSummary()));
        QVERIFY(fixture.controller->localInferenceSummary().contains(
            QStringLiteral("Local Only requires a local provider")));
        QVERIFY(!reachedHost(proxy_.requests, QLatin1String("api.openai.com")));
        fixture.controller->setLocalChatInferenceEnabled(true);
        QCOMPARE(fixture.controller->localChatInferenceStatus(), QStringLiteral("Blocked"));
    }

    // SEN-RT-001: a stalled cloud request with no configured timeout stays cancellable, the
    // cancellation reaches the HTTP request that runs it, and reading status meanwhile never
    // blocks on the in-flight worker.
    void stalledCloudRequestIsCancellable() {
        Fixture fixture(QString{}, QStringLiteral("openai-compatible"));
        fixture.controller->setLocalInferenceTimeoutMs(0); // product default: no user timeout
        settleBackgroundTraffic();
        proxy_.hold = true;
        const auto restore = qScopeGuard([this] { proxy_.hold = false; });
        const int disconnectsBefore = proxy_.disconnects;
        QVERIFY2(fixture.controller->runLocalInference(QStringLiteral("stalled prompt"),
                                                       QStringLiteral("gpt-test-model")),
                 qPrintable(fixture.controller->localInferenceSummary()));
        QTRY_VERIFY_WITH_TIMEOUT(proxy_.held > 0, 10000);
        QVERIFY(fixture.controller->localInferenceBusy());
        QElapsedTimer statusRead;
        statusRead.start();
        fixture.controller->localInferenceStreamingAvailable();
        fixture.controller->localChatInferenceStatus();
        QVERIFY2(statusRead.elapsed() < 1000, "status read blocked on the in-flight request");
        QVERIFY(fixture.controller->cancelLocalInference());
        QVERIFY(!fixture.controller->localInferenceBusy());
        // The worker aborts the stalled connection itself; the server never closes it.
        QTRY_VERIFY_WITH_TIMEOUT(proxy_.disconnects > disconnectsBefore, 5000);
    }
};

QTEST_MAIN(LocalOnlyManualInferenceTest)
#include "test_local_only_manual_inference.moc"
