// OASIS PROPSTRING records (9/10) must not become cell names (Room issue #13).

#include "database.h"
#include "oas_reader.h"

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

std::vector<std::uint8_t> makeOasWithLeadingPropString()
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
    file.insert(file.end(), start.begin(), start.end());

    // PROPSTRING implicit — previously stole cell-name ref 0.
    std::vector<std::uint8_t> prop;
    appendUInt(prop, 9);
    appendOasString(prop, "LIB=Basic");
    file.insert(file.end(), prop.begin(), prop.end());

    std::vector<std::uint8_t> cellName;
    appendUInt(cellName, 3);
    appendOasString(cellName, "CIRCLE");
    file.insert(file.end(), cellName.begin(), cellName.end());

    std::vector<std::uint8_t> cell;
    appendUInt(cell, 13);
    appendUInt(cell, 0);
    file.insert(file.end(), cell.begin(), cell.end());

    std::vector<std::uint8_t> end;
    appendUInt(end, 2);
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

} // namespace

int main(int argc, char **argv)
{
    const std::string path = (argc > 1) ? argv[1] : std::string("oas_propstring.oas");
    if (!writeFile(path, makeOasWithLeadingPropString())) {
        std::cerr << "cannot write " << path << '\n';
        return 1;
    }

    room::OasReader reader(path);
    room::OasHierarchy hier;
    if (!reader.readHierarchy(hier)) {
        std::cerr << "readHierarchy failed\n";
        for (const std::string &e : reader.errors()) {
            std::cerr << "  " << e << '\n';
        }
        return 2;
    }

    if (hier.allCells.count("LIB=Basic") != 0) {
        std::cerr << "PROPSTRING 'LIB=Basic' was treated as a cell name\n";
        return 3;
    }
    if (hier.allCells.count("CIRCLE") == 0) {
        std::cerr << "missing cell CIRCLE; cells:";
        for (const std::string &n : hier.allCells) {
            std::cerr << ' ' << n;
        }
        std::cerr << '\n';
        return 4;
    }
    if (hier.allCells.size() != 1) {
        std::cerr << "expected 1 cell, got " << hier.allCells.size() << '\n';
        return 5;
    }

    room::Database db;
    room::OasReader importer(path);
    if (!importer.importDatabase(db, "oas_import")) {
        std::cerr << "importDatabase failed\n";
        for (const std::string &e : importer.errors()) {
            std::cerr << "  " << e << '\n';
        }
        return 6;
    }
    if (db.lib().findCell("CIRCLE") == nullptr) {
        std::cerr << "imported library has no CIRCLE\n";
        return 7;
    }
    if (db.lib().findCell("LIB=Basic") != nullptr) {
        std::cerr << "imported library still has PROPSTRING as a cell\n";
        return 8;
    }

    std::cout << "oas_propstring_not_cellname OK\n";
    return 0;
}
