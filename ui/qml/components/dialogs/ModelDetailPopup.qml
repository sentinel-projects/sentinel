// SPDX-License-Identifier: GPL-3.0-or-later
pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import Sentinel.Desktop
SentinelOverlayModal {
    id: root
    required property var modelInfo
    property bool installed: false
    property bool activePull: false
    property real pullProgress: 0
    property string pullStatus: ""
    property string pullError: ""
    signal downloadRequested(string modelId)
    signal cancelRequested()
    signal ggufSearchRequested(string query)
    preferredWidth: 760
    preferredHeight: 680
    // The download destination is independent of the active chat provider.
    property int downloadTarget: 1
    property var catalogVariants: []
    property string lastRepository: ""
    property string lastOllamaId: ""
    property bool metadataLoading: false
    // #22: the source published no SHA-256/size for this Hugging Face file, so the download
    // cannot be verified. It needs an explicit confirmation step; Cancel is the default.
    readonly property bool unverifiedArtifact: !!modelInfo && modelInfo.verified === false
        && (downloadTarget === 3 || (downloadTarget === 1 && gguf && !modelInfo.installed))
    property bool confirmingUnverified: false
    onUnverifiedArtifactChanged: if (!unverifiedArtifact) confirmingUnverified = false
    onDownloadTargetChanged: confirmingUnverified = false
    function requestMetadata() {
        if (canPull && modelInfo.ollamaId !== lastOllamaId) { lastOllamaId = modelInfo.ollamaId; ollamaModelDetailFetcher.fetchDetails(modelInfo.ollamaId.split(':')[0]) }
        if (modelInfo && modelInfo.repositoryId && modelInfo.repositoryId !== lastRepository) {
            lastRepository = modelInfo.repositoryId; metadataLoading = true; ggufLibraryFetcher.fetchDetails(modelInfo.repositoryId)
        }
    }
    readonly property bool runtimeModel: !!(modelInfo && modelInfo.category === "Runtime")
    readonly property bool chatModel: !!(modelInfo && !modelInfo.cloudOnly && ["LLM", "Think", "Vision", "Embedding"].indexOf(modelInfo.category) >= 0)
    readonly property bool targetAvailable: runtimeModel ? !!modelInfo.externalUrl : downloadTarget === 0 ? canPull
        : downloadTarget === 1 ? (gguf ? modelInfo.chatCompatible !== false && modelInfo.category === "LLM" && (modelInfo.installed || modelInfo.downloadable) : chatModel)
        : downloadTarget === 3 ? !!(modelInfo && modelInfo.artifactDownloadable) : chatModel
    readonly property string targetExplanation: runtimeModel ? root.info("integration") : downloadTarget === 3 ? qsTr("Download the selected artifact from its pinned Hugging Face revision. Formats other than GGUF require their own compatible engine; downloading a file does not install that engine.") : modelInfo && modelInfo.cloudOnly
        ? qsTr("This catalog entry is cloud-only. No local download is available; use the model source for cloud availability.")
        : downloadTarget === 0
        ? (canPull ? qsTr("Download the selected variant into Ollama, regardless of your chat provider.") : qsTr("No verified Ollama variant is available for this model."))
        : downloadTarget === 1
          ? (gguf ? (modelInfo.chatCompatible !== false && modelInfo.category === "LLM" ? qsTr("Download or select this GGUF model for llama.cpp.") : qsTr("This GGUF file requires runtime capabilities that Sentinel chat does not currently support. Review its Hugging Face files and requirements.")) : chatModel ? qsTr("Find compatible GGUF files, then choose a quantization to download for llama.cpp.") : qsTr("This model requires a different runtime; no compatible llama.cpp download is available."))
          : (chatModel ? (managerRepository.length > 0 ? qsTr("Open this model in LM Studio's download screen. LM Studio manages the download.") : qsTr("Open the model catalog page to review available LM Studio downloads.")) : qsTr("This model requires a different runtime; it is not supported by LM Studio chat inference."))
    readonly property string targetError: downloadTarget === 0
        ? (pullError || ollamaModelDetailFetcher.errorText || ollamaPuller.errorText)
        : downloadTarget === 1 ? ggufLibraryFetcher.errorText : ""
    readonly property string targetAction: runtimeModel ? qsTr("Open runtime setup ↗") : downloadTarget === 0 ? qsTr("Download with Ollama")
        : downloadTarget === 1 ? (gguf ? (modelInfo.installed ? qsTr("Use with llama.cpp") : qsTr("Download for llama.cpp")) : qsTr("Choose GGUF for llama.cpp"))
        : downloadTarget === 3 ? qsTr("Download selected file") : (managerRepository.length > 0 ? qsTr("Open LM Studio downloads ↗") : qsTr("Open LM Studio catalog ↗"))
    property var selectedTagObj: null
    readonly property string effectiveOllamaId: selectedTagObj ? selectedTagObj.fullTag : (modelInfo && modelInfo.ollamaId ? modelInfo.ollamaId : "")
    readonly property bool gguf: !!(modelInfo && modelInfo.gguf)
    readonly property bool canPull: !!(modelInfo && modelInfo.ollamaId && modelInfo.provider !== "LM Studio")
    readonly property string managerRepository: modelInfo && modelInfo.repositoryId ? modelInfo.repositoryId
        : modelInfo && modelInfo.externalUrl && modelInfo.externalUrl.indexOf("https://huggingface.co/") === 0
          ? modelInfo.externalUrl.substring(23).split('/').slice(0, 2).join('/') : ""
    readonly property string managerUrl: managerRepository.length > 0
        ? "lmstudio://open_from_hf?model=" + encodeURIComponent(managerRepository) : modelInfo && modelInfo.externalUrl && modelInfo.externalUrl.indexOf("https://lmstudio.ai/models/") === 0 ? modelInfo.externalUrl : "lmstudio://"
    function info(key) { return modelInfo && (modelInfo[key] !== undefined && modelInfo[key] !== null && modelInfo[key] !== "") ? String(modelInfo[key]) : qsTr("Not reported") }
    onModelInfoChanged: {
        if (opened) requestMetadata()
    }
    onOpened: {
        lastRepository = ""; lastOllamaId = ""; selectedTagObj = null; confirmingUnverified = false
        downloadTarget = gguf || chatModel ? 1 : modelInfo && modelInfo.artifactDownloadable ? 3 : canPull ? 0 : managerRepository.length > 0 ? 3 : 2
        requestMetadata()
    }
    Connections {
        target: ggufLibraryFetcher
        function onChanged() {
            if (!root.opened || !root.modelInfo || !root.modelInfo.repositoryId) return
            if (!ggufLibraryFetcher.fetching) root.metadataLoading = false
            var entries = ggufLibraryFetcher.models
            var variants = []
            for (var i = 0; i < entries.length; i++) {
                var entry = entries[i]
                if (entry.repositoryId !== root.modelInfo.repositoryId) continue
                if (entry.filename) variants.push(Object.assign({}, entry, {variantLabel: entry.filename}))
                if (entry.id === root.modelInfo.id || (!root.modelInfo.filename && !entry.filename)) {
                    var merged = Object.assign({}, root.modelInfo)
                    Object.keys(entry).forEach(function(key) { if (entry[key] !== undefined && entry[key] !== "" && entry[key] !== null) merged[key] = entry[key] })
                    if (JSON.stringify(merged) !== JSON.stringify(root.modelInfo)) root.modelInfo = merged
                } else if (!root.gguf && root.canPull) {
                    var details = Object.assign({}, root.modelInfo)
                    ;["context", "license", "architecture", "modelCard", "input", "bestFor", "lastUpdated", "revision"].forEach(function(key) { if (entry[key] !== undefined && entry[key] !== "" && entry[key] !== null) details[key] = entry[key] })
                    if (JSON.stringify(details) !== JSON.stringify(root.modelInfo)) root.modelInfo = details
                }
            }
            if (variants.length > 0 && !root.canPull) root.catalogVariants = variants
        }
    }
    onClosed: ollamaModelDetailFetcher.cancel()
    contentItem: ColumnLayout {
        anchors.fill: parent
        anchors.margins: SentinelTheme.spaceLg
        spacing: SentinelTheme.spaceMd
        RowLayout {
            Layout.fillWidth: true
            Label { Layout.fillWidth: true; text: root.info("name"); font.pixelSize: 22; font.bold: true; color: SentinelTheme.textPrimary; wrapMode: Text.WordWrap }
            SentinelButton { text: "×"; Accessible.name: qsTr("Close model details"); onClicked: root.close() }
        }
        Label { Layout.fillWidth: true; text: qsTr("Publisher: %1 • Type: %2").arg(root.info("provider")).arg(root.info("category")); color: SentinelTheme.textMuted; wrapMode: Text.WordWrap }
        SentinelComboBox {
            Layout.fillWidth: true
            visible: root.catalogVariants.length > 1 || (root.catalogVariants.length > 0 && root.modelInfo && !root.modelInfo.filename && !root.canPull)
            model: root.catalogVariants
            textRole: "variantLabel"
            Accessible.name: qsTr("Model file or version")
            onActivated: function(index) {
                root.modelInfo = root.catalogVariants[index]
                root.selectedTagObj = null
                root.downloadTarget = root.gguf ? 1 : root.modelInfo.artifactDownloadable ? 3 : 1
            }
        }
        BusyIndicator { running: root.metadataLoading; visible: running; Layout.alignment: Qt.AlignHCenter }
        ScrollView {
            id: detailsScroll
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            contentWidth: availableWidth
            ColumnLayout {
                width: detailsScroll.availableWidth
                spacing: SentinelTheme.spaceMd
                Label { Layout.fillWidth: true; text: root.info("description"); color: SentinelTheme.textPrimary; wrapMode: Text.WordWrap; textFormat: Text.PlainText }
                Label { Layout.fillWidth: true; text: qsTr("Best for: %1").arg(root.info("bestFor")); color: SentinelTheme.textMuted; wrapMode: Text.WordWrap }
                GridLayout {
                    Layout.fillWidth: true
                    columns: root.width < 520 ? 1 : 2
                    columnSpacing: SentinelTheme.spaceLg
                    rowSpacing: SentinelTheme.spaceSm
                    Repeater {
                        model: root.runtimeModel ? [
                            {label: qsTr("Supported platforms"), value: root.info("platforms")},
                            {label: qsTr("Model formats"), value: root.info("modelFormats")},
                            {label: qsTr("Sentinel integration"), value: root.info("integration")},
                            {label: qsTr("Source checked"), value: root.info("validatedAt")}
                        ] : [
                            {label: qsTr("Context window"), value: root.info("context")},
                            {label: qsTr("Input"), value: root.info("input")},
                            {label: qsTr("Format"), value: root.info("format")},
                            {label: qsTr("Quantization"), value: root.selectedTagObj ? root.selectedTagObj.tag : root.info("quantization")},
                            {label: qsTr("Download size"), value: root.selectedTagObj ? root.selectedTagObj.size : root.metadataLoading && (!root.modelInfo.size || root.modelInfo.size === "—") ? qsTr("Retrieving exact file size…") : root.info("size")},
                            {label: qsTr("License"), value: root.info("license")},
                            {label: qsTr("Architecture"), value: root.info("architecture")},
                            {label: qsTr("Source task"), value: root.info("pipelineTask")},
                            {label: qsTr("Last updated"), value: root.info("lastUpdated")},
                            {label: qsTr("Source downloads"), value: root.info("downloads")},
                            {label: qsTr("Source likes"), value: root.info("likes")},
                            {label: qsTr("Revision"), value: root.info("revision")},
                            {label: qsTr("Repository"), value: root.info("repositoryId")},
                            {label: qsTr("Artifact"), value: root.info("filename")},
                            {label: qsTr("Local file"), value: root.info("localFile")},
                            {label: qsTr("Tags / capabilities"), value: root.modelInfo && root.modelInfo.tags && root.modelInfo.tags.length > 0 ? root.modelInfo.tags.join(", ") : qsTr("Not reported")}
                        ]
                        delegate: ColumnLayout {
                            required property var modelData
                            Layout.fillWidth: true
                            Label { text: parent.modelData.label; color: SentinelTheme.textMuted; font.pixelSize: SentinelTheme.fontTiny }
                            Label { Layout.fillWidth: true; text: parent.modelData.value; color: SentinelTheme.textPrimary; wrapMode: Text.WrapAnywhere; textFormat: Text.PlainText }
                        }
                    }
                }
                Label { Layout.fillWidth: true; visible: !!(root.modelInfo && root.modelInfo.modelCard); text: root.modelInfo ? root.modelInfo.modelCard || "" : ""; textFormat: Text.PlainText; color: SentinelTheme.textPrimary; wrapMode: Text.WordWrap }
                Label { Layout.fillWidth: true; visible: !!(root.modelInfo && root.modelInfo.runtimeNote); text: root.info("runtimeNote"); color: SentinelTheme.textMuted; wrapMode: Text.WordWrap }
                BusyIndicator { running: root.downloadTarget === 0 && ollamaModelDetailFetcher.fetching; visible: running; Layout.alignment: Qt.AlignHCenter }
                SentinelComboBox {
                    Layout.fillWidth: true
                    visible: root.downloadTarget === 0 && root.canPull && ollamaModelDetailFetcher.tags.length > 0
                    model: ollamaModelDetailFetcher.tags
                    textRole: "fullTag"
                    Accessible.name: qsTr("Model variant and quantization")
                    onModelChanged: {
                        if (!model || model.length === 0) { root.selectedTagObj = null; return }
                        var requested = root.modelInfo && root.modelInfo.ollamaId ? root.modelInfo.ollamaId : ""
                        if (requested.indexOf(':') < 0) requested += ":latest"
                        var chosen = 0
                        for (var i = 0; i < model.length; i++) if (model[i].fullTag === requested) { chosen = i; break }
                        currentIndex = chosen
                        root.selectedTagObj = model[chosen]
                    }
                    onActivated: root.selectedTagObj = model[currentIndex]
                }
                Label {
                    Layout.fillWidth: true
                    text: ollamaModelDetailFetcher.readme
                    visible: root.downloadTarget === 0 && root.canPull && text.length > 0
                    textFormat: Text.PlainText
                    wrapMode: Text.WordWrap
                    color: SentinelTheme.textPrimary
                }
                Label {
                    Layout.fillWidth: true
                    visible: root.targetError.length > 0
                    text: root.targetError
                    wrapMode: Text.WordWrap
                    color: SentinelTheme.warning
                }
            }
        }
        Label { Layout.fillWidth: true; visible: root.activePull || ggufLibraryFetcher.pulling; text: root.activePull ? root.pullStatus : ggufLibraryFetcher.statusText; color: SentinelTheme.textMuted; wrapMode: Text.WordWrap }
        ProgressBar { Layout.fillWidth: true; visible: root.activePull || ggufLibraryFetcher.pulling; value: root.activePull ? root.pullProgress : ggufLibraryFetcher.progress }
        Label { visible: !root.runtimeModel; text: qsTr("Download destination"); color: SentinelTheme.textPrimary; font.bold: true }
        SentinelComboBox {
            id: destinationSelector
            visible: !root.runtimeModel
            Layout.fillWidth: true
            model: ["Ollama", "llama.cpp", "LM Studio", "Hugging Face files"]
            currentIndex: root.downloadTarget
            Accessible.name: qsTr("Download destination")
            onActivated: root.downloadTarget = currentIndex
        }
        Label {
            Layout.fillWidth: true
            text: root.targetExplanation
            color: root.targetAvailable ? SentinelTheme.textMuted : SentinelTheme.warning
            wrapMode: Text.WordWrap
        }
        // SEN-RT-001: whether this model fits this computer, from reported hardware facts.
        Label {
            objectName: "modelFitSummary"
            Layout.fillWidth: true
            visible: !!root.modelInfo && !!root.modelInfo.fit && root.modelInfo.fit !== "unknown"
            text: {
                if (!root.modelInfo) return ""
                var verdict = root.modelInfo.fit === "compatible" ? qsTr("Fits this computer")
                    : root.modelInfo.fit === "likely-compatible" ? qsTr("Likely fits this computer")
                    : root.modelInfo.fit === "resource-constrained" ? qsTr("Tight fit for this computer")
                    : root.modelInfo.fit === "incompatible" ? qsTr("Does not fit this computer") : ""
                return root.modelInfo.fitSummary ? verdict + ": " + root.modelInfo.fitSummary : verdict
            }
            color: root.modelInfo && root.modelInfo.fit === "compatible" ? SentinelTheme.success
                : root.modelInfo && root.modelInfo.fit === "likely-compatible" ? SentinelTheme.textMuted
                : SentinelTheme.warning
            wrapMode: Text.WordWrap
        }
        Label {
            objectName: "modelUnverifiedWarning"
            Layout.fillWidth: true
            visible: root.unverifiedArtifact
            text: qsTr("Unverified file: the source did not publish a checksum and size for it, so Sentinel cannot check that the download is complete and unmodified. It is downloaded only if you confirm.")
            color: SentinelTheme.warning
            wrapMode: Text.WordWrap
        }
        Flow {
            objectName: "modelUnverifiedConfirmation"
            Layout.fillWidth: true
            visible: root.confirmingUnverified
            spacing: SentinelTheme.spaceSm
            Accessible.role: Accessible.AlertMessage
            Accessible.name: qsTr("Confirm unverified download")
            SentinelButton {
                id: unverifiedCancel
                objectName: "modelUnverifiedCancel"
                text: qsTr("Cancel")
                onClicked: root.confirmingUnverified = false
            }
            SentinelButton {
                objectName: "modelUnverifiedConfirm"
                text: qsTr("Download unverified file")
                onClicked: {
                    root.confirmingUnverified = false
                    if (root.downloadTarget === 3) ggufLibraryFetcher.downloadFileUnverified(root.modelInfo.id)
                    else ggufLibraryFetcher.downloadUnverified(root.modelInfo.id)
                }
            }
        }
        Flow {
            Layout.fillWidth: true
            spacing: SentinelTheme.spaceSm
            SentinelButton {
                objectName: "modelDownloadAction"
                text: root.targetAction
                enabled: root.targetAvailable && !root.metadataLoading && !ollamaPuller.pulling && !ggufLibraryFetcher.pulling && !root.confirmingUnverified
                onClicked: {
                    if (root.unverifiedArtifact) {
                        root.confirmingUnverified = true
                        unverifiedCancel.forceActiveFocus()
                        return
                    }
                    if (root.runtimeModel) Qt.openUrlExternally(root.modelInfo.documentationUrl || root.modelInfo.externalUrl)
                    else if (root.downloadTarget === 0) root.downloadRequested(root.effectiveOllamaId)
                    else if (root.downloadTarget === 3) ggufLibraryFetcher.downloadFile(root.modelInfo.id)
                    else if (root.downloadTarget === 2) Qt.openUrlExternally(root.managerUrl)
                    else if (!root.gguf) {
                        root.ggufSearchRequested(root.managerRepository ? root.managerRepository.split('/').pop() : (root.modelInfo.ollamaId || root.modelInfo.name).split(':')[0])
                        root.close()
                    } else if (root.modelInfo.installed) {
                        ggufLibraryFetcher.select(root.modelInfo.id)
                        root.close()
                    } else ggufLibraryFetcher.download(root.modelInfo.id)
                }
            }
            SentinelButton { visible: !root.runtimeModel && root.modelInfo && !!root.modelInfo.externalUrl; text: qsTr("Model source ↗"); onClicked: Qt.openUrlExternally(root.modelInfo.externalUrl) }
            SentinelButton { visible: root.activePull || ggufLibraryFetcher.pulling; text: qsTr("Cancel download"); onClicked: { if (ggufLibraryFetcher.pulling) ggufLibraryFetcher.cancel(); else root.cancelRequested() } }
        }
    }
}
