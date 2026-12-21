// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "DbusIntegration.h"

#include <QDBusConnection>
#include <QDBusError>
#include <QDebug>
#include <QJsonDocument>

namespace sentinel::daemon {

DbusIntegration::DbusIntegration(core::IntegrationApi api, QObject* parent)
    : QObject(parent), api_(std::move(api)) {}

bool DbusIntegration::registerOnSessionBus() {
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        qWarning().noquote() << "D-Bus integration off: no session bus.";
        return false;
    }
    if (!bus.registerService(QStringLiteral("org.roasd.Sentinel"))) {
        qWarning().noquote() << "D-Bus integration off: org.roasd.Sentinel is taken:"
                             << bus.lastError().message();
        return false;
    }
    if (!bus.registerObject(QStringLiteral("/org/roasd/Sentinel"), this,
                            QDBusConnection::ExportScriptableSlots)) {
        qWarning().noquote() << "D-Bus integration off: object registration failed.";
        bus.unregisterService(QStringLiteral("org.roasd.Sentinel"));
        return false;
    }
    return true;
}

QString DbusIntegration::Status() const {
    return QString::fromUtf8(QJsonDocument(api_.status()).toJson(QJsonDocument::Compact));
}

QString DbusIntegration::AddNote(const QString& text, const QString& caller) {
    const auto result = api_.addProjectNote(text, caller);
    return result.ok ? QString{} : result.error;
}

} // namespace sentinel::daemon
