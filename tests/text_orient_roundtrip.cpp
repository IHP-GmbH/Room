#include "database.h"
#include "enums.h"
#include "gds_exporter.h"
#include "gds_importer.h"
#include "gds_stream_import.h"
#include "shape.h"

#include <cmath>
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
        text.height = 1000;
        text.orient = orient;
        text.halign = halign;
        text.valign = valign;
        content.block().shapes().emplace_back(text);
    };
    add("r90", room::Orient::R90, 1, 1, 0, 0);
    add("m0", room::Orient::MY, 1, 1, 2000, 0);
    add("plain", room::Orient::R0, -1, -1, 4000, 0);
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
    return true;
}

bool checkAll(const room::Database &db, const char *stage, bool gdsAlignDefaults)
{
    const std::int8_t plainH = gdsAlignDefaults ? 0 : -1;
    const std::int8_t plainV = gdsAlignDefaults ? 0 : -1;
    return expectText(db, "r90", room::Orient::R90, 1, 1, stage)
        && expectText(db, "m0", room::Orient::MY, 1, 1, stage)
        && expectText(db, "plain", room::Orient::R0, plainH, plainV, stage);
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

    std::cout << "PASS text orient/align ROOM+GDS+stream round-trip\n";
    return 0;
}
