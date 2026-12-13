// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later

// #23: persistent ("always allow") grants expire after kPersistentPermissionLifetimeDays.

#include "sentinel/core/security/PathGuard.h"
#include "sentinel/core/security/PermissionService.h"
#include "sentinel/core/security/SQLitePermissionGrantStore.h"

#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QUuid>
#include <QtTest>

using namespace sentinel::core;

class PermissionGrantExpiryTest final : public QObject {
    Q_OBJECT

    static AuthorizationRequest readRequest(const QString& path) {
        return {SecurityDomain::FileSystem, AccessMode::Read, PathGuard::canonicalPath(path)};
    }

private slots:
    void persistentGrantExpiresAfterLifetime() {
        QTemporaryDir directory;
        auto store =
            std::make_shared<SQLitePermissionGrantStore>(directory.filePath("permissions.sqlite"));
        const auto start = QDateTime(QDate(2026, 12, 1), QTime(12, 0), QTimeZone::UTC);
        auto now = start;
        const auto clock = [&now] { return now; };
        PermissionService permissions(store, clock);
        const auto request = readRequest(directory.path());
        QVERIFY(permissions.grantAuthorization(request, "session", true));
        QCOMPARE(permissions.persistentGrants().size(), 1);
        QCOMPARE(permissions.persistentGrants().first().expiresAt,
                 start.addDays(kPersistentPermissionLifetimeDays));

        now = start.addDays(kPersistentPermissionLifetimeDays).addSecs(-1);
        QCOMPARE(permissions.evaluateAuthorization(request, "later"), PermissionEffect::Allow);
        now = start.addDays(kPersistentPermissionLifetimeDays);
        QCOMPARE(permissions.evaluateAuthorization(request, "later"), PermissionEffect::Ask);
        QVERIFY(permissions.persistentGrants().isEmpty());

        // The expiry survives a restart.
        PermissionService restored(store, clock);
        QCOMPARE(restored.evaluateAuthorization(request, "later"), PermissionEffect::Ask);
        now = start.addDays(1);
        QCOMPARE(restored.evaluateAuthorization(request, "later"), PermissionEffect::Allow);
    }

    void grantingAgainAfterExpiryRenewsInsteadOfDuplicating() {
        QTemporaryDir directory;
        auto store =
            std::make_shared<SQLitePermissionGrantStore>(directory.filePath("permissions.sqlite"));
        const auto start = QDateTime(QDate(2026, 12, 1), QTime(12, 0), QTimeZone::UTC);
        auto now = start;
        PermissionService permissions(store, [&now] { return now; });
        const auto request = readRequest(directory.path());
        QVERIFY(permissions.grantAuthorization(request, "session", true));
        now = start.addDays(kPersistentPermissionLifetimeDays + 5);
        QCOMPARE(permissions.evaluateAuthorization(request, "s"), PermissionEffect::Ask);
        QVERIFY(permissions.grantAuthorization(request, "session", true));
        QCOMPARE(permissions.evaluateAuthorization(request, "s"), PermissionEffect::Allow);
        QList<PersistentPermissionGrant> stored;
        QVERIFY(store->load(stored));
        QCOMPARE(stored.size(), 1);
        QCOMPARE(stored.first().expiresAt, now.addDays(kPersistentPermissionLifetimeDays));
    }

    void legacyGrantsGetAFullLifetimeOnUpgrade() {
        QTemporaryDir directory;
        const auto path = directory.filePath("legacy.sqlite");
        const auto scope = PathGuard::canonicalPath(directory.path());
        const QString connection = QUuid::createUuid().toString();
        {
            auto database = QSqlDatabase::addDatabase("QSQLITE", connection);
            database.setDatabaseName(path);
            QVERIFY(database.open());
            QSqlQuery query(database);
            QVERIFY(query.exec("CREATE TABLE permission_grants(grant_id TEXT PRIMARY KEY,domain "
                               "INTEGER NOT NULL,access INTEGER NOT NULL,resource_kind INTEGER "
                               "NOT NULL,resource_scope TEXT NOT NULL,decision INTEGER NOT NULL "
                               "CHECK(decision=1),created_at TEXT NOT NULL,plugin_owner_id TEXT "
                               "NOT NULL DEFAULT '')"));
            QVERIFY(query.exec("PRAGMA user_version=2"));
            query.prepare("INSERT INTO permission_grants VALUES "
                          "('legacy',?,?,?,?,1,'2025-01-01T00:00:00.000Z','')");
            query.addBindValue(static_cast<int>(SecurityDomain::FileSystem));
            query.addBindValue(static_cast<int>(AccessMode::Read));
            query.addBindValue(static_cast<int>(AuthorizationResourceKind::FileSystemPath));
            query.addBindValue(scope);
            QVERIFY(query.exec());
        }
        QSqlDatabase::removeDatabase(connection);
        const auto before = QDateTime::currentDateTimeUtc();
        auto store = std::make_shared<SQLitePermissionGrantStore>(path);
        QList<PersistentPermissionGrant> grants;
        QVERIFY(store->load(grants));
        QCOMPARE(grants.size(), 1);
        // Created long ago, but the upgrade must not silently revoke it nor keep it forever.
        QVERIFY(grants.first().expiresAt >= before.addDays(kPersistentPermissionLifetimeDays));
        QVERIFY(grants.first().expiresAt <=
                QDateTime::currentDateTimeUtc().addDays(kPersistentPermissionLifetimeDays));
        PermissionService permissions(store);
        QCOMPARE(permissions.evaluateAuthorization(readRequest(directory.path()), "s"),
                 PermissionEffect::Allow);
        PermissionService later(store, [&] { return before.addDays(365); });
        QCOMPARE(later.evaluateAuthorization(readRequest(directory.path()), "s"),
                 PermissionEffect::Ask);
    }
};

QTEST_MAIN(PermissionGrantExpiryTest)
#include "test_permission_grant_expiry.moc"
