// Qucs→ROOM→Qucs must keep PDK Lib pin offsets and original Qucs types (Room #23).

#include "database.h"
#include "qucs_exporter.h"
#include "qucs_importer.h"

#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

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

bool containsLine(const std::string &text, const std::string &needle)
{
    return text.find(needle) != std::string::npos;
}

const char kNmosSch[] = R"SCH(
<Qucs Schematic 24.4.1>
<Properties>
  <View=0,0,800,800,1,0,0>
  <Grid=10,10,1>
  <DataSet=nmos.dat>
  <DataDisplay=nmos.dpl>
  <OpenDisplay=0>
  <Script=nmos.m>
  <RunScript=0>
  <showFrame=0>
</Properties>
<Symbol>
</Symbol>
<Components>
  <Lib sg13_lv_nmos1 1 270 750 50 -20 0 0 "IHP_PDK_nonlinear_components" 0 "sg13_lv_nmos" 0 "0.15u" 1 "0.15u" 1 "1" 1 "1" 1 "1" 1>
  <Vdc V1 1 160 800 18 -26 0 1 "1 V" 1>
  <GND * 1 160 840 0 0 0 0>
  <GND * 1 270 840 0 0 0 0>
  <GND * 1 330 840 0 0 0 0>
</Components>
<Wires>
  <270 670 270 720 "" 0 0 0 "">
  <160 750 240 750 "" 0 0 0 "">
  <160 750 160 770 "" 0 0 0 "">
  <270 780 270 840 "" 0 0 0 "">
  <290 750 330 750 "" 0 0 0 "">
  <160 830 160 840 "" 0 0 0 "">
</Wires>
<Diagrams>
</Diagrams>
<Paintings>
</Paintings>
)SCH";

const char kSpiceParSch[] = R"SCH(
<Qucs Schematic 25.1.2>
<Properties>
  <View=0,0,800,800,1,0,0>
  <Grid=10,10,1>
  <DataSet=diode.dat>
  <DataDisplay=diode.dpl>
  <OpenDisplay=0>
  <Script=diode.m>
  <RunScript=0>
  <showFrame=0>
</Properties>
<Symbol>
</Symbol>
<Components>
  <SpicePar SpicePar1 1 330 120 -28 16 0 0 "Nx=1" 1>
  <Lib schottky_nbl2 1 320 570 -37 45 0 0 "IHP_PDK_nonlinear_components" 0 "schottky_nbl1" 0 "{Nx}" 1 "1" 1>
  <GND * 1 320 690 0 0 0 0>
</Components>
<Wires>
  <320 600 320 690 "" 0 0 0 "">
</Wires>
<Diagrams>
</Diagrams>
<Paintings>
</Paintings>
)SCH";

const char kTypesSch[] = R"SCH(
<Qucs Schematic 25.2.0>
<Properties>
  <View=0,0,800,800,1,0,0>
  <Grid=10,10,1>
  <DataSet=types.dat>
  <DataDisplay=types.dpl>
  <OpenDisplay=0>
  <Script=types.m>
  <RunScript=0>
  <showFrame=0>
</Properties>
<Symbol>
</Symbol>
<Components>
  <cmomi C1 1 220 210 -27 23 0 0 "cap_cmomi" 0 "X" 0 "10.0" 1 "70.0" 1>
  <S4Q_V V1 1 170 610 18 -26 0 1 "pwl(0 -1.2 400ns 1.2)" 1 "" 0 "" 0>
  <.CUSTOMSIM CUSTOM1 1 110 210 0 32 0 0 "save all\ntran 0.1n 400n" 1 "V(P)" 0 "out.raw" 0>
  <MC_N C2 1 380 640 -118 -11 0 3 "X" 0 "sg13_moscap_n" 0 "1.0" 1 "1.0" 1>
  <sg13g2_inv_1 X1 1 500 200 0 0 0 0>
  <GND * 1 170 760 0 0 0 0>
</Components>
<Wires>
  <170 640 170 760 "" 0 0 0 "">
</Wires>
<Diagrams>
</Diagrams>
<Paintings>
</Paintings>
)SCH";

const char kIsolboxSch[] = R"SCH(
<Qucs Schematic 25.1.2>
<Properties>
  <View=0,0,800,800,1,0,0>
  <Grid=10,10,1>
  <DataSet=isol.dat>
  <DataDisplay=isol.dpl>
  <OpenDisplay=0>
  <Script=isol.m>
  <RunScript=0>
  <showFrame=0>
</Properties>
<Symbol>
</Symbol>
<Components>
  <Lib isolbox1 1 300 750 20 -60 0 0 "IHP_PDK_nonlinear_components" 0 "isolbox" 0 "{size}" 1 "{size}" 1>
  <SpicePar SpicePar1 1 310 170 -28 18 0 0 "size=3u" 1>
  <GND * 1 300 850 0 0 0 0>
</Components>
<Wires>
  <300 600 300 660 "" 0 0 0 "">
  <300 780 300 850 "" 0 0 0 "">
  <240 720 300 720 "nwell_net" 200 790 13 "">
</Wires>
<Diagrams>
</Diagrams>
<Paintings>
</Paintings>
)SCH";

int roundtrip(const std::string &outDir, const std::string &stem, const char *sch, std::string &exported)
{
    const std::string schPath = outDir + "/" + stem + ".sch";
    const std::string roomPath = outDir + "/" + stem + ".schematic.room";
    const std::string outPath = outDir + "/" + stem + "_rt.sch";
    if (!writeText(schPath, sch)) {
        std::cerr << "cannot write " << schPath << '\n';
        return 1;
    }

    room::QucsImporter::Options opts;
    opts.libName = "qucs_issue23";
    room::QucsImporter importer(opts);
    room::Database db = importer.importFile(schPath);
    if (!importer.errors().empty()) {
        for (const auto &e : importer.errors()) {
            std::cerr << stem << " import: " << e << '\n';
        }
        return 2;
    }
    db.saveToFile(roomPath, room::ViewType::Schematic);

    room::QucsExporter exporter;
    exporter.exportCell(db, db.lib().cells().front().name(), outPath);
    if (!exporter.errors().empty()) {
        for (const auto &e : exporter.errors()) {
            std::cerr << stem << " export: " << e << '\n';
        }
        return 3;
    }
    exported = readText(outPath);
    return 0;
}

} // namespace

int main(int argc, char **argv)
{
    const std::string outDir = (argc > 1) ? argv[1] : std::string("build/tests/qucs_issue23");
    ensureDirectory(outDir);

    std::string nmos;
    if (const int rc = roundtrip(outDir, "dc_lv_nmos", kNmosSch, nmos)) {
        return rc;
    }
    if (!containsLine(nmos, "<270 670 270 720") || !containsLine(nmos, "<160 750 240 750")
        || !containsLine(nmos, "<270 780 270 840") || containsLine(nmos, "<290 670 290 720")
        || containsLine(nmos, "<250 750 250 750") || containsLine(nmos, "<250 750 240 750")) {
        std::cerr << "FET wires moved off Qucs pin offsets:\n" << nmos << '\n';
        return 4;
    }
    if (!containsLine(nmos, "<Lib sg13_lv_nmos1")) {
        std::cerr << "FET Lib instance lost:\n" << nmos << '\n';
        return 5;
    }

    std::string isol;
    if (const int rc = roundtrip(outDir, "dc_isolbox", kIsolboxSch, isol)) {
        return rc;
    }
    if (!containsLine(isol, "<300 600 300 660") || !containsLine(isol, "<240 720 300 720")
        || containsLine(isol, "<300 600 300 690") || containsLine(isol, "<240 750 300 750")) {
        std::cerr << "isolbox wires moved off Qucs pin offsets:\n" << isol << '\n';
        return 6;
    }
    if (!containsLine(isol, "<SpicePar SpicePar1") || containsLine(isol, "<Sub SpicePar1")) {
        std::cerr << "isolbox SpicePar became Sub:\n" << isol << '\n';
        return 7;
    }

    std::string spicePar;
    if (const int rc = roundtrip(outDir, "dc_schottkydiode", kSpiceParSch, spicePar)) {
        return rc;
    }
    if (!containsLine(spicePar, "<SpicePar SpicePar1") || containsLine(spicePar, "<Sub SpicePar1")
        || !containsLine(spicePar, "\"Nx=1\"")) {
        std::cerr << "SpicePar was not preserved:\n" << spicePar << '\n';
        return 8;
    }

    std::string types;
    if (const int rc = roundtrip(outDir, "qucs_types", kTypesSch, types)) {
        return rc;
    }
    if (!containsLine(types, "<cmomi C1") || !containsLine(types, "<S4Q_V V1")
        || !containsLine(types, "<.CUSTOMSIM CUSTOM1") || !containsLine(types, "<MC_N C2")
        || !containsLine(types, "<sg13g2_inv_1 X1") || containsLine(types, "<Sub ")) {
        std::cerr << "Qucs/PDK types rewritten:\n" << types << '\n';
        return 9;
    }
    if (!containsLine(types, "save all\\ntran 0.1n 400n")) {
        std::cerr << ".CUSTOMSIM script newlines lost:\n" << types << '\n';
        return 10;
    }

    std::cout << "qucs_pdk_roundtrip OK\n";
    return 0;
}
