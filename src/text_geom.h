#pragma once

#include "shape.h"

#include <cstdint>

namespace room {

inline std::uint8_t orientByte(Orient o)
{
    return static_cast<std::uint8_t>(o);
}

inline Orient orientFromByte(std::uint8_t value)
{
    return value <= 7 ? static_cast<Orient>(value) : Orient::R0;
}

/*! GDS PRESENTATION: bits 0-1 horizontal, 2-3 vertical, 4-5 font.
 *  Values match KLayout: HAlignLeft/Center/Right = 0/1/2, VAlignTop/Center/Bottom = 0/1/2. */
inline void applyGdsTextPresentation(Shape::TextData &text, std::uint16_t presentation)
{
    text.halign = static_cast<std::int8_t>(presentation & 0x3);
    text.valign = static_cast<std::int8_t>((presentation >> 2) & 0x3);
    text.font = static_cast<std::int8_t>((presentation >> 4) & 0x3);
}

inline std::uint16_t gdsTextPresentation(const Shape::TextData &text)
{
    std::uint16_t presentation = 0;
    if (text.halign >= 0) {
        presentation = static_cast<std::uint16_t>(presentation | (text.halign & 0x3));
    }
    if (text.valign >= 0) {
        presentation = static_cast<std::uint16_t>(presentation | ((text.valign & 0x3) << 2));
    }
    if (text.font >= 0) {
        presentation = static_cast<std::uint16_t>(presentation | ((text.font & 0x3) << 4));
    }
    return presentation;
}

} // namespace room
