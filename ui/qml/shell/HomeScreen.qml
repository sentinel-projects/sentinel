// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import Sentinel.Desktop

// Start screen: a calm centre (Sentinel's orb and a greeting) and three ways in:
// chat on the left, talk in the middle, open a project on the right.
Item {
    id: home
    objectName: "homeScreen"
    required property var viewModel
    property string userName: ""
    signal chatRequested()
    signal voiceRequested()
    signal projectRequested()

    readonly property string greetingTitle: userName.length > 0 ? qsTr("Welcome, %1!").arg(userName)
                                                                : qsTr("Welcome!")

    component DockButton: Button {
        id: dockButton
        property string glyph: ""
        hoverEnabled: true
        focusPolicy: Qt.StrongFocus
        implicitWidth: 112
        implicitHeight: 64
        Accessible.name: text
        contentItem: ColumnLayout {
            spacing: 4
            TablerGlyph {
                Layout.alignment: Qt.AlignHCenter
                text: dockButton.glyph
                color: SentinelTheme.textPrimary
                font.pixelSize: 26
            }
            Label {
                Layout.alignment: Qt.AlignHCenter
                text: dockButton.text
                color: SentinelTheme.textPrimary
                font.pixelSize: SentinelTheme.fontControl
                font.weight: Font.DemiBold
            }
        }
        background: Rectangle {
            radius: 16
            color: dockButton.hovered ? SentinelTheme.surfaceSoft : "transparent"
            border.width: dockButton.activeFocus ? 2 : 0
            border.color: SentinelTheme.focusBorder
        }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.bottomMargin: SentinelTheme.spaceXl
        spacing: 0

        Item { Layout.fillHeight: true; Layout.minimumHeight: SentinelTheme.spaceMd }

        // Sentinel's mascot greets the user; the orb stands in when the mascot is turned off.
        CoreWarden {
            objectName: "homeMascot"
            visible: coreWardenPreferences.mode !== "off"
            Layout.alignment: Qt.AlignHCenter
            viewModel: home.viewModel
            imageSize: Math.min(240, home.height * 0.3)
            neutral: true
            showStatus: false
            surfaceActive: home.visible
            Accessible.ignored: true
        }
        SentinelOrb {
            visible: coreWardenPreferences.mode === "off"
            Layout.alignment: Qt.AlignHCenter
            Layout.preferredWidth: Math.min(260, home.height * 0.3)
            Layout.preferredHeight: Layout.preferredWidth
            viewModel: home.viewModel
            active: true
            reducedMotion: home.viewModel.reducedMotionEnabled
            Accessible.ignored: true
        }

        Item { Layout.preferredHeight: SentinelTheme.spaceXl }

        Rectangle {
            objectName: "homeGreetingCard"
            Layout.alignment: Qt.AlignHCenter
            Layout.preferredWidth: Math.min(560, home.width - 48)
            Layout.preferredHeight: greetingColumn.implicitHeight + 44
            radius: 22
            color: SentinelTheme.panel
            border.width: 1
            border.color: SentinelTheme.separator

            ColumnLayout {
                id: greetingColumn
                anchors.fill: parent
                anchors.margins: 22
                spacing: 14
                Label {
                    Layout.fillWidth: true
                    text: home.greetingTitle
                    horizontalAlignment: Text.AlignHCenter
                    color: SentinelTheme.textPrimary
                    font.pixelSize: SentinelTheme.fontHero
                    font.weight: Font.Bold
                    wrapMode: Text.WordWrap
                }
                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 1
                    color: SentinelTheme.separator
                }
                Label {
                    Layout.fillWidth: true
                    text: qsTr("What shall we do today?")
                    horizontalAlignment: Text.AlignHCenter
                    color: SentinelTheme.textMuted
                    font.pixelSize: SentinelTheme.fontTitle
                }
            }
        }

        Item { Layout.fillHeight: true; Layout.minimumHeight: SentinelTheme.spaceXl }

        Rectangle {
            objectName: "homeDock"
            Layout.alignment: Qt.AlignHCenter
            Layout.preferredWidth: dockRow.implicitWidth + 64
            Layout.preferredHeight: 80
            radius: 26
            color: SentinelTheme.panel
            border.width: 1
            border.color: SentinelTheme.separator

            RowLayout {
                id: dockRow
                anchors.centerIn: parent
                spacing: 48

                DockButton {
                    objectName: "homeChatButton"
                    glyph: "message-circle"
                    text: qsTr("Chat")
                    onClicked: home.chatRequested()
                }
                Button {
                    id: talkButton
                    objectName: "homeVoiceButton"
                    Layout.preferredWidth: 80
                    Layout.preferredHeight: 80
                    Layout.topMargin: -30
                    hoverEnabled: true
                    focusPolicy: Qt.StrongFocus
                    Accessible.name: qsTr("Talk with Sentinel")
                    ToolTip.visible: hovered || activeFocus
                    ToolTip.text: Accessible.name
                    onClicked: home.voiceRequested()
                    contentItem: TablerGlyph {
                        text: "microphone"
                        color: SentinelTheme.textOnAccent
                        font.pixelSize: 32
                    }
                    background: Rectangle {
                        radius: width / 2
                        scale: talkButton.hovered ? 1.04 : 1.0
                        gradient: Gradient {
                            GradientStop { position: 0.0; color: SentinelTheme.accent }
                            GradientStop { position: 1.0; color: SentinelTheme.accentSecondary }
                        }
                        border.width: talkButton.activeFocus ? 3 : 0
                        border.color: SentinelTheme.focusBorder
                        Behavior on scale { NumberAnimation { duration: SentinelTheme.durationFast } }
                    }
                }
                DockButton {
                    objectName: "homeProjectButton"
                    glyph: "folder"
                    text: qsTr("Open project")
                    onClicked: home.projectRequested()
                }
            }
        }
    }
}
