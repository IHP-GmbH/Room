#include "varint_codec.h"

#include <cstdint>

namespace room {
namespace {

std::uint64_t zigzagEncode(std::int64_t value)
{
    // Shifted as unsigned: shifting a negative signed value left is undefined before C++20.
    return (static_cast<std::uint64_t>(value) << 1) ^ static_cast<std::uint64_t>(value >> 63);
}

std::int64_t zigzagDecode(std::uint64_t value)
{
    return static_cast<std::int64_t>((value >> 1) ^ (~(value & 1) + 1));
}

void appendVarint(std::vector<std::uint8_t> &out, std::uint64_t value)
{
    while (value >= 0x80) {
        out.push_back(static_cast<std::uint8_t>((value & 0x7F) | 0x80));
        value >>= 7;
    }
    out.push_back(static_cast<std::uint8_t>(value));
}

bool readVarint(const std::uint8_t *data, std::size_t size, std::size_t &cursor, std::uint64_t &value)
{
    value = 0;
    unsigned shift = 0;
    while (cursor < size) {
        const std::uint8_t byte = data[cursor++];
        value |= static_cast<std::uint64_t>(byte & 0x7F) << shift;
        if ((byte & 0x80) == 0) {
            return true;
        }
        shift += 7;
        if (shift > 63) {
            return false;
        }
    }
    return false;
}

} // namespace

std::vector<std::uint8_t> encodeVarint64(const std::vector<std::int64_t> &values)
{
    std::vector<std::uint8_t> out;
    // Zigzag varints for layout coords are usually 1–3 bytes; 2× is a solid first guess.
    out.reserve(values.size() * 2);
    for (const std::int64_t value : values) {
        appendVarint(out, zigzagEncode(value));
    }
    return out;
}

std::vector<std::int64_t> decodeVarint64(const std::uint8_t *data, std::size_t size)
{
    std::vector<std::int64_t> out;
    // Lower bound: every value occupies at least one byte.
    out.reserve(size);
    std::size_t cursor = 0;
    while (cursor < size) {
        std::uint64_t encoded = 0;
        if (!readVarint(data, size, cursor, encoded)) {
            break;
        }
        out.push_back(zigzagDecode(encoded));
    }
    return out;
}

std::vector<std::uint8_t> encodeDeltaPacked(const std::vector<std::int64_t> &values)
{
    std::vector<std::int64_t> deltas;
    deltas.reserve(values.size());
    std::int64_t previous = 0;
    for (const std::int64_t value : values) {
        // Wraps instead of overflowing, so any two Int64 values (or UInt64 ids) round-trip.
        deltas.push_back(static_cast<std::int64_t>(static_cast<std::uint64_t>(value) - static_cast<std::uint64_t>(previous)));
        previous = value;
    }
    return encodeVarint64(deltas);
}

std::vector<std::int64_t> decodeDeltaPacked(const std::uint8_t *data, std::size_t size)
{
    const std::vector<std::int64_t> deltas = decodeVarint64(data, size);
    std::vector<std::int64_t> out;
    out.reserve(deltas.size());
    std::int64_t absolute = 0;
    for (const std::int64_t delta : deltas) {
        absolute = static_cast<std::int64_t>(static_cast<std::uint64_t>(absolute) + static_cast<std::uint64_t>(delta));
        out.push_back(absolute);
    }
    return out;
}

} // namespace room
