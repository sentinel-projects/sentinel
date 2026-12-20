// SPDX-FileCopyrightText: 2026 Sopwit <sopwith.osdev@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sentinel/core/model/GgufMetadata.h"

#include <QFile>
#include <QHash>

#include <cstring>

namespace sentinel::core {

namespace {

enum GgufType : quint32 {
    U8 = 0,
    I8 = 1,
    U16 = 2,
    I16 = 3,
    U32 = 4,
    I32 = 5,
    F32 = 6,
    Bool = 7,
    String = 8,
    Array = 9,
    U64 = 10,
    I64 = 11,
    F64 = 12,
};

// Limits that keep a corrupt or hostile header from making the reader allocate or seek
// without bound; real models stay far below them.
constexpr quint64 kMaxKeyValues = 1u << 16;
constexpr quint64 kMaxStringBytes = 1u << 20;
constexpr quint64 kMaxArrayItems = 1u << 24;

class Reader {
public:
    explicit Reader(QFile& file) : file_(file) {}
    bool ok() const {
        return ok_;
    }

    template <typename T> T scalar() {
        T value{};
        if (!ok_ || file_.read(reinterpret_cast<char*>(&value), sizeof(T)) != qint64(sizeof(T)))
            ok_ = false;
        return value; // GGUF is little-endian, as are all supported hosts.
    }
    QByteArray string() {
        const auto size = scalar<quint64>();
        if (!ok_ || size > kMaxStringBytes) {
            ok_ = false;
            return {};
        }
        auto bytes = file_.read(qint64(size));
        if (bytes.size() != qint64(size))
            ok_ = false;
        return bytes;
    }
    void skip(quint64 bytes) {
        if (!ok_ || !file_.seek(file_.pos() + qint64(bytes)) || file_.pos() > file_.size())
            ok_ = false;
    }
    // Reads an integer of any integral GGUF type; other types are skipped.
    std::optional<qint64> value(quint32 type) {
        switch (type) {
        case U8:
            return scalar<quint8>();
        case I8:
            return scalar<qint8>();
        case U16:
            return scalar<quint16>();
        case I16:
            return scalar<qint16>();
        case U32:
            return scalar<quint32>();
        case I32:
            return scalar<qint32>();
        case U64:
            return qint64(scalar<quint64>());
        case I64:
            return scalar<qint64>();
        default:
            skipValue(type);
            return std::nullopt;
        }
    }
    void skipValue(quint32 type) {
        switch (type) {
        case U8:
        case I8:
        case Bool:
            skip(1);
            break;
        case U16:
        case I16:
            skip(2);
            break;
        case U32:
        case I32:
        case F32:
            skip(4);
            break;
        case U64:
        case I64:
        case F64:
            skip(8);
            break;
        case String:
            skip(scalar<quint64>());
            break;
        case Array: {
            const auto itemType = scalar<quint32>();
            const auto count = scalar<quint64>();
            if (!ok_ || count > kMaxArrayItems || itemType == Array) {
                ok_ = false;
                return;
            }
            for (quint64 i = 0; i < count && ok_; ++i)
                skipValue(itemType);
            break;
        }
        default:
            ok_ = false;
        }
    }

private:
    QFile& file_;
    bool ok_ = true;
};

} // namespace

std::optional<qint64> GgufModelShape::kvCacheBytesPerToken() const {
    if (!blockCount || !headCountKv || *blockCount <= 0 || *headCountKv <= 0)
        return std::nullopt;
    std::optional<qint64> headDimension;
    if (embeddingLength && headCount && *headCount > 0)
        headDimension = *embeddingLength / *headCount;
    const auto keys = keyLength ? keyLength : headDimension;
    const auto values = valueLength ? valueLength : headDimension;
    if (!keys || !values || *keys <= 0 || *values <= 0)
        return std::nullopt;
    constexpr qint64 bytesPerF16 = 2;
    return *blockCount * *headCountKv * (*keys + *values) * bytesPerF16;
}

std::optional<GgufModelShape> readGgufModelShape(const QString& filePath) {
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly))
        return std::nullopt;
    Reader reader(file);
    char magic[4] = {};
    if (file.read(magic, 4) != 4 || std::memcmp(magic, "GGUF", 4) != 0)
        return std::nullopt;
    const auto version = reader.scalar<quint32>();
    if (version < 2 || version > 3)
        return std::nullopt;
    reader.scalar<quint64>(); // tensor count
    const auto keyValues = reader.scalar<quint64>();
    if (!reader.ok() || keyValues > kMaxKeyValues)
        return std::nullopt;

    QHash<QByteArray, qint64> integers;
    GgufModelShape shape;
    for (quint64 i = 0; i < keyValues && reader.ok(); ++i) {
        const auto key = reader.string();
        const auto type = reader.scalar<quint32>();
        if (!reader.ok())
            break;
        if (key == "general.architecture" && type == String) {
            shape.architecture = QString::fromUtf8(reader.string());
            continue;
        }
        if (const auto number = reader.value(type))
            integers.insert(key, *number);
    }
    if (!reader.ok() || shape.architecture.isEmpty())
        return std::nullopt;

    const auto prefix = shape.architecture.toUtf8() + '.';
    auto field = [&](const char* name) -> std::optional<qint64> {
        const auto key = prefix + name;
        if (!integers.contains(key))
            return std::nullopt;
        return integers.value(key);
    };
    shape.trainedContextLength = field("context_length");
    shape.blockCount = field("block_count");
    shape.headCount = field("attention.head_count");
    shape.headCountKv = field("attention.head_count_kv");
    if (!shape.headCountKv)
        shape.headCountKv = shape.headCount; // No grouped-query attention.
    shape.embeddingLength = field("embedding_length");
    shape.keyLength = field("attention.key_length");
    shape.valueLength = field("attention.value_length");
    return shape;
}

} // namespace sentinel::core
