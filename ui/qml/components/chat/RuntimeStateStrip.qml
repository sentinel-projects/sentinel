// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import Sentinel.Desktop

// One plain line under the conversation while Sentinel works: what it is doing right now
// and how long it has been at it, so a slow local model never looks like a frozen window.
ColumnLayout {
    id: stateStrip
    objectName: "runtimeStateStrip"
    required property var viewModel
    property color accent: SentinelTheme.accent

    readonly property string errorText: viewModel.globalErrorVisible
                                       ? viewModel.globalErrorMessage
                                       : viewModel.conversationRuntimeLastErrorSummary === "No error or refusal yet."
                                         ? "" : viewModel.conversationRuntimeLastErrorSummary
    readonly property string activityText: describe(viewModel.agentAwaitingApproval,
                                                    viewModel.agentLoopActive,
                                                    viewModel.chatSendLifecycleState,
                                                    viewModel.latestAgentActivitySummary)
    property int elapsedSeconds: 0

    function describe(awaitingApproval, agentActive, sendState, activity) {
        if (awaitingApproval)
            return qsTr("Waiting for your approval")
        if (agentActive) {
            const text = String(activity || "")
            const colon = text.indexOf(":")
            if (colon > 0 && text.indexOf(" ") > colon)
                return qsTr("Using tool: %1").arg(text.slice(0, colon))
            switch (text) {
            case "SessionCreated":
            case "RunStarted":
            case "":
                return qsTr("Starting the agent")
            case "ToolRequested":
            case "ToolExecutionStarted":
                return qsTr("Running a tool")
            case "ToolExecutionCompleted":
            case "AgentStepCompleted":
                return qsTr("Reading the tool result")
            default:
                return qsTr("The model is thinking")
            }
        }
        if (sendState === "queued" || sendState === "validating")
            return qsTr("Sending")
        if (sendState === "sending")
            return qsTr("The model is preparing an answer")
        if (sendState === "streaming")
            return qsTr("Writing the answer")
        return qsTr("Working")
    }

    function formatElapsed(seconds) {
        if (seconds < 60)
            return qsTr("%1 s").arg(seconds)
        return qsTr("%1 min %2 s").arg(Math.floor(seconds / 60)).arg(seconds % 60)
    }

    spacing: SentinelTheme.spaceXs
    width: parent ? parent.width : implicitWidth

    onVisibleChanged: elapsedSeconds = 0

    Timer {
        interval: 1000
        repeat: true
        running: stateStrip.visible && !stateStrip.viewModel.agentAwaitingApproval
        onTriggered: stateStrip.elapsedSeconds += 1
    }

    RowLayout {
        Layout.alignment: Qt.AlignHCenter
        spacing: SentinelTheme.spaceSm

        Rectangle {
            id: pulse
            Layout.preferredWidth: 8
            Layout.preferredHeight: 8
            radius: 4
            color: stateStrip.viewModel.agentAwaitingApproval ? SentinelTheme.warning : stateStrip.accent
            SequentialAnimation on opacity {
                running: stateStrip.visible
                loops: Animation.Infinite
                NumberAnimation { from: 1.0; to: 0.25; duration: 700; easing.type: Easing.InOutQuad }
                NumberAnimation { from: 0.25; to: 1.0; duration: 700; easing.type: Easing.InOutQuad }
            }
        }

        Label {
            objectName: "runtimeActivityText"
            text: stateStrip.activityText
            color: SentinelTheme.textPrimary
            font.pixelSize: SentinelTheme.fontSmall
        }

        Label {
            objectName: "runtimeElapsedText"
            visible: stateStrip.elapsedSeconds > 0 && !stateStrip.viewModel.agentAwaitingApproval
            text: "· " + stateStrip.formatElapsed(stateStrip.elapsedSeconds)
            color: SentinelTheme.textMuted
            font.pixelSize: SentinelTheme.fontSmall
        }

        Label {
            visible: stateStrip.viewModel.activeRuntimeModelLabel.length > 0
            text: "· " + String(stateStrip.viewModel.activeRuntimeModelLabel).replace(/^Selected model: /, "")
            color: SentinelTheme.textMuted
            font.pixelSize: SentinelTheme.fontSmall
            elide: Text.ElideMiddle
            Layout.maximumWidth: 260
        }
    }

    Label {
        Layout.fillWidth: true
        visible: stateStrip.errorText.length > 0
        text: stateStrip.errorText
        color: SentinelTheme.errorText
        font.pixelSize: SentinelTheme.fontSmall
        horizontalAlignment: Text.AlignHCenter
        elide: Text.ElideRight
        maximumLineCount: 1
    }
}
