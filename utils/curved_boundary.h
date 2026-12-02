#pragma once

#include "shape.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace room {

/*! Exact curved-boundary metadata carried on a tessellated Polygon shape.
 *
 *  Dual representation (Keysight ADS-style):
 *  - Shape::Polygon points = linear approximation for GDS/OAS/standard layout tools
 *  - Properties under the curve.* namespace = exact description for ROOM-aware tools
 */
struct CurvedBoundaryInfo {
    std::string kind; // "rounded_rect"
    std::int64_t radius = 0;
    double chordError = 0.0;
    Box box; // original axis-aligned box before filleting
};

/*! Build a closed polygon approximating a rectangle with circular fillets at every corner.
 *
 *  Radius is clamped to min(width, height) / 2. Chord error controls arc sampling density
 *  (smaller → more vertices). Exact parameters are stored as shape properties so ROOM
 *  round-trips keep the curved intent while exporters can emit only the linear hull.
 *
 *  Returns nullopt when the box is empty/degenerate.
 */
std::optional<Shape> makeRoundedRectPolygon(const Box &box,
                                            std::int64_t radius,
                                            std::uint32_t layerId,
                                            double chordErrorDbu = 1.0);

/*! True when the shape carries curve.* exact-boundary metadata. */
bool hasExactCurvedBoundary(const Shape &shape);

/*! Parse curve.* properties written by makeRoundedRectPolygon. */
std::optional<CurvedBoundaryInfo> parseCurvedBoundaryInfo(const Shape &shape);

/*! Linear-only view for interoperability: drop curve.* props, keep tessellated hull. */
Shape simplifiedPolygonForExport(const Shape &shape);

} // namespace room
