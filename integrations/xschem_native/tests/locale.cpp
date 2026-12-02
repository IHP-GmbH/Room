// The Xschem editor adapter reads and saves stored decimals in a locale with a decimal comma (Qt apps
// set the user's with setlocale(LC_ALL, "")) as in the C locale. Exits 77, which ctest reports as
// skipped, when no such locale is installed.
//
// Usage: xschem_native_locale <scratch folder>

#include "room_xschem.h"
#include "xschem_importer.h"
#include "xschem_io.h"

#include <clocale>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <locale>
#include <stdexcept>
#include <string>
#include <vector>

using room::xschem::Record;
namespace fs = std::filesystem;

namespace {

void require(bool value, const std::string &message)
{
    if (!value) throw std::runtime_error(message);
}
void checked(int ok, rx_error *error)
{
    const auto message = rx_error_message(error);
    const std::string text(message.data ? message.data : "", message.size);
    rx_error_free(error);
    require(ok, text);
}
rx_string str(const std::string &s) { return {s.data(), s.size()}; }
int collect(void *out, const rx_record *r)
{
    Record v;
    v.kind = r->kind; v.layer = r->layer; v.rotation = r->rotation; v.flip = r->flip;
    v.values.assign(r->values, r->values + r->value_count);
    v.text.assign(r->text.data, r->text.size); v.attributes.assign(r->attributes.data, r->attributes.size); v.id = r->id;
    static_cast<std::vector<Record> *>(out)->push_back(std::move(v));
    return 1;
}
bool same(const std::vector<Record> &a, const std::vector<Record> &b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].kind != b[i].kind || a[i].layer != b[i].layer || a[i].rotation != b[i].rotation || a[i].flip != b[i].flip ||
            a[i].values != b[i].values || a[i].text != b[i].text || a[i].attributes != b[i].attributes || a[i].id != b[i].id)
            return false;
    return true;
}

// The cell's records, as Xschem reads them (no instance pins in this sheet).
std::vector<Record> read(rx_document *doc)
{
    std::vector<Record> records; rx_error *e = nullptr;
    int ok = rx_read(doc, {nullptr, 0}, collect, &records, &e); checked(ok, e);
    ok = rx_set_loaded_pins(doc, nullptr, 0, &e); checked(ok, e);
    return records;
}
std::vector<Record> open(const fs::path &path)
{
    rx_document *doc = nullptr; rx_error *e = nullptr;
    const int ok = rx_open(str(path.string()), &doc, &e); checked(ok, e);
    try {
        auto records = read(doc);
        rx_close(doc);
        return records;
    } catch (...) { rx_close(doc); throw; }
}
// Opens `path`, lets `edit` change the records and saves them.
template <class Edit> void save(const fs::path &path, Edit edit)
{
    rx_document *doc = nullptr; rx_error *e = nullptr;
    int ok = rx_open(str(path.string()), &doc, &e); checked(ok, e);
    try {
        auto records = read(doc);
        edit(records);
        ok = rx_begin(doc, &e); checked(ok, e);
        for (const auto &v : records) {
            const rx_record r{v.kind, v.layer, v.rotation, v.flip, v.values.data(), v.values.size(), str(v.text), str(v.attributes), v.id};
            ok = rx_append(doc, &r, &e); checked(ok, e);
        }
        ok = rx_append_pins(doc, nullptr, 0, &e); checked(ok, e);
        ok = rx_commit(doc, &e); checked(ok, e);
        rx_close(doc);
    } catch (...) { rx_close(doc); throw; }
}
Record &only(std::vector<Record> &records, char kind)
{
    for (auto &r : records) if (r.kind == kind) return r;
    throw std::runtime_error(std::string("No ") + kind + " record");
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
        require(argc == 2, "Usage: xschem_native_locale <scratch folder>");
        fs::create_directories(argv[1]);
        const fs::path path = fs::path(argv[1]) / "locale.room";
        {
            room::XschemImporter importer;
            auto db = importer.importText("v {xschem version=3.4.5 file_version=1.2}\nN 0 -12.5 0 30 {}\nT {hello} 1.5 -2.5 0 0 0.25 0.4 {}\n", ".sch",
                                          "locale");
            require(importer.errors().empty() && importer.warnings().empty(), "The sheet does not convert cleanly");
            db.saveToFile(path.string(), room::ViewType::Schematic);
        }
        // In the C locale: the text gets a size the converter's rule does not give, stored as native decimals.
        save(path, [](std::vector<Record> &records) { only(records, 'T').values[2] = 0.45; });
        const auto expected = open(path);
        const std::string name = commaLocale();
        if (name.empty()) {
            std::cout << "SKIP: no locale with a decimal comma is installed\n";
            return 77;
        }
        require(std::strtod("1.5", nullptr) == 1.0, name + " does not change strtod; the test would prove nothing");
        require(same(open(path), expected), "In " + name + " the stored records read differently");
        save(path, [](std::vector<Record> &records) {
            only(records, 'T').values[3] = 0.35;
            only(records, 'N').values[3] = 32.5;
        });
        auto records = open(path);
        require(only(records, 'T').values[3] == 0.35 && only(records, 'N').values[3] == 32.5, "In " + name + " a save lost decimals");
        std::cout << "PASS stored decimals read and saved alike in " << name << " and the C locale\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "FAIL " << e.what() << '\n';
        return 1;
    }
}
