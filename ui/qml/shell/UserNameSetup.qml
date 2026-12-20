// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import Sentinel.Desktop

// Asks once how Sentinel should address the user. The name greets them on the home
// screen and is meant for every model's instructions.
Rectangle {
    id: setup
    objectName: "userNameSetup"
    property bool active: false
    signal nameChosen(string name)

    visible: active
    color: SentinelTheme.backgroundBase
    focus: active

    onActiveChanged: if (active) Qt.callLater(function() { nameField.forceActiveFocus() })

    function accept() {
        const name = nameField.text.trim()
        if (name.length === 0)
            return
        setup.nameChosen(name)
    }

    MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons }

    Rectangle {
        anchors.centerIn: parent
        width: Math.min(520, parent.width - 48)
        height: column.implicitHeight + 56
        radius: 22
        color: SentinelTheme.panel
        border.width: 1
        border.color: SentinelTheme.separator

        ColumnLayout {
            id: column
            anchors.fill: parent
            anchors.margins: 28
            spacing: 16
            Label {
                Layout.fillWidth: true
                text: qsTr("Hello!")
                horizontalAlignment: Text.AlignHCenter
                color: SentinelTheme.textPrimary
                font.pixelSize: SentinelTheme.fontHero
                font.weight: Font.Bold
            }
            Label {
                Layout.fillWidth: true
                text: qsTr("What should Sentinel call you? Every model will remember this name.")
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.WordWrap
                color: SentinelTheme.textMuted
                font.pixelSize: SentinelTheme.fontBody
            }
            SentinelTextField {
                id: nameField
                objectName: "userNameField"
                Layout.fillWidth: true
                placeholderText: qsTr("Your name")
                maximumLength: 60
                Accessible.name: qsTr("Your name")
                onAccepted: setup.accept()
            }
            SentinelButton {
                objectName: "userNameContinueButton"
                Layout.alignment: Qt.AlignHCenter
                text: qsTr("Let's start")
                enabled: nameField.text.trim().length > 0
                onClicked: setup.accept()
            }
        }
    }
}
