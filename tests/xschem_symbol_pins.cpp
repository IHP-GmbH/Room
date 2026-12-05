// With a library path, the converter reads each instance's symbol as Xschem finds it (embedded,
// library folders, the schematic's folder), places its pins with the instance's rotation and flip,
// makes a pin lying on a wire a term of that wire's net, and stores a net where pins of two or more
// instances touch without a wire. Nets carry the names Xschem's netlister gives them. A symbol it
// cannot find fails the conversion. Without a library path symbols are not read.
//
// Usage: xschem_symbol_pins <fixture library folder> <scratch folder>

#include "database.h"
#include "xschem_exporter.h"
#include "xschem_importer.h"
#include "xschem_symbols.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace fs = std::filesystem;

namespace {

using Point = std::pair<long, long>;
struct NetView {
    std::string name;
    std::set<Point> points; // editor units
};

fs::path g_scratch;
std::vector<std::string> g_library;

// Nets of the schematic `body` written to <scratch>/<file> and converted from there.
std::vector<NetView> convert(const std::string &file, const std::string &body,
                             const std::optional<std::vector<std::string>> &libraryPath)
{
    const fs::path path = g_scratch / file;
    std::ofstream(path) << "v {xschem version=3.4.5 file_version=1.2}\n" << body;
    room::XschemImporter::Options options;
    options.libraryPath = libraryPath;
    room::XschemImporter importer(options);
    const room::Database db = importer.importFile(path.string());
    if (!importer.errors().empty()) throw std::runtime_error(importer.errors().front());
    std::vector<NetView> nets;
    for (const auto &net : db.lib().cells().at(0).findContent(room::ViewType::Schematic)->block().nets()) {
        NetView view{net.name(), {}};
        for (const auto &t : net.terms()) view.points.insert({t.position().x / 1000, t.position().y / 1000});
        nets.push_back(view);
    }
    return nets;
}

std::string describe(const std::vector<NetView> &nets)
{
    std::string out;
    for (const auto &n : nets) {
        out += " " + n.name + "{";
        for (const auto &[x, y] : n.points) out += "(" + std::to_string(x) + "," + std::to_string(y) + ")";
        out += "}";
    }
    return out.empty() ? " none" : out;
}

int failures = 0;

void check(const std::string &label, bool ok, const std::string &detail)
{
    std::cout << (ok ? "PASS " : "FAIL ") << label << (ok ? "" : ": " + detail) << '\n';
    if (!ok) ++failures;
}

// Exactly the nets `expected` (by term points), in any order.
void expectNets(const std::string &label, const std::string &body, std::vector<NetView> expected,
                const std::optional<std::vector<std::string>> &libraryPath = g_library)
{
    try {
        auto nets = convert(label.substr(0, label.find(' ')) + ".sch", body, libraryPath);
        const auto less = [](const NetView &a, const NetView &b) { return a.points < b.points; };
        std::sort(nets.begin(), nets.end(), less);
        std::sort(expected.begin(), expected.end(), less);
        bool ok = nets.size() == expected.size();
        for (std::size_t i = 0; ok && i < nets.size(); ++i) {
            // "#net" and "N$" stand for any name Xschem's netlister or the converter makes up.
            const bool madeUp = (expected[i].name == "#net" || expected[i].name == "N$") &&
                                nets[i].name.rfind(expected[i].name, 0) == 0;
            ok = nets[i].points == expected[i].points && (madeUp || nets[i].name == expected[i].name);
        }
        check(label, ok, "got" + describe(nets) + ", expected" + describe(expected));
    } catch (const std::exception &e) {
        check(label, false, std::string("conversion failed: ") + e.what());
    }
}

void expectRefusal(const std::string &label, const std::string &body, const std::vector<std::string> &words,
                   const std::vector<std::string> &libraryPath = g_library)
{
    try {
        const auto nets = convert(label.substr(0, label.find(' ')) + ".sch", body, libraryPath);
        check(label, false, "converted, nets" + describe(nets));
    } catch (const std::exception &e) {
        const std::string message = e.what();
        bool ok = true;
        for (const auto &w : words) ok = ok && message.find(w) != std::string::npos;
        check(label, ok, "message: " + message);
    }
}

} // namespace

int main(int argc, char **argv)
{
    if (argc != 3) {
        std::cerr << "usage: xschem_symbol_pins <fixture library> <scratch folder>\n";
        return 2;
    }
    const fs::path library = fs::absolute(argv[1]);
    g_scratch = fs::absolute(argv[2]);
    fs::remove_all(g_scratch);
    fs::create_directories(g_scratch);
    g_library = {(library / "devices").string(), library.string()};

    using room::xschem::XschemSymbols;
    check("Windows library paths keep drive letters",
          XschemSymbols::splitLibraryPath("C:/lib;D:/more", ';') == std::vector<std::string>{"C:/lib", "D:/more"}, "split drive letters");
    check("Unix library paths split on colon",
          XschemSymbols::splitLibraryPath("/lib:/more", ':') == std::vector<std::string>{"/lib", "/more"}, "incorrect folders");

    const std::string r1 = "C {res.sym} 0 0 0 0 {name=R1 value=1k}\n"; // pins (0,-30) and (0,30)
    expectNets("a pin inside a wire is a term of its net", r1 + "N -50 30 50 30 {}\n",
               {{"#net", {{-50, 30}, {0, 30}, {50, 30}}}});
    expectNets("a pin on no wire joins nothing", r1 + "N -50 40 50 40 {}\n", {{"#net", {{-50, 40}, {50, 40}}}});
    // nmos4 drain (20,-30) at rotation 1 with flip: x mirrored to -20, then turned: (30,-20).
    expectNets("a pin of a rotated and flipped instance is placed as Xschem places it",
               "C {nmos4.sym} 0 0 1 1 {name=M1 model=nmos}\nN 10 -20 60 -20 {}\n",
               {{"#net", {{10, -20}, {30, -20}, {60, -20}}}});
    for (const auto &[rotation, x, y] : std::vector<std::tuple<int, int, int>>{{0, -20, -30}, {2, 20, 30}, {3, -30, 20}}) {
        expectNets("mirrored rotation " + std::to_string(rotation),
                   "C {nmos4.sym} 0 0 " + std::to_string(rotation) + " 1 {name=M1 model=nmos}\nN " + std::to_string(x - 10) + " " +
                       std::to_string(y) + " " + std::to_string(x + 10) + " " + std::to_string(y) + " {}\n",
                   {{"#net", {{x - 10, y}, {x, y}, {x + 10, y}}}});
    }
    expectRefusal("a pin where wires of two labelled nets cross is a short",
                  r1 + "N -50 30 50 30 {}\nN 0 0 0 60 {}\nC {lab_pin.sym} -50 30 0 0 {name=p1 lab=A}\n"
                       "C {lab_pin.sym} 0 0 0 0 {name=p2 lab=B}\n",
                  {"(0, 30)", "A", "B", "short"});
    // As Xschem: labels name nets first, so the pin keeps A; the editor's save does the same.
    expectNets("a pin where a labelled wire crosses an unlabelled one is on the labelled net",
               "N 0 0 200 0 {lab=A}\nN 100 -100 100 10 {}\nC {lab_pin.sym} 0 0 0 0 {name=p1 lab=A}\n"
               "C {res.sym} 100 30 0 0 {name=R1 value=1k}\n",
               {{"A", {{0, 0}, {100, 0}, {200, 0}}}, {"#net", {{100, -100}, {100, 10}}}});
    expectNets("gnd.sym on a device pin without wire is a GND net", r1 + "C {gnd.sym} 0 30 0 0 {name=l1 lab=GND}\n",
               {{"GND", {{0, 30}}}});
    expectNets("two device pins touching are one made-up net", r1 + "C {res.sym} 0 60 0 0 {name=R2 value=1k}\n",
               {{"#net", {{0, 30}}}});
    expectNets("a device pin touching nothing makes no net", r1, {});
    expectNets("an ipin on a device pin names the net", r1 + "C {ipin.sym} 0 -30 0 0 {name=p1 lab=IN}\n",
               {{"IN", {{0, -30}}}});
    expectNets("a label instance names the wire net it touches", r1 + "N 0 30 100 30 {}\nC {lab_pin.sym} 100 30 0 0 {name=p1 lab=OUT}\n",
               {{"OUT", {{0, 30}, {100, 30}}}});
    expectNets("a label without lab takes the name an earlier label gives it",
               r1 + "N -50 30 50 30 {}\nC {lab_pin.sym} -50 30 0 0 {name=l1 lab=A}\nC {lab_pin.sym} 50 30 0 0 {name=l2}\n",
               {{"A", {{-50, 30}, {0, 30}, {50, 30}}}});
    expectNets("a stale wire lab gives way to the netlister's made-up name", r1 + "N 0 30 100 30 {lab=STALE}\n",
               {{"#net", {{0, 30}, {100, 30}}}});
    expectNets("a made-up wire lab gives way to the netlister's name", r1 + "N 0 30 100 30 {lab=#net7}\n", {{"#net1", {{0, 30}, {100, 30}}}});
    expectRefusal("gnd.sym and vdd.sym on one pin is a short",
                  r1 + "C {gnd.sym} 0 30 0 0 {name=l1 lab=GND}\nC {vdd.sym} 0 30 0 0 {name=l2 lab=VDD}\n",
                  {"(0, 30)", "GND", "VDD", "short"});
    expectRefusal("a symbol that is not found fails with instance and symbol", "C {nosuch.sym} 0 0 0 0 {name=X1}\n",
                  {"X1", "nosuch.sym", "not found"});
    expectRefusal("a symbol that is not found lists every library folder, missing ones marked",
                  "C {nosuch.sym} 0 0 0 0 {name=X1}\n", {"/no/such/folder (missing)" + std::string(1, XschemSymbols::pathSeparator), "devices"},
                  {"/no/such/folder", g_library.front()});
    expectRefusal("a Tcl symbol reference is refused",
                  "C {tcleval([xschem get current_dirname]/a.sym)} 0 0 0 0 {name=X2}\n", {"X2", "Tcl"});
    expectRefusal("a generator symbol reference is refused", "C {gen(1,2)} 0 0 0 0 {name=X6}\n", {"X6", "generator"});

    std::ofstream(g_scratch / "local.sym") << "v {xschem version=3.4.5 file_version=1.2}\nK {type=resistor}\n"
                                              "B 5 -2.5 27.5 2.5 32.5 {name=P}\nB 5 -2.5 -32.5 2.5 -27.5 {name=M}\n";
    expectNets("a ./ symbol is read from the schematic's folder", "C {./local.sym} 0 0 0 0 {name=X3}\nN -10 30 10 30 {}\n",
               {{"#net", {{-10, 30}, {0, 30}, {10, 30}}}});
    expectNets("an absolute symbol path is read as it is",
               "C {" + (g_scratch / "local.sym").string() + "} 0 0 0 0 {name=X4}\nN -10 -30 10 -30 {}\n",
               {{"#net", {{-10, -30}, {0, -30}, {10, -30}}}});
    expectNets("an embedded symbol is used before files",
               "C {nosuch_embedded.sym} 0 0 0 0 {name=X5 embed=true}\n[\nv {xschem version=3.4.5 file_version=1.2}\n"
               "K {type=resistor}\nB 5 -2.5 27.5 2.5 32.5 {name=P}\n]\nN -10 30 10 30 {}\n",
               {{"#net", {{-10, 30}, {0, 30}, {10, 30}}}});
    // Xschem stores a 1.0 reference with .sym added, embedded symbol included (load_inst), so it finds it.
    expectNets("an embedded symbol without extension in a 1.0 file is used",
               "v {xschem version=2.9.5 file_version=1.0}\nC {nosuch_embedded10} 0 0 0 0 {name=X6}\n[\n"
               "G {type=resistor}\nB 5 -2.5 27.5 2.5 32.5 {name=P}\n]\nN -10 30 10 30 {}\n",
               {{"#net", {{-10, 30}, {0, 30}, {10, 30}}}});
    std::ofstream(g_scratch / "empty-k.sym") << "K {}\nG {type=label}\nB 5 -2.5 -2.5 2.5 2.5 {name=P}\n";
    expectNets("an empty K allows a later G", "C {./empty-k.sym} 0 0 0 0 {name=p}\nN -10 0 10 0 {}\n",
               {{"#net", {{-10, 0}, {0, 0}, {10, 0}}}});
    const char *home = std::getenv("HOME");
    if (home) {
        const std::string relative = fs::relative(library, home).generic_string();
        expectNets("tilde library folders and comments", r1 + "N -50 30 50 30 {}\n",
                   {{"#net", {{-50, 30}, {0, 30}, {50, 30}}}},
                   std::vector<std::string>{"#ignored", "~/" + relative + "/devices", "~/" + relative});
    }
    expectRefusal("a symbol of a sheet exported from Qucs is looked up like any other",
                  "C {analogLib/R.sym} 0 0 0 0 {name=R1 qucs.type=R}\nN -50 30 50 30 {}\n", {"R1", "analogLib/R.sym", "not found"});
    // Xschem adds .sym only to references in file_version 1.0 files.
    expectRefusal("a reference without extension is taken as it is", "C {res} 0 0 0 0 {name=R1}\n", {"R1", "res", "not found"});
    expectNets("a reference without extension in a 1.0 file names the cell",
               "v {xschem version=2.9.9 file_version=1.0}\nC {res} 0 0 0 0 {name=R1}\nN -50 30 50 30 {}\n",
               {{"#net", {{-50, 30}, {0, 30}, {50, 30}}}});
    expectNets("without a library path symbols are not read", "C {nosuch.sym} 0 0 0 0 {name=X1}\nN 0 -30 0 30 {}\n",
               {{"N$", {{0, -30}, {0, 30}}}}, std::nullopt);

    {
        // Wire order decides #netN numbers and which net a pin on a crossing joins, so it must survive
        // a ROOM save (compact storage writes the labelled wire after the others).
        const std::string wires = "N 0 100 50 100 {}\nN 0 0 50 0 {lab=#net9}\nN 0 50 50 50 {}\n";
        std::ofstream(g_scratch / "order.sch") << "v {xschem version=3.4.5 file_version=1.2}\n" << wires;
        room::XschemImporter::Options options;
        options.libraryPath = g_library;
        room::XschemImporter importer(options);
        room::Database db = importer.importFile((g_scratch / "order.sch").string());
        db.saveToFile((g_scratch / "order.schematic.room").string(), room::ViewType::Schematic);
        const room::Database reloaded = room::Database::loadFromFile((g_scratch / "order.schematic.room").string());
        const auto wireEnds = [](const std::string &text) {
            std::istringstream lines(text);
            std::string ends;
            for (std::string line; std::getline(lines, line);)
                if (line.rfind("N ", 0) == 0) ends += line.substr(0, line.find(" {")) + "\n";
            return ends;
        };
        const std::string exported = wireEnds(room::XschemExporter().exportCellToString(reloaded, "order"));
        check("wires are exported in source order after a ROOM save", exported == wireEnds(wires), "got\n" + exported);
    }

    {
        // Read with symbols, instances stay as Xschem has them: gnd.sym and launcher.sym keep their
        // reference and every attribute (no Qucs mapping), and the export writes them back as read.
        // A file_version 1.0 file stores references as Xschem loads them, with .sym.
        const auto components = [](const std::string &text) {
            std::istringstream lines(text);
            std::string out;
            for (std::string line; std::getline(lines, line);)
                if (line.rfind("C ", 0) == 0) out += line + "\n";
            return out;
        };
        const auto roundTrip = [&](const std::string &file, const std::string &text) {
            std::ofstream(g_scratch / file) << text;
            room::XschemImporter::Options options;
            options.libraryPath = g_library;
            room::XschemImporter importer(options);
            room::Database db = importer.importFile((g_scratch / file).string());
            if (!importer.errors().empty()) return "conversion failed: " + importer.errors().front();
            const std::string room = (g_scratch / (file + ".room")).string();
            db.saveToFile(room, room::ViewType::Schematic);
            const room::Database reloaded = room::Database::loadFromFile(room);
            return components(room::XschemExporter().exportCellToString(reloaded, reloaded.lib().cells().at(0).name()));
        };
        const std::string devices = "C {devices/res.sym} 0 0 0 0 {name=R1 value=1k m=1}\n"
                                    "C {devices/gnd.sym} 0 30 0 0 {name=l1 lab=GND}\n"
                                    "C {devices/vdd.sym} 0 -30 0 0 {name=l2 lab=VDD}\n"
                                    "C {devices/launcher.sym} 100 100 0 0 {name=h1 descr=Run}\n";
        const std::string stored = roundTrip("stored.sch", "v {xschem version=3.4.5 file_version=1.2}\n" + devices);
        check("instances read with symbols are exported as read", stored == devices, "got\n" + stored);
        const std::string old = roundTrip("old.sch", "G {}\nC {devices/res} 0 0 0 0 {name=R1}\nC {devices/gnd} 0 30 0 0 {name=l1 lab=GND}\n");
        const std::string loaded = "C {devices/res.sym} 0 0 0 0 {name=R1}\nC {devices/gnd.sym} 0 30 0 0 {name=l1 lab=GND}\n";
        check("references of a 1.0 file are stored as Xschem loads them", old == loaded, "got\n" + old);
    }

    std::cout << (failures ? "FAILED " + std::to_string(failures) : std::string("xschem symbol pins OK")) << '\n';
    return failures ? 1 : 0;
}
