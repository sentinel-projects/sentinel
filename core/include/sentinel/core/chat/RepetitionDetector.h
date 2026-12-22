// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QString>

namespace sentinel::core {

// Notices a streamed answer that is stuck repeating itself, so it can stop long before the
// output limit. Deliberately slow to judge: the same block at least four times in a row and
// at least 600 characters of it. Rules and separators ("-----") never count.
class RepetitionDetector final {
public:
    static constexpr int kMinRepeats = 4;
    static constexpr int kMinRepeatedChars = 600;
    static constexpr int kMaxBlock = 800;

    // Adds streamed text; true once the answer is stuck.
    bool append(const QString& delta);
    // The answer with the repeated block kept once.
    QString trimmed() const;

private:
    static int repeatingBlock(const QString& text);
    QString text_;
    qsizetype checkedAt_ = 0;
    int block_ = 0;
};

} // namespace sentinel::core
