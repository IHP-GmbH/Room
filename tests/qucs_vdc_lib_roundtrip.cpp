// Qucs→ROOM→Qucs must not short Vdc nets or drop <Lib> parameters (Room #20).

#include "database.h"
#include "qucs_exporter.h"
#include "qucs_importer.h"
#include "shape.h"

#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>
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

bool writeText(const std::string &path, const std::string &text)
{
    std::ofstream out(path, std::ios::binary);
    if (!out) {
        return false;
    }
    out << text;
    return static_cast<bool>(out);
}

std::string readText(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

const std::string *prop(const std::vector<room::Property> &props, const std::string &name)
{
    for (const room::Property &p : props) {
        if (p.name == name) {
            return &p.value;
        }
    }
    return nullptr;
}

std::string wireLabel(const room::Shape &shape)
{
    if (const std::string *lab = prop(shape.properties(), "lab")) {
        return *lab;
    }
    if (const std::string *label = prop(shape.properties(), "label")) {
        return *label;
    }
    return {};
}

const char kDividerSch[] = R"SCH(
<Qucs Schematic 24.4.1>
<Properties>
  <View=0,0,800,800,1,0,0>
  <Grid=10,10,1>
  <DataSet=rc.dat>
  <DataDisplay=rc.dpl>
  <OpenDisplay=0>
  <Script=rc.m>
  <RunScript=0>
  <showFrame=0>
</Properties>
<Symbol>
</Symbol>
<Components>
  <Vdc V1 1 100 200 18 -26 0 1 "1 V" 1>
  <GND * 1 100 280 0 0 0 0>
  <R R1 1 200 120 -26 15 0 0 "1 kOhm" 1 "26.85" 0 "0.0" 0 "0.0" 0 "26.85" 0 "european" 0>
  <R R2 1 300 200 15 -26 0 1 "2 kOhm" 1 "26.85" 0 "0.0" 0 "0.0" 0 "26.85" 0 "european" 0>
  <GND * 1 300 280 0 0 0 0>
  <.DC DC1 1 400 100 0 46 0 0 "26.85" 0 "0.001" 0 "1 pA" 0 "1 uV" 0 "no" 0 "150" 0 "no" 0 "none" 0 "CroutLU" 0>
</Components>
<Wires>
  <100 120 100 170 "" 0 0 0 "">
  <100 120 170 120 "" 0 0 0 "">
  <230 120 300 120 "out" 270 90 20 "">
  <300 120 300 170 "" 0 0 0 "">
  <100 230 100 280 "" 0 0 0 "">
  <300 230 300 280 "" 0 0 0 "">
</Wires>
<Diagrams>
</Diagrams>
<Paintings>
</Paintings>
)SCH";

const char kLibSch[] = R"SCH(
<Qucs Schematic 24.4.1>
<Properties>
  <View=0,0,800,800,1,0,0>
  <Grid=10,10,1>
  <DataSet=lib.dat>
  <DataDisplay=lib.dpl>
  <OpenDisplay=0>
  <Script=lib.m>
  <RunScript=0>
  <showFrame=0>
</Properties>
<Symbol>
</Symbol>
<Components>
  <Lib cap_cmim1 1 200 200 -26 15 0 0 "IHP_PDK_basic_components" 0 "cap_cmim" 0 "70u" 1 "70u" 1>
  <GND * 1 200 280 0 0 0 0>
</Components>
<Wires>
  <200 230 200 280 "" 0 0 0 "">
</Wires>
<Diagrams>
</Diagrams>
<Paintings>
</Paintings>
)SCH";

} // namespace

int main(int argc, char **argv)
{
    const std::string outDir = (argc > 1) ? argv[1] : std::string("build/tests/qucs_issue20");
    ensureDirectory(outDir);

    const std::string dividerPath = outDir + "/rc_divider.sch";
    const std::string libPath = outDir + "/lib_cap.sch";
    const std::string dividerRoom = outDir + "/rc_divider.schematic.room";
    const std::string libRoom = outDir + "/lib_cap.schematic.room";
    const std::string dividerOut = outDir + "/rc_divider_roundtrip.sch";
    const std::string libOut = outDir + "/lib_cap_roundtrip.sch";

    if (!writeText(dividerPath, kDividerSch) || !writeText(libPath, kLibSch)) {
        std::cerr << "cannot write fixtures\n";
        return 1;
    }

    room::QucsImporter::Options opts;
    opts.libName = "qucs_issue20";
    room::QucsImporter importer(opts);
    room::Database divider = importer.importFile(dividerPath);
    if (!importer.errors().empty()) {
        for (const auto &e : importer.errors()) {
            std::cerr << "divider import: " << e << '\n';
        }
        return 2;
    }

    const room::Cell *cell = divider.lib().findCell(divider.lib().cells().front().name());
    const room::CellContent *sch = cell ? cell->findContent(room::ViewType::Schematic) : nullptr;
    if (sch == nullptr) {
        std::cerr << "no schematic after divider import\n";
        return 3;
    }

    int v1Labels = 0;
    for (const room::Shape &shape : sch->block().shapes()) {
        if (shape.type() != room::Shape::Type::Path) {
            continue;
        }
        if (wireLabel(shape) == "V1") {
            ++v1Labels;
        }
    }
    if (v1Labels >= 2) {
        std::cerr << "Vdc short: " << v1Labels << " wires labeled V1\n";
        return 4;
    }

    divider.saveToFile(dividerRoom, room::ViewType::Schematic);
    room::QucsExporter exporter;
    exporter.exportCell(divider, cell->name(), dividerOut);
    if (!exporter.errors().empty()) {
        for (const auto &e : exporter.errors()) {
            std::cerr << "divider export: " << e << '\n';
        }
        return 5;
    }

    const std::string dividerText = readText(dividerOut);
    // After round-trip, both ends of V1 must not share the same forced net name.
    // Count wire lines that literally use label V1 (excluding the component name).
    int wireV1 = 0;
    {
        std::istringstream in(dividerText);
        std::string line;
        bool inWires = false;
        while (std::getline(in, line)) {
            if (line.find("<Wires>") != std::string::npos) {
                inWires = true;
                continue;
            }
            if (line.find("</Wires>") != std::string::npos) {
                inWires = false;
                continue;
            }
            if (inWires && line.find("\"V1\"") != std::string::npos) {
                ++wireV1;
            }
        }
    }
    if (wireV1 >= 2) {
        std::cerr << "round-trip still has " << wireV1 << " wires labeled V1\n";
        return 6;
    }

    room::QucsImporter importer2(opts);
    room::Database libDb = importer2.importFile(libPath);
    if (!importer2.errors().empty()) {
        for (const auto &e : importer2.errors()) {
            std::cerr << "lib import: " << e << '\n';
        }
        return 7;
    }
    const std::string libCell = libDb.lib().cells().front().name();
    libDb.saveToFile(libRoom, room::ViewType::Schematic);
    room::QucsExporter exporter2;
    exporter2.exportCell(libDb, libCell, libOut);
    if (!exporter2.errors().empty()) {
        for (const auto &e : exporter2.errors()) {
            std::cerr << "lib export: " << e << '\n';
        }
        return 8;
    }

    const std::string libText = readText(libOut);
    if (libText.find("\"70u\"") == std::string::npos) {
        std::cerr << "Lib params lost; export was:\n" << libText << '\n';
        return 9;
    }
    if (libText.find("cap_cmim") == std::string::npos
        || libText.find("IHP_PDK_basic_components") == std::string::npos) {
        std::cerr << "Lib identity lost; export was:\n" << libText << '\n';
        return 10;
    }
    // Must not substitute the library path as a device parameter (old bug).
    const auto libLine = libText.find("<Lib ");
    if (libLine != std::string::npos) {
        const auto end = libText.find('>', libLine);
        const std::string line = libText.substr(libLine, end - libLine);
        // param values after component name should include 70u twice, not a path as 3rd value.
        const auto comp = line.find("\"cap_cmim\"");
        if (comp != std::string::npos) {
            const std::string after = line.substr(comp);
            if (after.find("IHP_PDK_basic_components") != std::string::npos
                && after.find("70u") == std::string::npos) {
                std::cerr << "Lib line reused library path as value: " << line << '\n';
                return 11;
            }
        }
    }

    std::cout << "qucs_vdc_lib_roundtrip OK\n";
    return 0;
}
