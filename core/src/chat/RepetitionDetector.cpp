// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/chat/RepetitionDetector.h"

#include <QSet>
#include <QStringView>

namespace sentinel::core {

int RepetitionDetector::repeatingBlock(const QString& text) {
    const auto size = text.size();
    for (int block = 1; block <= kMaxBlock; ++block) {
        const qsizetype span =
            std::max<qsizetype>(kMinRepeatedChars, qsizetype(block) * kMinRepeats);
        if (span > size)
            break;
        // Periodic when every character equals the one a block earlier.
        const QStringView tail = QStringView(text).right(span);
        if (tail.mid(block) != tail.left(span - block))
            continue;
        QSet<QChar> letters;
        for (const auto character : tail.left(block))
            if (character.isLetter())
                letters.insert(character.toLower());
        // The smallest period decides: a longer one repeats the same characters.
        return letters.size() >= 2 ? block : 0;
    }
    return 0;
}

bool RepetitionDetector::append(const QString& delta) {
    if (block_ > 0)
        return true;
    text_ += delta;
    if (text_.size() < kMinRepeatedChars || text_.size() - checkedAt_ < 48)
        return false;
    checkedAt_ = text_.size();
    block_ = repeatingBlock(text_);
    return block_ > 0;
}

QString RepetitionDetector::trimmed() const {
    if (block_ <= 0)
        return text_;
    auto start = text_.size() - block_;
    while (start > 0 && text_.at(start - 1) == text_.at(start - 1 + block_))
        --start;
    return text_.left(start + block_).trimmed();
}

} // namespace sentinel::core
