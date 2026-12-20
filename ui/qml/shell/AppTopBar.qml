// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import Sentinel.Desktop

// The one bar across the window: brand (home) on the left, the active model in the
// middle, models/settings and the less frequent pages on the right.
Item {
    id: bar
    objectName: "appTopBar"
    required property var viewModel
    property string currentPage: "Home"
    // Shown on the chat and project screens, where the resources panel exists.
    property bool resourcesToggleVisible: false
    property bool resourcesOpen: true
    signal pageRequested(string pageName)
    signal resourcesToggled()

    readonly property string provider: viewModel.selectedRuntimeProvider
    readonly property bool cloudProvider: provider === "cloud-api" || provider === "openai" || provider === "claude"
                                          || provider === "gemini" || provider === "deepseek" || provider === "groq"
                                          || provider === "mistral"
    readonly property var modelNames: provider === "lm-studio" ? viewModel.loadedLMStudioModelNames
                                                               : viewModel.ollamaModelNames

    implicitHeight: 56

    component BarButton: Button {
        id: control
        property string glyph: ""
        property bool selected: false
        hoverEnabled: true
        focusPolicy: Qt.StrongFocus
        implicitHeight: 38
        leftPadding: text.length > 0 ? 12 : 9
        rightPadding: text.length > 0 ? 14 : 9
        Accessible.name: text.length > 0 ? text : ToolTip.text
        ToolTip.visible: text.length === 0 && (hovered || activeFocus) && ToolTip.text.length > 0
        contentItem: RowLayout {
            spacing: 7
            TablerGlyph {
                visible: control.glyph.length > 0
                text: control.glyph
                color: control.selected ? SentinelTheme.accent : SentinelTheme.textPrimary
                font.pixelSize: 18
            }
            Label {
                visible: control.text.length > 0
                text: control.text
                color: control.selected ? SentinelTheme.accent : SentinelTheme.textPrimary
                font.pixelSize: SentinelTheme.fontControl
                font.weight: Font.Medium
            }
        }
        background: Rectangle {
            radius: height / 2
            color: control.selected ? SentinelTheme.withAlpha(SentinelTheme.accent, 0.14)
                   : control.hovered ? SentinelTheme.surfaceHover : SentinelTheme.panel
            border.width: control.activeFocus ? 2 : 1
            border.color: control.activeFocus ? SentinelTheme.focusBorder : SentinelTheme.separator
        }
    }

    RowLayout {
        anchors.fill: parent
        anchors.leftMargin: SentinelTheme.spaceMd
        anchors.rightMargin: SentinelTheme.spaceMd
        spacing: SentinelTheme.spaceSm

        // Brand: always leads back to the home screen.
        Button {
            id: brand
            objectName: "HomeNavigationButton"
            hoverEnabled: true
            focusPolicy: Qt.StrongFocus
            Accessible.name: qsTr("Home")
            onClicked: bar.pageRequested("Home")
            contentItem: RowLayout {
                spacing: 10
                Rectangle {
                    Layout.preferredWidth: 28
                    Layout.preferredHeight: 28
                    radius: 9
                    gradient: Gradient {
                        orientation: Gradient.Horizontal
                        GradientStop { position: 0.0; color: SentinelTheme.accent }
                        GradientStop { position: 1.0; color: SentinelTheme.accentSecondary }
                    }
                }
                Label {
                    text: "Sentinel"
                    color: SentinelTheme.textPrimary
                    font.pixelSize: SentinelTheme.fontTitle
                    font.weight: Font.Bold
                }
            }
            background: Rectangle {
                radius: 12
                color: brand.hovered ? SentinelTheme.surfaceSoft : "transparent"
                border.width: brand.activeFocus ? 2 : 0
                border.color: SentinelTheme.focusBorder
            }
        }

        BarButton {
            objectName: "DashboardNavigationButton"
            visible: bar.currentPage !== "Home"
            glyph: "message-circle"
            text: bar.width >= 1100 ? qsTr("Chat") : ""
            ToolTip.text: qsTr("Chat")
            selected: bar.currentPage === "Dashboard"
            onClicked: bar.pageRequested("Dashboard")
        }
        BarButton {
            objectName: "ProjectNavigationButton"
            visible: bar.currentPage !== "Home"
            glyph: "folder"
            text: bar.width >= 1100 ? qsTr("Project") : ""
            ToolTip.text: qsTr("Project")
            selected: bar.currentPage === "Project"
            onClicked: bar.pageRequested("Project")
        }

        Item { Layout.fillWidth: true }

        // Active model: provider-local model list, with a "Local"/"Cloud" tag.
        Rectangle {
            objectName: "topBarModelPill"
            Layout.preferredHeight: 42
            Layout.preferredWidth: Math.min(380, pillRow.implicitWidth + 20)
            radius: height / 2
            color: SentinelTheme.panel
            border.width: 1
            border.color: SentinelTheme.separator

            RowLayout {
                id: pillRow
                anchors.fill: parent
                anchors.leftMargin: 14
                anchors.rightMargin: 8
                spacing: 8
                Rectangle {
                    Layout.preferredWidth: 8
                    Layout.preferredHeight: 8
                    radius: 4
                    color: bar.viewModel.daemonConnected ? SentinelTheme.success : SentinelTheme.warning
                    Accessible.ignored: true
                }
                Label {
                    objectName: "topBarConnectionStatus"
                    visible: !bar.viewModel.daemonConnected
                    text: bar.viewModel.daemonConnectionStatus
                    color: SentinelTheme.warning
                    font.pixelSize: SentinelTheme.fontSmall
                }
                SentinelComboBox {
                    id: modelPicker
                    objectName: "topBarModelSelector"
                    Layout.preferredWidth: 230
                    Layout.preferredHeight: 32
                    flat: true
                    Accessible.name: qsTr("Model")
                    enabled: bar.modelNames.length > 0
                    model: bar.modelNames
                    currentIndex: bar.modelNames.indexOf(bar.viewModel.selectedLocalModel)
                    displayText: bar.viewModel.selectedLocalModel || qsTr("Choose model")
                    onActivated: function(index) { bar.viewModel.selectedLocalModel = bar.modelNames[index] }
                }
                Label {
                    text: bar.cloudProvider ? qsTr("Cloud") : qsTr("Local")
                    color: SentinelTheme.textPrimary
                    font.pixelSize: SentinelTheme.fontSmall
                    font.weight: Font.DemiBold
                    leftPadding: 10
                    rightPadding: 10
                    topPadding: 3
                    bottomPadding: 3
                    background: Rectangle {
                        radius: height / 2
                        color: SentinelTheme.withAlpha(bar.cloudProvider ? SentinelTheme.accent : SentinelTheme.success, 0.22)
                    }
                }
            }
        }

        Item { Layout.fillWidth: true }

        BarButton {
            objectName: "resourcesToggleButton"
            visible: bar.resourcesToggleVisible
            glyph: "layout-sidebar-right"
            ToolTip.text: bar.resourcesOpen ? qsTr("Hide resources") : qsTr("Show resources")
            selected: bar.resourcesOpen
            onClicked: bar.resourcesToggled()
        }
        BarButton {
            objectName: "ModelsNavigationButton"
            glyph: "download"
            text: bar.width >= 900 ? qsTr("Models") : ""
            ToolTip.text: qsTr("Models")
            selected: bar.currentPage === "Models"
            onClicked: bar.pageRequested("Models")
        }
        BarButton {
            objectName: "settingsNavigationButton"
            glyph: "settings"
            text: bar.width >= 900 ? qsTr("Settings") : ""
            ToolTip.text: qsTr("Settings")
            selected: bar.currentPage === "Settings"
            onClicked: bar.pageRequested("Settings")
        }
        BarButton {
            id: moreButton
            objectName: "moreNavigationButton"
            glyph: "dots"
            ToolTip.text: qsTr("More")
            selected: ["Memory", "Inspector", "Tools", "Extensions"].indexOf(bar.currentPage) >= 0
            onClicked: moreMenu.open()

            Menu {
                id: moreMenu
                y: moreButton.height + 6
                x: moreButton.width - width
                MenuItem { objectName: "MemoryNavigationButton"; text: qsTr("Memory"); onTriggered: bar.pageRequested("Memory") }
                MenuItem { objectName: "InspectorNavigationButton"; text: qsTr("Inspector"); onTriggered: bar.pageRequested("Inspector") }
                MenuItem { objectName: "ToolsNavigationButton"; text: qsTr("Tools"); onTriggered: bar.pageRequested("Tools") }
                MenuItem { objectName: "ExtensionsNavigationButton"; text: qsTr("Extensions"); onTriggered: bar.pageRequested("Extensions") }
            }
        }
    }
}
