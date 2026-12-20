// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef SENTINEL_CORE_MODEL_GGUFMETADATA_H
#define SENTINEL_CORE_MODEL_GGUFMETADATA_H

#include <QString>
#include <QtGlobal>

#include <optional>

namespace sentinel::core {

// The few header fields of a GGUF file that decide how large a context it can run with.
// Only the metadata section is read; tensor data is never touched.
struct GgufModelShape {
    QString architecture;
    std::optional<qint64> trainedContextLength;
    std::optional<qint64> blockCount;
    std::optional<qint64> headCount;
    std::optional<qint64> headCountKv;
    std::optional<qint64> embeddingLength;
    std::optional<qint64> keyLength;
    std::optional<qint64> valueLength;

    // Bytes of an f16 key/value cache per context token, when the header says enough.
    std::optional<qint64> kvCacheBytesPerToken() const;
};

// Reads the metadata of a GGUF v2/v3 file. Returns nothing for a file that is not GGUF,
// is truncated, or declares implausible sizes.
std::optional<GgufModelShape> readGgufModelShape(const QString& filePath);

} // namespace sentinel::core

#endif // SENTINEL_CORE_MODEL_GGUFMETADATA_H
