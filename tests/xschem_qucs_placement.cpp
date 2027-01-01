// Sources, capacitors, inductors and diodes of Xschem's devices library keep their connections in the
// Qucs export: for every rotation, with and without flip, each Qucs port lies on the Xschem pin it
// stands for. Qucs places a component by mirroring it first and turning it until its stored number of
// quarter turns is reached; the mirroring also turns the count of the constructor's quarter around.
// Usage: xschem_qucs_placement

#include "database.h"
#include "qucs_exporter.h"
#include "xschem_format.h"
#include "xschem_importer.h"

#include <cmath>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using Point = std::pair<int, int>;

struct Part {
    std::string symbol;
    std::string attributes;
    std::string qucsType;
    bool constructorTurn;       // the Qucs constructor calls rotate() ("fix historical flaw")
    std::vector<Point> ports;   // Qucs ports as declared, in the order of the Xschem pins (top, bottom)
};

// Qucs Component::rotate: a quarter turn counter-clockwise (y points down).
Point turned(Point p) { return {p.second, -p.first}; }

// Where Qucs puts a port of a component with the stored mirror and rotate fields.
Point qucsPort(Point p, bool constructorTurn, int mirror, int rotate)
{
    int count = 0;
    if (constructorTurn) {
        p = turned(p);
        count = 1;
    }
    if (mirror != 0) {
        p.second = -p.second;
        count = (count * 3) & 3;
    }
    for (; count != (rotate & 3); count = (count + 1) & 3) {
        p = turned(p);
    }
    return p;
}

// The exported component line of the only part in a schematic.
std::string exportedLine(const Part &part, int rotate, int flip)
{
    const std::string text = "v {xschem version=3.4.5 file_version=1.2}\nG {}\nK {}\nV {}\nS {}\nE {}\nC {devices/" +
                             part.symbol + "} 0 0 " + std::to_string(rotate) + " " + std::to_string(flip) + " {" +
                             part.attributes + "}\n";
    room::XschemImporter importer;
    const room::Database db = importer.importText(text, ".sch", "part");
    if (!importer.errors().empty()) {
        throw std::runtime_error("import: " + importer.errors().front());
    }
    std::istringstream lines(room::QucsExporter().exportCellToString(db, "part"));
    for (std::string line; std::getline(lines, line);) {
        if (line.rfind("<" + part.qucsType + " ", 0) == 0) {
            return line;
        }
    }
    return {};
}

} // namespace

int main()
{
    const std::vector<Point> plusRight = {{30, 0}, {-30, 0}};
    const std::vector<Point> plusLeft = {{-30, 0}, {30, 0}};
    // Both sources declare the port at (30, 0) first; Idc writes its second port as the first node.
    const std::vector<Part> parts = {
        {"vsource.sym", "name=V1 value=3", "Vdc", true, plusRight},
        {"isource.sym", "name=I0 value=1u", "Idc", true, plusLeft},
        {"capa.sym", "name=C1 value=1p", "C", false, plusLeft},
        {"ind.sym", "name=L1 value=1n", "L", false, plusLeft},
        {"diode.sym", "name=D1 model=D1N914 area=1", "DIODE_SPICE", false, plusLeft},
    };
    const std::vector<Point> xschemPins = {{0, -30}, {0, 30}};
    int failures = 0;
    for (const Part &part : parts) {
        for (int rotate = 0; rotate < 4; ++rotate) {
            for (int flip = 0; flip < 2; ++flip) {
                const std::string line = exportedLine(part, rotate, flip);
                // <type name active x y textX textY mirror rotate "..." 1 ...>
                std::istringstream fields(line);
                std::string type, name;
                int active = 0, x = 0, y = 0, textX = 0, textY = 0, mirror = 0, turns = 0;
                bool ok = static_cast<bool>(fields >> type >> name >> active >> x >> y >> textX >> textY >> mirror >> turns);
                for (std::size_t k = 0; ok && k < xschemPins.size(); ++k) {
                    const auto pin = room::xschem::placeSymbolPoint(xschemPins[k].first, xschemPins[k].second, 0, 0, rotate, flip);
                    const Point port = qucsPort(part.ports[k], part.constructorTurn, mirror, turns);
                    ok = port == Point{static_cast<int>(std::lround(pin.first)), static_cast<int>(std::lround(pin.second))};
                }
                if (part.qucsType == "DIODE_SPICE" && line.find("\"D1N914 area=1\"") == std::string::npos) {
                    ok = false;
                }
                std::cout << (ok ? "PASS " : "FAIL ") << part.symbol << " rotate " << rotate << " flip " << flip
                          << (ok ? "" : ": " + (line.empty() ? std::string("not exported") : line)) << '\n';
                failures += ok ? 0 : 1;
            }
        }
    }
    return failures == 0 ? 0 : 1;
}
