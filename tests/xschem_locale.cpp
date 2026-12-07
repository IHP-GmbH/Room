// The converter reads and writes Xschem numbers in a locale with a decimal comma (Qt apps set the
// user's with setlocale(LC_ALL, "")) exactly as in the C locale: records, symbol pins and nets.
// Exits 77, which ctest reports as skipped, when no such locale is installed.
//
// Usage: xschem_locale <fixture library folder>

#include "database.h"
#include "xschem_importer.h"
#include "xschem_io.h"

#include <clocale>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <locale>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

const char *kSheet = R"(v {xschem version=3.4.5 file_version=1.2}
G {}
K {}
V {}
S {}
E {}
N 1000 -12.5 1000 30 {}
N 1000 30 1250.5 30 {}
L 4 0 0 10.5 0.5 {}
B 4 1.5 1.5 3.25 3.25 {}
A 4 10 10 5.5 0 90 {}
P 4 3 0 0 1.5 0 1.5 2.5 {}
T {hello} 1.5 -2.5 0 0 0.25 0.4 {}
C {res.sym} 1000 -42.5 0 0 {name=R1 value=1.5k}
)";

void require(bool value, const std::string &message)
{
    if (!value) throw std::runtime_error(message);
}

// The sheet converted with symbols and exported again, followed by its nets (name and points).
std::string roundTrip(const std::vector<std::string> &library)
{
    room::XschemImporter::Options options;
    options.libraryPath = library;
    room::XschemImporter importer(options);
    const auto db = importer.importText(kSheet, ".sch", "locale");
    for (const auto *messages : {&importer.errors(), &importer.warnings()})
        require(messages->empty(), "The sheet does not convert cleanly: " + (messages->empty() ? "" : messages->front()));
    const auto &cell = db.lib().cells().at(0);
    const auto *view = cell.findContent(room::ViewType::Schematic);
    require(view, "No schematic view");
    std::ostringstream out; // takes the global locale, as a caller's stream does
    room::xschem::exportRecords(out, cell, *view);
    std::string text = out.str();
    for (const auto &net : view->block().nets()) {
        std::set<std::pair<long long, long long>> points;
        for (const auto &t : net.terms()) points.insert({t.position().x, t.position().y});
        text += "net " + net.name();
        for (const auto &[x, y] : points) text += " " + std::to_string(x) + "," + std::to_string(y);
        text += "\n";
    }
    return text;
}

// The sheet converted without symbols and saved compact to `file` (arcs become paths with their
// numbers as text properties).
void saveConverted(const fs::path &file)
{
    room::XschemImporter importer;
    auto db = importer.importText(kSheet, ".sch", "locale");
    require(importer.errors().empty(), "The sheet does not convert");
    db.saveToFile(file.string(), room::ViewType::Schematic);
}

// `file` loaded and exported as Xschem records.
std::string exported(const fs::path &file)
{
    const auto db = room::Database::loadFromFile(file.string());
    const auto &cell = db.lib().cells().at(0);
    const auto *view = cell.findContent(room::ViewType::Schematic);
    require(view, "No schematic view in " + file.string());
    std::ostringstream out;
    room::xschem::exportRecords(out, cell, *view);
    return out.str();
}

// Sets a locale whose decimal point is a comma, for C and C++; empty when none is installed.
std::string commaLocale()
{
    for (const char *name : {"de_DE.UTF-8", "de_DE.utf8", "de_DE", "fr_FR.UTF-8", "fr_FR.utf8", "fr_FR", "German_Germany.1252"}) {
        if (std::setlocale(LC_ALL, name) && std::string(std::localeconv()->decimal_point) == ",") {
            std::locale::global(std::locale(name));
            return name;
        }
    }
    std::setlocale(LC_ALL, "C");
    return {};
}

} // namespace

int main(int argc, char **argv)
{
    try {
        require(argc == 2, "Usage: xschem_locale <fixture library folder>");
        const fs::path library = fs::absolute(argv[1]);
        const std::vector<std::string> path = {(library / "devices").string(), library.string()};
        const std::string expected = roundTrip(path);
        require(expected.find("N 1000 -12.5 1000 30") != std::string::npos && expected.find("1250.5") != std::string::npos &&
                    expected.find("value=1.5k") != std::string::npos,
                "C locale round trip lost the decimals:\n" + expected);
        const fs::path inC = fs::temp_directory_path() / "xschem_locale_c.room";
        const fs::path inComma = fs::temp_directory_path() / "xschem_locale_comma.room";
        saveConverted(inC);
        const std::string expectedFile = exported(inC);
        require(expectedFile.find("A 4 10 10 5.5 0 90") != std::string::npos, "C locale save lost the arc radius:\n" + expectedFile);
        const std::string name = commaLocale();
        if (name.empty()) {
            std::cout << "SKIP: no locale with a decimal comma is installed\n";
            return 77;
        }
        require(std::strtod("1.5", nullptr) == 1.0, name + " does not change strtod; the test would prove nothing");
        const std::string actual = roundTrip(path);
        require(actual == expected, "In " + name + " the round trip differs:\n" + actual + "\nexpected:\n" + expected);
        // A file saved in the comma locale reads back the same there and in the C locale.
        saveConverted(inComma);
        require(exported(inComma) == expectedFile, "Saved and read in " + name + ", the sheet differs:\n" + exported(inComma));
        std::setlocale(LC_ALL, "C");
        std::locale::global(std::locale::classic());
        require(exported(inComma) == expectedFile, "Saved in " + name + " and read in C, the sheet differs:\n" + exported(inComma));
        fs::remove(inC);
        fs::remove(inComma);
        std::cout << "PASS Xschem numbers and saved arcs read and written alike in " << name << " and the C locale\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "FAIL " << e.what() << '\n';
        return 1;
    }
}
