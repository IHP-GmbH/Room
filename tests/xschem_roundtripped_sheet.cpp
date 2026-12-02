// A hand-written sheet carrying the qucs.type= that ROOM's Xschem export adds, read back with a
// library path, gets the nets Xschem's netlister gives it. Arguments: fixture library folder, scratch folder.

#include "database.h"
#include "xschem_importer.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace fs = std::filesystem;

int main(int argc, char **argv)
{
    if (argc != 3) return 2;
    const fs::path library = fs::absolute(argv[1]), scratch = fs::absolute(argv[2]);
    fs::create_directories(scratch);

    // ROOM's own Xschem export adds qucs.type= to mapped primitives (res.sym -> qucs.type=R). Read
    // back with a library path, res.sym is an Xschem symbol: Xschem joins the T junction and names
    // the net A. With a library path the converter must do the same, not quietly fall back.
    std::ofstream(scratch / "roundtripped.sch") << "v {xschem version=3.4.5 file_version=1.2}\n"
                                                   "C {res.sym} 0 0 0 0 {name=R1 qucs.type=R}\n"
                                                   "N 0 30 0 100 {}\nN -50 60 0 60 {}\n"
                                                   "C {lab_pin.sym} -50 60 0 0 {name=l1 lab=A}\n";
    room::XschemImporter::Options options;
    options.libraryPath = std::vector<std::string>{(library / "devices").string(), library.string()};
    room::XschemImporter importer(options);
    const room::Database db = importer.importFile((scratch / "roundtripped.sch").string());
    bool ok = importer.errors().empty();
    std::size_t nets = 0;
    bool pinOnA = false;
    if (ok) {
        for (const auto &net : db.lib().cells().at(0).findContent(room::ViewType::Schematic)->block().nets()) {
            ++nets;
            for (const auto &t : net.terms())
                if (net.name() == "A" && t.position().x == 0 && t.position().y == 30000) pinOnA = true;
        }
    }
    ok = ok && nets == 1 && pinOnA;
    std::cout << (ok ? "PASS " : "FAIL ") << "a sheet with qucs.type= instances is still read with symbols (one net A, R1 pin on it)\n";
    return ok ? 0 : 1;
}
