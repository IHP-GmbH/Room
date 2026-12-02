#include "curved_boundary.h"
#include "database.h"
#include "enums.h"
#include "gds_exporter.h"
#include "gds_importer.h"

#include <cmath>
#include <iostream>
#include <string>

#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#endif

namespace {

void ensureDirectory(const std::string &dirPath)
{
#ifdef _WIN32
    _mkdir(dirPath.c_str());
#else
    mkdir(dirPath.c_str(), 0755);
#endif
}

bool pointInExpandedBox(const room::Point &p, const room::Box &box, std::int64_t slack)
{
    return p.x >= box.llx - slack && p.x <= box.urx + slack && p.y >= box.lly - slack
        && p.y <= box.ury + slack;
}

double maxCornerChordError(const room::Shape &shape, const room::CurvedBoundaryInfo &info)
{
    // For each fillet center, measure max radial deviation of nearby polygon points.
    const double r = static_cast<double>(info.radius);
    if (r <= 0.0)
        return 0.0;

    const room::Point centers[4] = {
        {info.box.urx - info.radius, info.box.lly + info.radius},
        {info.box.urx - info.radius, info.box.ury - info.radius},
        {info.box.llx + info.radius, info.box.ury - info.radius},
        {info.box.llx + info.radius, info.box.lly + info.radius},
    };

    double worst = 0.0;
    const auto *poly = shape.polygon();
    if (poly == nullptr)
        return 1e9;
    for (const room::Point &pt : poly->points) {
        for (const room::Point &c : centers) {
            const double dx = static_cast<double>(pt.x - c.x);
            const double dy = static_cast<double>(pt.y - c.y);
            const double dist = std::sqrt(dx * dx + dy * dy);
            // Only consider points near the arc (within 1.5 r of a corner center).
            if (dist > r * 1.5 || dist < r * 0.5)
                continue;
            worst = std::max(worst, std::abs(dist - r));
        }
    }
    return worst;
}

} // namespace

int main(int argc, char *argv[])
{
    const std::string outDir = argc > 1 ? argv[1] : std::string("build/tests");
    ensureDirectory(outDir);

    const room::Box box(0, 0, 10000, 4000);
    const std::int64_t radius = 500;
    const double chordError = 2.0;

    auto shaped = room::makeRoundedRectPolygon(box, radius, /*layerId=*/0, chordError);
    if (!shaped) {
        std::cerr << "makeRoundedRectPolygon failed\n";
        return 1;
    }
    room::Shape shape = *shaped;

    if (shape.type() != room::Shape::Type::Polygon || shape.polygon() == nullptr) {
        std::cerr << "expected polygon shape\n";
        return 2;
    }
    if (shape.polygon()->points.size() <= 4) {
        std::cerr << "expected tessellated corners, got " << shape.polygon()->points.size()
                  << " points\n";
        return 3;
    }
    if (!room::hasExactCurvedBoundary(shape)) {
        std::cerr << "missing curve.* properties\n";
        return 4;
    }

    auto info = room::parseCurvedBoundaryInfo(shape);
    if (!info || info->kind != "rounded_rect" || info->radius != radius) {
        std::cerr << "parseCurvedBoundaryInfo mismatch\n";
        return 5;
    }
    if (std::abs(info->chordError - chordError) > 1e-9) {
        std::cerr << "chordError mismatch\n";
        return 6;
    }

    for (const room::Point &p : shape.polygon()->points) {
        if (!pointInExpandedBox(p, box, 1)) {
            std::cerr << "point outside box: " << p.x << "," << p.y << "\n";
            return 7;
        }
    }

    const double radialErr = maxCornerChordError(shape, *info);
    // Allow a few DBU for integer rounding on top of requested chord error.
    if (radialErr > chordError + 3.0) {
        std::cerr << "radial error too large: " << radialErr << " (budget " << chordError << ")\n";
        return 8;
    }

    // Sharp rectangle still gets curve metadata with radius 0 and 4 points.
    auto sharp = room::makeRoundedRectPolygon(box, 0, 0, chordError);
    if (!sharp || sharp->polygon()->points.size() != 4) {
        std::cerr << "zero-radius rounded rect should be 4-gon\n";
        return 9;
    }

    // ROOM round-trip keeps exact + approx.
    const std::string roomPath = outDir + "/curved_boundary_unit.layout.room";
    {
        room::Database db;
        db.setGenerator("curved_boundary_unit");
        room::Cell &cell = db.lib().getOrCreateCell("rounded_pad");
        room::CellContent &layout = cell.getOrCreateContent(room::ViewType::Layout, 1000.0);
        layout.layers().push_back(room::LayerSpec(1, 0, "metal1"));
        layout.block().shapes().push_back(shape);
        layout.block().recomputeBBox();
        db.saveToFile(roomPath, room::ViewType::Layout);
    }

    const room::Database loaded = room::Database::loadFromFile(roomPath);
    const room::Cell *cell = loaded.lib().findCell("rounded_pad");
    if (cell == nullptr) {
        std::cerr << "cell missing after load\n";
        return 10;
    }
    const room::CellContent *layout = cell->findContent(room::ViewType::Layout);
    if (layout == nullptr || layout->block().shapes().size() != 1) {
        std::cerr << "layout shape missing after load\n";
        return 11;
    }
    const room::Shape &loadedShape = layout->block().shapes().front();
    auto loadedInfo = room::parseCurvedBoundaryInfo(loadedShape);
    if (!loadedInfo || loadedInfo->radius != radius) {
        std::cerr << "curve props lost on ROOM round-trip\n";
        return 12;
    }
    if (loadedShape.polygon()->points.size() != shape.polygon()->points.size()) {
        std::cerr << "tessellation lost on ROOM round-trip\n";
        return 13;
    }

    // Export simplification drops curve.* but keeps the linear hull for GDS tools.
    const room::Shape simple = room::simplifiedPolygonForExport(loadedShape);
    if (room::hasExactCurvedBoundary(simple)) {
        std::cerr << "simplifiedPolygonForExport still has curve props\n";
        return 14;
    }
    if (simple.polygon()->points.size() != loadedShape.polygon()->points.size()) {
        std::cerr << "simplified hull size mismatch\n";
        return 15;
    }

    const std::string gdsPath = outDir + "/curved_boundary_unit.gds";
    {
        room::Database gdsDb;
        gdsDb.setGenerator("curved_boundary_unit");
        room::Cell &gcell = gdsDb.lib().getOrCreateCell("rounded_pad");
        room::CellContent &glayout = gcell.getOrCreateContent(room::ViewType::Layout, 1000.0);
        glayout.layers().push_back(room::LayerSpec(1, 0, "metal1"));
        glayout.block().shapes().push_back(simple);
        glayout.block().recomputeBBox();
        room::GdsExporter exporter;
        exporter.exportFile(gdsDb, gdsPath);
        if (!exporter.errors().empty()) {
            std::cerr << "GDS export failed: " << exporter.errors().front() << "\n";
            return 16;
        }
    }

    room::GdsImporter importer;
    room::Database fromGds = importer.importFile(gdsPath);
    if (!importer.errors().empty()) {
        std::cerr << "GDS import failed: " << importer.errors().front() << "\n";
        return 17;
    }
    const room::Cell *gcell = fromGds.lib().findCell("rounded_pad");
    if (gcell == nullptr) {
        std::cerr << "GDS reimport missing cell\n";
        return 18;
    }
    const room::CellContent *glayout = gcell->findContent(room::ViewType::Layout);
    if (glayout == nullptr || glayout->block().shapes().empty()) {
        std::cerr << "GDS reimport missing polygon\n";
        return 19;
    }
    bool foundPoly = false;
    for (const room::Shape &s : glayout->block().shapes()) {
        if (s.type() == room::Shape::Type::Polygon && s.polygon()
            && s.polygon()->points.size() > 4) {
            foundPoly = true;
            break;
        }
    }
    if (!foundPoly) {
        std::cerr << "GDS reimport did not keep tessellated polygon\n";
        return 20;
    }

    // Clamp: radius larger than half-min-side becomes a stadium/capsule-like full round.
    auto clamped = room::makeRoundedRectPolygon(box, 100000, 0, chordError);
    auto cinfo = room::parseCurvedBoundaryInfo(*clamped);
    if (!cinfo || cinfo->radius != 2000) { // min(10000,4000)/2 = 2000
        std::cerr << "radius clamp failed, got "
                  << (cinfo ? std::to_string(cinfo->radius) : std::string("nullopt")) << "\n";
        return 21;
    }

    std::cout << "curved_boundary_unit OK (points=" << shape.polygon()->points.size()
              << ", radialErr=" << radialErr << ")\n";
    return 0;
}
