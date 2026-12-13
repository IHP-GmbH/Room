// GDS UNITS second real is meters per dbu (issue #15). Round-trip must keep 1 nm.

#include "database.h"
#include "gds_exporter.h"
#include "gds_importer.h"
#include "gds_stream_import.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#endif

namespace {

void ensureParentDir(const std::string &path)
{
    const std::size_t slash = path.find_last_of("/\\");
    if (slash == std::string::npos) {
        return;
    }
    std::string partial;
    for (char ch : path.substr(0, slash + 1)) {
        partial.push_back(ch);
        if ((ch == '/' || ch == '\\') && partial.size() > 1) {
#ifdef _WIN32
            _mkdir(partial.c_str());
#else
            mkdir(partial.c_str(), 0755);
#endif
        }
    }
}

bool near(double value, double expected, double rel = 1e-6)
{
    const double scale = std::max(std::fabs(expected), 1e-30);
    return std::fabs(value - expected) / scale < rel;
}

double readGdsReal(const std::uint8_t *p)
{
    const std::uint8_t sign = (p[0] & 0x80) ? 1 : 0;
    const int exp = static_cast<int>(p[0] & 0x7F) - 64;
    double mant = 0.0;
    for (int i = 1; i < 8; ++i) {
        mant += static_cast<double>(p[i]) * std::pow(256.0, -i);
    }
    double value = mant * std::pow(16.0, exp);
    return sign ? -value : value;
}

bool readUnits(const std::string &path, double &userUnitsPerDbu, double &metersPerDbu)
{
    FILE *f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) {
        return false;
    }
    while (true) {
        std::uint8_t hdr[4];
        if (std::fread(hdr, 1, 4, f) != 4) {
            std::fclose(f);
            return false;
        }
        const int recLen = (static_cast<int>(hdr[0]) << 8) | hdr[1];
        const std::uint16_t recType = (static_cast<std::uint16_t>(hdr[2]) << 8) | hdr[3];
        const int payloadLen = recLen - 4;
        if (payloadLen < 0) {
            std::fclose(f);
            return false;
        }
        std::vector<std::uint8_t> payload(static_cast<std::size_t>(payloadLen));
        if (payloadLen > 0
            && std::fread(payload.data(), 1, static_cast<std::size_t>(payloadLen), f)
                   != static_cast<std::size_t>(payloadLen)) {
            std::fclose(f);
            return false;
        }
        if (recType == 0x0305 && payloadLen >= 16) {
            userUnitsPerDbu = readGdsReal(payload.data());
            metersPerDbu = readGdsReal(payload.data() + 8);
            std::fclose(f);
            return true;
        }
        if (recType == 0x0400) {
            std::fclose(f);
            return false;
        }
    }
}

const room::CellContent *topLayout(const room::Database &db)
{
    const room::Cell *top = db.lib().findCell("TOP");
    if (top == nullptr) {
        return nullptr;
    }
    return top->findContent(room::ViewType::Layout);
}

} // namespace

int main(int argc, char **argv)
{
    const std::string outDir = (argc > 1) ? argv[1] : std::string(".");
    const std::string exported = outDir + "/gds_units_roundtrip.gds";
    const std::string streamed = outDir + "/gds_units_roundtrip.room";
    ensureParentDir(exported);

    room::Database db;
    db.setFileView(room::ViewType::Layout);
    room::CellContent &top = db.lib().getOrCreateCell("TOP").getOrCreateContent(room::ViewType::Layout, 1000.0);
    top.setDbuPerMicron(1000.0);
    room::Shape::RectData box;
    box.layerId = 0;
    box.box = room::Box{1000, 2000, 3000, 5000};
    top.block().shapes().emplace_back(box);

    room::GdsExporter exporter;
    exporter.exportFile(db, exported);
    if (!exporter.errors().empty()) {
        std::cerr << "export: " << exporter.errors().front() << '\n';
        return 1;
    }

    double userUnitsPerDbu = 0.0;
    double metersPerDbu = 0.0;
    if (!readUnits(exported, userUnitsPerDbu, metersPerDbu)) {
        std::cerr << "UNITS record missing in exported GDS\n";
        return 2;
    }
    if (!near(userUnitsPerDbu, 0.001) || !near(metersPerDbu, 1e-9)) {
        std::cerr << "exported UNITS wrong: " << userUnitsPerDbu << ", " << metersPerDbu
                  << " (want 0.001, 1e-9)\n";
        return 3;
    }

    room::GdsImporter importer;
    const room::Database loaded = importer.importFile(exported);
    if (!importer.errors().empty()) {
        std::cerr << "import: " << importer.errors().front() << '\n';
        return 4;
    }
    const room::CellContent *layout = topLayout(loaded);
    if (layout == nullptr) {
        std::cerr << "TOP layout missing after import\n";
        return 5;
    }
    if (!near(layout->dbuPerMicron(), 1000.0, 1e-3)) {
        std::cerr << "imported dbuPerMicron=" << layout->dbuPerMicron() << " want 1000\n";
        return 6;
    }
    const room::Box bb = layout->block().bbox();
    if (bb.llx != 1000 || bb.lly != 2000 || bb.urx != 3000 || bb.ury != 5000) {
        std::cerr << "box dbu changed: " << bb.llx << "," << bb.lly << " " << bb.urx << "," << bb.ury << '\n';
        return 7;
    }

    const room::GdsStreamImportResult stream = room::importGdsStreamToRoom(exported, streamed);
    if (!stream.errors.empty()) {
        std::cerr << "stream: " << stream.errors.front() << '\n';
        return 8;
    }
    const room::Database fromStream = room::Database::loadFromFile(streamed);
    const room::CellContent *streamLayout = topLayout(fromStream);
    if (streamLayout == nullptr || !near(streamLayout->dbuPerMicron(), 1000.0, 1e-3)) {
        std::cerr << "stream dbuPerMicron="
                  << (streamLayout != nullptr ? streamLayout->dbuPerMicron() : 0.0) << " want 1000\n";
        return 9;
    }

    std::cout << "gds_units_roundtrip OK\n";
    return 0;
}
