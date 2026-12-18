#pragma once

#include "shape.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace room {

/*! KLayout stores GDS text height in MAG (user units), not WIDTH. */
inline double gdsUserUnitsPerDbu(double dbuPerMicron)
{
    return dbuPerMicron > 0.0 ? 1.0 / dbuPerMicron : 0.001;
}

inline std::uint32_t klayoutMagToTextHeight(double magUser, double dbuPerMicron)
{
    if (magUser <= 0.0 || dbuPerMicron <= 0.0) {
        return 0;
    }
    const double height = magUser * dbuPerMicron;
    if (height >= static_cast<double>(std::numeric_limits<std::uint32_t>::max())) {
        return std::numeric_limits<std::uint32_t>::max();
    }
    return static_cast<std::uint32_t>(std::llround(height));
}

inline double textHeightToKlayoutMag(std::uint32_t height, double mag, double dbuPerMicron)
{
    const double scale = (mag == 0.0) ? 1.0 : mag;
    return static_cast<double>(height) * scale * gdsUserUnitsPerDbu(dbuPerMicron);
}

inline void applyGdsTextSize(Shape::TextData &text,
                             std::uint32_t width,
                             bool hasWidth,
                             double mag,
                             bool hasMag,
                             double dbuPerMicron)
{
    if (hasWidth && width > 0) {
        text.height = width;
        if (hasMag) {
            const double sizeUser = static_cast<double>(width) * gdsUserUnitsPerDbu(dbuPerMicron);
            if (std::fabs(mag - sizeUser) <= 1e-6 * std::max(1.0, std::fabs(sizeUser))) {
                // Same file written for KLayout: MAG repeats the WIDTH height.
                text.mag = 1.0;
            } else {
                text.mag = mag == 0.0 ? 1.0 : mag;
            }
        } else {
            text.mag = 1.0;
        }
        return;
    }
    if (hasMag && mag != 0.0) {
        text.height = klayoutMagToTextHeight(mag, dbuPerMicron);
        text.mag = 1.0;
        return;
    }
    text.height = hasWidth ? width : 0;
    text.mag = 1.0;
}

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
