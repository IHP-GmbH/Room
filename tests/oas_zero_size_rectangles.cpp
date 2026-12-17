// OASIS/GDS edge markers: keep rectangles with zero width or height (Room #17).

#include "database.h"
#include "layer_spec.h"
#include "oas_importer.h"
#include "oas_exporter.h"
#include "shape.h"

#include <cstdint>
#include <cstdio>
#include <iostream>
#include <string>
#include <vector>

namespace {

void appendUInt(std::vector<std::uint8_t> &buf, std::uint64_t value)
{
    do {
        std::uint8_t b = static_cast<std::uint8_t>(value & 0x7F);
        value >>= 7;
        if (value != 0) {
            b |= 0x80;
        }
        buf.push_back(b);
    } while (value != 0);
}

void appendOasString(std::vector<std::uint8_t> &buf, const std::string &s)
{
    appendUInt(buf, s.size());
    buf.insert(buf.end(), s.begin(), s.end());
}

void appendSInt(std::vector<std::uint8_t> &buf, std::int64_t value)
{
    std::uint64_t encoded = 0;
    if (value < 0) {
        encoded = (static_cast<std::uint64_t>(-value) << 1) | 1ULL;
    } else {
        encoded = static_cast<std::uint64_t>(value) << 1;
    }
    appendUInt(buf, encoded);
}

void appendRectangle(std::vector<std::uint8_t> &buf,
                     std::uint16_t layer,
                     std::uint16_t datatype,
                     std::int64_t x,
                     std::int64_t y,
                     std::uint64_t w,
                     std::uint64_t h)
{
    std::vector<std::uint8_t> rec;
    appendUInt(rec, 20);
    rec.push_back(0x7B); // L D W H X Y explicit
    appendUInt(rec, layer);
    appendUInt(rec, datatype);
    appendUInt(rec, w);
    appendUInt(rec, h);
    appendSInt(rec, x);
    appendSInt(rec, y);
    buf.insert(buf.end(), rec.begin(), rec.end());
}

std::vector<std::uint8_t> makeEdgesOas()
{
    std::vector<std::uint8_t> file;
    const char magic[] = "%SEMI-OASIS\r\n";
    file.insert(file.end(), magic, magic + sizeof(magic) - 1);

    std::vector<std::uint8_t> start;
    appendUInt(start, 1); // START
    appendOasString(start, "1.0");
    appendUInt(start, 0);    // unit reciprocal flag
    appendUInt(start, 1000); // dbu-per-micron style unit
    appendUInt(start, 0);    // offset-flag
    for (int i = 0; i < 12; ++i) {
        appendUInt(start, 0);
    }
    file.insert(file.end(), start.begin(), start.end());

    std::vector<std::uint8_t> cellName;
    appendUInt(cellName, 3); // CELLNAME
    appendOasString(cellName, "TOP");
    file.insert(file.end(), cellName.begin(), cellName.end());

    std::vector<std::uint8_t> cell;
    appendUInt(cell, 13); // CELL by name ref 0
    appendUInt(cell, 0);
    file.insert(file.end(), cell.begin(), cell.end());

    // Metal square + EM-style zero-width / zero-height port edges.
    appendRectangle(file, 8, 0, 0, 0, 1000, 1000);
    appendRectangle(file, 201, 0, 1000, 0, 0, 1000);   // zero width
    appendRectangle(file, 202, 0, 0, 1000, 1000, 0); // zero height

    std::vector<std::uint8_t> end;
    appendUInt(end, 2); // END
    constexpr std::uint64_t padLen = 252;
    appendUInt(end, padLen);
    end.insert(end.end(), padLen, 0);
    appendUInt(end, 0);
    file.insert(file.end(), end.begin(), end.end());
    return file;
}

bool writeFile(const std::string &path, const std::vector<std::uint8_t> &data)
{
    FILE *f = std::fopen(path.c_str(), "wb");
    if (f == nullptr) {
        return false;
    }
    const std::size_t n = std::fwrite(data.data(), 1, data.size(), f);
    std::fclose(f);
    return n == data.size();
}

struct FoundRect {
    std::uint16_t layer = 0;
    std::int64_t llx = 0;
    std::int64_t lly = 0;
    std::int64_t urx = 0;
    std::int64_t ury = 0;
};

bool collectRects(const room::Database &db, std::vector<FoundRect> &out)
{
    out.clear();
    const room::Cell *cell = db.lib().findCell("TOP");
    if (cell == nullptr) {
        return false;
    }
    const room::CellContent *content = cell->findContent(room::ViewType::Layout);
    if (content == nullptr) {
        return false;
    }
    const auto &viewLayers = content->layers();
    const auto &libLayers = db.lib().layers();
    for (const room::Shape &shape : content->block().shapes()) {
        const room::Shape::RectData *rect = shape.rect();
        if (rect == nullptr) {
            continue;
        }
        FoundRect fr;
        fr.llx = rect->box.llx;
        fr.lly = rect->box.lly;
        fr.urx = rect->box.urx;
        fr.ury = rect->box.ury;
        if (rect->layerId < viewLayers.size()) {
            fr.layer = viewLayers[rect->layerId].layerNum;
        } else if (rect->layerId < libLayers.size()) {
            fr.layer = libLayers[rect->layerId].layerNum;
        }
        out.push_back(fr);
    }
    return true;
}

bool hasRect(const std::vector<FoundRect> &rects,
             std::uint16_t layer,
             std::int64_t llx,
             std::int64_t lly,
             std::int64_t urx,
             std::int64_t ury)
{
    for (const FoundRect &r : rects) {
        if (r.layer == layer && r.llx == llx && r.lly == lly && r.urx == urx && r.ury == ury) {
            return true;
        }
    }
    return false;
}

} // namespace

int main(int argc, char **argv)
{
    const std::string outDir = (argc > 1) ? argv[1] : std::string(".");
    const std::string oasPath = outDir + "/edges_zero_size.oas";
    const std::string roomPath = outDir + "/edges_zero_size.layout.room";
    const std::string oasOutPath = outDir + "/edges_zero_size_roundtrip.oas";

    if (!writeFile(oasPath, makeEdgesOas())) {
        std::cerr << "cannot write " << oasPath << '\n';
        return 1;
    }

    room::OasImporter importer;
    room::Database db = importer.importFile(oasPath);
    for (const auto &msg : importer.errors()) {
        std::cerr << "error: " << msg << '\n';
    }
    if (!importer.errors().empty()) {
        return 2;
    }

    std::vector<FoundRect> rects;
    if (!collectRects(db, rects)) {
        std::cerr << "missing TOP layout\n";
        return 3;
    }
    if (rects.size() != 3) {
        std::cerr << "expected 3 rectangles, got " << rects.size() << '\n';
        return 4;
    }
    if (!hasRect(rects, 8, 0, 0, 1000, 1000) ||
        !hasRect(rects, 201, 1000, 0, 1000, 1000) ||
        !hasRect(rects, 202, 0, 1000, 1000, 1000)) {
        std::cerr << "rectangle coordinates or layers mismatch after OAS import\n";
        for (const FoundRect &r : rects) {
            std::cerr << "  L" << r.layer << " (" << r.llx << "," << r.lly << ")-(" << r.urx << ","
                      << r.ury << ")\n";
        }
        return 5;
    }

    db.saveToFile(roomPath, room::ViewType::Layout);
    room::Database reloaded = room::Database::loadFromFile(roomPath);
    if (!collectRects(reloaded, rects) || rects.size() != 3 ||
        !hasRect(rects, 8, 0, 0, 1000, 1000) ||
        !hasRect(rects, 201, 1000, 0, 1000, 1000) ||
        !hasRect(rects, 202, 0, 1000, 1000, 1000)) {
        std::cerr << "zero-size rectangles lost after ROOM save/load\n";
        return 6;
    }

    room::OasExporter exporter;
    exporter.exportFile(reloaded, oasOutPath);
    room::OasImporter roundtrip;
    room::Database again = roundtrip.importFile(oasOutPath);
    if (!roundtrip.errors().empty() || !collectRects(again, rects) || rects.size() != 3 ||
        !hasRect(rects, 201, 1000, 0, 1000, 1000) ||
        !hasRect(rects, 202, 0, 1000, 1000, 1000)) {
        std::cerr << "zero-size rectangles lost after OAS round-trip\n";
        return 7;
    }

    std::cout << "oas_zero_size_rectangles OK\n";
    return 0;
}
