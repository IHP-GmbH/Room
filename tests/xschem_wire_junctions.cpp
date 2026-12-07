// Nets as Xschem's netlister makes them, with a library path: wires join at shared ends and where a
// wire ends on another (T junction); wires that only cross stay apart; a spice_ignore wire connects
// nothing; two names meeting on one net are refused as a short, but a pin where two unnamed wires
// cross joins the first wire's net; made-up names are unique per net.
// Without a library path nets stay as before: wires joined at shared ends only.
//
// Usage: xschem_wire_junctions <fixture library folder> <scratch folder>

#include "database.h"
#include "xschem_importer.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

fs::path g_scratch;
std::vector<std::string> g_library;
int failures = 0;

struct Result {
    std::vector<std::pair<std::string, std::set<std::pair<long, long>>>> nets; // name, term points (editor units)
    std::string error;
};

Result convert(const std::string &file, const std::string &body, std::optional<std::vector<std::string>> libraryPath)
{
    const fs::path path = g_scratch / file;
    std::ofstream(path) << "v {xschem version=3.4.5 file_version=1.2}\n" << body;
    room::XschemImporter::Options options;
    options.libraryPath = std::move(libraryPath);
    room::XschemImporter importer(options);
    const room::Database db = importer.importFile(path.string());
    Result result;
    if (!importer.errors().empty()) {
        result.error = importer.errors().front();
        return result;
    }
    for (const auto &net : db.lib().cells().at(0).findContent(room::ViewType::Schematic)->block().nets()) {
        std::set<std::pair<long, long>> points;
        for (const auto &t : net.terms()) points.insert({t.position().x / 1000, t.position().y / 1000});
        result.nets.push_back({net.name(), points});
    }
    return result;
}

Result withLibrary(const std::string &file, const std::string &body) { return convert(file, body, g_library); }

// Names of the nets with a term at (x, y).
std::set<std::string> namesAt(const Result &r, long x, long y)
{
    std::set<std::string> names;
    for (const auto &[name, points] : r.nets)
        if (points.count({x, y})) names.insert(name);
    return names;
}

void check(const std::string &label, bool ok, const Result &r)
{
    std::cout << (ok ? "PASS " : "FAIL ") << label;
    if (!ok) {
        std::cout << ":" << (r.error.empty() ? "" : " error " + r.error);
        for (const auto &[name, points] : r.nets) std::cout << ' ' << name << '(' << points.size() << ')';
    }
    std::cout << '\n';
    if (!ok) ++failures;
}

void expectNetCount(const std::string &label, const Result &r, std::size_t count) { check(label, r.error.empty() && r.nets.size() == count, r); }

void expectRefused(const std::string &label, const Result &r, const std::vector<std::string> &mentions)
{
    bool ok = !r.error.empty();
    for (const auto &m : mentions) ok = ok && r.error.find(m) != std::string::npos;
    check(label, ok, r);
}

} // namespace

int main(int argc, char **argv)
{
    if (argc != 3) {
        std::cerr << "usage: xschem_wire_junctions <fixture library> <scratch folder>\n";
        return 2;
    }
    const fs::path library = fs::absolute(argv[1]);
    g_scratch = fs::absolute(argv[2]);
    fs::remove_all(g_scratch);
    fs::create_directories(g_scratch);
    g_library = {(library / "devices").string(), library.string()};

    const std::string tee = "N 0 0 0 100 {}\nN 0 50 100 50 {}\n";
    expectNetCount("no library path: a T junction stays two nets, as before", convert("plain.sch", tee, std::nullopt), 2);
    expectNetCount("T junction joins", withLibrary("tee.sch", tee), 1);
    expectNetCount("T junction on a diagonal wire", withLibrary("diagonal.sch", "N 0 0 100 100 {}\nN 50 50 200 50 {}\n"), 1);
    expectNetCount("chain of T junctions",
                   withLibrary("chain.sch", "N 0 0 0 100 {}\nN 0 50 100 50 {}\nN 50 50 50 200 {}\nN 50 150 90 150 {}\n"), 1);
    expectNetCount("crossing wires stay apart", withLibrary("cross.sch", "N 0 0 0 100 {}\nN -50 50 50 50 {}\n"), 2);
    expectNetCount("wire ending past another stays apart", withLibrary("past.sch", "N 0 0 0 100 {}\nN 10 50 100 50 {}\n"), 2);

    const Result labelled = withLibrary("tee_label.sch", tee + "C {lab_pin.sym} 100 50 0 0 {name=p1 lab=A}\n");
    check("T junction takes the label", labelled.error.empty() && namesAt(labelled, 0, 0) == std::set<std::string>{"A"}, labelled);

    // res.sym pins are at (0, -30) and (0, 30) of the instance.
    const Result ignored = withLibrary("ignored_wire.sch", "C {lab_pin.sym} 0 0 0 0 {name=l1 lab=A}\n"
                                                         "C {lab_pin.sym} 200 0 0 0 {name=l2 lab=B}\n"
                                                         "C {res.sym} 0 60 0 0 {name=R1}\n"
                                                         "C {res.sym} 200 60 0 0 {name=R2}\n"
                                                         "N 0 0 0 30 {}\nN 200 0 200 30 {}\nN 0 0 200 0 {spice_ignore=true}\n");
    check("spice_ignore wire: R1 on A", ignored.error.empty() && namesAt(ignored, 0, 30) == std::set<std::string>{"A"}, ignored);
    check("spice_ignore wire: R2 on B", ignored.error.empty() && namesAt(ignored, 200, 30) == std::set<std::string>{"B"}, ignored);
    const Result ignoredUnder = withLibrary("ignored_under.sch", "C {res.sym} 50 30 0 0 {name=R1}\n"
                                                                 "N 0 0 100 0 {spice_ignore=true}\nN 40 0 60 0 {}\n");
    check("a spice_ignore wire under a wire hides neither the wire nor the pin on it",
          ignoredUnder.error.empty() && ignoredUnder.nets.size() == 1 && namesAt(ignoredUnder, 50, 0).size() == 1, ignoredUnder);

    expectRefused("two labels on one wired net are refused as a short",
                  withLibrary("label_short.sch", "C {lab_pin.sym} 0 0 0 0 {name=l1 lab=A}\n"
                                                 "C {lab_pin.sym} 100 0 0 0 {name=l2 lab=B}\n"
                                                 "N 0 0 100 0 {}\n"),
                  {"A and B", "shorted at", "(100, 0)"});
    // Xschem keeps such a pin on the first wire's net and reports the short only when netlisting.
    const Result pinCross = withLibrary("pin_cross.sch", "C {res.sym} 0 0 0 0 {name=R1}\nN -50 30 50 30 {}\nN 0 0 0 60 {}\n");
    check("a pin where two unnamed wires cross joins the first wire's net",
          pinCross.error.empty() && pinCross.nets.size() == 2 && namesAt(pinCross, 0, 30).size() == 1 &&
              namesAt(pinCross, 0, 30) == namesAt(pinCross, -50, 30) && namesAt(pinCross, 0, 30) != namesAt(pinCross, 0, 0),
          pinCross);

    // Stale made-up wire labs: Xschem names the two separate nets #net1 and #net2.
    const Result stale = withLibrary("stale_labels.sch", "C {res.sym} 0 60 0 0 {name=R1}\n"
                                                         "C {res.sym} 200 60 0 0 {name=R2}\n"
                                                         "N 0 0 0 30 {lab=#net1}\nN 200 0 200 30 {lab=#net1}\n");
    const auto a = namesAt(stale, 0, 30), b = namesAt(stale, 200, 30);
    check("separate nets with stale #net labs get different names", stale.error.empty() && a.size() == 1 && b.size() == 1 && a != b,
          stale);

    std::string longChain;
    for (int i = 0; i < 100000; ++i) longChain += "N " + std::to_string(i * 10) + " 0 " + std::to_string(i * 10 + 10) + " 0 {}\n";
    expectNetCount("a chain of 100000 wires is one net", withLibrary("long_chain.sch", longChain), 1);

    std::cout << (failures ? "FAILED " + std::to_string(failures) : std::string("xschem wire junctions OK")) << '\n';
    return failures ? 1 : 0;
}
