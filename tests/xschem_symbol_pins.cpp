// With a library path, the converter reads each instance's symbol as Xschem finds it (embedded,
// library folders, the schematic's folder), places its pins with the instance's rotation and flip,
// and makes a pin lying on a wire a term of that wire's net. A symbol it cannot find fails the
// conversion. Without a library path symbols are not read.
//
// Usage: xschem_symbol_pins <fixture library folder> <scratch folder>

#include "database.h"
#include "xschem_importer.h"
#include "xschem_symbols.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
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

// Exactly the nets `expected`, in any order.
void expectNets(const std::string &label, const std::string &body, std::vector<NetView> expected,
                const std::optional<std::vector<std::string>> &libraryPath = g_library)
{
    try {
        auto nets = convert(label.substr(0, label.find(' ')) + ".sch", body, libraryPath);
        const auto key = [](const NetView &n) { return std::tie(n.name, n.points); };
        const auto less = [&](const NetView &a, const NetView &b) { return key(a) < key(b); };
        std::sort(nets.begin(), nets.end(), less);
        std::sort(expected.begin(), expected.end(), less);
        bool ok = nets.size() == expected.size();
        for (std::size_t i = 0; ok && i < nets.size(); ++i) ok = key(nets[i]) == key(expected[i]);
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
    expectNets("a pin inside a wire is a term of its net", r1 + "N -50 30 50 30 {lab=OUT}\n",
               {{"OUT", {{-50, 30}, {0, 30}, {50, 30}}}});
    expectNets("a pin on no wire joins nothing", r1 + "N -50 40 50 40 {lab=OUT}\n", {{"OUT", {{-50, 40}, {50, 40}}}});
    // nmos4 drain (20,-30) at rotation 1 with flip: x mirrored to -20, then turned: (30,-20).
    expectNets("a pin of a rotated and flipped instance is placed as Xschem places it",
               "C {nmos4.sym} 0 0 1 1 {name=M1 model=nmos}\nN 10 -20 60 -20 {lab=D1}\n",
               {{"D1", {{10, -20}, {30, -20}, {60, -20}}}});
    for (const auto &[rotation, x, y] : std::vector<std::tuple<int, int, int>>{{0, -20, -30}, {2, 20, 30}, {3, -30, 20}}) {
        expectNets("mirrored rotation " + std::to_string(rotation),
                   "C {nmos4.sym} 0 0 " + std::to_string(rotation) + " 1 {name=M1 model=nmos}\nN " + std::to_string(x - 10) + " " +
                       std::to_string(y) + " " + std::to_string(x + 10) + " " + std::to_string(y) + " {lab=D}\n",
                   {{"D", {{x - 10, y}, {x, y}, {x + 10, y}}}});
    }
    expectRefusal("a pin on wires of two nets is refused", r1 + "N -50 30 50 30 {lab=A}\nN 0 0 0 60 {lab=B}\n",
                  {"(0, 30)", "two nets"});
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
               {{"N$1", {{-10, 30}, {0, 30}, {10, 30}}}});
    expectNets("an absolute symbol path is read as it is",
               "C {" + (g_scratch / "local.sym").string() + "} 0 0 0 0 {name=X4}\nN -10 -30 10 -30 {}\n",
               {{"N$1", {{-10, -30}, {0, -30}, {10, -30}}}});
    expectNets("an embedded symbol is used before files",
               "C {nosuch_embedded.sym} 0 0 0 0 {name=X5 embed=true}\n[\nv {xschem version=3.4.5 file_version=1.2}\n"
               "K {type=resistor}\nB 5 -2.5 27.5 2.5 32.5 {name=P}\n]\nN -10 30 10 30 {}\n",
               {{"N$1", {{-10, 30}, {0, 30}, {10, 30}}}});
    // Xschem stores a 1.0 reference with .sym added, embedded symbol included (load_inst), so it finds it.
    expectNets("an embedded symbol without extension in a 1.0 file is used",
               "v {xschem version=2.9.5 file_version=1.0}\nC {nosuch_embedded10} 0 0 0 0 {name=X6}\n[\n"
               "G {type=resistor}\nB 5 -2.5 27.5 2.5 32.5 {name=P}\n]\nN -10 30 10 30 {}\n",
               {{"N$1", {{-10, 30}, {0, 30}, {10, 30}}}});
    std::ofstream(g_scratch / "empty-k.sym") << "K {}\nG {type=label}\nB 5 -2.5 -2.5 2.5 2.5 {name=P}\n";
    expectNets("an empty K allows a later G", "C {./empty-k.sym} 0 0 0 0 {name=p}\nN -10 0 10 0 {}\n",
               {{"N$1", {{-10, 0}, {0, 0}, {10, 0}}}});
    const char *home = std::getenv("HOME");
    if (home) {
        const std::string relative = fs::relative(library, home).generic_string();
        expectNets("tilde library folders and comments", r1 + "N -50 30 50 30 {lab=OUT}\n",
                   {{"OUT", {{-50, 30}, {0, 30}, {50, 30}}}},
                   std::vector<std::string>{"#ignored", "~/" + relative + "/devices", "~/" + relative});
    }
    expectRefusal("a symbol of a sheet exported from Qucs is looked up like any other",
                  "C {analogLib/R.sym} 0 0 0 0 {name=R1 qucs.type=R}\nN -50 30 50 30 {}\n", {"R1", "analogLib/R.sym", "not found"});
    // Xschem adds .sym only to references in file_version 1.0 files.
    expectRefusal("a reference without extension is taken as it is", "C {res} 0 0 0 0 {name=R1}\n", {"R1", "res", "not found"});
    expectNets("a reference without extension in a 1.0 file names the cell",
               "v {xschem version=2.9.9 file_version=1.0}\nC {res} 0 0 0 0 {name=R1}\nN -50 30 50 30 {lab=OUT}\n",
               {{"OUT", {{-50, 30}, {0, 30}, {50, 30}}}});
    expectNets("without a library path symbols are not read", "C {nosuch.sym} 0 0 0 0 {name=X1}\nN 0 -30 0 30 {}\n",
               {{"N$1", {{0, -30}, {0, 30}}}}, std::nullopt);

    std::cout << (failures ? "FAILED " + std::to_string(failures) : std::string("xschem symbol pins OK")) << '\n';
    return failures ? 1 : 0;
}
