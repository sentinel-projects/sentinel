// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/integration/IntegrationApi.h"

#include "sentinel/core/app/AppMetadata.h"
#include "sentinel/core/project/ProjectSpace.h"

#include <QFileInfo>

namespace sentinel::core {

IntegrationApi::IntegrationApi(Sources sources) : sources_(std::move(sources)) {}

QJsonObject IntegrationApi::status() const {
    const auto root = sources_.projectRoot ? sources_.projectRoot() : QString{};
    return {{"version", AppMetadata::version()},
            {"provider_id", sources_.providerId ? sources_.providerId() : QString{}},
            {"model_id", sources_.modelId ? sources_.modelId() : QString{}},
            {"live_voice", sources_.liveVoice && sources_.liveVoice()},
            {"busy", sources_.busy && sources_.busy()},
            // The folder name only: other applications do not need the user's paths.
            {"project", root.isEmpty() ? QString{} : QFileInfo(root).fileName()},
            {"project_memory", !root.isEmpty() && ProjectSpace::present(root)}};
}

IntegrationApi::NoteResult IntegrationApi::addProjectNote(const QString& text,
                                                          const QString& caller) const {
    const auto root = sources_.projectRoot ? sources_.projectRoot() : QString{};
    if (root.isEmpty() || !ProjectSpace::present(root))
        return {false, QStringLiteral("no-project")};
    const auto note = text.simplified();
    if (note.isEmpty())
        return {false, QStringLiteral("empty")};
    if (note.size() > kMaxNoteChars)
        return {false, QStringLiteral("too-long")};
    const auto source = caller.simplified().left(40);
    if (!ProjectSpace(root).appendNote(note,
                                       source.isEmpty() ? QStringLiteral("uygulama") : source))
        return {false, QStringLiteral("write-failed")};
    return {true, {}};
}

} // namespace sentinel::core
