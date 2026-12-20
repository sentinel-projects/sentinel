// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import Sentinel.Desktop

// Full-window spoken conversation: Sentinel listens, thinks and answers aloud. The
// caption is support text; the conversation itself is voice.
Rectangle {
    id: live
    objectName: "voiceLiveOverlay"
    required property var viewModel
    property bool active: false
    // idle | listening | thinking | speaking; driven by the daemon's live conversation.
    readonly property string phase: viewModel.livePhase
    readonly property string caption: viewModel.liveCaption
    readonly property bool microphoneOpen: viewModel.liveMicrophoneOpen
    readonly property string mode: viewModel.liveMode
    signal closeRequested()
    signal microphoneToggled()

    visible: active
    color: SentinelTheme.backgroundBase
    focus: active
    Keys.onEscapePressed: live.closeRequested()
    onActiveChanged: if (active) Qt.callLater(function() { endButton.forceActiveFocus() })

    readonly property string stateText: !viewModel.liveConversationActive
                                        ? (viewModel.liveFailure.length > 0 ? qsTr("Voice is not available")
                                                                           : qsTr("Starting…"))
                                      : phase === "listening" ? qsTr("Listening…")
                                      : phase === "thinking" ? qsTr("Thinking…")
                                      : phase === "speaking" ? qsTr("Speaking")
                                      : mode === "push-to-talk" ? qsTr("Tap the microphone and talk")
                                      : qsTr("Microphone paused")
    // How this conversation listens, as the hardware plan chose it.
    readonly property string modeHint: mode === "full" ? qsTr("You can talk over Sentinel to interrupt it.")
                                     : mode === "push-to-talk" ? qsTr("Tap the microphone while you talk.")
                                     : qsTr("Sentinel stops listening while it speaks. With headphones you could interrupt it.")

    MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons }

    ColumnLayout {
        anchors.centerIn: parent
        width: Math.min(680, parent.width - 48)
        spacing: SentinelTheme.spaceXl

        // Sentinel's mascot carries the conversation: it listens, thinks and speaks.
        CoreWarden {
            id: mascot
            objectName: "voiceLiveMascot"
            Layout.alignment: Qt.AlignHCenter
            viewModel: live.viewModel
            imageSize: Math.min(280, live.height * 0.4)
            showStatus: false
            surfaceActive: live.active
            previewState: live.phase === "idle" ? "idle" : live.phase
            Accessible.ignored: true
        }

        Label {
            objectName: "voiceLiveState"
            Layout.fillWidth: true
            text: live.stateText
            horizontalAlignment: Text.AlignHCenter
            color: SentinelTheme.textPrimary
            font.pixelSize: SentinelTheme.fontTitle
            font.weight: Font.DemiBold
            Accessible.role: Accessible.StaticText
            Accessible.name: text
        }
        Label {
            objectName: "voiceLiveModeHint"
            Layout.fillWidth: true
            visible: viewModel.liveConversationActive
            text: live.modeHint
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.WordWrap
            color: SentinelTheme.textMuted
            font.pixelSize: SentinelTheme.fontSmall
        }
        Label {
            objectName: "voiceLiveCaption"
            Layout.fillWidth: true
            Layout.minimumHeight: 44
            text: live.caption
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.WordWrap
            color: SentinelTheme.textMuted
            font.pixelSize: SentinelTheme.fontBody
        }

        RowLayout {
            Layout.alignment: Qt.AlignHCenter
            spacing: SentinelTheme.spaceLg

            Button {
                id: micButton
                objectName: "voiceLiveMicButton"
                Layout.preferredWidth: 60
                Layout.preferredHeight: 60
                hoverEnabled: true
                focusPolicy: Qt.StrongFocus
                Accessible.name: live.microphoneOpen ? qsTr("Pause microphone") : qsTr("Open microphone")
                ToolTip.visible: hovered || activeFocus
                ToolTip.text: Accessible.name
                onClicked: live.microphoneToggled()
                contentItem: TablerGlyph {
                    text: live.microphoneOpen ? "microphone" : "microphone-off"
                    color: SentinelTheme.textPrimary
                    font.pixelSize: 24
                }
                background: Rectangle {
                    radius: width / 2
                    color: micButton.hovered ? SentinelTheme.surfaceHover : SentinelTheme.panel
                    border.width: micButton.activeFocus ? 2 : 1
                    border.color: micButton.activeFocus ? SentinelTheme.focusBorder : SentinelTheme.separator
                }
            }
            Button {
                id: endButton
                objectName: "voiceLiveEndButton"
                Layout.preferredWidth: 60
                Layout.preferredHeight: 60
                hoverEnabled: true
                focusPolicy: Qt.StrongFocus
                Accessible.name: qsTr("End conversation")
                ToolTip.visible: hovered || activeFocus
                ToolTip.text: Accessible.name
                onClicked: live.closeRequested()
                contentItem: TablerGlyph { text: "x"; color: "white"; font.pixelSize: 24 }
                background: Rectangle {
                    radius: width / 2
                    color: SentinelTheme.error
                    border.width: endButton.activeFocus ? 3 : 0
                    border.color: SentinelTheme.focusBorder
                }
            }
        }
    }
}
