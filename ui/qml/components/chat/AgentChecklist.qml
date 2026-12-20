// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import Sentinel.Desktop

// The agent's plan for the current task, ticked off as it works. The model writes it with
// the todo-write tool; this only shows it.
Rectangle {
    id: checklist
    objectName: "agentChecklist"
    // [{content, status}] with status pending | in_progress | completed | cancelled.
    property var items: []
    property bool expanded: true
    property color accent: SentinelTheme.accent

    readonly property int doneCount: {
        let done = 0
        for (let i = 0; i < items.length; ++i)
            if (items[i].status === "completed")
                ++done
        return done
    }

    visible: items.length > 0
    implicitHeight: column.implicitHeight + 16
    radius: 14
    color: SentinelTheme.panel
    border.width: 1
    border.color: SentinelTheme.separator
    Accessible.role: Accessible.List
    Accessible.name: qsTr("Plan, %1 of %2 done").arg(doneCount).arg(items.length)

    ColumnLayout {
        id: column
        anchors.fill: parent
        anchors.margins: 8
        spacing: 4

        Button {
            id: header
            objectName: "agentChecklistHeader"
            Layout.fillWidth: true
            flat: true
            hoverEnabled: true
            focusPolicy: Qt.StrongFocus
            Accessible.name: checklist.Accessible.name
            onClicked: checklist.expanded = !checklist.expanded
            contentItem: RowLayout {
                spacing: 8
                TablerGlyph { text: "list-check"; color: checklist.accent; font.pixelSize: 16 }
                Label {
                    Layout.fillWidth: true
                    text: qsTr("Plan · %1/%2").arg(checklist.doneCount).arg(checklist.items.length)
                    color: SentinelTheme.textPrimary
                    font.pixelSize: SentinelTheme.fontSmall
                    font.weight: Font.DemiBold
                }
                TablerGlyph {
                    text: checklist.expanded ? "chevron-down" : "chevron-right"
                    color: SentinelTheme.textMuted
                    font.pixelSize: 14
                }
            }
            background: Rectangle {
                radius: 8
                color: header.hovered ? SentinelTheme.surfaceSoft : "transparent"
                border.width: header.activeFocus ? 2 : 0
                border.color: SentinelTheme.focusBorder
            }
        }

        Repeater {
            model: checklist.expanded ? checklist.items : []
            delegate: RowLayout {
                id: entry
                required property var modelData
                readonly property string status: modelData.status || "pending"
                Layout.fillWidth: true
                Layout.leftMargin: 6
                spacing: 8
                Accessible.role: Accessible.ListItem
                Accessible.name: (status === "completed" ? qsTr("Done: %1")
                                 : status === "in_progress" ? qsTr("Working on: %1")
                                 : status === "cancelled" ? qsTr("Skipped: %1")
                                 : qsTr("To do: %1")).arg(modelData.content)

                Rectangle {
                    Layout.preferredWidth: 16
                    Layout.preferredHeight: 16
                    radius: 5
                    color: entry.status === "completed" ? checklist.accent : "transparent"
                    border.width: entry.status === "completed" ? 0 : 1.5
                    border.color: entry.status === "in_progress" ? checklist.accent : SentinelTheme.textMuted
                    TablerGlyph {
                        anchors.centerIn: parent
                        visible: entry.status === "completed"
                        text: "check"
                        color: SentinelTheme.textOnAccent
                        font.pixelSize: 12
                    }
                    Rectangle {
                        anchors.centerIn: parent
                        visible: entry.status === "in_progress"
                        width: 6
                        height: 6
                        radius: 3
                        color: checklist.accent
                        SequentialAnimation on opacity {
                            running: entry.status === "in_progress" && !SentinelTheme.reducedMotion
                            loops: Animation.Infinite
                            NumberAnimation { from: 1; to: 0.3; duration: 600 }
                            NumberAnimation { from: 0.3; to: 1; duration: 600 }
                        }
                    }
                }
                Label {
                    Layout.fillWidth: true
                    text: entry.modelData.content
                    wrapMode: Text.WordWrap
                    textFormat: Text.PlainText
                    font.pixelSize: SentinelTheme.fontSmall
                    font.strikeout: entry.status === "cancelled"
                    font.weight: entry.status === "in_progress" ? Font.DemiBold : Font.Normal
                    color: entry.status === "completed" || entry.status === "cancelled"
                           ? SentinelTheme.textMuted : SentinelTheme.textPrimary
                }
            }
        }
    }
}
