// OASIS PROPERTY records (28/29) must attach to shapes (Room issue #19).
// Mirrors KLayout's S_GDS_PROPERTY encoding for numeric GDS attrs.

#include "database.h"
#include "gds_property_codec.h"
#include "oas_reader.h"
#include "shape.h"

#include <cstdint>
#include <cstdio>
#include <iostream>
#include <optional>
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

std::vector<std::uint8_t> makePortShapeOas()
{
    std::vector<std::uint8_t> file;
    const char magic[] = "%SEMI-OASIS\r\n";
    file.insert(file.end(), magic, magic + sizeof(magic) - 1);

    // START
    std::vector<std::uint8_t> start;
    appendUInt(start, 1);
    appendOasString(start, "1.0");
    appendUInt(start, 0);
    appendUInt(start, 1000);
    appendUInt(start, 0); // tables not at end; offsets present
    for (int i = 0; i < 12; ++i) {
        appendUInt(start, 0);
    }
    file.insert(file.end(), start.begin(), start.end());

    // PROPNAME explicit ref 0 = S_GDS_PROPERTY
    {
        std::vector<std::uint8_t> rec;
        appendUInt(rec, 8);
        appendOasString(rec, "S_GDS_PROPERTY");
        appendUInt(rec, 0);
        file.insert(file.end(), rec.begin(), rec.end());
    }

    // PROPSTRING explicit ref 0 = port settings string
    const std::string portValue = "port:dir=Z;from=Metal1;to=Metal5;z0=50;v=1";
    {
        std::vector<std::uint8_t> rec;
        appendUInt(rec, 10);
        appendOasString(rec, portValue);
        appendUInt(rec, 0);
        file.insert(file.end(), rec.begin(), rec.end());
    }

    // CELLNAME implicit → ref 0 = TOP
    {
        std::vector<std::uint8_t> rec;
        appendUInt(rec, 3);
        appendOasString(rec, "TOP");
        file.insert(file.end(), rec.begin(), rec.end());
    }

    // CELL ref 0
    {
        std::vector<std::uint8_t> rec;
        appendUInt(rec, 13);
        appendUInt(rec, 0);
        file.insert(file.end(), rec.begin(), rec.end());
    }

    // RECTANGLE layer 201/0, box (0,0)-(1000,2000)
    {
        std::vector<std::uint8_t> rec;
        appendUInt(rec, 20);
        rec.push_back(0x7B); // L D W H X Y
        appendUInt(rec, 201);
        appendUInt(rec, 0);
        appendUInt(rec, 1000);
        appendUInt(rec, 2000);
        appendSInt(rec, 0);
        appendSInt(rec, 0);
        file.insert(file.end(), rec.begin(), rec.end());
    }

    // PROPERTY 28: S_GDS_PROPERTY [200, portValue] via name ref + value string ref
    // info: S=1, N=1, C=1, V=0, UUUU=2 → 0x27
    {
        std::vector<std::uint8_t> rec;
        appendUInt(rec, 28);
        rec.push_back(0x27);
        appendUInt(rec, 0); // propname ref
        appendUInt(rec, 8); // unsigned integer type
        appendUInt(rec, 200);
        appendUInt(rec, 13); // a-string by reference
        appendUInt(rec, 0);
        file.insert(file.end(), rec.begin(), rec.end());
    }

    // END
    {
        std::vector<std::uint8_t> end;
        appendUInt(end, 2);
        constexpr std::uint64_t padLen = 252;
        appendUInt(end, padLen);
        end.insert(end.end(), padLen, 0);
        appendUInt(end, 0);
        file.insert(file.end(), end.begin(), end.end());
    }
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

std::optional<std::string> findGdsProp200(const std::vector<room::Property> &props)
{
    for (const room::Property &prop : props) {
        if (!room::gds_prop::isGdsProperty(prop)) {
            continue;
        }
        const std::optional<std::int16_t> attr = room::gds_prop::attrOf(prop);
        if (attr && *attr == 200) {
            return prop.value;
        }
    }
    return std::nullopt;
}

} // namespace

int main(int argc, char **argv)
{
    const std::string path = (argc > 1) ? argv[1] : std::string("oas_shape_properties.oas");
    if (!writeFile(path, makePortShapeOas())) {
        std::cerr << "cannot write " << path << '\n';
        return 1;
    }

    room::Database db;
    room::OasReader reader(path);
    if (!reader.importDatabase(db, "oas_props")) {
        std::cerr << "importDatabase failed\n";
        for (const std::string &e : reader.errors()) {
            std::cerr << "  " << e << '\n';
        }
        return 2;
    }

    const room::Cell *cell = db.lib().findCell("TOP");
    if (cell == nullptr) {
        std::cerr << "missing cell TOP\n";
        return 3;
    }
    const room::CellContent *content = cell->findContent(room::ViewType::Layout);
    if (content == nullptr || content->block().shapes().empty()) {
        std::cerr << "missing shapes in TOP\n";
        return 4;
    }

    const std::optional<std::string> value = findGdsProp200(content->block().shapes().front().properties());
    if (!value) {
        std::cerr << "shape missing gds.prop.200\n";
        for (const room::Property &prop : content->block().shapes().front().properties()) {
            std::cerr << "  " << prop.name << " = " << prop.value << '\n';
        }
        return 5;
    }
    if (*value != "s:port:dir=Z;from=Metal1;to=Metal5;z0=50;v=1") {
        std::cerr << "unexpected property value: " << *value << '\n';
        return 6;
    }

    std::cout << "oas_shape_properties OK\n";
    return 0;
}
