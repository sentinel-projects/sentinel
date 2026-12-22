// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "sentinel/core/chat/RepetitionDetector.h"

#include <QByteArray>
#include <QJsonObject>
#include <QList>

namespace sentinel::core::provider {

// Reads a streamed chat completion (server-sent events) back into the body the same request
// would have returned without streaming, tool calls included. Streaming is only a means here:
// it lets a reply that keeps repeating itself be stopped early instead of at the output limit.
class StreamedChatCollector final {
public:
    void feed(const QByteArray& bytes);
    // The text or the reasoning is stuck; body() then reports finish_reason "length".
    bool looping() const {
        return looping_;
    }
    // Empty when neither events nor a plain JSON body arrived, or the stream broke off
    // before its end: a partial tool call is never returned as a whole one.
    QJsonObject body() const;

private:
    struct Call {
        QString id;
        QString name;
        QString arguments;
    };
    void event(const QByteArray& data);

    QByteArray pending_;
    QByteArray plain_; // a server that ignored "stream" and answered with one JSON object
    bool streamed_ = false;
    bool ended_ = false;
    bool failed_ = false;
    bool looping_ = false;
    QString text_;
    QString reasoning_;
    QString finish_;
    QList<Call> calls_;
    QJsonObject usage_;
    RepetitionDetector textLoop_;
    RepetitionDetector reasoningLoop_;
};

} // namespace sentinel::core::provider
