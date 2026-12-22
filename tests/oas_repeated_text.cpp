// Room issue #25: OASIS TEXT repetitions must keep every copy, and texttype is not a height.

#include "database.h"
#include "oas_reader.h"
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

void appendRecord(std::vector<std::uint8_t> &file, const std::vector<std::uint8_t> &rec)
{
    file.insert(file.end(), rec.begin(), rec.end());
}

std::vector<std::uint8_t> makeRepeatedTextOas()
{
    std::vector<std::uint8_t> file;
    const char magic[] = "%SEMI-OASIS\r\n";
    file.insert(file.end(), magic, magic + sizeof(magic) - 1);

    std::vector<std::uint8_t> start;
    appendUInt(start, 1);
    appendOasString(start, "1.0");
    appendUInt(start, 0);
    appendUInt(start, 1000);
    appendUInt(start, 0);
    for (int i = 0; i < 12; ++i) {
        appendUInt(start, 0);
    }
    appendRecord(file, start);

    {
        std::vector<std::uint8_t> rec;
        appendUInt(rec, 3);
        appendOasString(rec, "TOP");
        appendRecord(file, rec);
    }
    {
        std::vector<std::uint8_t> rec;
        appendUInt(rec, 13);
        appendUInt(rec, 0);
        appendRecord(file, rec);
    }

    // TEXT: C X Y R T L, string VDD, layer 134, texttype 25, origin, x-repetition of 4.
    {
        std::vector<std::uint8_t> rec;
        appendUInt(rec, 19);
        rec.push_back(0x5F);
        appendOasString(rec, "VDD");
        appendUInt(rec, 134);
        appendUInt(rec, 25);
        appendSInt(rec, 0);
        appendSInt(rec, 0);
        appendUInt(rec, 2); // repetition type 2
        appendUInt(rec, 2); // dimension: count = 2 + 2
        appendUInt(rec, 5000);
        appendRecord(file, rec);
    }

    // Single text OUT, texttype 25, no repetition.
    {
        std::vector<std::uint8_t> rec;
        appendUInt(rec, 19);
        rec.push_back(0x5B); // C X Y T L
        appendOasString(rec, "OUT");
        appendUInt(rec, 134);
        appendUInt(rec, 25);
        appendSInt(rec, 0);
        appendSInt(rec, 19000);
        appendRecord(file, rec);
    }

    {
        std::vector<std::uint8_t> end;
        appendUInt(end, 2);
        constexpr std::uint64_t padLen = 252;
        appendUInt(end, padLen);
        end.insert(end.end(), padLen, 0);
        appendUInt(end, 0);
        appendRecord(file, end);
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

} // namespace

int main(int argc, char **argv)
{
    const std::string path = (argc > 1) ? argv[1] : std::string("oas_repeated_text.oas");
    if (!writeFile(path, makeRepeatedTextOas())) {
        std::cerr << "cannot write " << path << '\n';
        return 1;
    }

    room::Database db;
    room::OasReader reader(path);
    if (!reader.importDatabase(db, "oas_text")) {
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
    if (content == nullptr) {
        std::cerr << "missing layout\n";
        return 4;
    }

    int vdd = 0;
    int out = 0;
    for (const room::Shape &shape : content->block().shapes()) {
        const room::Shape::TextData *text = shape.text();
        if (text == nullptr) {
            continue;
        }
        if (text->height != 0) {
            std::cerr << "text height " << text->height << " for " << text->text << '\n';
            return 5;
        }
        if (text->text == "VDD") {
            ++vdd;
        } else if (text->text == "OUT") {
            ++out;
        }
    }
    if (vdd != 4 || out != 1) {
        std::cerr << "texts VDD=" << vdd << " OUT=" << out << '\n';
        return 6;
    }

    std::cout << "oas_repeated_text OK\n";
    return 0;
}
