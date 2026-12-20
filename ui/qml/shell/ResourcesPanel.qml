// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import Sentinel.Desktop

// Right-hand panel: what the machine spends on the model. `metrics` is a plain object
// (gpuPercent, vramUsedGb, vramTotalGb, ramUsedGb, ramTotalGb, cpuPercent, diskUsedGb,
// diskTotalGb, gpuTemperatureC, cpuTemperatureC, tokensPerSecond, contextUsed,
// contextTotal, gpuName, gpuAsleep, gpuSharedMemory, onBattery, batteryPercent, engine); a missing value shows as a dash, never as zero.
Rectangle {
    id: panel
    objectName: "resourcesPanel"
    required property var viewModel
    property var metrics: ({})
    property bool open: true

    implicitWidth: open ? 290 : 0
    visible: implicitWidth > 0
    color: SentinelTheme.panel
    border.width: 1
    border.color: SentinelTheme.separator
    radius: SentinelTheme.radiusPanel
    clip: true

    Behavior on implicitWidth { NumberAnimation { duration: SentinelTheme.durationFast; easing.type: Easing.OutCubic } }

    function has(key) { return panel.metrics && panel.metrics[key] !== undefined && panel.metrics[key] !== null }
    function number(key, digits) { return has(key) ? Number(panel.metrics[key]).toFixed(digits) : "—" }

    component Meter: Rectangle {
        id: meter
        property string label: ""
        property string valueText: "—"
        property real fraction: -1
        property string hint: ""
        Layout.fillWidth: true
        implicitHeight: meterColumn.implicitHeight + 20
        radius: 14
        color: SentinelTheme.backgroundRaised
        border.width: 1
        border.color: SentinelTheme.separator
        Accessible.role: Accessible.StaticText
        Accessible.name: label + " " + valueText

        ColumnLayout {
            id: meterColumn
            anchors.fill: parent
            anchors.margins: 10
            spacing: 6
            RowLayout {
                Layout.fillWidth: true
                Label { Layout.fillWidth: true; text: meter.label; color: SentinelTheme.textPrimary; font.pixelSize: SentinelTheme.fontSmall; elide: Text.ElideRight }
                Label { text: meter.valueText; color: SentinelTheme.textPrimary; font.pixelSize: SentinelTheme.fontSmall; font.weight: Font.DemiBold }
            }
            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: 6
                radius: 3
                visible: meter.fraction >= 0
                color: SentinelTheme.surfaceSoft
                Rectangle {
                    width: parent.width * Math.max(0, Math.min(1, meter.fraction))
                    height: parent.height
                    radius: 3
                    color: meter.fraction > 0.85 ? SentinelTheme.error : meter.fraction > 0.7 ? SentinelTheme.warning : SentinelTheme.accent
                    Behavior on width { NumberAnimation { duration: SentinelTheme.durationNormal } }
                }
            }
            Label {
                visible: meter.hint.length > 0
                Layout.fillWidth: true
                text: meter.hint
                color: SentinelTheme.textMuted
                font.pixelSize: SentinelTheme.fontTiny
                wrapMode: Text.WordWrap
            }
        }
    }

    function used(usedKey, totalKey, unit) {
        return has(usedKey) && has(totalKey) ? number(usedKey, 1) + " / " + number(totalKey, 0) + " " + unit : "—"
    }
    function share(usedKey, totalKey) {
        return has(usedKey) && has(totalKey) && metrics[totalKey] > 0 ? metrics[usedKey] / metrics[totalKey] : -1
    }

    ScrollView {
        anchors.fill: parent
        anchors.margins: 12
        contentWidth: availableWidth
        visible: panel.open

        ColumnLayout {
            width: parent.width
            spacing: 10

            Label {
                text: qsTr("Resources")
                color: SentinelTheme.textPrimary
                font.pixelSize: SentinelTheme.fontCard
                font.weight: Font.Bold
            }
            Meter {
                label: panel.has("gpuName") ? qsTr("GPU · %1").arg(panel.metrics.gpuName) : qsTr("GPU")
                valueText: panel.metrics.gpuAsleep ? qsTr("Asleep")
                           : panel.has("gpuPercent") ? panel.number("gpuPercent", 0) + "%" : "—"
                fraction: panel.has("gpuPercent") ? panel.metrics.gpuPercent / 100 : -1
                hint: panel.metrics.gpuAsleep ? qsTr("Powered down to save energy; it wakes when a model needs it.") : ""
            }
            Meter {
                label: qsTr("Video memory")
                valueText: panel.metrics.gpuSharedMemory ? qsTr("Shared") : panel.used("vramUsedGb", "vramTotalGb", qsTr("GB"))
                hint: panel.metrics.gpuSharedMemory ? qsTr("This GPU uses system memory.") : ""
                fraction: panel.share("vramUsedGb", "vramTotalGb")
            }
            Meter {
                label: qsTr("Memory")
                valueText: panel.used("ramUsedGb", "ramTotalGb", qsTr("GB"))
                fraction: panel.share("ramUsedGb", "ramTotalGb")
            }
            Meter {
                label: qsTr("Processor")
                valueText: panel.has("cpuPercent") ? panel.number("cpuPercent", 0) + "%" : "—"
                fraction: panel.has("cpuPercent") ? panel.metrics.cpuPercent / 100 : -1
            }
            Meter {
                label: qsTr("Disk")
                valueText: panel.used("diskUsedGb", "diskTotalGb", qsTr("GB"))
                fraction: panel.share("diskUsedGb", "diskTotalGb")
            }
            Rectangle {
                Layout.fillWidth: true
                implicitHeight: facts.implicitHeight + 20
                radius: 14
                color: SentinelTheme.backgroundRaised
                border.width: 1
                border.color: SentinelTheme.separator
                GridLayout {
                    id: facts
                    anchors.fill: parent
                    anchors.margins: 10
                    columns: 2
                    columnSpacing: 10
                    rowSpacing: 5
                    Repeater {
                        model: [
                            [qsTr("GPU temperature"), panel.has("gpuTemperatureC") ? panel.number("gpuTemperatureC", 0) + " °C" : "—"],
                            [qsTr("CPU temperature"), panel.has("cpuTemperatureC") ? panel.number("cpuTemperatureC", 0) + " °C" : "—"],
                            [qsTr("Speed"), panel.has("tokensPerSecond") ? qsTr("%1 tokens/s").arg(panel.number("tokensPerSecond", 0)) : "—"],
                            [qsTr("Context"), panel.has("contextUsed") && panel.has("contextTotal") ? panel.metrics.contextUsed + " / " + panel.metrics.contextTotal : "—"],
                            [qsTr("Power"), !panel.has("onBattery") ? "—"
                                            : panel.metrics.onBattery ? (panel.has("batteryPercent") ? qsTr("Battery · %1%").arg(panel.number("batteryPercent", 0)) : qsTr("Battery"))
                                            : qsTr("Plugged in")],
                            [qsTr("Engine"), panel.has("engine") ? panel.metrics.engine : panel.viewModel.activeRuntimeProviderLabel || "—"]
                        ]
                        delegate: RowLayout {
                            required property var modelData
                            Layout.columnSpan: 2
                            Layout.fillWidth: true
                            Label { Layout.fillWidth: true; text: modelData[0]; color: SentinelTheme.textMuted; font.pixelSize: SentinelTheme.fontSmall }
                            Label { text: modelData[1]; color: SentinelTheme.textPrimary; font.pixelSize: SentinelTheme.fontSmall; font.weight: Font.DemiBold }
                        }
                    }
                }
            }
            Label {
                objectName: "resourcesUnavailableNote"
                visible: Object.keys(panel.metrics || {}).length === 0
                Layout.fillWidth: true
                text: qsTr("No measurements are available on this system.")
                color: SentinelTheme.textMuted
                font.pixelSize: SentinelTheme.fontTiny
                wrapMode: Text.WordWrap
            }
        }
    }
}
