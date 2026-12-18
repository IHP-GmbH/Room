#include "database.h"
#include "enums.h"
#include "gds_exporter.h"
#include "gds_importer.h"
#include "gds_stream_import.h"
#include "shape.h"

#include <cmath>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#endif

namespace {

void ensureDirectory(const std::string &dirPath)
{
    std::string partial;
    for (char ch : dirPath) {
        partial.push_back(ch);
        if (ch != '/' && ch != '\\') {
            continue;
        }
        if (partial.size() <= 1) {
            continue;
        }
#ifdef _WIN32
        _mkdir(partial.c_str());
#else
        mkdir(partial.c_str(), 0755);
#endif
    }
#ifdef _WIN32
    _mkdir(partial.c_str());
#else
    mkdir(partial.c_str(), 0755);
#endif
}

room::Database makeFixture()
{
    room::Database db;
    db.lib().setName("textlib");
    room::Cell &cell = db.lib().getOrCreateCell("TOP");
    room::CellContent &content = cell.getOrCreateContent(room::ViewType::Layout);
    content.layers().push_back(room::LayerSpec(10, 0, "10/0", room::LayerPurpose::Label));

    auto add = [&](const char *label, room::Orient orient, std::int8_t halign, std::int8_t valign,
                   std::int64_t x, std::int64_t y) {
        room::Shape::TextData text;
        text.layerId = 0;
        text.text = label;
        text.position = {x, y};
        text.height = 2000;
        text.orient = orient;
        text.halign = halign;
        text.valign = valign;
        content.block().shapes().emplace_back(text);
    };
    add("r90", room::Orient::R90, 1, 1, 0, 0);
    add("m0", room::Orient::MY, 1, 1, 2000, 0);
    add("plain", room::Orient::R0, -1, -1, 4000, 0);
    add("lefttop", room::Orient::R0, 0, 0, 6000, 0);
    return db;
}

const room::Shape::TextData *findText(const room::Database &db, const std::string &label)
{
    const room::Cell *cell = db.lib().findCell("TOP");
    if (cell == nullptr) {
        return nullptr;
    }
    const room::CellContent *content = cell->findContent(room::ViewType::Layout);
    if (content == nullptr) {
        return nullptr;
    }
    for (const room::Shape &shape : content->block().shapes()) {
        if (const room::Shape::TextData *text = shape.text()) {
            if (text->text == label) {
                return text;
            }
        }
    }
    return nullptr;
}

bool expectText(const room::Database &db, const char *label, room::Orient orient, std::int8_t halign,
                std::int8_t valign, const char *stage)
{
    const room::Shape::TextData *text = findText(db, label);
    if (text == nullptr) {
        std::cerr << stage << ": missing text '" << label << "'\n";
        return false;
    }
    if (text->orient != orient) {
        std::cerr << stage << ": '" << label << "' orient mismatch\n";
        return false;
    }
    if (text->halign != halign || text->valign != valign) {
        std::cerr << stage << ": '" << label << "' align got " << int(text->halign) << "/"
                  << int(text->valign) << " want " << int(halign) << "/" << int(valign) << "\n";
        return false;
    }
    if (text->height != 2000) {
        std::cerr << stage << ": '" << label << "' height got " << text->height << " want 2000\n";
        return false;
    }
    return true;
}

void writeRec(std::ostream &out, std::uint16_t type, const std::string &payload)
{
    const std::uint16_t len = static_cast<std::uint16_t>(4 + payload.size() + (payload.size() & 1));
    const char hdr[4] = {
        static_cast<char>((len >> 8) & 0xFF),
        static_cast<char>(len & 0xFF),
        static_cast<char>((type >> 8) & 0xFF),
        static_cast<char>(type & 0xFF),
    };
    out.write(hdr, 4);
    out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    if (payload.size() & 1) {
        out.put('\0');
    }
}

void writeI16(std::ostream &out, std::uint16_t type, std::int16_t value)
{
    std::string payload(2, '\0');
    payload[0] = static_cast<char>((value >> 8) & 0xFF);
    payload[1] = static_cast<char>(value & 0xFF);
    writeRec(out, type, payload);
}

bool writeKlayoutMagGds(const std::string &path)
{
    std::ofstream out(path, std::ios::binary);
    if (!out) {
        return false;
    }
    writeI16(out, 0x0002, 600);          // HEADER
    writeRec(out, 0x0102, std::string(24, '\0')); // BGNLIB
    writeRec(out, 0x0206, "MAGLIB");     // LIBNAME
    // UNITS: 0.001 user-unit/dbu, 1e-9 m/dbu
    std::string units(16, '\0');
    // GDS real 0.001 and 1e-9 are awkward; importer defaults to 1000 dbu/µm if UNITS missing.
    writeRec(out, 0x0305, units);
    writeRec(out, 0x0502, std::string(24, '\0')); // BGNSTR
    writeRec(out, 0x0606, "TOP");
    writeRec(out, 0x0C00, "");           // TEXT
    writeI16(out, 0x0D02, 10);           // LAYER
    writeI16(out, 0x1602, 0);            // TEXTTYPE
    writeI16(out, 0x1701, 0);            // PRESENTATION left/top
    writeI16(out, 0x1A01, 0);            // STRANS
    // MAG = 2.0 user units. With default 1000 dbu/µm that is 2000 dbu.
    // IEEE? GDS real: encode 2.0 as excess-64. Simpler: reuse exporter by importing after Room write.
    unsigned char mag[8] = {0x41, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}; // GDS real 2.0
    writeRec(out, 0x1B05, std::string(reinterpret_cast<char *>(mag), 8));
    writeRec(out, 0x1C05, std::string("\x42\x5A\x00\x00\x00\x00\x00\x00", 8)); // ANGLE 90
    std::string xy(8, '\0');
    writeRec(out, 0x1003, xy);
    writeRec(out, 0x1906, "MAG");
    writeRec(out, 0x1100, "");
    writeRec(out, 0x0700, "");
    writeRec(out, 0x0400, "");
    return static_cast<bool>(out);
}

bool checkAll(const room::Database &db, const char *stage, bool gdsAlignDefaults)
{
    (void)gdsAlignDefaults;
    return expectText(db, "r90", room::Orient::R90, 1, 1, stage)
        && expectText(db, "m0", room::Orient::MY, 1, 1, stage)
        && expectText(db, "plain", room::Orient::R0, -1, -1, stage)
        && expectText(db, "lefttop", room::Orient::R0, 0, 0, stage);
}

} // namespace

int main(int argc, char *argv[])
{
    if (argc != 2) {
        std::cerr << "Usage: " << argv[0] << " <out-dir>\n";
        return 1;
    }
    const std::string outDir = argv[1];
    ensureDirectory(outDir);
    const std::string roomPath = outDir + "/text_orient.layout.room";
    const std::string gdsPath = outDir + "/text_orient.gds";
    const std::string streamPath = outDir + "/text_orient_stream.layout.room";

    room::Database original = makeFixture();
    original.saveToFile(roomPath, room::ViewType::Layout);
    const room::Database reloaded = room::Database::loadFromFile(roomPath);
    if (!checkAll(reloaded, "room", false)) {
        return 2;
    }

    room::GdsExporter exporter;
    exporter.exportFile(original, gdsPath);
    room::GdsImporter importer;
    const room::Database fromGds = importer.importFile(gdsPath);
    if (!importer.errors().empty()) {
        std::cerr << "gds import: " << importer.errors().front() << "\n";
        return 3;
    }
    if (!checkAll(fromGds, "gds", true)) {
        return 4;
    }

    const room::GdsStreamImportResult streamed =
        room::importGdsStreamToRoom(gdsPath, streamPath, "textlib");
    if (!streamed.errors.empty()) {
        std::cerr << "stream import: " << streamed.errors.front() << "\n";
        return 5;
    }
    const room::Database fromStream = room::Database::loadFromFile(streamPath);
    if (!checkAll(fromStream, "stream", true)) {
        return 6;
    }

    if (!room::GdsImporter::hasAnnotatedTexts(gdsPath)) {
        std::cerr << "exported GDS should count as annotated texts (Door #45)\n";
        return 7;
    }

    const std::string magPath = outDir + "/text_klayout_mag.gds";
    if (!writeKlayoutMagGds(magPath)) {
        std::cerr << "cannot write KLayout MAG fixture\n";
        return 8;
    }
    room::GdsImporter magImporter;
    const room::Database fromMag = magImporter.importFile(magPath);
    const room::Shape::TextData *magText = findText(fromMag, "MAG");
    if (magText == nullptr || magText->height != 2000 || magText->orient != room::Orient::R90
        || magText->halign != 0 || magText->valign != 0) {
        std::cerr << "KLayout MAG/PRESENTATION import lost size, rotation, or left/top\n";
        return 9;
    }

    std::cout << "PASS text orient/align ROOM+GDS+stream round-trip\n";
    return 0;
}
