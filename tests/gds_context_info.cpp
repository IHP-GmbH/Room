// Room issue #25: KLayout $$$CONTEXT_INFO$$$ is metadata, not a layout top cell.

#include "database.h"
#include "enums.h"
#include "gds_exporter.h"
#include "gds_importer.h"
#include "gds_property_codec.h"
#include "gds_stream_import.h"

#include <cstdint>
#include <cstdio>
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
#ifdef _WIN32
    _mkdir(dirPath.c_str());
#else
    mkdir(dirPath.c_str(), 0755);
#endif
}

void appendBe16(std::vector<std::uint8_t> &out, std::uint16_t value)
{
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFF));
    out.push_back(static_cast<std::uint8_t>(value & 0xFF));
}

void appendRecord(std::vector<std::uint8_t> &out, std::uint16_t recType, const std::vector<std::uint8_t> &payload)
{
    std::vector<std::uint8_t> body = payload;
    if (body.size() % 2 == 1) {
        body.push_back(0);
    }
    appendBe16(out, static_cast<std::uint16_t>(4 + body.size()));
    appendBe16(out, recType);
    out.insert(out.end(), body.begin(), body.end());
}

void appendEmpty(std::vector<std::uint8_t> &out, std::uint16_t recType)
{
    appendRecord(out, recType, {});
}

void appendString(std::vector<std::uint8_t> &out, std::uint16_t recType, const std::string &text)
{
    appendRecord(out, recType, std::vector<std::uint8_t>(text.begin(), text.end()));
}

void appendInt16(std::vector<std::uint8_t> &out, std::uint16_t recType, std::int16_t value)
{
    std::vector<std::uint8_t> payload;
    appendBe16(payload, static_cast<std::uint16_t>(value));
    appendRecord(out, recType, payload);
}

bool writeFile(const std::string &path, const std::vector<std::uint8_t> &data)
{
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(out);
}

std::vector<std::uint8_t> makeContextGds()
{
    std::vector<std::uint8_t> gds;
    appendInt16(gds, 0x0002, 600);          // HEADER
    appendEmpty(gds, 0x0102);               // BGNLIB, filled below if needed
    // BGNLIB needs 24 bytes of timestamps; empty is accepted by the importer.
    appendString(gds, 0x0206, "CTXLIB");    // LIBNAME
    {
        std::vector<std::uint8_t> units(16, 0);
        appendRecord(gds, 0x0305, units);   // UNITS
    }

    // Leading KLayout context cell.
    appendEmpty(gds, 0x0502);               // BGNSTR
    appendString(gds, 0x0606, "$$$CONTEXT_INFO$$$");
    appendEmpty(gds, 0x0A00);               // SREF
    appendString(gds, 0x1206, "CIRCLE");    // SNAME
    appendRecord(gds, 0x1003, std::vector<std::uint8_t>(8, 0)); // XY
    appendInt16(gds, 0x2B02, 0);            // PROPATTR
    appendString(gds, 0x2C06, "pcell-circle");
    appendEmpty(gds, 0x1100);               // ENDEL
    appendEmpty(gds, 0x0700);               // ENDSTR

    appendEmpty(gds, 0x0502);
    appendString(gds, 0x0606, "CIRCLE");
    appendEmpty(gds, 0x0800);               // BOUNDARY
    appendInt16(gds, 0x0D02, 1);            // LAYER
    appendInt16(gds, 0x0E02, 0);            // DATATYPE
    {
        const std::int32_t xy[] = {0, 0, 1000, 0, 1000, 1000, 0, 1000, 0, 0};
        std::vector<std::uint8_t> raw;
        for (std::int32_t v : xy) {
            raw.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFF));
            raw.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFF));
            raw.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
            raw.push_back(static_cast<std::uint8_t>(v & 0xFF));
        }
        appendRecord(gds, 0x1003, raw);
    }
    appendEmpty(gds, 0x1100);
    appendEmpty(gds, 0x0700);

    appendEmpty(gds, 0x0502);
    appendString(gds, 0x0606, "TOP");
    appendEmpty(gds, 0x0A00);
    appendString(gds, 0x1206, "CIRCLE");
    appendRecord(gds, 0x1003, std::vector<std::uint8_t>(8, 0));
    appendEmpty(gds, 0x1100);
    appendEmpty(gds, 0x0700);

    appendEmpty(gds, 0x0400);               // ENDLIB
    return gds;
}

bool hasContext(const room::Cell &cell, const std::string &value)
{
    for (const room::Property &prop : cell.properties()) {
        if (prop.name == room::gds_prop::kKLayoutContextProp && prop.value == value) {
            return true;
        }
    }
    return false;
}

bool gdsHasCell(const std::string &path, const std::string &name)
{
    std::ifstream in(path, std::ios::binary);
    std::vector<std::uint8_t> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::size_t offset = 0;
    while (offset + 4 <= data.size()) {
        const std::uint16_t recLen = static_cast<std::uint16_t>((data[offset] << 8) | data[offset + 1]);
        const std::uint16_t recType = static_cast<std::uint16_t>((data[offset + 2] << 8) | data[offset + 3]);
        if (recLen < 4 || offset + recLen > data.size()) {
            break;
        }
        if (recType == 0x0606) {
            std::string cell(reinterpret_cast<const char *>(data.data() + offset + 4), recLen - 4);
            while (!cell.empty() && cell.back() == '\0') {
                cell.pop_back();
            }
            if (cell == name) {
                return true;
            }
        }
        offset += recLen;
    }
    return false;
}

} // namespace

int main(int argc, char **argv)
{
    const std::string outDir = (argc > 1) ? argv[1] : std::string("gds_context_info");
    ensureDirectory(outDir);
    const std::string gdsPath = outDir + "/context.gds";
    const std::string roomPath = outDir + "/context.layout.room";
    const std::string roundtrip = outDir + "/context_roundtrip.gds";
    const std::string streamPath = outDir + "/context_stream.layout.room";

    if (!writeFile(gdsPath, makeContextGds())) {
        std::cerr << "cannot write " << gdsPath << '\n';
        return 1;
    }

    room::GdsImporter importer;
    room::Database db = importer.importFile(gdsPath);
    if (!importer.errors().empty()) {
        std::cerr << "import failed\n";
        return 2;
    }
    if (db.lib().findCell("$$$CONTEXT_INFO$$$") != nullptr) {
        std::cerr << "CONTEXT_INFO imported as a layout cell\n";
        return 3;
    }
    const room::Cell *circle = db.lib().findCell("CIRCLE");
    if (circle == nullptr || !hasContext(*circle, "pcell-circle")) {
        std::cerr << "CIRCLE lost KLayout context\n";
        return 4;
    }
    if (db.lib().findCell("TOP") == nullptr) {
        std::cerr << "missing TOP\n";
        return 5;
    }

    db.saveToFile(roomPath, room::ViewType::Layout);
    room::Database loaded = room::Database::loadFromFile(roomPath);
    if (loaded.lib().findCell("CIRCLE") == nullptr) {
        std::cerr << "reload failed\n";
        return 7;
    }
    const room::Cell *reloaded = loaded.lib().findCell("CIRCLE");
    if (reloaded == nullptr || !hasContext(*reloaded, "pcell-circle")) {
        std::cerr << "context lost after .room save\n";
        return 8;
    }

    room::GdsExporter exporter;
    exporter.exportFile(loaded, roundtrip);
    if (!exporter.errors().empty() || !gdsHasCell(roundtrip, "$$$CONTEXT_INFO$$$")) {
        std::cerr << "room_to_gds did not write CONTEXT_INFO\n";
        return 9;
    }

    room::Database again = importer.importFile(roundtrip);
    const room::Cell *againCircle = again.lib().findCell("CIRCLE");
    if (again.lib().findCell("$$$CONTEXT_INFO$$$") != nullptr || againCircle == nullptr ||
        !hasContext(*againCircle, "pcell-circle")) {
        std::cerr << "context lost after GDS roundtrip\n";
        return 10;
    }

    const room::GdsStreamImportResult streamed = room::importGdsStreamToRoom(gdsPath, streamPath, "ctx");
    if (!streamed.errors.empty()) {
        std::cerr << "stream import failed\n";
        return 11;
    }
    room::Database streamDb = room::Database::loadFromFile(streamPath);
    if (streamDb.lib().findCell("$$$CONTEXT_INFO$$$") != nullptr || streamDb.lib().findCell("TOP") == nullptr) {
        std::cerr << "stream import kept CONTEXT_INFO as a cell\n";
        return 12;
    }

    std::cout << "gds_context_info OK\n";
    return 0;
}
