// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import Sentinel.Desktop

Item {
    id: dashboardPage
    signal voiceSettingsRequested()
    required property var viewModel
    function focusComposer() { homeChatSurface.focusComposer() }
    function restoreDraft(text) { homeChatSurface.restoreDraft(text) }
    HomeChatSurface {
        id: homeChatSurface
        objectName: "dashboardChatSurface"
        anchors.fill: parent
        viewModel: dashboardPage.viewModel
        keepConversationSidebar: true
        showModelSelectors: false
        showModeSwitch: false
        onVoiceSettingsRequested: dashboardPage.voiceSettingsRequested()
    }
}
