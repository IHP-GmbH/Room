#include "database.h"
#include "enums.h"
#include "gds_exporter.h"
#include "gds_importer.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

void writeRec(FILE *f, std::uint16_t recType, const void *data, int dataLen)
{
    const std::uint16_t len = static_cast<std::uint16_t>(4 + dataLen);
    const std::uint8_t hdr[4] = {
        static_cast<std::uint8_t>(len >> 8),
        static_cast<std::uint8_t>(len & 0xFF),
        static_cast<std::uint8_t>(recType >> 8),
        static_cast<std::uint8_t>(recType & 0xFF),
    };
    std::fwrite(hdr, 1, 4, f);
    if (dataLen > 0) {
        std::fwrite(data, 1, static_cast<std::size_t>(dataLen), f);
    }
}

void writeEmptyRec(FILE *f, std::uint16_t recType)
{
    writeRec(f, recType, nullptr, 0);
}

void writeInt16(FILE *f, std::uint16_t recType, std::int16_t value)
{
    const std::uint8_t data[2] = {
        static_cast<std::uint8_t>((value >> 8) & 0xFF),
        static_cast<std::uint8_t>(value & 0xFF),
    };
    writeRec(f, recType, data, 2);
}

void writeString(FILE *f, std::uint16_t recType, const std::string &s)
{
    std::string padded = s;
    if (padded.size() % 2 == 1) {
        padded.push_back('\0');
    }
    writeRec(f, recType, padded.data(), static_cast<int>(padded.size()));
}

void writeGdsReal(FILE *f, std::uint16_t recType, double value)
{
    std::uint8_t out[8];
    if (value == 0.0) {
        std::memset(out, 0, 8);
    } else {
        const bool negative = value < 0.0;
        double mant = negative ? -value : value;
        int exp = 0;
        while (mant >= 1.0 && exp < 63) {
            mant /= 16.0;
            ++exp;
        }
        while (mant > 0.0 && mant < 0.0625 && exp > -64) {
            mant *= 16.0;
            --exp;
        }
        out[0] = static_cast<std::uint8_t>((negative ? 0x80 : 0x00) | (exp + 64));
        for (int i = 1; i < 8; ++i) {
            mant *= 256.0;
            out[i] = static_cast<std::uint8_t>(mant);
            mant -= out[i];
        }
    }
    writeRec(f, recType, out, 8);
}

void writeUnits(FILE *f)
{
    const std::uint8_t data[16] = {
        0x3e, 0x63, 0x45, 0x78, 0x45, 0x00, 0x00, 0x00, 0x3e, 0x41, 0x89, 0x37,
        0x4b, 0xc6, 0xa7, 0xf0,
    };
    writeRec(f, 0x0305, data, 16);
}

void writeXY1(FILE *f, std::int32_t x, std::int32_t y)
{
    std::uint8_t xy[8] = {
        static_cast<std::uint8_t>((x >> 24) & 0xFF), static_cast<std::uint8_t>((x >> 16) & 0xFF),
        static_cast<std::uint8_t>((x >> 8) & 0xFF),  static_cast<std::uint8_t>(x & 0xFF),
        static_cast<std::uint8_t>((y >> 24) & 0xFF), static_cast<std::uint8_t>((y >> 16) & 0xFF),
        static_cast<std::uint8_t>((y >> 8) & 0xFF),  static_cast<std::uint8_t>(y & 0xFF),
    };
    writeRec(f, 0x1003, xy, 8);
}

void writeRectCell(FILE *f, const char *name)
{
    writeEmptyRec(f, 0x0502); // BGNSTR
    writeString(f, 0x0606, name);
    writeEmptyRec(f, 0x0800); // BOUNDARY
    writeInt16(f, 0x0D02, 1);
    writeInt16(f, 0x0E02, 0);
    const std::int32_t xy[10] = {0, 0, 100, 0, 100, 40, 0, 40, 0, 0};
    std::uint8_t xyBytes[40];
    for (int i = 0; i < 10; ++i) {
        const std::int32_t v = xy[i];
        xyBytes[i * 4 + 0] = static_cast<std::uint8_t>((v >> 24) & 0xFF);
        xyBytes[i * 4 + 1] = static_cast<std::uint8_t>((v >> 16) & 0xFF);
        xyBytes[i * 4 + 2] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
        xyBytes[i * 4 + 3] = static_cast<std::uint8_t>(v & 0xFF);
    }
    writeRec(f, 0x1003, xyBytes, 40);
    writeEmptyRec(f, 0x1100); // ENDEL
    writeEmptyRec(f, 0x0700); // ENDSTR
}

bool writeFixtureGds(const std::string &path)
{
    FILE *f = std::fopen(path.c_str(), "wb");
    if (!f) {
        return false;
    }

    writeInt16(f, 0x0002, 600);
    writeEmptyRec(f, 0x0102);
    writeString(f, 0x0206, "orient_test");
    writeUnits(f);

    writeRectCell(f, "PAD");

    writeEmptyRec(f, 0x0502); // TOP
    writeString(f, 0x0606, "TOP");

    struct Inst {
        std::uint16_t strans;
        double angle;
        std::int32_t x;
        std::int32_t y;
    };
    // Standard GDS: angle in ANGLE record, reflection in STRANS bit15.
    // ROOM mirrors follow KLayout (m0→MY, m45→MY90, m90→MX, m135→MX90); see Room #21.
    const Inst insts[] = {
        {0x0000, 0.0, 0, 0},       // R0
        {0x0000, 90.0, 200, 0},    // R90
        {0x0000, 180.0, 400, 0},   // R180
        {0x0000, 270.0, 600, 0},   // R270
        {0x8000, 0.0, 0, 200},     // MY  (KLayout m0)
        {0x8000, 90.0, 200, 200},  // MY90 (KLayout m45)
        {0x8000, 180.0, 400, 200}, // MX  (KLayout m90)
        {0x8000, 270.0, 600, 200}, // MX90 (KLayout m135)
    };
    for (const Inst &inst : insts) {
        writeEmptyRec(f, 0x0A00); // SREF
        writeString(f, 0x1206, "PAD");
        writeInt16(f, 0x1A01, static_cast<std::int16_t>(inst.strans));
        if (inst.angle != 0.0) {
            writeGdsReal(f, 0x1C05, inst.angle);
        }
        writeXY1(f, inst.x, inst.y);
        writeEmptyRec(f, 0x1100);
    }

    writeEmptyRec(f, 0x0700);
    writeEmptyRec(f, 0x0400);
    std::fclose(f);
    return true;
}

const char *orientName(room::Orient o)
{
    switch (o) {
    case room::Orient::R0: return "R0";
    case room::Orient::R90: return "R90";
    case room::Orient::R180: return "R180";
    case room::Orient::R270: return "R270";
    case room::Orient::MX: return "MX";
    case room::Orient::MX90: return "MX90";
    case room::Orient::MY: return "MY";
    case room::Orient::MY90: return "MY90";
    }
    return "?";
}

bool expectOrient(const room::Database &db, std::size_t index, room::Orient want)
{
    const room::Cell *top = db.lib().findCell("TOP");
    if (!top) {
        std::cerr << "TOP cell missing\n";
        return false;
    }
    const room::CellContent *content = top->findContent(room::ViewType::Layout);
    if (!content) {
        std::cerr << "TOP layout missing\n";
        return false;
    }
    const auto &insts = content->block().instances();
    if (index >= insts.size()) {
        std::cerr << "instance " << index << " missing (have " << insts.size() << ")\n";
        return false;
    }
    const room::Orient got = insts[index].transform().orient;
    if (got != want) {
        std::cerr << "instance " << index << ": got " << orientName(got) << " want "
                  << orientName(want) << "\n";
        return false;
    }
    return true;
}

} // namespace

int main(int argc, char *argv[])
{
    if (argc != 4) {
        std::cerr << "Usage: " << argv[0] << " <fixture.gds> <roundtrip.gds> <out.room>\n";
        return 1;
    }

    const std::string fixture = argv[1];
    const std::string roundtrip = argv[2];
    const std::string roomPath = argv[3];

    if (!writeFixtureGds(fixture)) {
        std::cerr << "cannot write fixture " << fixture << "\n";
        return 2;
    }

    room::GdsImporter importer;
    room::Database db = importer.importFile(fixture);
    if (!importer.errors().empty()) {
        for (const auto &e : importer.errors()) {
            std::cerr << "import error: " << e << "\n";
        }
        return 3;
    }

    const room::Orient expected[] = {
        room::Orient::R0,   room::Orient::R90,  room::Orient::R180, room::Orient::R270,
        room::Orient::MY,   room::Orient::MY90, room::Orient::MX,   room::Orient::MX90,
    };
    for (std::size_t i = 0; i < 8; ++i) {
        if (!expectOrient(db, i, expected[i])) {
            return 4;
        }
    }
    std::cout << "PASS GdsImporter reads standard ANGLE/STRANS orients\n";

    db.saveToFile(roomPath, room::ViewType::Layout);
    room::GdsExporter exporter;
    exporter.exportFile(db, roundtrip);
    if (!exporter.errors().empty()) {
        for (const auto &e : exporter.errors()) {
            std::cerr << "export error: " << e << "\n";
        }
        return 5;
    }

    room::Database again = importer.importFile(roundtrip);
    if (!importer.errors().empty()) {
        for (const auto &e : importer.errors()) {
            std::cerr << "reimport error: " << e << "\n";
        }
        return 6;
    }
    for (std::size_t i = 0; i < 8; ++i) {
        if (!expectOrient(again, i, expected[i])) {
            return 7;
        }
    }
    std::cout << "PASS GDS->ROOM->GDS orient round-trip\n";
    return 0;
}
