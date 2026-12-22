// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/provider/protocols/openai_compatible/StreamedChatCollector.h"

#include <QJsonArray>
#include <QJsonDocument>

namespace sentinel::core::provider {

namespace {
constexpr qsizetype kMaxBytes = 8 * 1024 * 1024;
constexpr int kMaxCalls = 64;
} // namespace

void StreamedChatCollector::feed(const QByteArray& bytes) {
    if (failed_ || looping_)
        return;
    pending_ += bytes;
    if (pending_.size() + plain_.size() > kMaxBytes) {
        failed_ = true;
        return;
    }
    for (qsizetype end; (end = pending_.indexOf('\n')) >= 0;) {
        const auto line = pending_.left(end);
        pending_.remove(0, end + 1);
        if (line.startsWith("data:")) {
            streamed_ = true;
            event(line.mid(5).trimmed());
        } else if (!streamed_) {
            plain_ += line + '\n';
        }
    }
}

void StreamedChatCollector::event(const QByteArray& data) {
    if (data == "[DONE]") {
        ended_ = true;
        return;
    }
    const auto document = QJsonDocument::fromJson(data);
    if (!document.isObject() || document.object().contains(QStringLiteral("error"))) {
        failed_ = true;
        return;
    }
    const auto object = document.object();
    if (object.value(QStringLiteral("usage")).isObject())
        usage_ = object.value(QStringLiteral("usage")).toObject();
    const auto choices = object.value(QStringLiteral("choices")).toArray();
    if (choices.isEmpty())
        return;
    const auto choice = choices.first().toObject();
    if (choice.value(QStringLiteral("finish_reason")).isString())
        finish_ = choice.value(QStringLiteral("finish_reason")).toString();
    const auto delta = choice.value(QStringLiteral("delta")).toObject();
    const auto text = delta.value(QStringLiteral("content")).toString();
    const auto reasoning = delta.value(QStringLiteral("reasoning_content")).toString();
    text_ += text;
    reasoning_ += reasoning;
    looping_ = (!text.isEmpty() && textLoop_.append(text)) ||
               (!reasoning.isEmpty() && reasoningLoop_.append(reasoning));
    for (const auto& value : delta.value(QStringLiteral("tool_calls")).toArray()) {
        const auto part = value.toObject();
        const int index = part.value(QStringLiteral("index")).toInt(int(calls_.size()));
        if (index < 0 || index >= kMaxCalls) {
            failed_ = true;
            return;
        }
        while (calls_.size() <= index)
            calls_.append(Call{});
        auto& call = calls_[index];
        const auto function = part.value(QStringLiteral("function")).toObject();
        if (call.id.isEmpty())
            call.id = part.value(QStringLiteral("id")).toString();
        if (call.name.isEmpty())
            call.name = function.value(QStringLiteral("name")).toString();
        call.arguments += function.value(QStringLiteral("arguments")).toString();
    }
}

QJsonObject StreamedChatCollector::body() const {
    if (!streamed_)
        return QJsonDocument::fromJson(plain_ + pending_).object();
    if (failed_ || (!looping_ && !ended_ && finish_.isEmpty()))
        return {};
    QJsonObject message{{QStringLiteral("role"), QStringLiteral("assistant")},
                        {QStringLiteral("content"), text_}};
    if (!calls_.isEmpty() && !looping_) {
        QJsonArray calls;
        for (const auto& call : calls_)
            calls.append(QJsonObject{{QStringLiteral("id"), call.id},
                                     {QStringLiteral("type"), QStringLiteral("function")},
                                     {QStringLiteral("function"),
                                      QJsonObject{{QStringLiteral("name"), call.name},
                                                  {QStringLiteral("arguments"), call.arguments}}}});
        message.insert(QStringLiteral("tool_calls"), calls);
    }
    QJsonObject body{{QStringLiteral("choices"),
                      QJsonArray{QJsonObject{{QStringLiteral("index"), 0},
                                             {QStringLiteral("message"), message},
                                             {QStringLiteral("finish_reason"),
                                              looping_ ? QStringLiteral("length") : finish_}}}}};
    if (!usage_.isEmpty())
        body.insert(QStringLiteral("usage"), usage_);
    return body;
}

} // namespace sentinel::core::provider
