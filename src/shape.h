#pragma once

#include "types.h"

#include <cstdint>
#include <vector>

namespace room {

/*!****************************************************************************************
 * \brief The Shape class is a tagged union of rect, polygon, path, and text geometry.
 *
 * Each shape belongs to a layer (layerId) and may carry string key/value properties.
 *****************************************************************************************/
class Shape {
public:
    enum class Type { Rect, Polygon, Path, Text, Arc };

    struct RectData {
        Box box;
        std::uint32_t layerId = 0;
        std::uint32_t columns = 0;
        std::uint32_t rows = 0;
        std::int64_t stepX = 0;
        std::int64_t stepY = 0;
        std::int64_t colY = 0;
        std::int64_t rowX = 0;
        std::vector<Point> copies;
    };
    struct PolygonData {
        std::vector<Point> points;
        std::uint32_t layerId = 0;
        std::uint32_t columns = 0;
        std::uint32_t rows = 0;
        std::int64_t stepX = 0;
        std::int64_t stepY = 0;
        std::int64_t colY = 0;
        std::int64_t rowX = 0;
        std::vector<Point> copies;
    };
    struct PathData {
        std::vector<Point> points;
        std::uint32_t width = 0;
        std::uint32_t layerId = 0;
        std::int32_t bgnExt = 0;
        std::int32_t endExt = 0;
        bool round = false;
        std::uint32_t columns = 0;
        std::uint32_t rows = 0;
        std::int64_t stepX = 0;
        std::int64_t stepY = 0;
        std::int64_t colY = 0;
        std::int64_t rowX = 0;
        std::vector<Point> copies;
    };
    struct TextData {
        Point position;
        std::string text;
        std::uint32_t layerId = 0;
        std::uint32_t height = 0;
        Orient orient = Orient::R0;
        double mag = 1.0;
        std::int8_t halign = -1; //!< KLayout HAlign; -1 = unset (NoHAlign)
        std::int8_t valign = -1; //!< KLayout VAlign; -1 = unset (NoVAlign)
        std::int8_t font = -1;   //!< KLayout Font; -1 = unset (NoFont)
    };
    struct ArcData {
        Point center;
        double radius = 0.0;
        double startAngle = 0.0;
        double endAngle = 0.0;
        std::uint32_t width = 0;
        std::uint32_t layerId = 0;
    };

    explicit Shape(RectData data);
    explicit Shape(PolygonData data);
    explicit Shape(PathData data);
    explicit Shape(TextData data);
    explicit Shape(ArcData data);

    Type                                                type() const { return m_type; }
    const RectData *                                    rect() const;
    const PolygonData *                                 polygon() const;
    const PathData *                                    path() const;
    const TextData *                                    text() const;
    const ArcData *                                     arc() const;

    std::vector<Property> &                             properties() { return m_properties; }
    const std::vector<Property> &                       properties() const { return m_properties; }

    /// Object id, unique per block across shapes, instances and nets; 0 = unassigned (object_ids.h).
    std::uint64_t                                       id() const { return m_id; }
    void                                                setId(std::uint64_t id) { m_id = id; }

private:
    Type                                                m_type;
    RectData                                            m_rect;
    PolygonData                                         m_polygon;
    PathData                                            m_path;
    TextData                                            m_text;
    ArcData                                             m_arc;
    std::vector<Property>                               m_properties;
    std::uint64_t                                       m_id = 0;
};

} // namespace room
