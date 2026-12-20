// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "DesktopDaemonFixture.h"
#include "sentinel/core/chat/SQLiteConversationStore.h"
#include "sentinel/desktop/DesktopBackupHelper.h"
#include "sentinel/desktop/DesktopRuntimeClient.h"
#include "sentinel/desktop/DesktopShellViewModel.h"
#include "sentinel/desktop/viewmodels/AgentInspectorViewModel.h"
#include <QAccessible>
#include <QApplication>
#include <QDirIterator>
#include <QImage>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QSqlQuery>
#include <QStandardPaths>
#include <QTest>
#include <QUuid>
namespace sentinel::test {
inline QQuickItem* desktopItem(QQuickItem* parent, const QString& name, bool prefix = false) {
    if ((prefix ? parent->objectName().startsWith(name) : parent->objectName() == name) &&
        parent->isVisible()) {
        return parent;
    }
    for (auto* child : parent->childItems()) {
        if (auto* found = desktopItem(child, name, prefix)) {
            return found;
        }
    }
    return nullptr;
}
inline QByteArray desktopBytes(const QString& path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}
inline bool desktopContains(QQuickItem* item, const QString& text) {
    if (item->isVisible() && item->property("text").toString().contains(text)) {
        return true;
    }
    for (auto* child : item->childItems()) {
        if (desktopContains(child, text)) {
            return true;
        }
    }
    return false;
}
inline int desktopSuccessfulWrites(const QString& session) {
    const auto connection = QUuid::createUuid().toString();
    int count = -1;
    {
        auto db = QSqlDatabase::addDatabase("QSQLITE", connection);
        db.setDatabaseName(QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation))
                               .filePath("agent_runs.sqlite3"));
        if (db.open()) {
            QSqlQuery query(db);
            query.prepare("SELECT COUNT(*) FROM agent_tool_calls c JOIN agent_steps s ON "
                          "c.step_id=s.step_id JOIN agent_runs r ON s.run_id=r.run_id WHERE "
                          "r.session_id=? AND c.tool_id='write-file' AND c.status='Succeeded'");
            query.addBindValue(session);
            if (query.exec() && query.next()) {
                count = query.value(0).toInt();
            }
        }
    }
    QSqlDatabase::removeDatabase(connection);
    return count;
}
inline int runDesktopDaemonInteraction(QQuickWindow* window, desktop::DesktopShellViewModel& vm,
                                       desktop::DesktopRuntimeClient& runtime,
                                       desktop::DaemonClient& transport,
                                       desktop::AgentInspectorViewModel& inspector,
                                       daemon::DaemonIpcServer& server,
                                       core::ApplicationController& controller,
                                       const std::shared_ptr<DesktopScript>& script,
                                       const QDir& profile) {
    auto check = [&](bool ok, const char* expression, int line) {
        if (!ok) {
            qCritical().noquote() << "P606_FAIL" << line << expression;
        }
        return ok;
    };
#define P606_CHECK(expression)                                                                     \
    do {                                                                                           \
        if (!check(bool(expression), #expression, __LINE__))                                       \
            return 220;                                                                            \
    } while (false)
    auto item = [&](const QString& name) { return desktopItem(window->contentItem(), name); };
    // Sanitizer builds with software rendering run several times slower; scale waits so the
    // fixed budget measures readiness, not build speed. Normal builds keep 5 s.
#if defined(__SANITIZE_ADDRESS__)
    constexpr int waitMs = 30000;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
    constexpr int waitMs = 30000;
#else
    constexpr int waitMs = 5000;
#endif
#else
    constexpr int waitMs = 5000;
#endif
    auto wait = [&](auto condition) { return QTest::qWaitFor(condition, waitMs); };
    auto activate = [&](const QString& name) {
        // Wait for the control to exist and be enabled, then press it exactly once.
        QQuickItem* target = nullptr;
        if (!wait([&] {
                target = item(name);
                return target && target->isEnabled();
            })) {
            return false;
        }
        target->forceActiveFocus();
        QTest::keyClick(window, Qt::Key_Space);
        QTest::qWait(30);
        return true;
    };
    // Memory and the inspector live in the top bar's "More" menu: open it, then press the
    // entry once its popup is shown.
    auto activateMenuEntry = [&](const QString& name) {
        if (!activate("moreNavigationButton"))
            return false;
        QQuickItem* entry = nullptr;
        if (!wait([&] {
                entry = desktopItem(window->contentItem(), name);
                return entry && entry->isVisible() && entry->isEnabled();
            }))
            return false;
        entry->forceActiveFocus();
        QTest::keyClick(window, Qt::Key_Space);
        QTest::qWait(30);
        return true;
    };
    auto type = [&](const QByteArray& text) {
        auto* prompt = item("chatPromptInput");
        if (!prompt || !prompt->isEnabled()) {
            return false;
        }
        prompt->forceActiveFocus();
        QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_Backspace);
        for (auto c : text) {
            QTest::keyClick(window, c);
        }
        return true;
    };
    // Submit the typed prompt with Return once sending is actually available. After a new
    // conversation or a finished run the composer re-enables asynchronously; a Return pressed
    // before that is ignored, which made the ASan e2e flaky (SEN-MDL-001).
    auto submit = [&] {
        if (!wait([&] {
                auto* send = item("chatSendButton");
                return send && send->isEnabled();
            })) {
            return false;
        }
        QTest::keyClick(window, Qt::Key_Return);
        return true;
    };
    QSignalSpy wireEvents(&transport, &desktop::DaemonClient::eventReceived);
    auto approvalRun = [&](const QJsonValue& approvalId) {
        for (const auto& event : wireEvents) {
            const auto payload = event[1].toJsonObject();
            if (event[0].toString() == "approval.requested" &&
                payload.value("approval_id") == approvalId) {
                return payload.value("run_id").toString();
            }
        }
        return QString{};
    };
    auto state = [&] {
        return controller.agentRuntime()->sessionState(controller.activeAgentSessionId());
    };
    auto record = [&](const QString& scenario, const QJsonObject& oracle = QJsonObject{}) {
        auto o = oracle;
        o.insert("scenario", scenario);
        o.insert("outcome", "pass");
        qInfo().noquote() << "P606_SCENARIO" << QJsonDocument(o).toJson(QJsonDocument::Compact);
    };
    auto renderedComposer = [&] {
        auto* prompt = item("chatComposer");
        if (!prompt) {
            return false;
        }
        QTest::qWait(50);
        const auto image = window->grabWindow();
        const auto region = prompt->mapRectToScene(prompt->boundingRect())
                                .toAlignedRect()
                                .intersected(image.rect());
        int dark = 0;
        for (int y = region.top(); y <= region.bottom(); ++y) {
            for (int x = region.left(); x <= region.right(); ++x) {
                if (qGray(image.pixel(x, y)) < 160) {
                    ++dark;
                }
            }
        }
        return dark > 10;
    };
    const auto captureRoot = qEnvironmentVariable("SENTINEL_DESKTOP_DAEMON_EVIDENCE_DIR");
    auto capture = [&](const QString& tag) {
        if (captureRoot.isEmpty()) {
            return true;
        }
        QTest::mouseMove(window, QPoint(window->width() - 5, 5));
        QTest::qWait(100);
        const auto image = window->grabWindow();
        if (image.isNull() || !image.save(QDir(captureRoot).filePath(tag + ".png"))) {
            return false;
        }
        qInfo().noquote() << "P606_CAPTURE"
                          << QJsonDocument(
                                 QJsonObject{{"tag", tag},
                                             {"width", image.width()},
                                             {"height", image.height()},
                                             {"dpr", window->devicePixelRatio()},
                                             {"font", QApplication::font().family()},
                                             {"fontPointSize", QApplication::font().pointSizeF()},
                                             {"theme", vm.themeName()},
                                             {"renderer", "software"},
                                             {"motion", "reduced"}})
                                 .toJson(QJsonDocument::Compact);
        return true;
    };
    if (!captureRoot.isEmpty()) {
        const auto allowed =
            QFileInfo(QStringLiteral(CERTIFICATION_DAEMON_EVIDENCE_ROOT)).canonicalFilePath();
        const auto requested = QFileInfo(captureRoot).canonicalFilePath();
        P606_CHECK(!allowed.isEmpty() && requested.startsWith(allowed + QDir::separator()));
    }
#if defined(_MSC_VER)
    qInfo().noquote() << "P606_ENV" << QString::fromLatin1(qVersion()) << " compiler MSVC "
                      << _MSC_VER;
#else
    qInfo().noquote() << "P606_ENV" << QString::fromLatin1(qVersion()) << " compiler "
                      << QString::fromLatin1(__VERSION__);
#endif
    P606_CHECK(window);
    window->setWidth(780);
    window->setHeight(720);
    window->requestActivate();
    P606_CHECK(!vm.daemonConnected() && !runtime.ready());
    // First run asks for the user's name, then the home screen leads to chat.
    if (auto* setup = item("userNameSetup"); setup && setup->isVisible()) {
        P606_CHECK(item("userNameField"));
        item("userNameField")->setProperty("text", QStringLiteral("P606"));
        P606_CHECK(activate("userNameContinueButton"));
        P606_CHECK(wait([&] { return !setup->isVisible(); }));
    }
    P606_CHECK(activate("homeChatButton"));
    P606_CHECK(desktopContains(window->contentItem(), "Disconnected"));
    P606_CHECK(type("disconnected text"));
    P606_CHECK(item("chatSendButton") && !item("chatSendButton")->isEnabled());
    P606_CHECK(renderedComposer());
    P606_CHECK(capture("disconnected-compact"));
    record("disconnected", {{"rendered_composer", true}});
    P606_CHECK(server.startServer(profile.filePath("absent.sock")));
    transport.connectToDaemon();
    P606_CHECK(wait([&] { return runtime.ready() && vm.daemonConnected(); }));
    P606_CHECK(vm.localChatSendAvailable());
    P606_CHECK(item("chatSendButton")->isEnabled());
    record("connected", {{"ready", runtime.ready()}, {"send_enabled", true}});
    window->setWidth(1320);
    P606_CHECK(type("p606 streaming message"));
    P606_CHECK(submit());
    const auto firstSession = runtime.sessionId();
    P606_CHECK(wait([&] {
        return script->entered.available() == 1 &&
               desktopContains(window->contentItem(), "p606_delta");
    }));
    script->entered.acquire();
    P606_CHECK(runtime.sessionId() == firstSession);
    P606_CHECK(!item("chatPromptInput")->isEnabled());
    P606_CHECK(renderedComposer());
    P606_CHECK(capture("streaming-wide"));
    record("chat-stream", {{"session_matches", true}, {"rendered_composer", true}});
    script->release.release();
    P606_CHECK(wait([&] { return vm.chatSendLifecycleState() == "completed"; }));
    core::SQLiteConversationStore persisted(profile.filePath("chat.sqlite3"));
    auto stored = persisted.loadMessages(firstSession);
    P606_CHECK(!stored.isEmpty() && stored.last().content == "p606_delta completed" &&
               stored.last().status == core::ChatMessageStatus::Completed);
    P606_CHECK(desktopContains(window->contentItem(), stored.last().content));
    record("chat-persisted", {{"output", stored.last().content}});
    P606_CHECK(activate("chatNewConversation"));
    P606_CHECK(wait([&] { return runtime.sessionId() != firstSession && runtime.ready(); }));
    const auto cancelSession = runtime.sessionId();
    P606_CHECK(type("p606 cancelled message"));
    P606_CHECK(submit());
    P606_CHECK(wait([&] {
        return script->entered.available() == 1 &&
               desktopContains(window->contentItem(), "p606_delta");
    }));
    script->entered.acquire();
    P606_CHECK(activate("chatSendButton"));
    P606_CHECK(wait([&] { return vm.chatSendLifecycleState() == "cancelled"; }));
    P606_CHECK(wait([&] { return desktopContains(window->contentItem(), "Response cancelled."); }));
    P606_CHECK(capture("cancelled-wide"));
    stored = persisted.loadMessages(cancelSession);
    P606_CHECK(!stored.isEmpty() && stored.last().status == core::ChatMessageStatus::Cancelled);
    P606_CHECK(persisted.loadMessages(firstSession).last().content == "p606_delta completed");
    record("chat-cancel",
           {{"state", "cancelled"}, {"other_session_unchanged", true}, {"visible_notice", true}});
    // The shell has no Chat/Agent switch; the project composer always runs the agent. This
    // scripted provider has no native tools, so drive the same composer in its agent role.
    P606_CHECK(item("dashboardChatSurface"));
    item("dashboardChatSurface")->setProperty("forceAgent", true);
    script->decisions = 0;
    P606_CHECK(type("update allowed.txt and read back its content"));
    P606_CHECK(submit());
    P606_CHECK(
        wait([&] { return !runtime.pendingApproval().isEmpty() && item("daemonApprovalDeny"); }));
    QTest::qWait(100);
    auto pending = runtime.pendingApproval();
    P606_CHECK(state().phase == core::AgentLoopPhase::AwaitingApproval);
    P606_CHECK(wait([&] {
        return !pending.value("approval_id").toString().isEmpty() &&
               approvalRun(pending.value("approval_id")) == runtime.runId();
    }));
    // Event envelopes carry run_id; the nested snapshot approval intentionally does not.
    if (pending.contains("run_id")) {
        P606_CHECK(pending.value("run_id").toString() == runtime.runId());
    }
    P606_CHECK(desktopBytes(script->path) == "p606 original bytes\n");
    P606_CHECK(item("daemonApprovalDeny")->hasActiveFocus());
    auto* accessibleDeny = QAccessible::queryAccessibleInterface(item("daemonApprovalDeny"));
    P606_CHECK(accessibleDeny && accessibleDeny->role() == QAccessible::Button &&
               accessibleDeny->text(QAccessible::Name) == "Deny");
    auto* deny = item("daemonApprovalDeny");
    auto* modalContent = deny->parentItem();
    for (int i = 0; i < 7; ++i) {
        QTest::keyClick(window, Qt::Key_Tab);
        P606_CHECK(modalContent->isAncestorOf(window->activeFocusItem()));
    }
    QTest::keyClick(window, Qt::Key_Escape);
    P606_CHECK(runtime.pendingApproval().value("approval_id") == pending.value("approval_id"));
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, QPoint(5, 5));
    P606_CHECK(modalContent->isAncestorOf(window->activeFocusItem()));
    for (int i = 0; i < 3 && !deny->hasActiveFocus(); ++i) {
        QTest::keyClick(window, Qt::Key_Tab);
    }
    P606_CHECK(deny->hasActiveFocus());
    P606_CHECK(capture("approval-deny"));
    record("approval-focus", {{"correct_run", true}, {"default", "deny"}});
    QTest::keyClick(window, Qt::Key_Return);
    P606_CHECK(wait([&] {
        return state().phase == core::AgentLoopPhase::Failed && runtime.pendingApproval().isEmpty();
    }));
    P606_CHECK(desktopBytes(script->path) == "p606 original bytes\n");
    P606_CHECK(controller.persistentPermissionGrants().isEmpty());
    P606_CHECK(desktopSuccessfulWrites(controller.activeAgentSessionId()) == 0);
    P606_CHECK(!item("daemonApprovalDeny"));
    P606_CHECK(wait([&] {
        const auto* target = item("chatPromptInput");
        return target && target->hasActiveFocus();
    }));
    record("approval-deny", {{"mutation", false}, {"focus_restored", true}});
    script->decisions = 0;
    P606_CHECK(type("update allowed.txt and read back its content again"));
    P606_CHECK(submit());
    P606_CHECK(
        wait([&] { return !runtime.pendingApproval().isEmpty() && item("daemonApprovalDeny"); }));
    QTest::qWait(100);
    P606_CHECK(runtime.pendingApproval().value("approval_id") != pending.value("approval_id"));
    P606_CHECK(item("daemonApprovalDeny")->hasActiveFocus());
    P606_CHECK(desktopBytes(script->path) == "p606 original bytes\n");
    QTest::keyClick(window, Qt::Key_Tab);
    P606_CHECK(item("daemonApprovalAllow")->hasActiveFocus());
    QTest::keyClick(window, Qt::Key_Return);
    P606_CHECK(wait([&] {
        return state().phase == core::AgentLoopPhase::Completed &&
               runtime.pendingApproval().isEmpty();
    }));
    P606_CHECK(script->sawObservation.load());
    P606_CHECK(desktopBytes(script->path) == "p606 authorized bytes\n");
    P606_CHECK(controller.persistentPermissionGrants().isEmpty());
    P606_CHECK(state().steps.size() == 2);
    P606_CHECK(desktopSuccessfulWrites(controller.activeAgentSessionId()) == 1);
    const auto final = state().finalAnswer;
    P606_CHECK(wait([&] {
        auto m = persisted.loadMessages(cancelSession);
        return !m.isEmpty() && m.last().content == final;
    }));
    record("approval-allow",
           {{"sha256", QString::fromLatin1(QCryptographicHash::hash(desktopBytes(script->path),
                                                                    QCryptographicHash::Sha256)
                                               .toHex())},
            {"steps", state().steps.size()},
            {"successful_writes", 1}});
    transport.disconnectFromDaemon();
    P606_CHECK(wait([&] { return !vm.daemonConnected() && !runtime.ready(); }));
    transport.connectToDaemon();
    P606_CHECK(wait([&] { return vm.daemonConnected() && runtime.ready(); }));
    P606_CHECK(runtime.sessionId() == cancelSession);
    P606_CHECK(desktopBytes(script->path) == "p606 authorized bytes\n");
    record("reconnect", {{"session_matches", true}});
    QString completedRun;
    for (const auto& event :
         controller.agentRuntime()->eventHistory(controller.activeAgentSessionId())) {
        if (event.type == core::AgentEventType::AgentCompleted) {
            completedRun = event.turnId;
        }
    }
    P606_CHECK(!completedRun.isEmpty());
    P606_CHECK(activateMenuEntry("InspectorNavigationButton"));
    P606_CHECK(wait([&] { return inspector.runs()->rowCount() >= 2; }));
    auto* row = item("inspectorRun-" + completedRun);
    P606_CHECK(row);
    row->forceActiveFocus();
    QTest::keyClick(window, Qt::Key_Space);
    P606_CHECK(wait([&] {
        return inspector.selectedRun().value("state").toString() == "Completed" &&
               item("inspectorRunState");
    }));
    P606_CHECK(inspector.selectedRunId() == completedRun);
    P606_CHECK(item("inspectorRunState")->property("text").toString().contains("Completed"));
    P606_CHECK(capture("inspector-wide"));
    record("inspector",
           {{"state", inspector.selectedRun().value("state").toString()}, {"correct_run", true}});
    window->setWidth(780);
    auto larger = QApplication::font();
    larger.setPointSize(20);
    QApplication::setFont(larger);
    P606_CHECK(capture("inspector-compact-large-font"));
    record("layouts",
           {{"compact_width", 780}, {"wide_width", 1320}, {"application_font_points", 20}});
    P606_CHECK(activate("DashboardNavigationButton"));
    window->setWidth(1320);
    QTest::qWait(50);
    auto conversationExists = [&] {
        for (const auto& c : persisted.listConversations()) {
            if (c.id == cancelSession) {
                return true;
            }
        }
        return false;
    };
    P606_CHECK(conversationExists());
    if (item("chatSidebarToggle")) {
        P606_CHECK(activate("chatSidebarToggle"));
    }
    P606_CHECK(wait([&] { return item("chatConversationMenu-" + cancelSession) != nullptr; }));
    P606_CHECK(activate("chatConversationMenu-" + cancelSession));
    P606_CHECK(activate("chatDeleteConversation"));
    P606_CHECK(wait([&] { return item("chatDeleteCancel") && item("chatDeleteConfirm"); }));
    QTest::keyClick(window, Qt::Key_Return);
    P606_CHECK(conversationExists());
    P606_CHECK(capture("delete-confirmation"));
    P606_CHECK(activate("chatDeleteCancel"));
    P606_CHECK(conversationExists());
    P606_CHECK(activate("chatConversationMenu-" + cancelSession));
    P606_CHECK(activate("chatDeleteConversation"));
    P606_CHECK(activate("chatDeleteConfirm"));
    P606_CHECK(wait([&] { return !conversationExists(); }));
    P606_CHECK(persisted.loadMessages(cancelSession).isEmpty());
    P606_CHECK(persisted.loadMessages(firstSession).last().content == "p606_delta completed");
    record("delete-confirmation",
           {{"deliberate_activation", true}, {"other_session_unchanged", true}, {"deleted", true}});
    const auto memoryType = [&](const QString& field, const QByteArray& text) {
        item(field)->forceActiveFocus();
        for (auto c : text) {
            QTest::keyClick(window, c);
        }
    };
    // P8-03: exercise the production Memory page through the real daemon/client bridge.
    P606_CHECK(wait([&] { return runtime.ready(); }));
    P606_CHECK(activateMenuEntry("MemoryNavigationButton"));
    P606_CHECK(wait([&] { return item("memoryCreate") && item("memoryCreate")->isEnabled(); }));
    P606_CHECK(activate("memoryCreate"));
    P606_CHECK(wait([&] { return item("memoryKey") && item("memoryKey")->isVisible(); }));
    memoryType("memoryKey", "p803-ui-key");
    memoryType("memoryValue", "p803-ui-value");
    P606_CHECK(activate("memorySave"));
    P606_CHECK(
        wait([&] { return item("memoryInspectRecord") && controller.memoryEntryCount() == 1; }));
    P606_CHECK(activate("memoryRankedSearch"));
    P606_CHECK(wait([&] {
        return desktopContains(window->contentItem(), "Lexical score") &&
               desktopContains(window->contentItem(), "Semantic: unavailable");
    }));
    P606_CHECK(activate("memoryRefreshIndex"));
    P606_CHECK(wait([&] {
        const auto* target = item("memoryCancelDestructive");
        return target && target->hasActiveFocus();
    }));
    QTest::keyClick(window, Qt::Key_Return);
    P606_CHECK(controller.memoryEntryCount() == 1);
    P606_CHECK(activate("memoryRefreshIndex"));
    P606_CHECK(wait([&] {
        const auto* target = item("memoryConfirmationText");
        return target && target->isVisible();
    }));
    memoryType("memoryConfirmationText", "REFRESH");
    P606_CHECK(activate("memoryConfirmDestructive"));
    P606_CHECK(wait([&] {
        const auto* cancel = item("memoryCancelDestructive");
        const auto* scopeChoice = item("memoryScopeChoice");
        return desktopContains(window->contentItem(), "projection rows refreshed") && !cancel &&
               scopeChoice && scopeChoice->hasActiveFocus();
    }));
    P606_CHECK(capture("memory-retrieval"));
    record("memory-retrieval", {{"real_ipc", true},
                                {"semantic_unavailable", true},
                                {"bounded_refresh", true},
                                {"keyboard_cancel_safe", true}});
    P606_CHECK(activate("memoryInspectRecord"));
    P606_CHECK(wait([&] {
        const auto* value = item("memoryValue");
        return value && value->isVisible() && value->property("text").toString() == "p803-ui-value";
    }));
    item("memoryValue")->forceActiveFocus();
    QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
    memoryType("memoryValue", "p803-corrected");
    P606_CHECK(activate("memorySave"));
    P606_CHECK(
        wait([&] { return controller.memoryEntries().join(' ').contains("p803-corrected"); }));
    P606_CHECK(activate("memoryInspectRecord"));
    P606_CHECK(
        wait([&] { return item("memoryDeleteOne") && item("memoryDeleteOne")->isVisible(); }));
    P606_CHECK(activate("memoryDeleteOne"));
    P606_CHECK(wait([&] {
        return item("memoryCancelDestructive") && item("memoryCancelDestructive")->hasActiveFocus();
    }));
    QTest::keyClick(window, Qt::Key_Return);
    P606_CHECK(controller.memoryEntryCount() == 1);
    P606_CHECK(activate("memoryDeleteOne"));
    P606_CHECK(wait([&] {
        return item("memoryConfirmationText") && item("memoryConfirmationText")->isVisible();
    }));
    P606_CHECK(!item("memoryConfirmDestructive")->isEnabled());
    memoryType("memoryConfirmationText", "DELETE");
    P606_CHECK(activate("memoryConfirmDestructive"));
    P606_CHECK(wait([&] { return controller.memoryEntryCount() == 0; }));
    window->setWidth(640);
    QTest::qWait(50);
    P606_CHECK(item("memoryReload")->isVisible());
    P606_CHECK(capture("memory-compact"));
    record("memory-management", {{"real_ipc", true},
                                 {"created", true},
                                 {"corrected", true},
                                 {"keyboard_cancel_safe", true},
                                 {"deleted", true},
                                 {"compact_width", 640}});
    // P8-05: native file boundary plus actual QML preflight/Cancel/confirm flow.
    auto* backup = qobject_cast<desktop::DesktopBackupHelper*>(vm.backupManager());
    P606_CHECK(backup);
    vm.remember("p805-key", "restored through v2");
    P606_CHECK(wait([&] { return controller.memoryEntryCount() == 1 && runtime.ready(); }));
    const auto listed = controller.manageMemory({{"operation", "list"}, {"scope", 1}});
    const QVariantMap archiveContext{{"scope", 1},
                                     {"session", listed.value("session")},
                                     {"workspace", listed.value("workspace")}};
    const auto archiveUrl = QUrl::fromLocalFile(profile.filePath("keyboard.smem"));
    P606_CHECK(backup->exportMemoryFile(archiveUrl, archiveContext));
    P606_CHECK(wait([&] { return !backup->busy(); }));
    P606_CHECK(backup->status().contains("saved successfully"));
    auto clear = archiveContext;
    clear["operation"] = "clear";
    clear["confirmed"] = true;
    clear["confirmation"] = "DELETE";
    P606_CHECK(controller.manageMemory(clear).value("status") == "Ready");
    P606_CHECK(backup->inspectMemoryFile(archiveUrl, archiveContext));
    P606_CHECK(wait([&] {
        return backup->memoryReady() && item("memoryLargeImportCancel") &&
               item("memoryLargeImportCancel")->hasActiveFocus();
    }));
    QTest::keyClick(window, Qt::Key_Space);
    P606_CHECK(wait([&] { return !backup->memoryTransferActive(); }));
    P606_CHECK(controller.memoryEntryCount() == 0);
    P606_CHECK(backup->inspectMemoryFile(archiveUrl, archiveContext));
    P606_CHECK(wait([&] { return backup->memoryReady() && item("memoryLargeImportApply"); }));
    P606_CHECK(activate("memoryLargeImportApply"));
    P606_CHECK(wait([&] { return !backup->busy() && controller.memoryEntryCount() == 1; }));
    P606_CHECK(backup->status().contains("restored successfully"));
    P606_CHECK(wait([&] { return item("memoryInspectRecord"); }));
    P606_CHECK(activate("memoryInspectRecord"));
    P606_CHECK(wait([&] { return item("memoryHistory") && item("memoryHistory")->isVisible(); }));
    P606_CHECK(activate("memoryHistory"));
    P606_CHECK(wait([&] {
        return item("memoryHistoryClose") && item("memoryHistoryClose")->hasActiveFocus() &&
               desktopContains(window->contentItem(), "local-recorded-event");
    }));
    QTest::keyClick(window, Qt::Key_Space);
    QTest::keyClick(window, Qt::Key_Escape);
    P606_CHECK(wait([&] { return !item("memoryValue"); }));
    P606_CHECK(capture("memory-archive-complete"));
    record("memory-archive", {{"native_file", true},
                              {"preflight", true},
                              {"cancel_safe", true},
                              {"keyboard_confirm", true},
                              {"restored", true}});
    // P8-06: production Settings flow reports the blocked combined contract.
    P606_CHECK(activate("settingsNavigationButton"));
    P606_CHECK(wait([&] { return item("settingsPage"); }));
    item("settingsPage")->setProperty("activeCategory", "System");
    P606_CHECK(wait([&] {
        return item("coordinatedBackupStatus") &&
               item("coordinatedBackupStatus")->property("text").toString().contains("Blocked");
    }));
    const auto portableUrl = QUrl::fromLocalFile(profile.filePath("portable-settings.json"));
    P606_CHECK(backup->exportFile(portableUrl, {"settings"}));
    P606_CHECK(wait([&] { return !backup->busy(); }));
    P606_CHECK(backup->inspectFile(portableUrl));
    P606_CHECK(wait([&] { return item("backupReviewed"); }));
    P606_CHECK(activate("backupReviewed"));
    P606_CHECK(activate("backupRestoreSelected"));
    P606_CHECK(wait([&] {
        return item("backupRestoreCancel") && item("backupRestoreCancel")->hasActiveFocus();
    }));
    auto* accessibleCancel = QAccessible::queryAccessibleInterface(item("backupRestoreCancel"));
    P606_CHECK(accessibleCancel && accessibleCancel->role() == QAccessible::Button);
    P606_CHECK(capture("backup-confirm-cancel"));
    const auto profileBeforeCancel = desktopBytes(profile.filePath("settings.json"));
    P606_CHECK(activate("backupRestoreCancel"));
    P606_CHECK(desktopBytes(profile.filePath("settings.json")) == profileBeforeCancel);
    P606_CHECK(wait([&] {
        const auto* target = item("backupReviewed");
        return target && target->hasActiveFocus();
    }));
    P606_CHECK(!item("backupReviewed")->property("checked").toBool());
    P606_CHECK(capture("backup-blocked-compact"));
    window->setWidth(1280);
    P606_CHECK(capture("backup-blocked-wide"));
    P606_CHECK(!backup->inspectFile(QUrl::fromLocalFile(profile.filePath("missing-backup.json"))));
    P606_CHECK(backup->importDomains().isEmpty());
    P606_CHECK(!backup->status().isEmpty());
    transport.disconnectFromDaemon();
    P606_CHECK(wait([&] { return !vm.daemonConnected(); }));
    P606_CHECK(wait([&] {
        return item("coordinatedBackupStatus")->property("text").toString().contains("Connect");
    }));
    P606_CHECK(!item("backupExportButton")->isEnabled());
    transport.connectToDaemon();
    P606_CHECK(wait([&] { return vm.daemonConnected() && runtime.ready(); }));
    record("coordinated-backup-blocked", {{"real_ipc", true},
                                          {"cancel_default", true},
                                          {"focus_restored", true},
                                          {"responsive", true},
                                          {"disconnected", true},
                                          {"invalid_file", true}});
    // AT-05: actual Desktop QML -> settings IPC -> authoritative settings,
    // without submitting inference or granting an execution permission.
    core::ModelCapabilities timeoutCaps;
    timeoutCaps.streaming = core::CapabilitySupport::Supported;
    controller.modelService()->setModelCapabilities("lm-studio", "timeout-fixture", timeoutCaps);
    controller.modelService()->setSelectedModel({"lm-studio", "timeout-fixture"});
    item("settingsPage")->setProperty("activeCategory", "AI");
    P606_CHECK(wait([&] {
        return item("inferenceTimeoutSettings") &&
               item("inferenceTimeoutSettings")->property("loaded").toBool() &&
               item("inferenceTimeoutSettings")->property("supported").toBool();
    }));
    auto* timeoutPanel = item("inferenceTimeoutSettings");
    auto* timeoutMode = item("inferenceTimeoutMode");
    P606_CHECK(
        timeoutMode && QAccessible::queryAccessibleInterface(timeoutMode) &&
        !QAccessible::queryAccessibleInterface(timeoutMode)->text(QAccessible::Name).isEmpty());
    timeoutMode->forceActiveFocus(Qt::TabFocusReason);
    QTest::keyClick(window, Qt::Key_Space);
    QTest::keyClick(window, Qt::Key_Home);
    QTest::keyClick(window, Qt::Key_Down);
    QTest::keyClick(window, Qt::Key_Return);
    P606_CHECK(wait([&] { return timeoutPanel->property("draftMode").toString() == "extended"; }));
    // Invalid zero total remains a visible validation error, not a write.
    const auto timeoutBefore = desktopBytes(profile.filePath("settings.json"));
    P606_CHECK(activate("inferenceTimeoutSave"));
    P606_CHECK(desktopBytes(profile.filePath("settings.json")) == timeoutBefore);
    P606_CHECK(
        item("inferenceTimeoutStatus")->property("text").toString().contains("valid seconds"));
    auto typeTimeout = [&](const QString& name, const QByteArray& digits) {
        auto* field = item(name);
        if (!field)
            return false;
        field->forceActiveFocus(Qt::TabFocusReason);
        QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_Backspace);
        for (auto digit : digits)
            QTest::keyClick(window, digit);
        return true;
    };
    P606_CHECK(typeTimeout("inferenceTimeoutInitial", "120"));
    P606_CHECK(typeTimeout("inferenceTimeoutIdle", "60"));
    P606_CHECK(typeTimeout("inferenceTimeoutTotal", "600"));
    P606_CHECK(activate("inferenceTimeoutSave"));
    P606_CHECK(wait([&] {
        return !timeoutPanel->property("awaiting").toBool() &&
               item("inferenceTimeoutStatus")->property("text").toString().contains("saved");
    }));
    P606_CHECK(controller.modelService()->chatTimeoutPolicySnapshot().value("totalMs").toInt() ==
               600000);
    P606_CHECK(item("inferenceTimeoutEffective")->property("text").toString().contains("600"));
    for (const auto& theme : {QString("Paper"), QString("Liquid Glass Dark")}) {
        vm.setThemeName(theme);
        window->setWidth(560);
        QTest::qWait(40);
        P606_CHECK(timeoutPanel->width() <= window->width());
        auto* scroll = item("settingsContentScroll");
        auto* flick = scroll ? scroll->property("contentItem").value<QObject*>() : nullptr;
        P606_CHECK(flick);
        const auto panelY = timeoutPanel->mapToScene(QPointF()).y();
        const auto viewportY = scroll->mapToScene(QPointF()).y();
        flick->setProperty(
            "contentY", qMax(0.0, flick->property("contentY").toDouble() + panelY - viewportY - 8));
        QTest::qWait(40);
        P606_CHECK(capture("timeout-" + theme));
    }
    QTest::keyClick(window, Qt::Key_Tab);
    P606_CHECK(window->activeFocusItem() && window->activeFocusItem()->isVisible());
    transport.disconnectFromDaemon();
    P606_CHECK(wait([&] { return !vm.daemonConnected(); }));
    P606_CHECK(!item("inferenceTimeoutReset")->isEnabled());
    P606_CHECK(
        item("inferenceTimeoutEffective")->property("text").toString().contains("unavailable"));
    transport.connectToDaemon();
    P606_CHECK(wait([&] { return runtime.ready() && timeoutPanel->property("loaded").toBool(); }));
    P606_CHECK(controller.modelService()->chatTimeoutPolicySnapshot().value("totalMs").toInt() ==
               600000);
    P606_CHECK(activate("inferenceTimeoutReset"));
    P606_CHECK(wait([&] {
        return !timeoutPanel->property("awaiting").toBool() && controller.modelService()
                                                                   ->chatTimeoutPolicySnapshot()
                                                                   .value("compatibility")
                                                                   .toBool();
    }));
    controller.modelService()->setSelectedModel({"ollama", "sentinel-test-model"});
    P606_CHECK(wait([&] { return !timeoutPanel->property("supported").toBool(); }));
    P606_CHECK(item("inferenceTimeoutMode")->property("count").toInt() == 1);
    record("adaptive-timeout-settings", {{"real_ipc", true},
                                         {"keyboard_save_reset", true},
                                         {"invalid_no_write", true},
                                         {"effective_values", true},
                                         {"disconnect_no_replay", true},
                                         {"light_dark_compact", true}});
    P606_CHECK(!script->timedOut.load());
#undef P606_CHECK
    return 0;
}
} // namespace sentinel::test
