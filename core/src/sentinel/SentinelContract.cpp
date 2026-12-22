// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/sentinel/SentinelContract.h"

#include "sentinel/core/app/AppMetadata.h"
#include "sentinel/core/model/HardwareCapabilityService.h"

#include <QLocale>
#include <QSettings>
#include <QTimeZone>

namespace sentinel::core {

namespace {

QString modeLine(SentinelInteractionMode mode) {
    switch (mode) {
    case SentinelInteractionMode::Voice:
        return QStringLiteral(
            "Mode: spoken conversation. You are talking with the user by voice: you hear them "
            "through speech recognition (the transcript may contain recognition mistakes) and "
            "your answer is read aloud by a speech engine. Never say you are only chatting in "
            "text. Answer in one to three short spoken sentences, like in a conversation. No "
            "lists, headings, code, tables, links or emoji. If more detail would help, offer "
            "it in one sentence instead of giving it.");
    case SentinelInteractionMode::Agent:
        return QStringLiteral(
            "Mode: task. The user typed a request; you can work on their computer through the "
            "tools listed below.");
    case SentinelInteractionMode::Project:
        return QStringLiteral(
            "Mode: project. You are working inside the user's project folder through tools. "
            "The project's memory is its .sentinel/ folder; its summary is below. Follow the "
            "user's notes (.sentinel/Notlar.md: you may only add to the end, never remove). "
            "For a large codebase read .sentinel/harita.md before searching. Use project-record "
            "to keep the memory: a decision with its reason, the summary after you changed "
            "something, a note or todo the user asks you to keep.");
    case SentinelInteractionMode::TextChat:
        break;
    }
    return QStringLiteral(
        "Mode: written chat. The user types and reads your answers on screen. In this mode you "
        "have no tools: you cannot read files, run commands or browse, and you do not offer "
        "to. For work on files or the computer, tell the user to switch to agent mode.");
}

QString languageName(const QString& language) {
    if (language.trimmed().isEmpty())
        return {};
    const QLocale locale(language);
    if (locale.language() == QLocale::C)
        return language.trimmed().left(48);
    return QLocale::languageToString(locale.language());
}

} // namespace

int SentinelContract::estimateTokens(const QString& text) {
    return int((text.toUtf8().size() + 2) / 3);
}

QString SentinelContract::build(const SentinelContractInput& input, int tokenBudget) {
    // Fixed core: never dropped.
    QStringList core;
    const auto model = input.modelId.trimmed().left(128);
    core << QStringLiteral(
                "You are Sentinel, the user's private assistant in Ro-ASD, running on the user's "
                "own computer. Always introduce yourself as Sentinel and never by another name.")
         << (model.isEmpty()
                 ? QStringLiteral("A local language model generates your words; that is a "
                                  "technical detail, not your identity.")
                 : QStringLiteral("The language model behind you right now is \"%1\"; that is "
                                  "a technical detail, not your identity. Name it only when "
                                  "asked which model you run.")
                       .arg(model));
    const auto language = languageName(input.language);
    QString userLine;
    const auto name = input.userName.trimmed().left(80);
    if (!name.isEmpty())
        userLine = QStringLiteral("The user you are talking with is named %1 (that is the "
                                  "user's name, not yours; when asked \"what is my name\", "
                                  "answer that the user's name is %1). ")
                       .arg(name);
    else
        userLine = QStringLiteral("You do not know the user's name; if asked, say so. ");
    userLine += language.isEmpty()
                    ? QStringLiteral("Reply in the language the user writes or speaks in.")
                    : QStringLiteral("The user's language is %1: reply in it unless the user "
                                     "switches language.")
                          .arg(language);
    userLine += QStringLiteral(" Be accurate and concise; do not invent facts about the user.");
    core << userLine;
    if (input.now.isValid()) {
        const auto now = input.now;
        core << QStringLiteral("Current date and time: %1 (%2)%3. Answer date and time "
                               "questions from this, without tools.")
                    .arg(now.toString(QStringLiteral("yyyy-MM-dd HH:mm")),
                         QLocale(QLocale::English).dayName(now.date().dayOfWeek()),
                         input.timeZone.isEmpty()
                             ? QString{}
                             : QStringLiteral(", time zone %1").arg(input.timeZone));
    }
    core << modeLine(input.mode);

    // Optional sections, in the order they are dropped under a tight budget (first dropped
    // first): capability details, machine line, then the project summary is shortened.
    QString capabilities;
    if (!input.capabilities.isEmpty())
        capabilities = QStringLiteral("Tools open in this session:\n- ") +
                       input.capabilities.join(QStringLiteral("\n- "));
    QString machine;
    if (!input.machineSummary.trimmed().isEmpty())
        machine = QStringLiteral("This computer: %1").arg(input.machineSummary.trimmed().left(300));
    QString project;
    if (!input.projectSummary.trimmed().isEmpty())
        project = QStringLiteral("Project summary:\n") + input.projectSummary.trimmed();

    auto assemble = [&] {
        QStringList parts = core;
        for (const auto* part : {&project, &machine, &capabilities})
            if (!part->isEmpty())
                parts << *part;
        return parts.join(QStringLiteral("\n"));
    };
    auto text = assemble();
    if (tokenBudget <= 0 || estimateTokens(text) <= tokenBudget)
        return text;
    // Capability details go first: keep only the tool names.
    if (!input.capabilities.isEmpty()) {
        QStringList names;
        for (const auto& entry : input.capabilities)
            names << entry.section(QLatin1Char(':'), 0, 0).trimmed();
        capabilities =
            QStringLiteral("Tools open in this session: ") + names.join(QStringLiteral(", "));
        text = assemble();
        if (estimateTokens(text) <= tokenBudget)
            return text;
    }
    machine.clear();
    text = assemble();
    if (estimateTokens(text) <= tokenBudget)
        return text;
    if (!project.isEmpty()) {
        const int over = (estimateTokens(text) - tokenBudget) * 3;
        const int keep = int(project.size()) - over - 3;
        project = keep > 40 ? project.left(keep) + QStringLiteral("...") : QString{};
        text = assemble();
        if (estimateTokens(text) <= tokenBudget)
            return text;
    }
    capabilities.clear();
    project.clear();
    return assemble();
}

QString SentinelContract::machineSummary(const HardwareFacts& facts) {
    QStringList parts;
    if (!facts.operatingSystem.isEmpty() || !facts.cpuArchitecture.isEmpty())
        parts
            << QStringLiteral("%1 %2").arg(facts.operatingSystem, facts.cpuArchitecture).trimmed();
    if (facts.logicalCpuCount > 0)
        parts << QStringLiteral("%1 CPU threads").arg(facts.logicalCpuCount);
    if (facts.systemRamBytes)
        parts << QStringLiteral("%1 GB RAM")
                     .arg(double(*facts.systemRamBytes) / (1024.0 * 1024 * 1024), 0, 'f', 1);
    for (const auto& gpu : facts.gpus) {
        QString line = gpu.name.isEmpty() ? QStringLiteral("GPU") : gpu.name;
        if (gpu.reportedVramBytes)
            line += QStringLiteral(" (%1 GB)")
                        .arg(double(*gpu.reportedVramBytes) / (1024.0 * 1024 * 1024), 0, 'f', 1);
        if (!gpu.backend.isEmpty())
            line += QStringLiteral(" via %1").arg(gpu.backend);
        parts << line;
    }
    return parts.join(QStringLiteral(", "));
}

QString SentinelContract::storedUserName() {
    // Written by the desktop shell (QML Settings, category "Shell"); the daemon runs under a
    // different application name, so open the desktop's settings explicitly.
    QSettings settings(AppMetadata::organizationName(), AppMetadata::displayName());
    return settings.value(QStringLiteral("Shell/userName")).toString().trimmed();
}

SentinelContractInput SentinelContract::localDefaults() {
    SentinelContractInput input;
    input.userName = storedUserName();
    // The system locale is often English on Turkish desktops; the caller decides the
    // language from the user's own words instead (empty means "reply in their language").
    input.now = QDateTime::currentDateTime();
    input.timeZone = QString::fromUtf8(QTimeZone::systemTimeZoneId());
    return input;
}

} // namespace sentinel::core
