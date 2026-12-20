// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Dialogs
import QtQuick.Layouts
import QtQuick.Shapes
import Qt.labs.folderlistmodel
import Sentinel.Desktop

// "Open project": the user picks a folder; the left side lists its files under the
// project's summary and chat, the middle shows either the summary Sentinel keeps in the
// project's .sentinel folder or the chat about the project.
Item {
    id: project
    objectName: "projectScreen"
    required property var viewModel
    property string userName: ""
    // Absolute path of the open project folder; empty until the user picks one.
    property string projectPath: ""
    property var recentProjects: []
    property string tab: "summary"
    signal projectOpened(string path)

    readonly property string projectName: projectPath.length > 0
                                          ? projectPath.substring(projectPath.lastIndexOf("/") + 1) : ""
    readonly property bool notesPresent: sentinelFolder.status === FolderListModel.Ready
                                         && sentinelFolder.indexOf(Qt.resolvedUrl("file://" + projectPath + "/.sentinel/Notlar.md")) >= 0

    function openFolder(path) {
        // The agent works in the project folder from now on.
        project.viewModel.openProjectFolder(path)
        project.projectPath = path
        project.tab = "summary"
        browser.folder = "file://" + path
        project.projectOpened(path)
    }
    function localPath(url) {
        const text = url.toString()
        return decodeURIComponent(text.startsWith("file://") ? text.substring(7) : text)
    }

    FolderDialog {
        id: folderDialog
        title: qsTr("Choose a project folder")
        onAccepted: project.openFolder(project.localPath(selectedFolder))
    }

    FolderListModel {
        id: sentinelFolder
        folder: project.projectPath.length > 0 ? "file://" + project.projectPath + "/.sentinel" : ""
        showDirs: false
        showHidden: true
    }

    component SideRow: Button {
        id: row
        property string glyph: ""
        property string detail: ""
        property bool selected: false
        property int indent: 0
        Layout.fillWidth: true
        hoverEnabled: true
        focusPolicy: Qt.StrongFocus
        leftPadding: 10 + indent * 16
        Accessible.name: detail.length > 0 ? text + ", " + detail : text
        contentItem: RowLayout {
            spacing: 9
            TablerGlyph { visible: row.glyph.length > 0; text: row.glyph; color: row.selected ? SentinelTheme.accent : SentinelTheme.textMuted; font.pixelSize: 17 }
            ColumnLayout {
                Layout.fillWidth: true
                spacing: 0
                Label { Layout.fillWidth: true; text: row.text; color: SentinelTheme.textPrimary; font.pixelSize: SentinelTheme.fontBody; elide: Text.ElideRight }
                Label { visible: row.detail.length > 0; Layout.fillWidth: true; text: row.detail; color: SentinelTheme.textMuted; font.pixelSize: SentinelTheme.fontTiny; elide: Text.ElideMiddle }
            }
        }
        background: Rectangle {
            radius: 10
            color: row.selected ? SentinelTheme.withAlpha(SentinelTheme.accent, 0.14)
                   : row.hovered ? SentinelTheme.surfaceSoft : "transparent"
            border.width: row.activeFocus ? 2 : 0
            border.color: SentinelTheme.focusBorder
        }
    }

    component NoteCard: Rectangle {
        id: card
        property string glyph: ""
        property string title: ""
        property string subtitle: ""
        property string body: ""
        property bool highlighted: false
        default property alias extra: extraColumn.data
        width: 270
        height: cardColumn.implicitHeight + 26
        radius: 12
        color: highlighted ? Qt.tint(SentinelTheme.backgroundRaised, SentinelTheme.withAlpha(SentinelTheme.warning, 0.25))
                           : SentinelTheme.backgroundRaised
        border.width: 1.5
        border.color: SentinelTheme.withAlpha(SentinelTheme.textPrimary, 0.55)
        ColumnLayout {
            id: cardColumn
            anchors.fill: parent
            anchors.margins: 13
            spacing: 4
            RowLayout {
                spacing: 8
                TablerGlyph { text: card.glyph; color: SentinelTheme.accent; font.pixelSize: 18 }
                Label { text: card.title; color: SentinelTheme.textPrimary; font.pixelSize: SentinelTheme.fontCard; font.weight: Font.Bold }
            }
            Label { visible: card.subtitle.length > 0; Layout.fillWidth: true; text: card.subtitle; color: SentinelTheme.textMuted; font.pixelSize: SentinelTheme.fontSmall; elide: Text.ElideRight }
            Label { Layout.fillWidth: true; Layout.topMargin: 4; text: card.body; color: SentinelTheme.textPrimary; font.pixelSize: SentinelTheme.fontSmall; wrapMode: Text.WordWrap; textFormat: Text.PlainText }
            ColumnLayout { id: extraColumn; Layout.fillWidth: true }
        }
    }

    RowLayout {
        anchors.fill: parent
        spacing: SentinelTheme.spaceMd

        // Left: project, its two views, then its files.
        Rectangle {
            objectName: "projectSidebar"
            Layout.preferredWidth: 280
            Layout.fillHeight: true
            radius: SentinelTheme.radiusPanel
            color: SentinelTheme.panel
            border.width: 1
            border.color: SentinelTheme.separator

            ColumnLayout {
                anchors.fill: parent
                anchors.margins: 10
                spacing: 6

                RowLayout {
                    Layout.fillWidth: true
                    Label { Layout.fillWidth: true; leftPadding: 4; text: qsTr("Project"); color: SentinelTheme.textPrimary; font.pixelSize: SentinelTheme.fontCard; font.weight: Font.Bold }
                    ToolButton {
                        objectName: "projectChooseFolderButton"
                        Accessible.name: qsTr("Open another folder")
                        ToolTip.visible: hovered
                        ToolTip.text: Accessible.name
                        onClicked: folderDialog.open()
                        contentItem: TablerGlyph { text: "folder-open"; color: SentinelTheme.textMuted; font.pixelSize: 18 }
                    }
                }

                // No project yet: recent folders.
                ColumnLayout {
                    visible: project.projectPath.length === 0
                    Layout.fillWidth: true
                    spacing: 2
                    Label { visible: project.recentProjects.length > 0; leftPadding: 6; text: qsTr("Recent projects"); color: SentinelTheme.textMuted; font.pixelSize: SentinelTheme.fontTiny }
                    Repeater {
                        model: project.recentProjects
                        delegate: SideRow {
                            required property string modelData
                            glyph: "folder"
                            text: modelData.substring(modelData.lastIndexOf("/") + 1)
                            detail: modelData
                            onClicked: project.openFolder(modelData)
                        }
                    }
                }

                // Open project: name, Summary / Chat, files.
                Rectangle {
                    visible: project.projectPath.length > 0
                    Layout.fillWidth: true
                    implicitHeight: projectInfo.implicitHeight + 20
                    radius: 14
                    color: SentinelTheme.backgroundRaised
                    border.width: 1
                    border.color: SentinelTheme.separator
                    ColumnLayout {
                        id: projectInfo
                        anchors.fill: parent
                        anchors.margins: 10
                        spacing: 2
                        Label { Layout.fillWidth: true; text: project.projectName; color: SentinelTheme.textPrimary; font.pixelSize: SentinelTheme.fontBody; font.weight: Font.Bold; elide: Text.ElideRight }
                        Label { Layout.fillWidth: true; text: project.projectPath; color: SentinelTheme.textMuted; font.pixelSize: SentinelTheme.fontTiny; elide: Text.ElideMiddle }
                    }
                }
                SideRow {
                    objectName: "projectSummaryTab"
                    visible: project.projectPath.length > 0
                    glyph: "notes"
                    text: qsTr("Summary")
                    selected: project.tab === "summary"
                    onClicked: project.tab = "summary"
                }
                SideRow {
                    objectName: "projectChatTab"
                    visible: project.projectPath.length > 0
                    glyph: "message-circle"
                    text: qsTr("Chat")
                    selected: project.tab === "chat"
                    onClicked: project.tab = "chat"
                }

                RowLayout {
                    visible: project.projectPath.length > 0
                    Layout.fillWidth: true
                    Layout.topMargin: 8
                    Label {
                        Layout.fillWidth: true
                        leftPadding: 6
                        text: qsTr("Files")
                        color: SentinelTheme.textMuted
                        font.pixelSize: SentinelTheme.fontTiny
                    }
                    ToolButton {
                        objectName: "projectFolderUpButton"
                        visible: project.localPath(browser.folder) !== project.projectPath
                        Accessible.name: qsTr("Up one folder")
                        onClicked: browser.folder = browser.parentFolder
                        contentItem: TablerGlyph { text: "arrow-left"; color: SentinelTheme.textMuted; font.pixelSize: 16 }
                    }
                }
                ListView {
                    id: fileList
                    objectName: "projectFileList"
                    visible: project.projectPath.length > 0
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    clip: true
                    spacing: 1
                    model: FolderListModel {
                        id: browser
                        showDirsFirst: true
                        showHidden: true
                        showDotAndDotDot: false
                        sortCaseSensitive: false
                        nameFilters: []
                    }
                    delegate: SideRow {
                        required property string fileName
                        required property bool fileIsDir
                        required property url fileUrl
                        width: fileList.width
                        glyph: fileIsDir ? "folder" : "file"
                        text: fileName
                        onClicked: if (fileIsDir) browser.folder = fileUrl
                    }
                    ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
                }
                Item { visible: project.projectPath.length === 0; Layout.fillHeight: true }
            }
        }

        // Middle.
        Rectangle {
            Layout.fillWidth: true
            Layout.fillHeight: true
            radius: SentinelTheme.radiusPanel
            color: SentinelTheme.backgroundRaised
            border.width: 1
            border.color: SentinelTheme.separator
            clip: true

            // No project yet.
            ColumnLayout {
                visible: project.projectPath.length === 0
                anchors.centerIn: parent
                width: Math.min(440, parent.width - 48)
                spacing: 14
                TablerGlyph { Layout.alignment: Qt.AlignHCenter; text: "folder"; color: SentinelTheme.accent; font.pixelSize: 48 }
                Label { Layout.fillWidth: true; text: qsTr("Open a project folder"); horizontalAlignment: Text.AlignHCenter; color: SentinelTheme.textPrimary; font.pixelSize: SentinelTheme.fontTitle; font.weight: Font.Bold }
                Label {
                    Layout.fillWidth: true
                    text: qsTr("Sentinel sees the files in the folder, keeps its notes in a .sentinel folder there, and writes code or runs commands only with your approval.")
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.WordWrap
                    color: SentinelTheme.textMuted
                    font.pixelSize: SentinelTheme.fontBody
                }
                SentinelButton {
                    objectName: "projectPickFolderButton"
                    Layout.alignment: Qt.AlignHCenter
                    text: qsTr("Choose folder…")
                    onClicked: folderDialog.open()
                }
            }

            // Summary: notes → short summary → spoken summary.
            Flickable {
                id: summaryView
                objectName: "projectSummaryView"
                visible: project.projectPath.length > 0 && project.tab === "summary"
                anchors.fill: parent
                contentWidth: width
                contentHeight: summaryColumn.implicitHeight + 48
                clip: true
                ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

                // Dotted canvas.
                Canvas {
                    width: summaryView.width
                    height: Math.max(summaryView.height, summaryView.contentHeight)
                    onPaint: {
                        const ctx = getContext("2d")
                        ctx.clearRect(0, 0, width, height)
                        ctx.fillStyle = SentinelTheme.separator
                        for (let x = 9; x < width; x += 18)
                            for (let y = 9; y < height; y += 18)
                                ctx.fillRect(x, y, 1.4, 1.4)
                    }
                    onWidthChanged: requestPaint()
                    onHeightChanged: requestPaint()
                }

                ColumnLayout {
                    id: summaryColumn
                    x: Math.max(24, (summaryView.width - width) / 2)
                    y: 24
                    width: Math.min(900, summaryView.width - 48)
                    spacing: SentinelTheme.spaceLg

                    Item {
                        id: flow
                        Layout.fillWidth: true
                        Layout.preferredHeight: briefCard.y + briefCard.height + 20
                        readonly property real columnStep: (width - notesCard.width) / 2

                        NoteCard {
                            id: notesCard
                            x: 0
                            y: 20
                            glyph: "file-text"
                            title: "Notlar.md"
                            subtitle: qsTr("Project notes · kept by Sentinel")
                            body: project.notesPresent ? qsTr("Sentinel's notes for this project are in .sentinel/Notlar.md.")
                                                       : qsTr("Sentinel has not taken notes in this project yet. They will appear here after your first chat.")
                        }
                        NoteCard {
                            id: briefCard
                            x: flow.columnStep
                            y: Math.max(notesCard.y + notesCard.height, audioCard.y + audioCard.height) + 50
                            highlighted: true
                            glyph: "notes"
                            title: qsTr("Short summary")
                            body: qsTr("Where the project stands and what is next, written by the model after each session.")
                        }
                        NoteCard {
                            id: audioCard
                            x: flow.columnStep * 2
                            y: 10
                            glyph: "volume-2"
                            title: "ozet.wav"
                            subtitle: qsTr("Spoken summary")
                            body: qsTr("Sentinel reads the short summary aloud.")
                            SentinelButton {
                                objectName: "projectListenButton"
                                text: qsTr("Listen")
                                iconName: "player-play"
                                enabled: false
                            }
                        }

                        // Notes flow into the short summary, which becomes the spoken one.
                        Shape {
                            anchors.fill: parent
                            z: -1
                            preferredRendererType: Shape.CurveRenderer
                            ShapePath {
                                strokeColor: SentinelTheme.accent
                                strokeWidth: 2
                                fillColor: "transparent"
                                startX: notesCard.x + notesCard.width / 2; startY: notesCard.y + notesCard.height
                                PathCubic {
                                    x: briefCard.x; y: briefCard.y + briefCard.height / 2
                                    control1X: notesCard.x + notesCard.width / 2; control1Y: briefCard.y + briefCard.height / 2
                                    control2X: briefCard.x - 40; control2Y: briefCard.y + briefCard.height / 2
                                }
                            }
                            ShapePath {
                                strokeColor: SentinelTheme.accent
                                strokeWidth: 2
                                fillColor: "transparent"
                                startX: briefCard.x + briefCard.width; startY: briefCard.y + briefCard.height / 2
                                PathCubic {
                                    x: audioCard.x + audioCard.width / 2; y: audioCard.y + audioCard.height
                                    control1X: briefCard.x + briefCard.width + 40; control1Y: briefCard.y + briefCard.height / 2
                                    control2X: audioCard.x + audioCard.width / 2; control2Y: briefCard.y + briefCard.height / 2
                                }
                            }
                        }
                    }

                    GridLayout {
                        Layout.fillWidth: true
                        columns: summaryColumn.width >= 640 ? 3 : 1
                        columnSpacing: SentinelTheme.spaceMd
                        rowSpacing: SentinelTheme.spaceMd
                        Repeater {
                            model: [
                                ["alert-triangle", qsTr("Watch out for"), qsTr("Risks and open problems Sentinel noticed.")],
                                ["brain", qsTr("Saved to memory"), qsTr("What Sentinel will remember about this project.")],
                                ["pin", qsTr("Recent sessions"), qsTr("What was done, newest first.")]
                            ]
                            delegate: Rectangle {
                                required property var modelData
                                Layout.fillWidth: true
                                implicitHeight: infoColumn.implicitHeight + 22
                                radius: 14
                                color: SentinelTheme.backgroundRaised
                                border.width: 1
                                border.color: SentinelTheme.separator
                                ColumnLayout {
                                    id: infoColumn
                                    anchors.fill: parent
                                    anchors.margins: 11
                                    spacing: 4
                                    RowLayout {
                                        spacing: 6
                                        TablerGlyph { text: modelData[0]; color: SentinelTheme.accent; font.pixelSize: 16 }
                                        Label { text: modelData[1]; color: SentinelTheme.textPrimary; font.pixelSize: SentinelTheme.fontBody; font.weight: Font.DemiBold }
                                    }
                                    Label { Layout.fillWidth: true; text: modelData[2]; color: SentinelTheme.textMuted; font.pixelSize: SentinelTheme.fontSmall; wrapMode: Text.WordWrap }
                                }
                            }
                        }
                    }

                    SentinelButton {
                        objectName: "projectContinueChatButton"
                        Layout.alignment: Qt.AlignHCenter
                        text: qsTr("Continue in chat")
                        onClicked: project.tab = "chat"
                    }
                }
            }

            // Chat about the project, created the first time it is opened.
            Loader {
                id: projectChat
                objectName: "projectChatLoader"
                anchors.fill: parent
                active: project.projectPath.length > 0 && project.tab === "chat"
                visible: active
                sourceComponent: HomeChatSurface {
                    objectName: "projectChatSurface"
                    viewModel: project.viewModel
                    conversationSidebarOpen: false
                    showModelSelectors: false
                    showModeSwitch: false
                    forceAgent: true
                }
            }
        }
    }
}
