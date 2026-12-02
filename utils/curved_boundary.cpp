#include "curved_boundary.h"

#include <algorithm>
#include <cmath>
#include <sstream>
#include <string>

namespace room {
namespace {

constexpr double kPi = 3.14159265358979323846;

std::string findProp(const std::vector<Property> &props, const std::string &name)
{
    for (const Property &p : props) {
        if (p.name == name)
            return p.value;
    }
    return {};
}

void setProp(std::vector<Property> &props, const std::string &name, const std::string &value)
{
    for (Property &p : props) {
        if (p.name == name) {
            p.value = value;
            return;
        }
    }
    props.emplace_back(name, value);
}

std::string i64ToString(std::int64_t v)
{
    return std::to_string(v);
}

std::string doubleToString(double v)
{
    std::ostringstream oss;
    oss.precision(17);
    oss << v;
    return oss.str();
}

bool parseI64(const std::string &s, std::int64_t &out)
{
    if (s.empty())
        return false;
    try {
        size_t idx = 0;
        const long long v = std::stoll(s, &idx);
        if (idx != s.size())
            return false;
        out = static_cast<std::int64_t>(v);
        return true;
    } catch (...) {
        return false;
    }
}

bool parseDouble(const std::string &s, double &out)
{
    if (s.empty())
        return false;
    try {
        size_t idx = 0;
        const double v = std::stod(s, &idx);
        if (idx != s.size())
            return false;
        out = v;
        return true;
    } catch (...) {
        return false;
    }
}

std::uint32_t arcSegmentCount(double radius, double chordError, double sweepRadians)
{
    if (radius <= 0.0 || sweepRadians <= 0.0)
        return 1;
    const double e = std::max(chordError, 1e-9);
    // chord error ≈ r (1 - cos(θ/2)) ⇒ θ = 2 acos(1 - e/r)
    double ratio = 1.0 - e / radius;
    if (ratio < -1.0)
        ratio = -1.0;
    if (ratio > 1.0)
        ratio = 1.0;
    double theta = 2.0 * std::acos(ratio);
    if (!(theta > 1e-12))
        theta = sweepRadians;
    const double n = std::ceil(sweepRadians / theta);
    return static_cast<std::uint32_t>(std::max(1.0, n));
}

void appendArc(std::vector<Point> &pts,
               double cx,
               double cy,
               double radius,
               double startRad,
               double endRad,
               std::uint32_t segments,
               bool includeStart)
{
    if (segments == 0)
        segments = 1;
    for (std::uint32_t i = includeStart ? 0u : 1u; i <= segments; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(segments);
        const double a = startRad + (endRad - startRad) * t;
        const auto x = static_cast<std::int64_t>(std::llround(cx + radius * std::cos(a)));
        const auto y = static_cast<std::int64_t>(std::llround(cy + radius * std::sin(a)));
        if (!pts.empty() && pts.back().x == x && pts.back().y == y)
            continue;
        pts.emplace_back(x, y);
    }
}

} // namespace

std::optional<Shape> makeRoundedRectPolygon(const Box &box,
                                            std::int64_t radius,
                                            std::uint32_t layerId,
                                            double chordErrorDbu)
{
    if (box.empty())
        return std::nullopt;

    const std::int64_t width = box.urx - box.llx;
    const std::int64_t height = box.ury - box.lly;
    if (width <= 0 || height <= 0)
        return std::nullopt;

    std::int64_t r = radius;
    if (r < 0)
        r = 0;
    const std::int64_t maxR = std::min(width, height) / 2;
    if (r > maxR)
        r = maxR;

    double chord = chordErrorDbu;
    if (!(chord > 0.0))
        chord = 1.0;

    Shape::PolygonData poly;
    poly.layerId = layerId;

    if (r == 0) {
        poly.points = {
            {box.llx, box.lly},
            {box.urx, box.lly},
            {box.urx, box.ury},
            {box.llx, box.ury},
        };
    } else {
        const double rd = static_cast<double>(r);
        const std::uint32_t segs = arcSegmentCount(rd, chord, kPi / 2.0);
        // CCW: bottom edge → lower-right arc → right → upper-right → top → upper-left → left → lower-left
        const double x0 = static_cast<double>(box.llx);
        const double y0 = static_cast<double>(box.lly);
        const double x1 = static_cast<double>(box.urx);
        const double y1 = static_cast<double>(box.ury);

        poly.points.emplace_back(box.llx + r, box.lly);
        poly.points.emplace_back(box.urx - r, box.lly);
        appendArc(poly.points, x1 - rd, y0 + rd, rd, -kPi / 2.0, 0.0, segs, false);
        poly.points.emplace_back(box.urx, box.lly + r);
        poly.points.emplace_back(box.urx, box.ury - r);
        appendArc(poly.points, x1 - rd, y1 - rd, rd, 0.0, kPi / 2.0, segs, false);
        poly.points.emplace_back(box.urx - r, box.ury);
        poly.points.emplace_back(box.llx + r, box.ury);
        appendArc(poly.points, x0 + rd, y1 - rd, rd, kPi / 2.0, kPi, segs, false);
        poly.points.emplace_back(box.llx, box.ury - r);
        poly.points.emplace_back(box.llx, box.lly + r);
        appendArc(poly.points, x0 + rd, y0 + rd, rd, kPi, 3.0 * kPi / 2.0, segs, false);
    }

    // Drop accidental duplicate closing vertex if last == first.
    if (poly.points.size() >= 2 && poly.points.front().x == poly.points.back().x
        && poly.points.front().y == poly.points.back().y) {
        poly.points.pop_back();
    }

    Shape shape(poly);
    auto &props = shape.properties();
    setProp(props, "curve.kind", "rounded_rect");
    setProp(props, "curve.radius", i64ToString(r));
    setProp(props, "curve.chordError", doubleToString(chord));
    setProp(props, "curve.llx", i64ToString(box.llx));
    setProp(props, "curve.lly", i64ToString(box.lly));
    setProp(props, "curve.urx", i64ToString(box.urx));
    setProp(props, "curve.ury", i64ToString(box.ury));
    setProp(props, "curve.approx", "1");
    return shape;
}

bool hasExactCurvedBoundary(const Shape &shape)
{
    if (shape.type() != Shape::Type::Polygon)
        return false;
    return !findProp(shape.properties(), "curve.kind").empty();
}

std::optional<CurvedBoundaryInfo> parseCurvedBoundaryInfo(const Shape &shape)
{
    if (!hasExactCurvedBoundary(shape))
        return std::nullopt;

    CurvedBoundaryInfo info;
    info.kind = findProp(shape.properties(), "curve.kind");
    if (info.kind != "rounded_rect")
        return std::nullopt;

    if (!parseI64(findProp(shape.properties(), "curve.radius"), info.radius))
        return std::nullopt;
    if (!parseDouble(findProp(shape.properties(), "curve.chordError"), info.chordError))
        return std::nullopt;

    std::int64_t llx = 0, lly = 0, urx = 0, ury = 0;
    if (!parseI64(findProp(shape.properties(), "curve.llx"), llx)
        || !parseI64(findProp(shape.properties(), "curve.lly"), lly)
        || !parseI64(findProp(shape.properties(), "curve.urx"), urx)
        || !parseI64(findProp(shape.properties(), "curve.ury"), ury)) {
        return std::nullopt;
    }
    info.box = Box(llx, lly, urx, ury);
    return info;
}

Shape simplifiedPolygonForExport(const Shape &shape)
{
    if (shape.type() != Shape::Type::Polygon || shape.polygon() == nullptr)
        return shape;

    Shape::PolygonData poly = *shape.polygon();
    Shape out(poly);
    for (const Property &p : shape.properties()) {
        if (p.name.rfind("curve.", 0) == 0)
            continue;
        out.properties().push_back(p);
    }
    return out;
}

} // namespace room
