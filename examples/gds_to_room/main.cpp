#include "database.h"
#include "gds_importer.h"
#include "text_dump.h"

#if defined(ROOM_GDS_VIA_OAS)
#include "klayout_util.h"
#include "oas_importer.h"
#endif

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

constexpr const char *kDefaultGds = "examples/gds_to_room/data/sg13g2_stdcell.gds";
constexpr const char *kDefaultRoom = "examples/gds_to_room/output/sg13g2_inv_2.room";

void printUsage(const char *prog)
{
    std::cerr << "Usage: " << prog
              << " [--all-cells] [--via-oas|--direct] [--dump dump.txt] <input.gds|dir> <output.room> [cell-name]\n"
              << "\n"
              << "  input       GDSII file or directory of *.gds files\n"
              << "  output.room ROOM file path\n"
              << "  cell-name   optional single cell to keep (default: auto-detect inv2)\n"
              << "  --all-cells import every cell (skip inv2 filter)\n"
              << "  --via-oas   GDS→OAS (KLayout)→ROOM for OAS-sized compact output (default when KLayout is found)\n"
              << "  --direct    native GdsImporter→ROOM (skip OAS bridge)\n"
              << "  --dump      write optional text dump (off by default; never printed to stdout)\n"
              << "\n"
              << "With no arguments, runs the bundled sg13g2 demo (single inv2 cell).\n"
              << "\n"
              << "Examples:\n"
              << "  " << prog << " --all-cells C:/pdk/stdcell/gds out/stdcell.room\n"
              << "  " << prog << " data/chip.gds out/layout.room TOP\n"
              << "  " << prog << " --dump out/layout.txt data/chip.gds out/layout.room\n";
}

std::string defaultDumpPath(const std::string &roomPath)
{
    if (roomPath.size() >= 5 && roomPath.compare(roomPath.size() - 5, 5, ".room") == 0) {
        return roomPath.substr(0, roomPath.size() - 5) + ".txt";
    }
    return roomPath + ".txt";
}

std::string toLower(std::string value)
{
    for (char &ch : value) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return value;
}

bool endsWith(const std::string &value, const std::string &suffix)
{
    return value.size() >= suffix.size() &&
           value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string findInv2CellName(const room::Lib &lib)
{
    if (const room::Cell *cell = lib.findCell("sg13g2_inv_2")) {
        return cell->name();
    }

    for (const room::Cell &cell : lib.cells()) {
        const std::string lower = toLower(cell.name());
        if (lower == "inv2" || endsWith(lower, "_inv_2") || lower.find("inv_2") != std::string::npos) {
            return cell.name();
        }
    }

    return {};
}

std::vector<std::string> listInvCells(const room::Lib &lib)
{
    std::vector<std::string> names;
    for (const room::Cell &cell : lib.cells()) {
        if (toLower(cell.name()).find("inv") != std::string::npos) {
            names.push_back(cell.name());
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

bool isGdsExtension(const std::string &extLower)
{
    return extLower == ".gds" || extLower == ".gds2";
}

bool looksLikeGdsFile(const std::string &path)
{
    const std::size_t dot = path.find_last_of('.');
    if (dot == std::string::npos) {
        return false;
    }
    return isGdsExtension(toLower(path.substr(dot)));
}

std::vector<std::string> collectGdsInputs(const std::string &input)
{
    std::vector<std::string> files;
    if (looksLikeGdsFile(input)) {
        files.push_back(input);
        return files;
    }

#ifdef _WIN32
    const std::string pattern = input;
    const std::string glob = (pattern.empty() || pattern.back() == '\\' || pattern.back() == '/')
                                 ? pattern + "*.gds"
                                 : pattern + "\\*.gds";
    WIN32_FIND_DATAA entry{};
    const HANDLE handle = FindFirstFileA(glob.c_str(), &entry);
    if (handle != INVALID_HANDLE_VALUE) {
        do {
            if ((entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                const char sep = (pattern.empty() || pattern.back() == '\\' || pattern.back() == '/') ? '\0' : '\\';
                files.push_back(sep ? pattern + sep + entry.cFileName : pattern + entry.cFileName);
            }
        } while (FindNextFileA(handle, &entry));
        FindClose(handle);
    }
#else
    DIR *dir = opendir(input.c_str());
    if (dir != nullptr) {
        while (dirent *entry = readdir(dir)) {
            const std::string name = entry->d_name;
            if (looksLikeGdsFile(name)) {
                files.push_back(input + "/" + name);
            }
        }
        closedir(dir);
    }
#endif

    std::sort(files.begin(), files.end());
    return files;
}

void appendImportedLib(room::Database &target, room::Database &&source)
{
    for (room::Cell &cell : source.lib().cells()) {
        if (target.lib().findCell(cell.name()) != nullptr) {
            std::cerr << "warning: duplicate cell skipped: " << cell.name() << "\n";
            continue;
        }
        target.lib().cells().push_back(std::move(cell));
    }

    for (const room::LayerSpec &layer : source.lib().layers()) {
        const auto exists = std::any_of(target.lib().layers().begin(), target.lib().layers().end(),
                                        [&](const room::LayerSpec &existing) {
                                            return existing.layerNum == layer.layerNum &&
                                                   existing.dataType == layer.dataType;
                                        });
        if (!exists) {
            target.lib().layers().push_back(layer);
        }
    }
}

bool keepSingleCell(room::Database &db, const std::string &cellName)
{
    std::vector<room::Cell> &cells = db.lib().cells();
    const auto it = std::find_if(cells.begin(), cells.end(), [&](const room::Cell &cell) {
        return cell.name() == cellName;
    });
    if (it == cells.end()) {
        return false;
    }

    room::Cell kept = std::move(*it);
    cells.clear();
    cells.push_back(std::move(kept));
    return true;
}

#if defined(ROOM_GDS_VIA_OAS)

std::string siblingPath(const std::string &base, const std::string &suffix)
{
    return base + suffix;
}

bool writeTempGdsToOasScript(const std::string &scriptPath, std::string &error)
{
    std::ofstream out(scriptPath, std::ios::binary);
    if (!out) {
        error = "Cannot write temp KLayout script: " + scriptPath;
        return false;
    }
    out << "# Auto-generated by gds_to_room: GDS -> OASIS\n"
        << "gds = $gds\n"
        << "oas = $oas\n"
        << "layout = RBA::Layout::new\n"
        << "layout.read(gds)\n"
        << "layout.write(oas)\n";
    if (!out) {
        error = "Failed writing temp KLayout script: " + scriptPath;
        return false;
    }
    return true;
}

bool importGdsViaOas(const std::string &gdsPath, const std::string &roomPath, room::Database &db,
                     std::vector<std::string> &warnings, std::vector<std::string> &errors)
{
    if (room::findKLayoutExecutable().empty()) {
        errors.push_back("KLayout not found (set KLAYOUT_EXE)");
        return false;
    }

    // Write temps beside the ROOM output (GDS may live in a read-only PDK tree).
    const std::string scriptFile = siblingPath(roomPath, ".gds_to_oas.tmp.drc");
    const std::string oasPath = siblingPath(roomPath, ".gds_to_oas.tmp.oas");
    std::string scriptError;
    if (!writeTempGdsToOasScript(scriptFile, scriptError)) {
        errors.push_back(scriptError);
        return false;
    }

    std::unordered_map<std::string, std::string> vars{{"gds", gdsPath}, {"oas", oasPath}};
    std::vector<std::string> klayoutErrors;
    const bool converted = room::runKLayoutBatch(scriptFile, vars, klayoutErrors);
    std::remove(scriptFile.c_str());
    if (!converted) {
        errors.insert(errors.end(), klayoutErrors.begin(), klayoutErrors.end());
        std::remove(oasPath.c_str());
        return false;
    }
    if (!std::ifstream(oasPath, std::ios::binary)) {
        errors.push_back("KLayout GDS→OAS produced no file: " + oasPath);
        return false;
    }

    room::OasImporter::Options opts;
    opts.libName = "gds_via_oas";
    room::OasImporter importer(opts);
    db = importer.importFile(oasPath);
    warnings.insert(warnings.end(), importer.warnings().begin(), importer.warnings().end());
    errors.insert(errors.end(), importer.errors().begin(), importer.errors().end());
    std::remove(oasPath.c_str());
    return errors.empty();
}

#endif // ROOM_GDS_VIA_OAS

room::Database importGdsDirect(const std::vector<std::string> &gdsFiles, std::vector<std::string> &warnings,
                               std::vector<std::string> &errors)
{
    room::GdsImporter::Options opts;
    opts.libName = "sg13g2_stdcell";
    room::GdsImporter importer(opts);

    std::cout << "Importing GDS: " << gdsFiles.front() << "\n";
    room::Database db = importer.importFile(gdsFiles.front());
    for (std::size_t i = 1; i < gdsFiles.size(); ++i) {
        std::cout << "Importing GDS: " << gdsFiles[i] << "\n";
        appendImportedLib(db, importer.importFile(gdsFiles[i]));
    }
    warnings = importer.warnings();
    errors = importer.errors();
    return db;
}

} // namespace

int main(int argc, char *argv[])
{
    if (argc >= 2 && std::string(argv[1]) == "--help") {
        printUsage(argv[0]);
        return 0;
    }
    if (argc == 2) {
        printUsage(argv[0]);
        return 1;
    }

    bool allCells = false;
    bool forceViaOas = false;
    bool forceDirect = false;
    std::string dumpPath;
    std::vector<std::string> positional;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--all-cells") {
            allCells = true;
        } else if (arg == "--via-oas") {
            forceViaOas = true;
        } else if (arg == "--direct") {
            forceDirect = true;
        } else if (arg == "--dump") {
            if (i + 1 >= argc) {
                std::cerr << "--dump requires a path argument\n";
                return 1;
            }
            dumpPath = argv[++i];
        } else {
            positional.push_back(arg);
        }
    }

    const bool useDefaults = positional.empty();
    const std::string inputPath = useDefaults ? kDefaultGds : positional[0];
    const std::string roomPath = useDefaults ? kDefaultRoom : positional[1];
    // Legacy positional dump.txt (3rd arg ending in .txt) still accepted.
    std::string requestedCell;
    if (!useDefaults && positional.size() >= 3) {
        if (endsWith(toLower(positional[2]), ".txt") && dumpPath.empty()) {
            dumpPath = positional[2];
            if (positional.size() >= 4) {
                requestedCell = positional[3];
            }
        } else {
            requestedCell = positional[2];
        }
    }
    if (useDefaults && dumpPath.empty()) {
        dumpPath = defaultDumpPath(kDefaultRoom);
    }

    if (!useDefaults && positional.size() < 2) {
        printUsage(argv[0]);
        return 1;
    }

    const std::vector<std::string> gdsFiles = collectGdsInputs(inputPath);
    if (gdsFiles.empty()) {
        std::cerr << "No GDS files found: " << inputPath << "\n";
        return 1;
    }

    std::vector<std::string> warnings;
    std::vector<std::string> errors;
    room::Database db;

#if defined(ROOM_GDS_VIA_OAS)
    const bool envDirect = std::getenv("ROOM_GDS_DIRECT") != nullptr;
    const bool annotatedTexts = gdsFiles.size() == 1 && room::GdsImporter::hasAnnotatedTexts(gdsFiles.front());
    const bool preferViaOas = forceViaOas || (!forceDirect && !envDirect && !annotatedTexts && gdsFiles.size() == 1 &&
                                              !room::findKLayoutExecutable().empty());
    if (annotatedTexts && !forceViaOas && !forceDirect) {
        std::cout << "GDS texts have rotation, size, or alignment; using direct import (Door #45)\n";
    }
    if (preferViaOas) {
        std::cout << "Importing GDS via OAS (KLayout): " << gdsFiles.front() << "\n";
        if (!importGdsViaOas(gdsFiles.front(), roomPath, db, warnings, errors)) {
            std::cerr << "warning: GDS→OAS bridge failed; falling back to direct GdsImporter\n";
            for (const auto &e : errors) {
                std::cerr << "  " << e << "\n";
            }
            warnings.clear();
            errors.clear();
            db = importGdsDirect(gdsFiles, warnings, errors);
        }
    } else {
        db = importGdsDirect(gdsFiles, warnings, errors);
    }
#else
    (void)forceViaOas;
    (void)forceDirect;
    db = importGdsDirect(gdsFiles, warnings, errors);
#endif

    for (const auto &w : warnings) {
        std::cerr << "warning: " << w << "\n";
    }
    for (const auto &e : errors) {
        std::cerr << "error: " << e << "\n";
    }
    if (!errors.empty()) {
        return 2;
    }

    std::string cellName = requestedCell;
    if (!allCells) {
        if (cellName.empty()) {
            cellName = findInv2CellName(db.lib());
        } else if (db.lib().findCell(cellName) == nullptr) {
            std::cerr << "Cell not found: " << cellName << "\n";
            return 3;
        }

        if (!cellName.empty() && !keepSingleCell(db, cellName)) {
            std::cerr << "Cell not found in " << inputPath << ": " << cellName << "\n";
            std::cerr << "Available inv* cells:\n";
            for (const std::string &name : listInvCells(db.lib())) {
                std::cerr << "  " << name << "\n";
            }
            return 3;
        }
    } else {
        cellName.clear();
    }

    db.setGenerator("ROOM gds_to_room");
    db.setTechnology("sg13g2");

    db.saveToFile(roomPath, room::ViewType::Layout);
    std::cout << "Saved ROOM file: " << roomPath << "\n";
    if (!cellName.empty()) {
        std::cout << "  cell: " << cellName << "\n";
    } else {
        std::cout << "  cells: " << db.lib().cells().size() << "\n";
    }

    // Never dump full geometry to stdout — LibMan streams converter output into the UI
    // log and a multi-MB text dump freezes the import dialog (~180k lines on large chips).
    if (!dumpPath.empty()) {
        room::TextDumper dumper;
        dumper.dumpToFile(db, dumpPath);
        std::cout << "Text dump: " << dumpPath << "\n";
    }

    return 0;
}
