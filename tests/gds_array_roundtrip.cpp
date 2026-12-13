// room_to_gds must emit AREF for regular arrays and one SREF per irregular offset (issue #14).

#include "database.h"
#include "gds_exporter.h"
#include "gds_importer.h"

#include <iostream>
#include <set>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#endif

namespace {

void ensureParentDir(const std::string &path)
{
    const std::size_t slash = path.find_last_of("/\\");
    if (slash == std::string::npos) {
        return;
    }
    std::string partial;
    for (char ch : path.substr(0, slash + 1)) {
        partial.push_back(ch);
        if ((ch == '/' || ch == '\\') && partial.size() > 1) {
#ifdef _WIN32
            _mkdir(partial.c_str());
#else
            mkdir(partial.c_str(), 0755);
#endif
        }
    }
}

std::size_t placementCount(const room::Instance &inst)
{
    if (inst.columns() > 1 || inst.rows() > 1) {
        const std::uint32_t columns = inst.columns() == 0 ? 1 : inst.columns();
        const std::uint32_t rows = inst.rows() == 0 ? 1 : inst.rows();
        return static_cast<std::size_t>(columns) * static_cast<std::size_t>(rows);
    }
    if (inst.offsets().size() > 1) {
        return inst.offsets().size();
    }
    return 1;
}

const room::CellContent *topLayout(const room::Database &db)
{
    const room::Cell *top = db.lib().findCell("TOP");
    if (top == nullptr) {
        return nullptr;
    }
    return top->findContent(room::ViewType::Layout);
}

} // namespace

int main(int argc, char **argv)
{
    const std::string gdsPath = (argc > 1) ? argv[1] : std::string("gds_array_roundtrip.gds");
    ensureParentDir(gdsPath);

    room::Database db;
    db.setFileView(room::ViewType::Layout);

    room::CellContent &sub = db.lib().getOrCreateCell("SUB").getOrCreateContent(room::ViewType::Layout);
    room::Shape::RectData box;
    box.layerId = 0;
    box.box = room::Box{0, 0, 100, 100};
    sub.block().shapes().emplace_back(box);

    room::CellContent &top = db.lib().getOrCreateCell("TOP").getOrCreateContent(room::ViewType::Layout);
    room::Instance arrayInst("SUB", room::Transform(0, 0));
    arrayInst.setArray(3, 2, 1000, 1000, 0, 0);
    top.block().instances().push_back(std::move(arrayInst));

    room::Instance irregular("SUB", room::Transform(0, 10000));
    irregular.setOffsets({{0, 0}, {3000, 3000}, {7000, 7000}});
    top.block().instances().push_back(std::move(irregular));

    room::GdsExporter exporter;
    exporter.exportFile(db, gdsPath);
    if (!exporter.errors().empty()) {
        std::cerr << "export: " << exporter.errors().front() << '\n';
        return 1;
    }

    room::GdsImporter importer;
    const room::Database loaded = importer.importFile(gdsPath);
    if (!importer.errors().empty()) {
        std::cerr << "import: " << importer.errors().front() << '\n';
        return 2;
    }

    const room::CellContent *layout = topLayout(loaded);
    if (layout == nullptr) {
        std::cerr << "TOP layout missing after import\n";
        return 3;
    }

    std::size_t placements = 0;
    bool sawArray = false;
    std::set<std::pair<std::int64_t, std::int64_t>> singles;
    for (const room::Instance &inst : layout->block().instances()) {
        if (inst.cellName() != "SUB") {
            continue;
        }
        placements += placementCount(inst);
        if (inst.columns() == 3 && inst.rows() == 2) {
            sawArray = true;
            if (inst.stepX() != 1000 || inst.stepY() != 1000 || inst.colY() != 0 || inst.rowX() != 0) {
                std::cerr << "AREF pitch mismatch stepX=" << inst.stepX() << " stepY=" << inst.stepY()
                          << " colY=" << inst.colY() << " rowX=" << inst.rowX() << '\n';
                return 4;
            }
            if (inst.transform().x != 0 || inst.transform().y != 0) {
                std::cerr << "AREF origin mismatch\n";
                return 5;
            }
        } else if (inst.columns() <= 1 && inst.rows() <= 1 && inst.offsets().size() <= 1) {
            singles.insert({inst.transform().x, inst.transform().y});
        }
    }

    if (!sawArray) {
        std::cerr << "regular 3x2 AREF missing after round-trip\n";
        return 6;
    }
    if (singles.count({0, 10000}) == 0 || singles.count({3000, 13000}) == 0
        || singles.count({7000, 17000}) == 0) {
        std::cerr << "irregular SREF positions missing; have " << singles.size() << " singles\n";
        return 7;
    }
    if (placements != 9) {
        std::cerr << "expected 9 SUB placements (6 array + 3 offsets), got " << placements << '\n';
        return 8;
    }

    std::cout << "gds_array_roundtrip OK\n";
    return 0;
}
