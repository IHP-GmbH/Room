// Relative snpPath next to *.emmodel.room must resolve for lookalike netlisting (Door#10).

#include "database.h"
#include "em_model_data.h"
#include "em_model_netlist.h"
#include "touchstone_to_spice.h"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#endif

namespace {

void ensureDir(const std::string &path)
{
#ifdef _WIN32
    _mkdir(path.c_str());
#else
    mkdir(path.c_str(), 0755);
#endif
}

} // namespace

int main()
{
    const char *tmpdir = std::getenv("TEMP");
    if (tmpdir == nullptr || !*tmpdir) {
        tmpdir = std::getenv("TMP");
    }
    if (tmpdir == nullptr || !*tmpdir) {
        tmpdir = "/tmp";
    }
    const std::string dir = std::string(tmpdir) + "/room_em_rel_snp";
    ensureDir(dir);

    const std::string snp = dir + "/cell.s2p";
    {
        std::ofstream out(snp);
        out << "# HZ S RI R 50\n";
        out << "1e9 0.1 0.0 0.0 0.0 0.0 0.0 0.1 0.0\n";
    }

    const std::string emPath = dir + "/cell.emmodel.room";
    {
        room::Database db;
        db.setFileView(room::ViewType::EmModel);
        room::CellContent &content =
            db.lib().getOrCreateCell("cell").getOrCreateContent(room::ViewType::EmModel);
        room::EmModelViewData model;
        model.snpPath = "cell.s2p";
        model.z0 = 50.0;
        model.topology.layoutPath = "cell.layout.room";
        content.setEmModel(std::move(model));
        db.saveToFile(emPath, room::ViewType::EmModel, room::SaveOptions{true, false, true, 1});
    }

    const std::string symPath = dir + "/cell.symbol.room";
    {
        room::Database db;
        db.setFileView(room::ViewType::Symbol);
        room::CellContent &content =
            db.lib().getOrCreateCell("cell").getOrCreateContent(room::ViewType::Symbol);
        content.properties().push_back({"em.lookalike", "1"});
        content.properties().push_back({"type", "subcircuit"});
        db.saveToFile(symPath, room::ViewType::Symbol, room::SaveOptions{true, false, true, 1});
    }

    room::EmModelNetlistInfo info;
    std::string err;
    if (!room::tryLoadEmModelNetlist(symPath, info, &err)) {
        std::cerr << "tryLoadEmModelNetlist failed: " << err << "\n";
        return 1;
    }
    if (!info.lookalike) {
        std::cerr << "expected lookalike\n";
        return 2;
    }
    if (info.snpPath.find("cell.s2p") == std::string::npos) {
        std::cerr << "unexpected snpPath: " << info.snpPath << "\n";
        return 3;
    }

    const std::string spicePath = dir + "/cell.spice";
    err = room::writeLookalikeSpiceForSymbolRoom(symPath, spicePath, "cell");
    if (!err.empty()) {
        std::cerr << "writeLookalikeSpice failed: " << err << "\n";
        return 4;
    }

    std::ifstream in(spicePath);
    std::string spice((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (spice.find(".SUBCKT") == std::string::npos) {
        std::cerr << "spice missing SUBCKT\n" << spice << "\n";
        return 5;
    }

    std::cout << "em_model_relative_snp OK\n";
    return 0;
}
