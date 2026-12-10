#include "room_xschem.h"
#include "database.h"
#include "serialization.h"
#include "room_file_io.h"
#include "compact_codec.h"
#include "xschem_importer.h"
#include "xschem_io.h"
#include "xschem_symbols.h"
#include "coord_scale.h"
#include "object_ids.h"
#include "lib_index.h"
#include <capnp/serialize.h>
#include <capnp/schema.h>
#include <algorithm>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <tuple>
#include <cmath>
#include <cctype>
#include <cstdlib>
#include <sstream>
#include <stdexcept>
#include <sys/resource.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>

using room::xschem::Record;
namespace fs = std::filesystem;

void require(bool value, const std::string &message)
{
    if (!value) throw std::runtime_error(message);
}
void checked(int ok, rx_error *error)
{
    auto msg = rx_error_message(error);
    std::string text(msg.data ? msg.data : "", msg.size);
    rx_error_free(error);
    require(ok, text);
}
rx_string str(const std::string &s) { return {s.data(), s.size()}; }
struct Document {
    rx_document *doc = nullptr;
    explicit Document(const fs::path &path) {
        rx_error *e = nullptr; const auto s = path.string(); int ok = rx_open(str(s), &doc, &e); checked(ok, e);
    }
    ~Document() { rx_close(doc); }
};
int collect(void *out, const rx_record *r)
{
    Record v; v.kind = r->kind; v.layer = r->layer; v.rotation = r->rotation; v.flip = r->flip;
    if (r->value_count) v.values.assign(r->values, r->values + r->value_count);
    v.text.assign(r->text.data, r->text.size); v.attributes.assign(r->attributes.data, r->attributes.size); v.id = r->id;
    static_cast<std::vector<Record> *>(out)->push_back(std::move(v)); return 1;
}
// Pins as Xschem sends them: x/y pairs, the instance of each (none given: each pin its own
// instance) and the net Xschem's netlister gave each (none given: no names).
std::vector<rx_pin> pinsOf(const std::vector<double> &xy, const std::vector<std::string> &nets = {},
                           const std::vector<size_t> &instances = {})
{
    require(nets.empty() || nets.size() * 2 == xy.size(), "One net name per pin");
    require(instances.empty() || instances.size() * 2 == xy.size(), "One instance per pin");
    std::vector<rx_pin> pins;
    for (size_t i = 0; i < xy.size(); i += 2)
        pins.push_back({xy[i], xy[i + 1], instances.empty() ? i / 2 : instances[i / 2], nets.empty() ? rx_string{nullptr, 0} : str(nets[i / 2])});
    return pins;
}
// Read the cell, then report Xschem's instance pins as loaded (see pinsOf), as Xschem does.
std::vector<Record> read(Document &doc, const std::vector<double> &loadedPins = {}, const std::vector<std::string> &loadedNets = {},
                         const std::vector<size_t> &instances = {})
{
    std::vector<Record> result; rx_error *e = nullptr;
    int ok = rx_read(doc.doc, {nullptr, 0}, collect, &result, &e); checked(ok, e);
    const auto pins = pinsOf(loadedPins, loadedNets, instances);
    ok = rx_set_loaded_pins(doc.doc, pins.data(), pins.size(), &e); checked(ok, e);
    return result;
}
// Stage a snapshot like Xschem: its records, then its instance pins (see pinsOf).
void stage(Document &doc, const std::vector<Record> &records, const std::vector<double> &pins = {},
           const std::vector<std::string> &nets = {}, const std::vector<size_t> &instances = {})
{
    rx_error *e = nullptr; int ok = rx_begin(doc.doc, &e); checked(ok, e);
    for (const auto &v : records) {
        rx_record r{v.kind, v.layer, v.rotation, v.flip, v.values.data(), v.values.size(), str(v.text), str(v.attributes), v.id};
        ok = rx_append(doc.doc, &r, &e); checked(ok, e);
    }
    const auto staged = pinsOf(pins, nets, instances);
    ok = rx_append_pins(doc.doc, staged.data(), staged.size(), &e); checked(ok, e);
}
std::string bytes(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary); require(bool(in), "Read fixture bytes");
    std::ostringstream out; out << in.rdbuf(); return out.str();
}
// The Cap'n Proto message in ROOM file bytes (ROOMZ frames unwrapped).
std::string message(const std::string &file)
{
    const auto decoded = room::decodeRoomFileBytes(file.data(), file.size());
    return std::string(decoded.begin(), decoded.end());
}
// Add the backslash escapes Xschem's strings need (before \\, { and }).
std::string encodeString(const std::string &value)
{
    std::string out;
    for (const char c : value) {
        if (c == '\\' || c == '{' || c == '}') out += '\\';
        out += c;
    }
    return out;
}
std::string formatted(const std::vector<Record> &records)
{
    std::ostringstream out;
    for (const auto &r : records) out << room::xschem::formatRecord(r) << '\n';
    return out.str();
}

// Oracle: the records Xschem receives are the exporter's, parsed back into values. Instance
// attributes are the stored ones instead of the exporter's Qucs remapping; instanceAttributes
// compares them with the source.
void oracle(const fs::path &source, const fs::path &target)
{
    room::XschemImporter importer;
    auto db = importer.importFile(source.string());
    require(importer.errors().empty(), "Cannot import " + source.string());
    db.saveToFile(target.string(), room::ViewType::Schematic);
    auto persisted = room::Database::loadFromFile(target.string());
    const auto &cell = persisted.lib().cells().front();
    const auto *view = cell.findContent(room::ViewType::Schematic);
    require(view, "Expected schematic view");
    std::ostringstream out; room::xschem::exportRecords(out, cell, *view);
    std::vector<std::string> errors;
    std::vector<Record> parsed;
    for (const auto &line : room::xschem::readRecordsFromText(out.str(), errors)) parsed.push_back(room::xschem::parseRecord(line));
    require(errors.empty(), "Exporter output could not be parsed");
    Document doc(target); auto direct = read(doc);
    auto withoutInstanceAttributes = [](std::vector<Record> records) {
        for (auto &r : records) if (r.kind == 'C') r.attributes.clear();
        return records;
    };
    require(formatted(withoutInstanceAttributes(direct)) == formatted(withoutInstanceAttributes(parsed)),
            "Typed/export oracle mismatch for " + source.string());
    std::cout << "PASS direct/export oracle: " << source.filename() << " (" << direct.size() << " records)\n";
}

// Xschem attributes as ordered key/value pairs (quoted values unescaped).
std::vector<std::pair<std::string, std::string>> attributePairs(const std::string &encoded)
{
    const auto body = room::xschem::decodeString(encoded);
    std::vector<std::pair<std::string, std::string>> result;
    size_t i = 0;
    while (true) {
        while (i < body.size() && std::isspace(static_cast<unsigned char>(body[i]))) ++i;
        if (i == body.size()) return result;
        const auto eq = body.find('=', i);
        require(eq != std::string::npos, "Malformed attributes: " + body);
        std::string key = body.substr(i, eq - i), value;
        i = eq + 1;
        if (i < body.size() && body[i] == '"') {
            for (++i; i < body.size() && body[i] != '"'; ++i) { if (body[i] == '\\') ++i; value += body[i]; }
            ++i;
        } else while (i < body.size() && !std::isspace(static_cast<unsigned char>(body[i]))) value += body[i++];
        result.emplace_back(std::move(key), std::move(value));
    }
}

// Every instance attribute of the source .sch reaches Xschem unchanged when the converted file opens.
void instanceAttributes(const fs::path &source, const fs::path &target)
{
    room::XschemImporter importer;
    auto db = importer.importFile(source.string());
    require(importer.errors().empty(), "Cannot import " + source.string());
    db.saveToFile(target.string(), room::ViewType::Schematic);
    std::vector<std::string> errors;
    std::vector<Record> want;
    for (const auto &line : room::xschem::readRecordsFromText(bytes(source), errors)) {
        auto r = room::xschem::parseRecord(line);
        if (r.kind == 'C') want.push_back(r);
    }
    Document doc(target);
    std::vector<Record> got;
    for (const auto &r : read(doc)) if (r.kind == 'C') got.push_back(r);
    require(errors.empty() && want.size() == got.size(), "Instance count differs for " + source.string());
    for (size_t i = 0; i < want.size(); ++i)
        require(attributePairs(want[i].attributes) == attributePairs(got[i].attributes),
                source.filename().string() + ": attributes differ\n  source " + want[i].attributes + "\n  opened " + got[i].attributes);
    std::cout << "PASS instance attributes round-trip: " << source.filename() << " (" << want.size() << " instances)\n";
}

int collectNet(void *out, const rx_net *n)
{
    static_cast<std::map<std::string, uint64_t> *>(out)->emplace(std::string(n->name.data, n->name.size), n->id); return 1;
}
std::map<std::string, uint64_t> nets(Document &doc)
{
    std::map<std::string, uint64_t> result; rx_error *e = nullptr;
    int ok = rx_read_nets(doc.doc, collectNet, &result, &e); checked(ok, e); return result;
}
std::vector<uint64_t> ids(const std::vector<Record> &records)
{
    std::vector<uint64_t> result;
    for (const auto &r : records) result.push_back(r.id);
    return result;
}

// Ids: given on open in memory only, stored by the first save, stable after, never forged.
void objectIds(const fs::path &source, const fs::path &target, bool compact)
{
    room::XschemImporter importer;
    auto db = importer.importFile(source.string());
    require(importer.errors().empty(), "Cannot import " + source.string());
    db.saveToFile(target.string(), room::ViewType::Schematic, {compact});
    const auto original = bytes(target);
    std::vector<Record> first; std::map<std::string, uint64_t> firstNets;
    {
        Document doc(target); first = read(doc); firstNets = nets(doc);
    }
    require(bytes(target) == original, "Open and read without save changed the file");
    std::set<uint64_t> seen;
    for (const auto &r : first) {
        const bool object = std::string("CNLBPAT").find(r.kind) != std::string::npos;
        require(object ? r.id && seen.insert(r.id).second : !r.id, std::string("Bad delivered id on ") + r.kind);
    }
    for (const auto &[name, id] : firstNets) require(id && seen.insert(id).second, "Bad net id: " + name);
    {
        Document doc(target); auto again = read(doc);
        require(ids(again) == ids(first) && nets(doc) == firstNets, "Unsaved ids are not deterministic");
        auto forged = again;
        auto it = std::find_if(forged.begin(), forged.end(), [](const auto &r) { return r.id; });
        require(it != forged.end(), "Fixture has no objects");
        it->id = *seen.rbegin() + 1;
        stage(doc, forged); rx_error *e = nullptr;
        require(!rx_commit(doc.doc, &e) && bytes(target) == original, "Forged id accepted or file changed");
        rx_error_free(e);
        stage(doc, again); e = nullptr; { const int ok = rx_commit(doc.doc, &e); checked(ok, e); }
    }
    require(bytes(target) != original, "First save did not store ids");
    const auto saved = room::Database::loadFromFile(target.string());
    const auto &block = saved.lib().cells()[0].findContent(room::ViewType::Schematic)->block();
    for (const auto &shape : block.shapes()) require(shape.id(), "Saved shape without id");
    for (const auto &inst : block.instances()) require(inst.id(), "Saved instance without id");
    for (const auto &net : block.nets()) require(net.id(), "Saved net without id");
    const auto stored = bytes(target);
    {
        Document doc(target); auto reopened = read(doc);
        require(formatted(reopened) == formatted(first) && ids(reopened) == ids(first) && nets(doc) == firstNets,
                "Ids or records changed across save/reopen");
    }
    require(bytes(target) == stored, "Reopen without save changed the file");
    std::cout << "PASS ids: " << source.filename() << " byte-identical until saved, unique, persisted and stable (compact=" << compact << ")\n";
}

// A file with a duplicate id refuses to open.
void duplicateIds(const fs::path &target)
{
    room::Database db;
    auto &v = db.lib().getOrCreateCell("flat").getOrCreateContent(room::ViewType::Schematic);
    for (const char *name : {"R1", "R2"}) {
        room::Instance inst("devices/res.sym", {}); inst.properties() = {{"name", name}, {"value", "10"}};
        inst.setId(7 + v.block().instances().size()); v.block().instances().push_back(inst);
    }
    // Writers refuse what readers refuse, so the duplicate is patched into the written message.
    capnp::MallocMessageBuilder message;
    auto root = message.initRoot<room::schema::Database>();
    room::writeDatabase(root, db, {});
    root.getLib().getCells()[0].getContents()[0].getPayload().getSchematic().getCompact().getInstances()[1].setId(7);
    const auto flat = capnp::messageToFlatArray(message);
    std::ofstream(target, std::ios::binary).write(reinterpret_cast<const char *>(flat.asBytes().begin()), flat.asBytes().size());
    const auto original = bytes(target);
    rx_document *doc = nullptr; rx_error *e = nullptr; const auto path = target.string();
    require(!rx_open(str(path), &doc, &e) && !doc, "Duplicate ids opened");
    auto msg = rx_error_message(e);
    require(std::string(msg.data, msg.size).find("Duplicate object id 7") != std::string::npos, "Missing duplicate id error");
    rx_error_free(e);
    require(bytes(target) == original, "Refused open changed the file");
    std::cout << "PASS duplicate ids refuse open; file unchanged\n";
}

// Save a selected schematic while checking unrelated layout, cells and future root fields.
void saves(const fs::path &target, bool compact, bool compressed)
{
    room::Database db;
    auto &cell = db.lib().getOrCreateCell("flat");
    auto &sch = cell.getOrCreateContent(room::ViewType::Schematic);
    sch.setDbuPerEditorUnit(1000);
    room::Instance inst("devices/res.sym", {});
    inst.properties() = {{"name", "R1"}, {"value", "1k"}, {"xschem.native.attributes", "name=R1 value=1k"}, {"vendor.hidden", "KEEP-INSTANCE"}};
    // Exercise both absent provenance and existing provenance between ordinary attributes.
    if (compressed) inst.properties().insert(inst.properties().begin() + 1, {"editor.xschem.symbol", "devices/res.sym"});
    sch.block().instances().push_back(inst);
    room::Instance second("devices/res.sym", {30000,40000});
    second.properties() = {{"name", "R2"}, {"value", "5k"}, {"xschem.native.attributes", "name=R2 value=5k"}};
    sch.block().instances().push_back(second);
    room::Shape::TextData text; text.text = "flat view"; text.position = {0,10000}; text.layerId = 1;
    room::Shape shape(text);
    shape.properties() = {{"xschem.native.attributes", ""}, {"xschem.native.layer", "0"},
        {"xschem.native.rotate", "0"}, {"xschem.native.flip", "0"}, {"xschem.native.sizeX", "0.4"}, {"xschem.native.sizeY", "0.6"}, {"vendor.opaque", "MUST-KEEP"}};
    sch.block().shapes().push_back(shape);
    room::Shape::PathData wire; wire.points = {{0,0}, {20000,0}};
    room::Shape wireShape(wire);
    wireShape.properties() = {{"xschem.native.attributes", ""}, {"xschem.native.layer", "0"}};
    sch.layers().emplace_back(0, 0, "wire", room::LayerPurpose::Wire);
    sch.layers().emplace_back(1, 0, "drawing");
    sch.block().shapes().push_back(wireShape);
    room::Net clock("clock", room::SigType::Clock);
    clock.terms().emplace_back("CLK", 0, room::Point{42,43});
    sch.block().nets().push_back(clock);
    auto &layout = cell.getOrCreateContent(room::ViewType::Layout);
    room::Shape::RectData rectangle; rectangle.box = {1,2,300,400}; layout.block().shapes().emplace_back(rectangle);
    auto &other = db.lib().getOrCreateCell("untouched");
    other.properties().push_back({"opaque metadata", "preserve this"});
    db.saveToFile(target.string(), room::ViewType::Schematic, {compact});
    // Enlarge the root with an unknown pointer field. Generated readers cannot see it.
    auto original = message(bytes(target));
    kj::ArrayInputStream input(kj::arrayPtr(reinterpret_cast<const kj::byte *>(original.data()), original.size()));
    capnp::InputStreamMessageReader reader(input);
    capnp::MallocMessageBuilder future;
    auto raw = future.initRoot<capnp::AnyPointer>().initAsAnyStruct(1, 8);
    auto known = reader.getRoot<room::schema::Database>();
    auto knownRaw = capnp::toAny(known);
    auto pointers = raw.getPointerSection();
    for (unsigned i = 0; i < knownRaw.getPointerSection().size(); ++i) pointers[i].set(knownRaw.getPointerSection()[i]);
    pointers[7].setAs<capnp::Text>("unknown future metadata");
    auto futureBytes = capnp::messageToFlatArray(future);
    { std::ofstream out(target, std::ios::binary); auto b = futureBytes.asBytes();
      if (compressed) { auto z = room::compressRoomPayload(b.begin(), b.size()); out.write(reinterpret_cast<const char *>(z.data()), z.size()); }
      else out.write(reinterpret_cast<const char *>(b.begin()), b.size()); }
    if (compressed) {
        const auto valid = bytes(target);
        // Trailing bytes after a ROOMZ frame are refused by the bounded reader (follow-up PR).
        for (const bool trailing : {false}) {
            auto corrupt = valid;
            if (trailing) corrupt.push_back('x');
            else corrupt.back() ^= 1;
            const auto path = target.parent_path() / (trailing ? "roomz-trailing.room" : "roomz-corrupt.room");
            { std::ofstream out(path, std::ios::binary); out.write(corrupt.data(), corrupt.size()); }
            rx_document *damaged = nullptr; rx_error *error = nullptr;
            const std::string name = path.string();
            const int ok = rx_open({name.data(), name.size()}, &damaged, &error);
            require(!ok && !damaged && error, "Corrupt ROOMZ accepted");
            rx_error_free(error);
        }
        std::cout << "PASS corrupt and trailing ROOMZ refused at open\n";
    }
    Document doc(target); auto records = read(doc);
    for (auto &r : records) if (r.kind == 'C' && r.attributes.find("name=R1 ") == 0) r.attributes = "name=R1 value=2k";
    stage(doc, records);
    rx_error *e = nullptr; int ok = rx_commit(doc.doc, &e); checked(ok, e);
    auto after = room::Database::loadFromFile(target.string());
    require(after.lib().cells()[0].findContent(room::ViewType::Layout)->block().shapes()[0].rect()->box.urx == 300, "Layout changed");
    require(after.lib().cells()[1].properties()[0].value == "preserve this", "Other cell changed");
    const auto savedFile = bytes(target);
    require(room::isRoomZPayload(savedFile.data(), savedFile.size()) == compressed, "Save changed framing");
    const auto savedBytes = message(savedFile);
    kj::ArrayInputStream savedInput(kj::arrayPtr(reinterpret_cast<const kj::byte *>(savedBytes.data()), savedBytes.size()));
    capnp::InputStreamMessageReader saved(savedInput);
    auto savedRaw = capnp::toAny(saved.getRoot<room::schema::Database>());
    require(savedRaw.getPointerSection()[7].getAs<capnp::Text>() == "unknown future metadata", "Unknown field lost");
    auto expected = future.getRoot<room::schema::Database>();
    auto expectedView = expected.getLib().getCells()[0].getContents()[0].getPayload().getSchematic();
    auto expectedInstances = compact ? expectedView.getCompact().getInstances() : expectedView.getBlock().getInstances();
    for (auto p : expectedInstances[0].getProperties()) {
        if (p.getName().asReader() == "value") p.setValue("2k");
        if (p.getName().asReader() == "xschem.native.attributes") p.setValue("name=R1 value=2k");
    }
    // The first save also stores the ids given on open: shapes in read order, instances, nets.
    if (compact) {
        std::vector<std::uint64_t> ids(expectedView.getCompact().getLayerShapes().size()); // one shape per layer
        for (unsigned i = 0; i < ids.size(); ++i) ids[i] = i + 1;
        room::setCompactShapeIds(expectedView.getCompact(), ids);
    } else {
        auto shapes = expectedView.getBlock().getShapes();
        for (unsigned i = 0; i < shapes.size(); ++i) shapes[i].setId(i + 1);
    }
    expectedInstances[0].setId(3); expectedInstances[1].setId(4);
    (compact ? expectedView.getCompact().getNets() : expectedView.getBlock().getNets())[0].setId(5);
    expectedView.getBlock().setHighestId(5);  // and the largest id given, in the block (shell)
    auto expectedBytes = capnp::canonicalize(expected.asReader());
    auto actualBytes = capnp::canonicalize(saved.getRoot<room::schema::Database>());
    require(expectedBytes.size() == actualBytes.size() && !std::memcmp(expectedBytes.begin(), actualBytes.begin(), expectedBytes.size() * sizeof(capnp::word)),
        "Whole decoded message differs beyond the two allowed attribute values");
    auto originalLayout = capnp::canonicalize(known.getLib().getCells()[0].getContents()[1]);
    auto savedLayout = capnp::canonicalize(saved.getRoot<room::schema::Database>().getLib().getCells()[0].getContents()[1]);
    require(originalLayout.size() == savedLayout.size() && !std::memcmp(originalLayout.begin(), savedLayout.begin(), originalLayout.size() * sizeof(capnp::word)), "Untouched layout region differs");
    const auto &savedSch = *after.lib().cells()[0].findContent(room::ViewType::Schematic);
    require(savedSch.block().nets()[0].name() == "clock" && savedSch.block().nets()[0].terms()[0].position().x == 42, "Explicit net/terminal lost");
    std::cout << "PASS whole decoded message and untouched canonical layout bytes; opaque properties and explicit nets preserved (compact=" << compact << ")\n";
    Document reopened(target);
    require(formatted(read(reopened)) == formatted(records), "Edited record did not survive reopen");
    std::cout << "PASS stable identity across reordered objects; save/reopen preserves exact edited records\n";
    // Future fields inside the selected payload survive parameter saves too.
    capnp::MallocMessageBuilder unknownPayload, patched;
    auto extended = unknownPayload.initRoot<capnp::AnyPointer>().initAsAnyStruct(1, 5);
    auto schematic = capnp::toAny(saved.getRoot<room::schema::Database>().getLib().getCells()[0].getContents()[0].getPayload().getSchematic());
    for (unsigned i = 0; i < schematic.getPointerSection().size(); ++i)
        extended.getPointerSection()[i].set(schematic.getPointerSection()[i]);
    extended.getPointerSection()[4].setAs<capnp::Text>("future schematic data");
    patched.setRoot(saved.getRoot<room::schema::Database>());
    auto payload = patched.getRoot<room::schema::Database>().getLib().getCells()[0].getContents()[0].getPayload();
    capnp::toAny(payload).getPointerSection()[0].set(unknownPayload.getRoot<capnp::AnyPointer>());
    auto unknownBytes = capnp::messageToFlatArray(patched);
    const auto unknownPath = target.parent_path() / "unknown-edited.room";
    { std::ofstream out(unknownPath, std::ios::binary); const auto b = unknownBytes.asBytes(); out.write(reinterpret_cast<const char *>(b.begin()), b.size()); }
    Document unknown(unknownPath);
    auto futureRecords = read(unknown);
    for (auto &r : futureRecords) if (r.kind == 'C' && r.attributes.find("name=R1 ") == 0) r.attributes = "name=R1 value=3k";
    stage(unknown, futureRecords); e = nullptr;
    ok = rx_commit(unknown.doc, &e); checked(ok, e);
    const auto preserved = message(bytes(unknownPath));
    kj::ArrayInputStream futureInput(kj::arrayPtr(reinterpret_cast<const kj::byte *>(preserved.data()), preserved.size()));
    capnp::InputStreamMessageReader futureReader(futureInput);
    auto futureSch = capnp::toAny(futureReader.getRoot<room::schema::Database>().getLib().getCells()[0].getContents()[0].getPayload().getSchematic());
    require(futureSch.getPointerSection()[4].getAs<capnp::Text>() == "future schematic data", "Future selected payload lost");
    std::cout << "PASS unknown selected-payload data preserved through parameter save\n";
    // Every prohibited state change must fail without changing even one original byte.
    const auto baseline = read(reopened);
    auto refuse = [&](std::vector<Record> edited, const std::string &label) {
        const auto originalBytes = bytes(target);
        stage(reopened, edited); rx_error *error = nullptr;
        const int result = rx_commit(reopened.doc, &error);
        require(!result, "Accepted forbidden edit: " + label);
        auto msg = rx_error_message(error);
        require(msg.size > 0, "Missing refusal diagnostic"); rx_error_free(error);
        require(bytes(target) == originalBytes, "Forbidden edit wrote file: " + label);
        std::cout << "PASS refuse " << label << "; original byte-identical\n";
    };
    auto mutate = [&](const std::string &label, auto change) {
        auto edited = baseline; change(edited); refuse(edited, label);
    };
    auto instance = [](auto &records) -> Record & { return *std::find_if(records.begin(), records.end(), [](const auto &r) { return r.kind == 'C'; }); };
    mutate("copied instance keeping its id", [&](auto &r) { auto v = instance(r); v.attributes = "name=R9 value=2k"; r.push_back(v); });
    mutate("changed version header", [&](auto &r) { for (auto &v : r) if (v.kind == 'v') v.attributes += " changed=1"; });
    mutate("changed global", [&](auto &r) { for (auto &v : r) if (v.kind == 'G') v.attributes = "changed=1"; });
    mutate("object id changing kind", [&](auto &r) { for (auto &v : r) if (v.kind == 'T') v.id = instance(r).id; instance(r).id = 0; });
    mutate("unknown id", [&](auto &r) { instance(r).id = 999999; });
    for (const std::string missing : {"xschem.native.layer", "xschem.native.sizeY", "xschem.native.attributes", "xschem.native.rotate", "xschem.native.flip"}) {
        auto corrupt = db;
        auto &props = corrupt.lib().cells()[0].contents()[0].block().shapes()[0].properties();
        props.erase(std::remove_if(props.begin(), props.end(), [&](const auto &p) { return p.name == missing; }), props.end());
        const auto corruptPath = target.parent_path() / ("corrupt-" + missing + ".room");
        corrupt.saveToFile(corruptPath.string(), room::ViewType::Schematic, {false});
        Document damaged(corruptPath); std::vector<Record> received; e = nullptr;
        ok = rx_read(damaged.doc, {nullptr, 0}, collect, &received, &e);
        require(!ok && received.empty(), "Corrupt metadata accepted: " + missing);
        auto msg = rx_error_message(e);
        require(std::string(msg.data, msg.size).find("metadata") != std::string::npos, "Missing corrupt metadata error");
        rx_error_free(e);
    }
    for (const auto &[field, value] : std::vector<std::pair<std::string, std::string>>{{"xschem.native.layer", "4x"}, {"xschem.native.sizeY", "big"}}) {
        auto corrupt = db;
        for (auto &p : corrupt.lib().cells()[0].contents()[0].block().shapes()[0].properties()) if (p.name == field) p.value = value;
        const auto corruptPath = target.parent_path() / ("corrupt-value-" + field + ".room");
        corrupt.saveToFile(corruptPath.string(), room::ViewType::Schematic, {false});
        Document damaged(corruptPath); std::vector<Record> received; e = nullptr;
        ok = rx_read(damaged.doc, {nullptr, 0}, collect, &received, &e);
        auto msg = rx_error_message(e); const std::string text(msg.data ? msg.data : "", msg.size); rx_error_free(e);
        require(!ok && text.find(field + ": '" + value + "'") != std::string::npos, "Corrupt " + field + " not named: " + text);
    }
    std::cout << "PASS corrupt native metadata groups return errors without crashing\n";
    for (const auto invalid : {"magnification"}) {
        auto unsupported = db;
        auto &instances = unsupported.lib().cells()[0].contents()[0].block().instances();
        instances[0].transform().mag = 2;
        const auto path = target.parent_path() / (std::string("invalid-") + invalid + ".room");
        unsupported.saveToFile(path.string(), room::ViewType::Schematic, {compact});
        Document damaged(path); std::vector<Record> received; e = nullptr;
        ok = rx_read(damaged.doc, {nullptr, 0}, collect, &received, &e);
        require(!ok && received.empty(), std::string("Unsupported open accepted: ") + invalid);
        require(rx_error_message(e).size > 0, "Missing unsupported open error"); rx_error_free(e);
    }
    std::cout << "PASS magnification refused before object delivery\n";
    {   // A file converted before graphs were shapes keeps its graph only in section.graph, without
        // a ROOM id; the refusal names it and asks for a new conversion.
        room::XschemImporter importer;
        auto graph = importer.importText("v {xschem version=3.4.5 file_version=1.2}\n", ".sch", "graph");
        graph.lib().cells()[0].contents()[0].properties().push_back({"section.graph", "B 2 0 0 100 100 {flags=graph}"});
        const auto path = target.parent_path() / "graph.room";
        graph.saveToFile(path.string(), room::ViewType::Schematic, {false});
        Document damaged(path); std::vector<Record> received; e = nullptr;
        ok = rx_read(damaged.doc, {nullptr, 0}, collect, &received, &e);
        const auto msg = rx_error_message(e);
        require(!ok && std::string(msg.data, msg.size).find("convert the .sch again") != std::string::npos,
                "Graph box refusal does not say so: " + std::string(msg.data, msg.size));
        rx_error_free(e);
    }
    std::cout << "PASS graphs of earlier conversions refused by name\n";

    // An unrelated writer publishes newer bytes after the session opens.
    Document stale(target); auto staleRecords = read(stale); stage(stale, staleRecords);
    { std::ofstream out(target, std::ios::binary | std::ios::app); out << 'x'; }
    const auto newer = bytes(target); e = nullptr; ok = rx_commit(stale.doc, &e);
    require(!ok, "Stale revision was accepted");
    auto message = rx_error_message(e); require(std::string(message.data, message.size).find("conflict") != std::string::npos, "Missing conflict diagnostic"); rx_error_free(e);
    require(bytes(target) == newer, "Stale save changed original bytes");
    std::cout << "PASS stale revision refused; original byte-identical\n";
    { std::ofstream out(target, std::ios::binary); out << savedBytes; }
    Document failure(target); auto failureRecords = read(failure); stage(failure, failureRecords);
    struct rlimit limit, originalLimit; require(!getrlimit(RLIMIT_FSIZE, &originalLimit), "getrlimit");
    limit = originalLimit; limit.rlim_cur = 1;
    auto previous = std::signal(SIGXFSZ, SIG_IGN);
    require(!setrlimit(RLIMIT_FSIZE, &limit), "inject write failure");
    e = nullptr; ok = rx_commit(failure.doc, &e);
    require(!setrlimit(RLIMIT_FSIZE, &originalLimit), "restore file limit"); std::signal(SIGXFSZ, previous);
    require(!ok, "Injected write failure was accepted"); rx_error_free(e);
    require(bytes(target) == savedBytes, "Write failure changed original bytes");
    std::cout << "PASS injected write failure; original byte-identical\n";
}

// Exercise decoded parameter values with and without exact-attribute metadata.
void escapedValues(const fs::path &target)
{
    for (bool metadata : {false, true}) {
        // A new Database each time: it overwrites what the adapter saved without a conflict check.
        auto write = [&] {
            room::Database db;
            auto &view = db.lib().getOrCreateCell("flat").getOrCreateContent(room::ViewType::Schematic);
            room::Instance inst("devices/res.sym", {});
            inst.properties() = {{"name", "R1"}, {"value", "10"}};
            if (metadata) inst.properties().push_back({"xschem.native.attributes", "name=R1 value=10"});
            view.block().instances().push_back(inst);
            db.saveToFile(target.string(), room::ViewType::Schematic);
        };
        write();
        for (const std::string value : {"{braces}", "a\"b", "a\\b", "ends\\", "a b", "a\nb"}) {
            write();
            Document doc(target); auto records = read(doc);
            std::string quoted = "\"";
            for (char c : value) { if (c == '\\' || c == '"') quoted += '\\'; quoted += c; }
            quoted += '"';
            for (auto &r : records) if (r.kind == 'C') {
                auto body = room::xschem::decodeString(r.attributes);
                body.replace(body.find("value=10"), 8, "value=" + quoted);
                r.attributes = encodeString(body);
            }
            stage(doc, records); rx_error *e = nullptr; int ok = rx_commit(doc.doc, &e); checked(ok, e);
            auto saved = room::Database::loadFromFile(target.string());
            const auto &props = saved.lib().cells()[0].contents()[0].block().instances()[0].properties();
            require(props[1].value == value, "Escaped value did not round-trip exactly");
            Document reopened(target); auto again = read(reopened); stage(reopened, again);
            ok = rx_commit(reopened.doc, &e); checked(ok, e);
        }
        // Reject CR before publication, including an outer escaped CR.
        for (const std::string cr : {"\r", "\\\r"}) {
            Document doc(target); auto records = read(doc);
            const auto original = bytes(target);
            require(room::xschem::decodeString("a" + cr + "b") == "a\rb", "Decoder lost CR");
            rx_error *e = nullptr; const int begun = rx_begin(doc.doc, &e); checked(begun, e);
            bool refused = false;
            for (auto &r : records) if (r.kind == 'C') {
                r.attributes = "name=R1 value=\"a" + cr + "b\"";
                rx_record c{r.kind, r.layer, r.rotation, r.flip, r.values.data(), r.values.size(), str(r.text), str(r.attributes)};
                refused = !rx_append(doc.doc, &c, &e);
                auto message = rx_error_message(e);
                require(std::string(message.data, message.size).find("Carriage returns") != std::string::npos,
                        "Missing CR diagnostic");
                rx_error_free(e);
            }
            require(refused && bytes(target) == original, "CR was accepted or changed original");
        }
        std::cout << "PASS CR refused without changing original; exact decoding (metadata=" << metadata << ")\n";
        std::cout << "PASS exact braces, quotes, backslashes, spaces and newlines (metadata=" << metadata << ")\n";
    }
}

// A writer waiting for the sibling lock must recheck the revision after acquiring it.
void lockedConflict(const fs::path &target)
{
    room::Database db;
    auto &v = db.lib().getOrCreateCell("flat").getOrCreateContent(room::ViewType::Schematic);
    room::Instance inst("devices/res.sym", {}); inst.properties() = {{"name", "R1"}, {"value", "10"}};
    v.block().instances().push_back(inst); db.saveToFile(target.string(), room::ViewType::Schematic);
    v.block().instances()[0].properties()[1].value = "999";
    const auto externalPath = target.string() + ".external";
    db.saveToFile(externalPath, room::ViewType::Schematic);
    int gate[2]; require(pipe(gate) == 0, "pipe");
    int fd = open((target.string() + ".lock").c_str(), O_CREAT | O_RDWR, 0600);
    require(fd >= 0 && flock(fd, LOCK_EX) == 0, "lock");
    auto child = fork(); require(child >= 0, "fork");
    if (!child) {
        close(fd); close(gate[0]);
        Document doc(target); auto r = read(doc);
        for (auto &record : r) if (record.kind == 'C') record.attributes.replace(record.attributes.find("value=10"), 8, "value=222");
        stage(doc, r); require(write(gate[1], "r", 1) == 1, "signal");
        rx_error *e = nullptr; int ok = rx_commit(doc.doc, &e);
        auto message = rx_error_message(e);
        bool conflict = std::string(message.data ? message.data : "", message.size).find("conflict") != std::string::npos;
        rx_error_free(e); _exit(!ok && conflict ? 0 : 1);
    }
    close(gate[1]); char ready; require(::read(gate[0], &ready, 1) == 1, "ready"); close(gate[0]);
    require(rename(externalPath.c_str(), target.c_str()) == 0, "publish external");
    const auto external = bytes(target);
    require(flock(fd, LOCK_UN) == 0, "unlock"); close(fd);
    int status; require(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0, "Waiting writer failed to refuse conflict");
    require(bytes(target) == external, "Concurrent update overwritten");
    std::cout << "PASS locked concurrent writer refused; external update retained\n";
}

template<class F> auto withRoot(const std::string &file, F &&fn)
{
    const auto data = message(file);
    kj::ArrayInputStream input(kj::arrayPtr(reinterpret_cast<const kj::byte *>(data.data()), data.size()));
    capnp::InputStreamMessageReader reader(input);
    return fn(reader.getRoot<room::schema::Database>());
}
bool sameWords(const kj::Array<capnp::word> &a, const kj::Array<capnp::word> &b)
{
    return a.size() == b.size() && !std::memcmp(a.begin(), b.begin(), a.size() * sizeof(capnp::word));
}
template<class T> unsigned knownPointers() { return capnp::Schema::from<T>().getProto().getStruct().getPointerCount(); }
// Give every element of a struct list one extra pointer; the given elements hold text there
// (a field from a newer schema).
void enlargeList(capnp::AnyPointer::Builder slot, const std::map<unsigned, const char *> &texts)
{
    auto old = slot.asReader().getAs<capnp::AnyList>().as<capnp::List<capnp::AnyStruct>>();
    require(old.size() > texts.rbegin()->first, "List too short to enlarge");
    const uint16_t dataWords = old[0].getDataSection().size() / 8, pointers = old[0].getPointerSection().size();
    capnp::MallocMessageBuilder scratch;
    auto list = scratch.initRoot<capnp::AnyPointer>().initAsListOfAnyStruct(dataWords, pointers + 1, old.size());
    for (unsigned i = 0; i < old.size(); ++i) {
        auto data = old[i].getDataSection(); std::memcpy(list[i].getDataSection().begin(), data.begin(), std::min<size_t>(data.size(), dataWords * 8u));
        for (unsigned j = 0; j < old[i].getPointerSection().size(); ++j) list[i].getPointerSection()[j].set(old[i].getPointerSection()[j]);
    }
    for (const auto &[element, text] : texts) list[element].getPointerSection()[pointers].setAs<capnp::Text>(text);
    slot.set(scratch.getRoot<capnp::AnyPointer>().asReader());
}
void enlargeList(capnp::AnyPointer::Builder slot, unsigned element, const char *text) { enlargeList(slot, {{element, text}}); }
std::string unknownText(capnp::AnyStruct::Reader r, unsigned pointer)
{
    auto p = r.getPointerSection();
    return pointer < p.size() && !p[pointer].isNull() ? std::string(p[pointer].getAs<capnp::Text>().cStr()) : "";
}

// Free editing: insert, delete, move, rotate, rename, change symbol, wires, texts, lines, copy,
// reorder; untouched data, ids and fields of newer schemas survive; refusals change nothing.
void freeEdits(const fs::path &dir, bool compact)
{
    room::Database db;
    auto &cell = db.lib().getOrCreateCell("flat");
    auto &sch = cell.getOrCreateContent(room::ViewType::Schematic);
    sch.setDbuPerEditorUnit(1000);
    sch.layers().emplace_back(0, 0, "wire", room::LayerPurpose::Wire);
    sch.layers().emplace_back(1, 0, "drawing");
    sch.layers().emplace_back(2, 0, "label", room::LayerPurpose::Label);
    for (auto [name, x] : {std::pair{"R1", 0}, std::pair{"R2", 100000}}) {
        room::Instance inst("devices/res.sym", {x, 0});
        inst.properties() = {{"name", name}, {"value", "1k"}, {"vendor.hidden", "KEEP"}};
        sch.block().instances().push_back(inst);
    }
    room::Shape::PathData wire; wire.layerId = 0; wire.width = 1; wire.points = {{0, -30000}, {100000, -30000}};
    room::Shape wireShape(wire); wireShape.properties() = {{"lab", "A"}};
    sch.block().shapes().push_back(wireShape);
    room::Shape::TextData text; text.text = "note"; text.layerId = 2; text.position = {0, 50000}; text.height = 400;
    room::Shape textShape(text); textShape.properties() = {{"rotate", "0"}, {"mirror", "0"}, {"sizeY", "0.4"}};
    sch.block().shapes().push_back(textShape);
    room::Net net("A"); net.terms().emplace_back("A", 0, room::Point{0, -30000}); net.terms().emplace_back("A", 0, room::Point{100000, -30000});
    sch.block().nets().push_back(net);
    auto &layout = cell.getOrCreateContent(room::ViewType::Layout);
    room::Shape::RectData rectangle; rectangle.box = {1, 2, 300, 400}; layout.block().shapes().emplace_back(rectangle);
    db.lib().getOrCreateCell("untouched").properties().push_back({"opaque", "preserve"});
    const auto fixture = dir / (compact ? "free-compact.room" : "free.room");
    db.saveToFile(fixture.string(), room::ViewType::Schematic, {compact});
    // R2 and the wire carry a pointer field from a newer schema.
    {
        auto original = bytes(fixture);
        capnp::MallocMessageBuilder message;
        withRoot(original, [&](auto root) { message.setRoot(root); return 0; });
        auto view = message.getRoot<room::schema::Database>().getLib().getCells()[0].getContents()[0].getPayload().getSchematic();
        auto container = compact ? capnp::toAny(view.getCompact()) : capnp::toAny(view.getBlock());
        enlargeList(container.getPointerSection()[1], 1, "KEEP-UNKNOWN-INSTANCE");
        if (!compact) enlargeList(capnp::toAny(view.getBlock()).getPointerSection()[0], 0, "KEEP-UNKNOWN-SHAPE");
        auto flat = capnp::messageToFlatArray(message);
        std::ofstream out(fixture, std::ios::binary); auto b = flat.asBytes(); out.write(reinterpret_cast<const char *>(b.begin()), b.size());
    }
    const auto fixtureBytes = bytes(fixture);
    const auto canonicalRegion = [](const std::string &data, unsigned cellIndex, int content) {
        return withRoot(data, [&](auto root) {
            auto c = root.getLib().getCells()[cellIndex];
            return content < 0 ? capnp::canonicalize(c) : capnp::canonicalize(c.getContents()[content]);
        });
    };
    const auto layoutBefore = canonicalRegion(fixtureBytes, 0, 1), otherBefore = canonicalRegion(fixtureBytes, 1, -1);
    auto find = [](std::vector<Record> &records, const std::string &needle) -> Record & {
        auto it = std::find_if(records.begin(), records.end(), [&](const auto &r) { return (r.attributes + r.text).find(needle) != std::string::npos; });
        require(it != records.end(), "No record with " + needle); return *it;
    };
    auto byKind = [](const std::vector<Record> &records, char kind) {
        std::vector<Record> out; for (const auto &r : records) if (r.kind == kind) out.push_back(r); return out;
    };
    int scenario = 0;
    auto accept = [&](const std::string &label, auto change) {
        const auto path = dir / ((compact ? "free-compact-" : "free-") + std::to_string(++scenario) + ".room");
        { std::ofstream out(path, std::ios::binary); out << fixtureBytes; }
        std::vector<Record> before, staged;
        {
            Document doc(path); before = read(doc); staged = before; change(staged);
            stage(doc, staged); rx_error *e = nullptr; { const int ok = rx_commit(doc.doc, &e); checked(ok, e); }
        }
        Document reopened(path); const auto after = read(reopened);
        std::set<uint64_t> seen, oldIds;
        for (const auto &r : before) if (r.id) oldIds.insert(r.id);
        for (char kind : std::string("CNLT")) {
            auto want = byKind(staged, kind), got = byKind(after, kind);
            require(want.size() == got.size(), label + ": object count differs for " + kind);
            for (size_t i = 0; i < want.size(); ++i) {
                auto w = want[i]; const auto &g = got[i];
                require(g.id && seen.insert(g.id).second, label + ": duplicate or missing id");
                if (w.id && !(w.id & RX_LOCAL_ID)) require(g.id == w.id, label + ": id of a surviving object changed");
                else require(!oldIds.count(g.id), label + ": new object reused an old id");
                w.id = g.id;
                if ((w.kind == 'N' || w.kind == 'L') && std::make_pair(w.values[0], w.values[1]) > std::make_pair(w.values[2], w.values[3])) {
                    std::swap(w.values[0], w.values[2]); std::swap(w.values[1], w.values[3]);
                }
                require(formatted({w}) == formatted({g}), label + ": reopened object differs\n  want " + formatted({w}) + "  got  " + formatted({g}));
            }
        }
        const auto saved = bytes(path);
        require(sameWords(canonicalRegion(saved, 0, 1), layoutBefore), label + ": layout view changed");
        // The persisted library index (edited cell's entry, top cells, placement count) matches a fresh
        // build; the other cell's entry is left as stored.
        const auto fresh = room::LibIndex::build(room::Database::loadFromFile(path.string()).lib(), room::ViewType::Schematic);
        const auto otherEntry = [](const std::string &data) {
            return withRoot(data, [](auto root) { return capnp::canonicalize(root.getLib().getIndex().getEntries()[1]); });
        };
        require(sameWords(otherEntry(saved), otherEntry(fixtureBytes)), label + ": library index entry of the other cell changed");
        withRoot(saved, [&](auto root) {
            const auto index = root.getLib().getIndex();
            std::vector<std::string> top;
            for (auto t : index.getTopCells()) top.push_back(t.cStr());
            require(top == fresh.topCells && index.getPlacementCount() == fresh.placementCount && index.getEntries().size() == 2,
                    label + ": library index is stale");
            for (auto entry : index.getEntries()) {
                const std::string name = entry.getName().cStr();
                if (name != "flat") continue;
                const auto box = entry.getBbox(); const auto want = fresh.cellBboxes.at(name);
                std::vector<std::string> refs;
                for (auto r : entry.getChildRefs()) refs.push_back(r.cStr());
                require(box.getLlx() == want.llx && box.getLly() == want.lly && box.getUrx() == want.urx && box.getUry() == want.ury &&
                        refs == fresh.childRefs.at(name) && entry.getRefCount() == fresh.referenceCount.at(name),
                        label + ": library index entry of " + name + " is stale");
            }
            return 0;
        });
        require(sameWords(canonicalRegion(saved, 1, -1), otherBefore), label + ": other cell changed");
        withRoot(saved, [&](auto root) {
            auto view = root.getLib().getCells()[0].getContents()[0].getPayload().getSchematic();
            // A compact view whose shapes changed is stored in block form.
            bool kept = false;
            for (auto instances : {view.getCompact().getInstances(), view.getBlock().getInstances()})
                for (auto inst : instances) kept |= unknownText(capnp::AnyStruct::Reader(inst), knownPointers<room::schema::Instance>()) == "KEEP-UNKNOWN-INSTANCE";
            require(kept, label + ": unknown instance field lost");
            if (!compact) {
                bool shapeKept = false;
                for (auto shape : view.getBlock().getShapes()) shapeKept |= unknownText(capnp::AnyStruct::Reader(shape), knownPointers<room::schema::Shape>()) == "KEEP-UNKNOWN-SHAPE";
                require(shapeKept || label.find("deleted wire") != std::string::npos, label + ": unknown shape field lost");
            }
            return 0;
        });
        std::cout << "PASS " << label << ": reopen equals staged, ids stable, layout/other cell identical (compact=" << compact << ")\n";
        return after;
    };
    accept("added instance and wire", [&](auto &r) {
        Record c; c.kind = 'C'; c.text = "devices/res.sym"; c.values = {200, 0}; c.attributes = "name=R3 value=2k"; r.push_back(c);
        Record n; n.kind = 'N'; n.values = {100, 0}; n.values.push_back(200); n.values.push_back(0); n.attributes = "lab=B"; n.id = RX_LOCAL_ID | 1; r.push_back(n);
    });
    accept("deleted instance R1", [&](auto &r) { r.erase(std::find_if(r.begin(), r.end(), [](const auto &v) { return v.kind == 'C' && v.attributes.find("name=R1") != std::string::npos; })); });
    accept("moved R2 with its wire", [&](auto &r) { find(r, "name=R2").values[1] = 40; find(r, "lab=A").values[3] = 40; });
    accept("rotated and flipped R2", [&](auto &r) { find(r, "name=R2").rotation = 1; find(r, "name=R2").flip = 1; });
    accept("renamed R2 and added a key", [&](auto &r) { find(r, "name=R2").attributes = "name=R7 value=1k extra=\"a b\""; });
    accept("changed symbol of R1", [&](auto &r) { find(r, "name=R1").text = "devices/capa.sym"; });
    accept("deleted wire", [&](auto &r) { r.erase(std::find_if(r.begin(), r.end(), [](const auto &v) { return v.kind == 'N'; })); });
    accept("edited and moved text", [&](auto &r) { auto &t = find(r, "note"); t.text = "edited note"; t.values[0] = 10; });
    accept("added line", [&](auto &r) { Record l; l.kind = 'L'; l.layer = 4; l.values = {0, 0, 50, 50}; l.attributes = "dash=3"; r.push_back(l); });
    accept("pasted copy of R1", [&](auto &r) { auto c = find(r, "name=R1"); c.id = 0; c.values[0] = 300; c.attributes = "name=R8 value=1k"; r.push_back(c); });
    accept("reordered instances", [&](auto &r) {
        auto a = std::find_if(r.begin(), r.end(), [](const auto &v) { return v.kind == 'C'; });
        auto b = std::find_if(a + 1, r.end(), [](const auto &v) { return v.kind == 'C'; });
        std::iter_swap(a, b);
    });
    // Unchanged wires keep nets untouched; changed wires rebuild them and the net keeps its id.
    {
        const auto path = dir / ((compact ? "free-compact-" : "free-") + std::string("nets.room"));
        { std::ofstream out(path, std::ios::binary); out << fixtureBytes; }
        Document doc(path); auto records = read(doc); const auto before = nets(doc);
        Record n; n.kind = 'N'; n.values = {100, -30, 100, -80}; n.attributes = ""; records.push_back(n);
        stage(doc, records); rx_error *e = nullptr; { const int ok = rx_commit(doc.doc, &e); checked(ok, e); }
        Document reopened(path); read(reopened); const auto after = nets(reopened);
        require(after.count("A") && after.at("A") == before.at("A") && after.size() == 1, "Net A must keep its id and absorb the new wire");
        const auto saved = room::Database::loadFromFile(path.string());
        require(saved.lib().cells()[0].findContent(room::ViewType::Schematic)->block().nets()[0].terms().size() == 3, "Net A terms not rebuilt");
        std::cout << "PASS nets rebuilt from wires; net keeps its id (compact=" << compact << ")\n";
    }
    // Editor-local ids map to the same ROOM id on later saves; deleted objects come back with their id.
    {
        const auto path = dir / ((compact ? "free-compact-" : "free-") + std::string("local.room"));
        { std::ofstream out(path, std::ios::binary); out << fixtureBytes; }
        Document doc(path); auto base = read(doc);
        auto withNew = base;
        Record l; l.kind = 'L'; l.layer = 4; l.values = {0, 0, 10, 10}; l.id = RX_LOCAL_ID | 42; withNew.push_back(l);
        rx_error *e = nullptr;
        stage(doc, withNew); { const int ok = rx_commit(doc.doc, &e); checked(ok, e); }
        const auto assigned = [&] { Document again(path); auto r = read(again); return std::find_if(r.begin(), r.end(), [](const auto &v) { return v.kind == 'L'; })->id; }();
        auto r1 = std::find_if(base.begin(), base.end(), [](const auto &v) { return v.kind == 'C'; });
        auto deleted = base; deleted.erase(deleted.begin() + (r1 - base.begin()));
        stage(doc, deleted); { const int ok = rx_commit(doc.doc, &e); checked(ok, e); }           // line and R1 gone
        stage(doc, withNew); { const int ok = rx_commit(doc.doc, &e); checked(ok, e); }           // undo: both back
        Document again(path); auto back = read(again);
        auto line = std::find_if(back.begin(), back.end(), [](const auto &v) { return v.kind == 'L'; });
        require(line != back.end() && line->id == assigned, "Local id did not map to its first ROOM id");
        require(std::any_of(back.begin(), back.end(), [&](const auto &v) { return v.id == r1->id && v.kind == 'C'; }), "Deleted object did not come back with its id");
        std::cout << "PASS editor-local ids stable across saves; undo after save restores ids (compact=" << compact << ")\n";
    }
    // The attributes of an object as last saved: read ones, then the commit's, also via a local id.
    {
        const auto path = dir / ((compact ? "free-compact-" : "free-") + std::string("saved-attributes.room"));
        { std::ofstream out(path, std::ios::binary); out << fixtureBytes; }
        Document doc(path); auto records = read(doc);
        auto wire = std::find_if(records.begin(), records.end(), [](const auto &v) { return v.kind == 'N'; });
        require(wire != records.end(), "Fixture has no wire");
        auto saved = [&](uint64_t id) {
            rx_string s{};
            return rx_saved_attributes(doc.doc, id, &s) ? std::optional<std::string>(std::string(s.data, s.size)) : std::nullopt;
        };
        require(saved(wire->id) == wire->attributes, "Read attributes not remembered");
        require(!saved(RX_LOCAL_ID | 9) && !saved(1u << 30), "Unknown id has saved attributes");
        wire->attributes = "lab=renamed";
        Record l; l.kind = 'L'; l.layer = 4; l.values = {0, 0, 10, 10}; l.attributes = "dash=3"; l.id = RX_LOCAL_ID | 9;
        records.push_back(l);
        stage(doc, records); rx_error *e = nullptr; { const int ok = rx_commit(doc.doc, &e); checked(ok, e); }
        require(saved(wire->id) == std::string("lab=renamed") && saved(RX_LOCAL_ID | 9) == std::string("dash=3"),
                "Committed attributes not remembered");
        std::cout << "PASS attributes as last saved, by read and editor-local id (compact=" << compact << ")\n";
    }
    // Ids of objects deleted in an earlier session are never given out again.
    {
        const auto path = dir / ((compact ? "free-compact-" : "free-") + std::string("no-reuse.room"));
        { std::ofstream out(path, std::ios::binary); out << fixtureBytes; }
        auto commitOnce = [&](const std::function<void(std::vector<Record> &)> &edit) {
            Document doc(path); auto records = read(doc); edit(records);
            stage(doc, records); rx_error *e = nullptr; const int ok = rx_commit(doc.doc, &e); checked(ok, e);
        };
        auto addLine = [](std::vector<Record> &r) {
            Record l; l.kind = 'L'; l.layer = 4; l.values = {0, 0, 10, 10}; l.id = RX_LOCAL_ID | 7; r.push_back(l);
        };
        auto lineId = [&] {
            Document doc(path); auto r = read(doc);
            return std::find_if(r.begin(), r.end(), [](const auto &v) { return v.kind == 'L'; })->id;
        };
        commitOnce(addLine);
        const auto deletedId = lineId();
        commitOnce([](std::vector<Record> &r) { r.erase(std::find_if(r.begin(), r.end(), [](const auto &v) { return v.kind == 'L'; })); });
        commitOnce(addLine);
        const auto newId = lineId();
        require(newId > deletedId, "Deleted id " + std::to_string(deletedId) + " given out again as " + std::to_string(newId));
        std::cout << "PASS ids deleted in an earlier session are not reused (compact=" << compact << ")\n";
    }
    // Fields of a newer schema inside a replaced sub-struct refuse the edit; nothing is written.
    {
        const auto path = dir / ((compact ? "free-compact-" : "free-") + std::string("newer.room"));
        capnp::MallocMessageBuilder message;
        withRoot(fixtureBytes, [&](auto root) { message.setRoot(root); return 0; });
        auto view = message.getRoot<room::schema::Database>().getLib().getCells()[0].getContents()[0].getPayload().getSchematic();
        auto instance = (compact ? view.getCompact().getInstances() : view.getBlock().getInstances())[0];
        enlargeList(capnp::toAny(instance).getPointerSection()[2], 0, "NEWER-PROPERTY-FIELD");
        auto flat = capnp::messageToFlatArray(message);
        { std::ofstream out(path, std::ios::binary); auto b = flat.asBytes(); out.write(reinterpret_cast<const char *>(b.begin()), b.size()); }
        const auto original = bytes(path);
        Document doc(path); auto records = read(doc);
        find(records, "name=R1").values[0] = 10;
        stage(doc, records); rx_error *e = nullptr;
        require(!rx_commit(doc.doc, &e) && bytes(path) == original, "Edit dropping newer-schema fields was accepted");
        auto msg = rx_error_message(e); require(std::string(msg.data, msg.size).find("newer tool") != std::string::npos, "Missing newer-schema refusal"); rx_error_free(e);
        std::cout << "PASS edit that would drop newer-schema fields refused; file unchanged (compact=" << compact << ")\n";
    }
}

// A deleted instance, wire and net restored later in the session (undo after save) get back
// what Xschem never saw: hidden properties and fields of newer schemas. Uses freeEdits' fixture.
void restoredObjects(const fs::path &dir, bool compact)
{
    const auto path = dir / (compact ? "restore-compact.room" : "restore.room");
    {
        capnp::MallocMessageBuilder message;
        withRoot(bytes(dir / (compact ? "free-compact.room" : "free.room")), [&](auto root) { message.setRoot(root); return 0; });
        auto view = message.getRoot<room::schema::Database>().getLib().getCells()[0].getContents()[0].getPayload().getSchematic();
        enlargeList((compact ? capnp::toAny(view.getCompact()) : capnp::toAny(view.getBlock())).getPointerSection()[2], 0, "KEEP-UNKNOWN-NET");
        // R2 as an earlier save left it: exact Xschem attributes, plus a property only another tool sees.
        auto props = (compact ? view.getCompact().getInstances() : view.getBlock().getInstances())[1].initProperties(4);
        const char *values[][2] = {{"name", "R2"}, {"value", "1k"}, {"vendor.hidden", "KEEP"}, {"xschem.native.attributes", "name=R2 value=1k"}};
        for (unsigned i = 0; i < 4; ++i) { props[i].setName(values[i][0]); props[i].setValue(values[i][1]); }
        auto flat = capnp::messageToFlatArray(message);
        std::ofstream out(path, std::ios::binary); auto b = flat.asBytes(); out.write(reinterpret_cast<const char *>(b.begin()), b.size());
    }
    Document doc(path);
    auto edited = read(doc);
    auto r2 = std::find_if(edited.begin(), edited.end(), [](const auto &r) { return r.attributes.find("name=R2") != std::string::npos; });
    require(r2 != edited.end() && r2->attributes == "name=R2 value=1k", "Fixture R2");
    r2->attributes = "name=R2 value=2k";
    const auto r2id = r2->id;
    auto wire = std::find_if(edited.begin(), edited.end(), [](const auto &r) { return r.kind == 'N'; });
    wire->values[3] = wire->values[1];                        // touch the wire so nets rebuild
    const auto wireId = wire->id;
    const auto netId = nets(doc).at("A");
    auto commit = [&](const std::vector<Record> &records) {
        stage(doc, records); rx_error *e = nullptr; const int ok = rx_commit(doc.doc, &e); checked(ok, e);
    };
    commit(edited);
    auto deleted = edited;
    deleted.erase(std::remove_if(deleted.begin(), deleted.end(), [&](const auto &r) { return r.id == r2id || r.id == wireId; }), deleted.end());
    commit(deleted);
    withRoot(bytes(path), [&](auto root) {
        auto view = root.getLib().getCells()[0].getContents()[0].getPayload().getSchematic();
        for (auto inst : view.getBlock().getInstances()) require(inst.getId() != r2id, "R2 not deleted");
        require(view.getBlock().getNets().size() == 0, "Net A not deleted with its only wire");
        return 0;
    });
    commit(edited);                                          // undo after save
    withRoot(bytes(path), [&](auto root) {
        auto block = root.getLib().getCells()[0].getContents()[0].getPayload().getSchematic().getBlock();
        bool instance = false, shape = compact, net = false;
        for (auto inst : block.getInstances()) if (inst.getId() == r2id) {
            bool hidden = false;
            for (auto p : inst.getProperties()) hidden |= std::string(p.getName().cStr()) == "vendor.hidden" && std::string(p.getValue().cStr()) == "KEEP";
            instance = hidden && unknownText(capnp::AnyStruct::Reader(inst), knownPointers<room::schema::Instance>()) == "KEEP-UNKNOWN-INSTANCE";
        }
        for (auto s : block.getShapes()) if (s.getId() == wireId && !compact) // compact fixtures have no shape field
            shape = unknownText(capnp::AnyStruct::Reader(s), knownPointers<room::schema::Shape>()) == "KEEP-UNKNOWN-SHAPE";
        for (auto n : block.getNets()) if (n.getId() == netId)
            net = unknownText(capnp::AnyStruct::Reader(n), knownPointers<room::schema::Net>()) == "KEEP-UNKNOWN-NET";
        require(instance, "Restored R2 lost its id, hidden property or newer-schema field");
        require(shape, "Restored wire lost its newer-schema field");
        require(net, "Restored net lost its id or newer-schema field");
        return 0;
    });
    std::cout << "PASS deleted instance, wire and net restored after save keep ids, hidden properties and newer-schema fields (compact=" << compact << ")\n";
}

bool commitOrUnchanged(Document &doc, const fs::path &path, std::string &message);

// Net policy: ids, signal types and newer-schema fields follow terms and wires, not the converter's
// renumbered N$k names; nets from other tools (terms without wires) are kept; typed nets win merges.
void netIdentity(const fs::path &dir)
{
    const auto fixture = dir / "net-identity.room";
    {
        room::Database db;
        auto &cell = db.lib().getOrCreateCell("flat");
        auto &sch = cell.getOrCreateContent(room::ViewType::Schematic);
        sch.setDbuPerEditorUnit(1000);
        std::vector<std::string> warnings;
        room::xschem::importRecords({"N 0 0 100 0 {}", "N 0 100 100 100 {}", "N 0 200 100 200 {}", "N 300 0 400 0 {}", "N 400 0 500 0 {}"}, cell, sch, warnings);
        require(warnings.empty() && sch.block().nets().size() == 4, "Net fixture");
        for (auto &net : sch.block().nets()) {
            const auto y = net.terms()[0].position().y, x = net.terms()[0].position().x;
            if (x < 300000 && std::abs(y) == 100000) net.setSigType(room::SigType::Clock);
            if (x >= 300000) net.setSigType(room::SigType::Power);
        }
        // Nets of another tool: pins without wires.
        room::Net ext("EXT"); ext.terms().emplace_back("p1", 0, room::Point{600000, 0}); ext.terms().emplace_back("p2", 0, room::Point{700000, 0});
        room::Net ck2("CK2", room::SigType::Clock); ck2.terms().emplace_back("p", 0, room::Point{800000, 0});
        sch.block().nets().push_back(ext); sch.block().nets().push_back(ck2);
        room::assignMissingObjectIds(sch.block());
        db.saveToFile(fixture.string(), room::ViewType::Schematic, {false});
        // The clock net and EXT carry a field from a newer schema.
        size_t clock = 0;
        for (size_t k = 0; k < sch.block().nets().size(); ++k) if (sch.block().nets()[k].sigType() == room::SigType::Clock && !clock) clock = k;
        const auto original = bytes(fixture);
        capnp::MallocMessageBuilder message;
        withRoot(original, [&](auto root) { message.setRoot(root); return 0; });
        auto view = message.getRoot<room::schema::Database>().getLib().getCells()[0].getContents()[0].getPayload().getSchematic();
        enlargeList(capnp::toAny(view.getBlock()).getPointerSection()[2], {{unsigned(clock), "CLOCK-DATA"}, {4u, "EXT-DATA"}});
        auto flat = capnp::messageToFlatArray(message);
        std::ofstream out(fixture, std::ios::binary); auto b = flat.asBytes(); out.write(reinterpret_cast<const char *>(b.begin()), b.size());
    }
    const auto fixtureBytes = bytes(fixture);
    // A net as saved: name, signal type, term points (DBU) and its newer-schema field.
    struct NetState {
        uint64_t id; std::string name; room::SigType type; std::set<std::pair<int64_t, int64_t>> points; std::string unknown;
        bool operator==(const NetState &o) const { return std::tie(id, name, type, points, unknown) == std::tie(o.id, o.name, o.type, o.points, o.unknown); }
    };
    auto netsOf = [](const fs::path &path) {
        std::vector<NetState> result;
        withRoot(bytes(path), [&](auto root) {
            for (auto n : root.getLib().getCells()[0].getContents()[0].getPayload().getSchematic().getBlock().getNets()) {
                NetState state{n.getId(), n.getName().cStr(), room::SigType(n.getSigType()), {}, unknownText(capnp::AnyStruct::Reader(n), knownPointers<room::schema::Net>())};
                for (auto t : n.getTerms()) state.points.insert({t.getPosition().getX(), std::abs(t.getPosition().getY())});
                result.push_back(state);
            }
            return 0;
        });
        return result;
    };
    // The net with a term at editor point (x, y).
    auto netAt = [&](const fs::path &path, double x, double y) {
        const auto all = netsOf(path);
        std::vector<NetState> found;
        for (const auto &n : all) if (n.points.count({int64_t(x * 1000), int64_t(std::abs(y) * 1000)})) found.push_back(n);
        require(found.size() == 1, "Expected one net at (" + std::to_string(x) + ", " + std::to_string(y) + "), found " + std::to_string(found.size()));
        return found[0];
    };
    auto byName = [&](const fs::path &path, const std::string &name) {
        for (const auto &n : netsOf(path)) if (n.name == name) return n;
        throw std::runtime_error("No net " + name);
    };
    auto wireAt = [](std::vector<Record> &r, double x, double y) -> Record & {
        auto it = std::find_if(r.begin(), r.end(), [&](const auto &v) { return v.kind == 'N' && v.values[0] == x && std::abs(v.values[1]) == y; });
        require(it != r.end(), "No wire"); return *it;
    };
    auto erase = [&](std::vector<Record> &r, double x, double y) { r.erase(r.begin() + (&wireAt(r, x, y) - r.data())); };
    // Like Xschem, a new wire gets an editor-local id that it keeps over later saves.
    uint64_t local = 0;
    auto wire = [&](std::vector<Record> &r, double x1, double y1, double x2, double y2) {
        Record n; n.kind = 'N'; n.values = {x1, y1, x2, y2}; n.id = RX_LOCAL_ID | ++local; r.push_back(n);
    };
    int cases = 0;
    // Device pins sit at the wire ends (not at the power net's middle junction).
    const std::vector<double> pins = {0, 0, 100, 0, 0, 100, 100, 100, 0, 200, 100, 200, 300, 0, 500, 0};
    // Saves each change in turn in one session; the last must be refused iff !accepted.
    auto run = [&](std::vector<std::function<void(std::vector<Record> &)>> changes, bool accepted) {
        const auto path = dir / ("net-identity-" + std::to_string(++cases) + ".room");
        { std::ofstream out(path, std::ios::binary); out << fixtureBytes; }
        Document doc(path); auto staged = read(doc);
        std::string text;
        for (size_t i = 0; i < changes.size(); ++i) {
            changes[i](staged);
            stage(doc, staged, pins);
            const auto before = bytes(path);
            const bool ok = commitOrUnchanged(doc, path, text);
            const bool want = accepted || i + 1 < changes.size();
            require(ok == want, "Net case " + std::to_string(cases) + (ok ? ": accepted" : ": refused: " + text));
            if (!ok) require(bytes(path) == before, "Refusal changed the file");
        }
        return std::make_pair(path, text);
    };
    const auto clock = netAt(fixture, 0, 100), power = netAt(fixture, 300, 0), ext = byName(fixture, "EXT"), ck2 = byName(fixture, "CK2");
    require(clock.type == room::SigType::Clock && clock.unknown == "CLOCK-DATA" && ext.unknown == "EXT-DATA", "Fixture nets");
    {   // Deleting the y=0 wire renumbers N$k; the clock net keeps id, type and field; other tools' nets stay untouched.
        auto [path, _] = run({[&](auto &r) { erase(r, 0, 0); }}, true);
        require(netAt(path, 0, 100) == clock && netAt(path, 0, 200).id == netAt(fixture, 0, 200).id, "Net on a kept wire changed");
        require(byName(path, "EXT") == ext && byName(path, "CK2") == ck2, "Unrelated wire edit changed a net without wires");
    }
    {   // A label renames the net; it keeps its id.
        auto [path, _] = run({[&](auto &r) { wireAt(r, 0, 100).attributes = "lab=CLK"; }}, true);
        require(netAt(path, 0, 100).id == clock.id && netAt(path, 0, 100).name == "CLK", "Renamed net lost its id");
    }
    {   // Splitting the power net: the larger part keeps the id, both parts stay power.
        auto [path, _] = run({[&](auto &r) { wireAt(r, 400, 0).values = {410, 0, 500, 0}; }}, true);
        const auto a = netAt(path, 300, 0), b = netAt(path, 410, 0);
        require(a.type == room::SigType::Power && b.type == room::SigType::Power, "Split lost the signal type");
        require(a.id == power.id && b.id != power.id, "The larger part keeps the net id");
    }
    {   // Redrawing the clock net's only wire (delete, draw again, reversed) keeps id, type and field.
        auto [path, _] = run({[&](auto &r) { erase(r, 0, 100); wire(r, 100, 100, 0, 100); }}, true);
        require(netAt(path, 0, 100) == clock, "Redrawn clock net lost its id, type or field");
    }
    {   // Redrawn with a corner (two wires, same end terminals): still the same net.
        auto [path, _] = run({[&](auto &r) { erase(r, 0, 100); wire(r, 0, 100, 50, 100); wire(r, 50, 100, 100, 100); }}, true);
        const auto n = netAt(path, 0, 100);
        require(n.id == clock.id && n.type == clock.type && n.unknown == clock.unknown, "Clock net redrawn with a corner lost its identity");
    }
    {   // Joining the clock net and a plain net keeps the clock net's id, type and field.
        auto [path, _] = run({[&](auto &r) { wire(r, 100, 100, 100, 200); }}, true);
        const auto n = netAt(path, 0, 200);
        require(n.id == clock.id && n.type == room::SigType::Clock && n.unknown == "CLOCK-DATA" && netAt(path, 0, 100).id == clock.id,
                "Join of clock and plain net lost the clock net");
    }
    {   // Joining clock and power refuses, naming both nets.
        auto [path, text] = run({[&](auto &r) { wire(r, 100, 100, 300, 0); }}, false);
        require(text.find("different signal types") != std::string::npos && text.find(clock.name + " (clock)") != std::string::npos &&
                text.find(power.name + " (power)") != std::string::npos, "Refusal does not name both nets: " + text);
    }
    {   // A wire from EXT's pin continues EXT (id, name, field, other pin); a later unrelated wire edit keeps it.
        auto [path, _] = run({[&](auto &r) { wire(r, 600, 0, 650, 0); }, [&](auto &r) { erase(r, 0, 0); }}, true);
        const auto n = netAt(path, 600, 0);
        require(n.id == ext.id && n.name == "EXT" && n.unknown == "EXT-DATA" && n.points.count({700000, 0}) && n.points.count({650000, 0}),
                "Wire from a pin of another tool's net lost that net");
    }
    {   // The same with a typed net of another tool: two saves, no refusal, still clock.
        auto [path, _] = run({[&](auto &r) { wire(r, 800, 0, 850, 0); }, [&](auto &r) { wire(r, 850, 0, 900, 0); }}, true);
        const auto n = netAt(path, 900, 0);
        require(n.id == ck2.id && n.name == "CK2" && n.type == room::SigType::Clock && n.points.count({800000, 0}), "Clock net of another tool lost");
    }
    {   // A wire joining EXT and CK2: the typed CK2 continues and takes EXT's other pin.
        auto [path, _] = run({[&](auto &r) { wire(r, 600, 0, 800, 0); }}, true);
        const auto n = netAt(path, 700, 0);
        require(n.id == ck2.id && n.type == room::SigType::Clock && n.points.count({600000, 0}) && n.points.count({800000, 0}),
                "Merge of EXT into CK2 lost a pin or the clock net");
    }
    std::cout << "PASS net policy: ids, types and fields follow terms and wires (renumbering, renames, splits, redraws); "
                 "nets of other tools kept; typed nets win joins; two types refuse naming both\n";
}

// Net ownership follows instance pins and wires, never bare points where an old net's wire ended
// (review 5 H1), and a net no changed wire group touches stays byte-identical (H2). Fixture: R1 and
// R2 (pins at (0,±30) and (300,±30)) between a VDD rail (label pin l1 at (-200,-100)) and an OUT
// rail (l2 at (-200,100)), plus EXT, another tool's clock net, on OUT's wire junction (0,100).
void netOwnership(const fs::path &dir)
{
    auto fixture = [&](room::SigType out) {
        const auto path = dir / ("net-ownership-" + room::sigTypeToString(out) + ".room");
        room::Database db;
        auto &cell = db.lib().getOrCreateCell("flat");
        auto &sch = cell.getOrCreateContent(room::ViewType::Schematic);
        sch.setDbuPerEditorUnit(1000);
        std::vector<std::string> warnings;
        room::xschem::importRecords({"N -200 -100 0 -100 {lab=VDD}", "N 0 -100 300 -100 {lab=VDD}", "N 0 -100 0 -30 {lab=VDD}",
                                     "N 300 -100 300 -30 {lab=VDD}", "N -200 100 0 100 {lab=OUT}", "N 0 100 300 100 {lab=OUT}",
                                     "N 0 30 0 100 {lab=OUT}", "N 300 30 300 100 {lab=OUT}"}, cell, sch, warnings);
        require(warnings.empty() && sch.block().nets().size() == 2, "Ownership fixture");
        for (auto &net : sch.block().nets()) net.setSigType(net.name() == "VDD" ? room::SigType::Power : out);
        room::Net ext("EXT", room::SigType::Clock); ext.terms().emplace_back("p", 0, room::Point{0, 100000});
        sch.block().nets().push_back(ext);
        room::assignMissingObjectIds(sch.block());
        db.saveToFile(path.string(), room::ViewType::Schematic, {false});
        return path;
    };
    struct NetState {
        uint64_t id; std::string name; room::SigType type; std::set<std::pair<int64_t, int64_t>> points;
        bool operator==(const NetState &o) const { return std::tie(id, name, type, points) == std::tie(o.id, o.name, o.type, o.points); }
    };
    auto netsOf = [](const fs::path &path) {
        std::vector<NetState> result;
        withRoot(bytes(path), [&](auto root) {
            for (auto n : root.getLib().getCells()[0].getContents()[0].getPayload().getSchematic().getBlock().getNets()) {
                NetState state{n.getId(), n.getName().cStr(), room::SigType(n.getSigType()), {}};
                for (auto t : n.getTerms()) state.points.insert({t.getPosition().getX() / 1000, t.getPosition().getY() / 1000});
                result.push_back(state);
            }
            return 0;
        });
        return result;
    };
    // The one Xschem net (not EXT) with a term at (x, y).
    auto netAt = [&](const fs::path &path, int64_t x, int64_t y) {
        std::vector<NetState> found;
        for (const auto &n : netsOf(path)) if (n.name != "EXT" && n.points.count({x, y})) found.push_back(n);
        require(found.size() == 1, "Expected one net at (" + std::to_string(x) + ", " + std::to_string(y) + "), found " + std::to_string(found.size()));
        return found[0];
    };
    auto byName = [&](const fs::path &path, const std::string &name) {
        for (const auto &n : netsOf(path)) if (n.name == name) return n;
        throw std::runtime_error("No net " + name);
    };
    auto erase = [](std::vector<Record> &r, double x1, double y1) {
        const auto it = std::find_if(r.begin(), r.end(), [&](const auto &v) { return v.kind == 'N' && v.values[0] == x1 && v.values[1] == y1; });
        require(it != r.end(), "No wire"); r.erase(it);
    };
    uint64_t local = 0;
    auto wire = [&](std::vector<Record> &r, double x1, double y1, double x2, double y2) {
        Record n; n.kind = 'N'; n.values = {x1, y1, x2, y2}; n.id = RX_LOCAL_ID | ++local; r.push_back(n);
    };
    auto deleteVdd = [&](std::vector<Record> &r) { erase(r, -200, -100); erase(r, 0, -100); erase(r, 0, -100); erase(r, 300, -100); };
    const std::vector<double> pins = {-200, -100, -200, 100, 0, -30, 0, 30, 300, -30, 300, 30};
    const std::vector<double> pinsWithoutL1(pins.begin() + 2, pins.end());
    int cases = 0;
    // Saves each step in turn in one session (records change, pins as given); all must be accepted.
    auto run = [&](const fs::path &source, std::vector<std::pair<std::function<void(std::vector<Record> &)>, std::vector<double>>> steps) {
        const auto path = dir / ("net-ownership-" + std::to_string(++cases) + ".room");
        fs::copy_file(source, path, fs::copy_options::overwrite_existing);
        Document doc(path); auto staged = read(doc);
        for (auto &[change, stepPins] : steps) {
            change(staged); stage(doc, staged, stepPins); std::string text;
            const bool ok = commitOrUnchanged(doc, path, text);
            require(ok, "Ownership case " + std::to_string(cases) + " refused: " + text);
        }
        return path;
    };
    const auto signal = fixture(room::SigType::Signal), ground = fixture(room::SigType::Ground);
    const auto vdd = byName(signal, "VDD"), out = byName(signal, "OUT"), ext = byName(signal, "EXT");
    auto rewire = [&](std::vector<Record> &r) { erase(r, 300, -100); wire(r, 300, -30, 450, -30); wire(r, 450, -30, 450, 100); wire(r, 450, 100, 300, 100); };
    {   // R2's top pin moves from VDD to OUT: both nets keep id and type.
        const auto path = run(signal, {{rewire, pins}});
        require(netAt(path, 0, 30).id == out.id && netAt(path, 0, 30).type == room::SigType::Signal, "Rewired pin leaked VDD's type into OUT");
        require(netAt(path, 0, -30).id == vdd.id && netAt(path, 0, -30).type == room::SigType::Power, "VDD lost its id or type");
        require(netAt(path, 300, -30).id == out.id, "R2's top pin is not on OUT");
        require(byName(path, "EXT") == ext, "EXT changed");
    }
    {   // The same when OUT is ground: nothing is joined, so nothing is refused.
        const auto path = run(ground, {{rewire, pins}});
        require(netAt(path, 0, 30).id == byName(ground, "OUT").id && netAt(path, 0, 30).type == room::SigType::Ground, "OUT lost ground");
    }
    {   // VDD deleted with its label, R1's top pin tied to OUT: OUT keeps its id and stays a signal.
        const auto path = run(signal, {{[&](auto &r) { deleteVdd(r); wire(r, 0, -30, -200, -30); wire(r, -200, -30, -200, 100); }, pinsWithoutL1}});
        const auto n = netAt(path, 0, -30);
        require(n.id == out.id && n.type == room::SigType::Signal, "OUT took VDD's id or type");
    }
    {   // R2's top pin disconnected from VDD, a stub left on it: the stub is a new signal net.
        const auto path = run(signal, {{[&](auto &r) { erase(r, 300, -100); wire(r, 300, -30, 360, -30); }, pins}});
        const auto stub = netAt(path, 360, -30);
        require(stub.id != vdd.id && stub.id != out.id && stub.type == room::SigType::Signal, "Stub took VDD's id or type");
        require(netAt(path, 0, -30).id == vdd.id && netAt(path, 0, -30).type == room::SigType::Power, "VDD lost its id or type");
    }
    {   // VDD deleted and saved; a later stub on R1's old VDD pin is a new signal net.
        const auto path = run(signal, {{deleteVdd, pinsWithoutL1}, {[&](auto &r) { wire(r, 0, -30, 0, -60); }, pinsWithoutL1}});
        const auto stub = netAt(path, 0, -60);
        require(stub.id != vdd.id && stub.type == room::SigType::Signal, "Deleted VDD came back on a stub");
    }
    {   // A wire far away: every net stays as it was, EXT included.
        const auto path = run(signal, {{[&](auto &r) { wire(r, 600, -600, 650, -600); }, pins}});
        require(byName(path, "VDD") == vdd && byName(path, "OUT") == out && byName(path, "EXT") == ext, "Unrelated wire changed a net");
    }
    {   // A wire added to OUT: OUT keeps id and type, EXT (on OUT's junction) stays as it was.
        const auto path = run(signal, {{[&](auto &r) { wire(r, 300, 100, 400, 100); }, pins}});
        const auto n = netAt(path, 400, 100);
        require(n.id == out.id && n.type == room::SigType::Signal && byName(path, "EXT") == ext, "Edit of OUT absorbed EXT");
    }
    // A loose VDD wire, saved, then moved (same record) or cut and pasted (same id, new place) onto
    // OUT's end: it holds nothing of VDD any more, so OUT keeps its type (review 6 H3).
    auto extend = [&](auto &r) { wire(r, 300, -100, 450, -100); };
    auto loose = [](std::vector<Record> &r) {
        const auto it = std::find_if(r.begin(), r.end(), [](const auto &v) { return v.kind == 'N' && v.values[0] == 300 && v.values[1] == -100 && v.values[2] == 450; });
        require(it != r.end(), "No loose wire"); return it;
    };
    auto moveLoose = [&](auto &r) { loose(r)->values = {300, 100, 450, 100}; };
    auto cutPasteLoose = [&](auto &r) { auto w = *loose(r); r.erase(loose(r)); w.values = {300, 100, 450, 100}; r.push_back(w); };
    for (const auto &[source, type] : {std::pair{signal, room::SigType::Signal}, std::pair{ground, room::SigType::Ground}})
        for (const auto &move : {std::function<void(std::vector<Record> &)>(moveLoose), std::function<void(std::vector<Record> &)>(cutPasteLoose)}) {
            const auto path = run(source, {{extend, pins}, {move, pins}});
            const auto n = netAt(path, 450, 100);
            require(n.id == byName(source, "OUT").id && n.type == type, "A wire moved off VDD carried VDD's type into OUT");
            require(netAt(path, 0, -30).id == vdd.id && netAt(path, 0, -30).type == room::SigType::Power, "VDD lost its id or type");
        }
    {   // Everything moved: no pin or wire stays in place, but the wires keep their ids, so both nets
        // keep id and type.
        auto shift = [](std::vector<Record> &r) { for (auto &v : r) if (v.kind == 'N') { v.values[0] += 1000; v.values[2] += 1000; } };
        auto moved = pins;
        for (size_t i = 0; i < moved.size(); i += 2) moved[i] += 1000;
        const auto path = run(signal, {{shift, moved}});
        require(netAt(path, 1000, -30).id == vdd.id && netAt(path, 1000, -30).type == room::SigType::Power &&
                netAt(path, 1000, 30).id == out.id, "Moved nets lost their ids or types");
    }
    {   // Made-up names stay unique: the VDD rail loses its label and Xschem calls it #net2, the name a
        // loose unlabelled wire saved earlier still has (review 6 L2).
        auto unlabel = [&](std::vector<Record> &r) {
            erase(r, -200, -100);
            for (auto &v : r) if (v.kind == 'N' && v.attributes == "lab=VDD") v.attributes = "lab=#net2";
        };
        const auto path = run(signal, {{[&](auto &r) { wire(r, 600, -600, 650, -600); r.back().attributes = "lab=#net2"; }, pins},
                                       {unlabel, pinsWithoutL1}});
        std::set<std::string> names;
        for (const auto &n : netsOf(path)) require(names.insert(n.name).second, "Two nets named " + n.name);
        require(netAt(path, 0, -30).id == vdd.id && netAt(path, 650, -600).name == "#net2", "Rail or loose wire lost its id or name");
    }
    std::cout << "PASS net ownership: a pin moved between nets, a deleted net's pin reused, a stub on a pin, a revived pin and a "
                 "moved or cut-and-pasted wire take no id or type from where they were; unrelated nets and another tool's net on a "
                 "junction stay unchanged; made-up names stay unique\n";
}

// Xschem connects an instance pin that lies on the middle of a wire; the saved ROOM net holds that
// point as a term, keeps its id, and drops it when the pin leaves, with or without wire edits.
// Another tool's term on A's middle (no Xschem pin there) stays through all of it. A pin the file
// lacks (a converted file) joins its net only when a save touches that net.
void pinsOnWires(const fs::path &dir)
{
    const auto path = dir / "pins-on-wires.room";
    {
        room::Database db;
        auto &cell = db.lib().getOrCreateCell("flat");
        auto &sch = cell.getOrCreateContent(room::ViewType::Schematic);
        sch.setDbuPerEditorUnit(1000);
        std::vector<std::string> warnings;
        room::xschem::importRecords({"N 0 0 100 0 {lab=A}", "N 0 100 100 100 {lab=B}"}, cell, sch, warnings);
        require(warnings.empty() && sch.block().nets().size() == 2, "Pin fixture");
        for (auto &net : sch.block().nets()) if (net.name() == "A") net.terms().emplace_back("A", 0, room::Point{70000, 0});
        room::assignMissingObjectIds(sch.block());
        db.saveToFile(path.string(), room::ViewType::Schematic, {false});
    }
    // Net name -> (id, term points in editor units).
    auto netsNow = [&] {
        std::map<std::string, std::pair<uint64_t, std::set<std::pair<int64_t, int64_t>>>> result;
        withRoot(bytes(path), [&](auto root) {
            for (auto n : root.getLib().getCells()[0].getContents()[0].getPayload().getSchematic().getBlock().getNets()) {
                auto &[id, points] = result[n.getName().cStr()];
                id = n.getId();
                for (auto t : n.getTerms()) points.insert({t.getPosition().getX() / 1000, t.getPosition().getY() / 1000});
            }
            return 0;
        });
        return result;
    };
    const auto opened = netsNow();
    Document doc(path); auto records = read(doc);
    std::string message;
    auto save = [&](const std::vector<double> &pins, const std::string &what) {
        stage(doc, records, pins);
        require(commitOrUnchanged(doc, path, message), what + ": refused: " + message);
        const auto now = netsNow();
        require(now.at("A").first == opened.at("A").first && now.at("B").first == opened.at("B").first, what + ": a net lost its id");
        return now;
    };
    // A device on A's middle, saved together with an unrelated new wire.
    Record wire; wire.kind = 'N'; wire.values = {500, 500, 600, 500}; wire.id = RX_LOCAL_ID | 1; records.push_back(wire);
    auto now = save({50, 0, 50, 40}, "pin on A with a wire edit");
    require(now.at("A").second.count({50, 0}) && !now.at("B").second.count({50, 40}), "Pin on the middle of A is not in net A");
    // A device on B's middle, no wire edit.
    now = save({50, 0, 50, 40, 30, 100}, "pin on B without a wire edit");
    require(now.at("B").second.count({30, 100}) && now.at("A").second.count({50, 0}), "Pin on the middle of B is not in net B");
    // Both devices leave their wires.
    now = save({50, 40, 30, 140}, "pins leave their wires");
    require(!now.at("A").second.count({50, 0}) && !now.at("B").second.count({30, 100}), "A pin that left its wire is still a term");
    require(now.at("A").second.count({70, 0}), "Another tool's term on A's middle was dropped");
    // Nets an edit does not touch stay as they are (the moved wire is a net of its own).
    auto untouched = [&](const auto &nets) { return nets.at("A") == now.at("A") && nets.at("B") == now.at("B"); };
    records.back().values = {500, 600, 600, 600};
    require(untouched(save({50, 40, 30, 140}, "an unrelated wire edit")), "An unrelated wire edit changed A or B");
    // Reopened with a pin on B's middle that the file lacks: unrelated saves keep B as it is.
    {
        Document reopened(path); records = read(reopened, {30, 100});
        records.back().values = {500, 700, 600, 700};
        stage(reopened, records, {30, 100});
        require(commitOrUnchanged(reopened, path, message), "converted pin: refused: " + message);
        require(untouched(netsNow()), "An unrelated save added a pin the file lacked");
    }
    // Without Xschem's pins as loaded, a save refuses.
    {
        Document unknown(path); std::vector<Record> received; rx_error *e = nullptr;
        const int ok = rx_read(unknown.doc, {nullptr, 0}, collect, &received, &e); checked(ok, e);
        stage(unknown, received);
        require(!commitOrUnchanged(unknown, path, message) && message.find("pins as loaded") != std::string::npos,
                "Save without pins as loaded: " + message);
    }
    std::cout << "PASS a pin on the middle of a wire is a term of that wire's net, and stops being one when it leaves; another tool's "
                 "term there stays; a pin the file lacks waits for a save that touches its net; unknown loaded pins refuse\n";
}

// Pins Xschem connects without a wire (equal points; a label there names them) become ROOM terms,
// also in a converted file that lacks them: a net of their own, or of the net with their label name.
// They keep their id over saves, leave with the pins, follow a label added, renamed or deleted in
// place, and a short between two named nets on one point refuses.
void pinNets(const fs::path &dir)
{
    const auto path = dir / "pin-nets.room";
    {
        room::Database db;
        auto &cell = db.lib().getOrCreateCell("flat");
        auto &sch = cell.getOrCreateContent(room::ViewType::Schematic);
        sch.setDbuPerEditorUnit(1000);
        std::vector<std::string> warnings;
        room::xschem::importRecords({"N 200 -30 200 -100 {lab=VDD}"}, cell, sch, warnings);
        require(warnings.empty() && sch.block().nets().size() == 1, "Pin net fixture");
        room::Net ext("EXT"); ext.terms().emplace_back("p", 0, room::Point{500000, 500000});
        sch.block().nets().push_back(ext);
        room::assignMissingObjectIds(sch.block());
        db.saveToFile(path.string(), room::ViewType::Schematic, {false});
    }
    using Points = std::set<std::pair<int64_t, int64_t>>;
    struct NetState {
        uint64_t id; std::string name; Points points;
        bool operator==(const NetState &o) const { return std::tie(id, name, points) == std::tie(o.id, o.name, o.points); }
    };
    auto netsNow = [&] {
        std::vector<NetState> result;
        withRoot(bytes(path), [&](auto root) {
            for (auto n : root.getLib().getCells()[0].getContents()[0].getPayload().getSchematic().getBlock().getNets()) {
                NetState state{n.getId(), n.getName().cStr(), {}};
                for (auto t : n.getTerms()) state.points.insert({t.getPosition().getX() / 1000, t.getPosition().getY() / 1000});
                result.push_back(state);
            }
            return 0;
        });
        return result;
    };
    auto at = [](const std::vector<NetState> &nets, int64_t x, int64_t y) {
        std::vector<NetState> found;
        for (const auto &n : nets) if (n.points.count({x, y})) found.push_back(n);
        return found;
    };
    const auto opened = netsNow();
    // R1 (0,-30)-(0,30) with vdd.sym on its top pin; C1 (0,30)-(0,90) on R1's bottom pin, gnd.sym on
    // its bottom pin; R2 (200,-30)-(200,30): top pin wired to vdd.sym, gnd.sym on its bottom pin.
    const std::vector<double> pins = {0, -30, 0, 30, 0, 30, 0, 90, 0, -30, 0, 90, 200, -30, 200, 30, 200, -100, 200, 30};
    const std::vector<std::string> nets = {"VDD", "#net1", "#net1", "GND", "VDD", "GND", "VDD", "GND", "VDD", "GND"};
    Document doc(path); auto records = read(doc, pins, nets);
    std::string message;
    auto save = [&](const std::vector<double> &xy, const std::vector<std::string> &names, const std::string &what) {
        stage(doc, records, xy, names);
        require(commitOrUnchanged(doc, path, message), what + ": refused: " + message);
        return netsNow();
    };
    // The one net with a term at (x, y), with that name and these points.
    auto only = [&](const std::vector<NetState> &nets, int64_t x, int64_t y, const std::string &name, const Points &points) {
        const auto found = at(nets, x, y);
        require(found.size() == 1 && found[0].name == name && found[0].points == points,
                "Expected one net " + name + " at (" + std::to_string(x) + ", " + std::to_string(y) + ") with " +
                    std::to_string(points.size()) + " terms");
        return found[0];
    };
    auto one = [&](const std::vector<NetState> &nets, int64_t x, int64_t y, const std::string &name) { return only(nets, x, y, name, {{x, y}}); };
    const Points vddPoints = {{200, -30}, {200, -100}, {0, -30}}, gndPoints = {{0, 90}, {200, 30}};
    // A converted file lacks them: a save that changes nothing adds them. vdd.sym on R1 joins the VDD
    // wire net, keeping its id; the two gnd.sym are one net GND, as in Xschem.
    const auto first = save(pins, nets, "first save");
    const auto touching = one(first, 0, 30, "#net1"), gnd = only(first, 0, 90, "GND", gndPoints);
    const auto vdd = only(first, 0, -30, "VDD", vddPoints);
    require(first.size() == opened.size() + 2, "Expected two nets added");
    // Every converted net stays as it was, except that VDD gains exactly vdd.sym's point on R1.
    for (auto n : opened) {
        if (n.name == "VDD") require(n.points.insert({0, -30}).second, "Converted VDD already had (0, -30)");
        require(std::count(first.begin(), first.end(), n) == 1, "Converted net changed: " + n.name);
    }
    // Xschem renumbers made-up names on every netlist run: nothing changes.
    auto renumbered = nets; renumbered[1] = renumbered[2] = "#net7";
    require(save(pins, renumbered, "renumbered") == first, "A save with renumbered made-up names changed nets");
    // Reopened (names as stored): a save that changes nothing leaves every net as it is.
    {
        Document reopened(path); auto again = read(reopened, pins, renumbered);
        stage(reopened, again, pins, renumbered);
        require(commitOrUnchanged(reopened, path, message), "reopened: refused: " + message);
        require(netsNow() == first, "Reopened save changed nets");
    }
    Document doc2(path); records = read(doc2, pins, nets);
    auto save2 = [&](const std::vector<double> &xy, const std::vector<std::string> &names, const std::string &what) {
        stage(doc2, records, xy, names);
        require(commitOrUnchanged(doc2, path, message), what + ": refused: " + message);
        return netsNow();
    };
    // gnd.sym moved off C1's pin: GND at (0,90) goes, the others stay with their ids.
    auto moved = pins; moved[10] = 300; moved[11] = 200;
    auto movedNets = nets; movedNets[3] = "#net2";
    auto now = save2(moved, movedNets, "label moved off");
    require(at(now, 0, 90).empty() && at(now, 300, 200).empty(), "A label moved off a pin left a net behind");
    require(one(now, 0, 30, "#net1") == touching && only(now, 0, -30, "VDD", vddPoints) == vdd, "Other pin nets changed");
    require(one(now, 200, 30, "GND").id == gnd.id, "GND lost its id when one of its labels moved off");
    // Moved back: GND at (0,90) again.
    const auto back = only(save2(pins, nets, "label moved back"), 0, 90, "GND", gndPoints);
    require(back.id == gnd.id, "GND lost its id when its label came back");
    // Only the name Xschem gives the pins changes (no wire, no pin moves): ROOM follows it. The
    // label at (0,90) renamed GND -> AAA: a new net, GND keeps its id at (200,30).
    auto renamed = nets; renamed[3] = renamed[5] = "AAA";
    now = save2(pins, renamed, "label renamed");
    require(one(now, 0, 90, "AAA").id != gnd.id && one(now, 200, 30, "GND").id == gnd.id, "A renamed label took GND's id");
    // gnd.sym added where R1 and C1 already touch: #net1 joins GND, which keeps its id.
    auto labelled = pins; labelled.insert(labelled.end(), {0, 30});
    auto labelledNets = nets; labelledNets[1] = labelledNets[2] = "GND"; labelledNets.push_back("GND");
    const Points joined = {{0, 30}, {0, 90}, {200, 30}};
    require(only(save2(labelled, labelledNets, "label added"), 0, 30, "GND", joined).id == gnd.id, "Labelled pin did not join GND");
    // ... and deleted again, R1 and C1 still touching: Xschem's made-up name, not GND.
    auto unlabelledNets = nets; unlabelledNets[1] = unlabelledNets[2] = "#net3";
    now = save2(pins, unlabelledNets, "label deleted");
    require(one(now, 0, 30, "#net3").id != gnd.id && only(now, 0, 90, "GND", gndPoints).id == gnd.id, "A deleted label took GND's id");
    // vdd.sym added on C1's bottom pin, next to gnd.sym: a short between named nets, refused.
    auto shorted = pins; shorted.insert(shorted.end(), {0, 90});
    auto shortedNets = nets; shortedNets.push_back("VDD");
    const auto before = bytes(path);
    stage(doc2, records, shorted, shortedNets);
    require(!commitOrUnchanged(doc2, path, message) && message.find("(0, 90)") != std::string::npos &&
            message.find("GND and VDD") != std::string::npos && message.find("short Xschem also reports") != std::string::npos,
            "Short not refused: " + message);
    require(bytes(path) == before, "Refused short changed the file");
    // Another tool names the net where R1 and C1 touch (Xschem shows a made-up name there). Plain
    // saves keep the name and the file; a label added there in Xschem then names the net.
    {
        auto db = room::Database::loadFromFile(path.string());
        auto &block = db.lib().cells()[0].contents()[0].block();
        for (auto &n : block.nets()) if (n.name() == "#net3") {
            n.setName("MID");
            for (auto &t : n.terms()) t = room::Term("MID", t.layerId(), t.position());
        }
        db.saveToFile(path.string(), room::ViewType::Schematic, {false});
    }
    const auto mid = one(netsNow(), 0, 30, "MID");
    Document doc3(path); records = read(doc3, pins, unlabelledNets);
    std::string saved;
    for (const auto *what : {"first plain save", "second plain save"}) {
        stage(doc3, records, pins, renumbered);
        require(commitOrUnchanged(doc3, path, message), std::string(what) + ": refused: " + message);
        require(one(netsNow(), 0, 30, "MID") == mid, std::string(what) + " changed another tool's pin net name");
        require(saved.empty() || bytes(path) == saved, std::string(what) + " rewrote the file");
        saved = bytes(path);
    }
    stage(doc3, records, labelled, labelledNets);
    require(commitOrUnchanged(doc3, path, message), "label added on MID: refused: " + message);
    require(only(netsNow(), 0, 30, "GND", joined).id == gnd.id, "A label added in Xschem did not join another tool's pin net to GND");
    std::cout << "PASS pins touching without a wire are ROOM terms: added to a converted file, on the net of their label name, kept "
                 "over saves and renumbered names, gone with the label, renamed with it in place, a short refused, another tool's "
                 "name kept until a label there names the net\n";
}

// Two pins of one name on one instance (doublepin.sym) join the wires they lie on, as in Xschem;
// where those wires carry two label names, Xschem reports a short and the save is refused.
void pinsNamedAlike(const fs::path &dir)
{
    const auto path = dir / "pins-named-alike.room";
    {
        room::Database db;
        auto &cell = db.lib().getOrCreateCell("flat");
        auto &sch = cell.getOrCreateContent(room::ViewType::Schematic);
        sch.setDbuPerEditorUnit(1000);
        std::vector<std::string> warnings;
        room::xschem::importRecords({"N -250 10 -150 10 {lab=X}", "N 150 10 250 10 {lab=Y}"}, cell, sch, warnings);
        require(warnings.empty() && sch.block().nets().size() == 2, "Pins named alike fixture");
        room::assignMissingObjectIds(sch.block());
        db.saveToFile(path.string(), room::ViewType::Schematic, {false});
    }
    Document doc(path); auto records = read(doc);
    const auto before = bytes(path);
    stage(doc, records, {-150, 10, 150, 10}, {"X", "X"}, {0, 0});
    std::string message;
    require(!commitOrUnchanged(doc, path, message) && message.find("X and Y") != std::string::npos &&
            message.find("short Xschem also reports") != std::string::npos, "Pins of one name on labels X and Y were not refused: " + message);
    require(bytes(path) == before, "Refused short changed the file");
    std::cout << "PASS pins of one name on one instance joining labels X and Y refuse as a short\n";
}

// A device pin where a labelled wire crosses an unlabelled one is saved on the labelled net, as
// Xschem names it; where two labelled wires cross, the save is refused. A read after that refused
// save starts over, so the next save works.
void pinOnCrossing(const fs::path &dir)
{
    const auto path = dir / "pin-on-crossing.room";
    {
        room::Database db;
        auto &cell = db.lib().getOrCreateCell("flat");
        auto &sch = cell.getOrCreateContent(room::ViewType::Schematic);
        sch.setDbuPerEditorUnit(1000);
        std::vector<std::string> warnings;
        room::xschem::importRecords({"N 0 0 200 0 {lab=A}"}, cell, sch, warnings);
        require(warnings.empty() && sch.block().nets().size() == 1, "Crossing fixture");
        room::assignMissingObjectIds(sch.block());
        db.saveToFile(path.string(), room::ViewType::Schematic, {false});
    }
    // R1, placed in this session: pins (100, 0) on both wires, (100, 60) on none.
    const std::vector<double> pins = {100, 0, 100, 60};
    Document doc(path); auto records = read(doc);
    Record cross; cross.kind = 'N'; cross.values = {100, -100, 100, 10}; cross.id = RX_LOCAL_ID | 1;
    std::string message;
    cross.attributes = "lab=B";
    auto labelled = records; labelled.push_back(cross);
    stage(doc, labelled, pins);
    require(!commitOrUnchanged(doc, path, message) && message.find("A and B") != std::string::npos &&
            message.find("(100, 0)") != std::string::npos, "A pin where two labelled wires cross was not refused: " + message);
    // Only '#' names are made up (as in the converter): net5 is a label, so net5 and B short.
    records = read(doc);
    cross.attributes = "lab=net5";
    auto net5 = records; net5.push_back(cross);
    stage(doc, net5, pins);
    require(!commitOrUnchanged(doc, path, message) && message.find("A and net5") != std::string::npos,
            "A pin where labelled wires A and net5 cross was not refused: " + message);
    records = read(doc);
    cross.attributes = "lab=#net1";
    auto unlabelled = records; unlabelled.push_back(cross);
    stage(doc, unlabelled, pins);
    require(commitOrUnchanged(doc, path, message), "A pin where a labelled wire crosses an unlabelled one: refused: " + message);
    const auto db = room::Database::loadFromFile(path.string());
    std::map<std::string, std::set<std::pair<int64_t, int64_t>>> nets;
    for (const auto &n : db.lib().cells()[0].contents()[0].block().nets())
        for (const auto &t : n.terms()) nets[n.name()].insert({t.position().x / 1000, t.position().y / 1000});
    require(nets.size() == 2 && nets.at("A") == std::set<std::pair<int64_t, int64_t>>{{0, 0}, {100, 0}, {200, 0}},
            "The pin is not on net A");
    std::cout << "PASS a pin where a labelled wire crosses an unlabelled one is on the labelled net; two labelled wires (net5 too) refuse; "
                 "a read after a refused save starts over\n";
}

// Commit; a refused save must leave the file as it was.
bool commitOrUnchanged(Document &doc, const fs::path &path, std::string &message)
{
    const auto before = bytes(path);
    rx_error *e = nullptr; const int ok = rx_commit(doc.doc, &e);
    auto msg = rx_error_message(e); message.assign(msg.data ? msg.data : "", msg.size); rx_error_free(e);
    require(ok || bytes(path) == before, "Save reported failure but the file changed: " + message);
    return ok;
}

// Large designs (n resistors, two wires each) open, are read twice (as Xschem reads every
// document), save twice in one session and reopen, in block form and in compact form (which the
// first wire edit turns into block form).
void largeDesign(const fs::path &dir, int resistors, bool compact)
{
    const auto path = dir / ("large-" + std::to_string(resistors) + (compact ? "-compact" : "") + ".room");
    {
        room::Database db;
        auto &cell = db.lib().getOrCreateCell("flat");
        auto &sch = cell.getOrCreateContent(room::ViewType::Schematic);
        sch.setDbuPerEditorUnit(1000);
        std::vector<std::string> lines, warnings;
        for (int i = 0; i < resistors; ++i) {
            const int x = (i % 50) * 100, y = (i / 50) * 200;
            lines.push_back("C {res.sym} " + std::to_string(x) + " " + std::to_string(y) + " 0 0 {name=R" + std::to_string(i) + " value=1k}");
            lines.push_back("N " + std::to_string(x) + " " + std::to_string(y - 30) + " " + std::to_string(x) + " " + std::to_string(y - 60) + " {lab=a" + std::to_string(i) + "}");
            lines.push_back("N " + std::to_string(x) + " " + std::to_string(y + 30) + " " + std::to_string(x) + " " + std::to_string(y + 60) + " {lab=b" + std::to_string(i) + "}");
        }
        room::xschem::importRecords(lines, cell, sch, warnings);
        require(warnings.empty(), "Large fixture");
        room::assignMissingObjectIds(sch.block());
        db.saveToFile(path.string(), room::ViewType::Schematic, {compact});
    }
    const std::string label = std::to_string(resistors) + " resistors (compact=" + std::to_string(compact) + ")";
    auto count = [](const std::vector<Record> &records, char kind) {
        return std::count_if(records.begin(), records.end(), [&](const auto &r) { return r.kind == kind; });
    };
    {
        Document doc(path); read(doc); auto records = read(doc);
        for (int k = 0; k < 2; ++k) {
            // Like Xschem: a new wire gets an editor-local id, and the snapshot is not reread.
            Record wire; wire.kind = 'N'; wire.values = {90000.0 + k, 90000, 90100.0 + k, 90000}; wire.id = RX_LOCAL_ID | (k + 1);
            records.push_back(wire);
            stage(doc, records); std::string message;
            require(commitOrUnchanged(doc, path, message), label + ": save " + std::to_string(k + 1) + " refused: " + message);
        }
    }
    Document reopened(path); const auto records = read(reopened);
    require(count(records, 'C') == resistors && count(records, 'N') == 2 * resistors + 2, label + ": reopened object counts differ");
    std::cout << "PASS large design: " << label << " opens, reads twice, saves twice in one session and reopens\n";
}

// A new or pasted res.sym stays an external reference; a cell named like it that holds a
// schematic (hierarchy) is refused with the original bytes intact.
void externalLeafCopies(const fs::path &dir)
{
    const auto source = dir / "leaf-copy.sch", target = dir / "leaf-copy.room";
    { std::ofstream out(source); out << "v {xschem version=3.4.8 file_version=1.2}\nC {res.sym} 0 0 0 0 {name=R1 value=1k}\n"; }
    room::XschemImporter importer;
    auto db = importer.importFile(source.string());
    require(importer.errors().empty(), "Cannot import " + source.string());
    db.saveToFile(target.string(), room::ViewType::Schematic);
    {
        Document doc(target); auto records = read(doc);
        auto original = std::find_if(records.begin(), records.end(), [](const auto &r) { return r.kind == 'C'; });
        require(original != records.end(), "Expected resistor record");
        const auto originalId = original->id;
        auto copy = *original; copy.id = RX_LOCAL_ID | 1; copy.values[0] += 200; copy.attributes = "name=R2 value=2k";
        records.push_back(copy);
        stage(doc, records); rx_error *error = nullptr; const int ok = rx_commit(doc.doc, &error); checked(ok, error);
        Document reopened(target); const auto saved = read(reopened);
        std::set<uint64_t> ids;
        for (const auto &record : saved) if (record.kind == 'C') { require(record.text == "res.sym", "External reference changed"); ids.insert(record.id); }
        require(ids.size() == 2 && ids.count(originalId), "Copy needs a fresh persistent id");
    }
    auto hierarchical = room::Database::loadFromFile(target.string());
    auto &cells = hierarchical.lib().cells();
    cells.emplace_back("res");
    cells.back().contents().emplace_back(room::ViewType::Schematic);
    hierarchical.saveToFile(target.string(), room::ViewType::Schematic);
    const auto before = bytes(target);
    Document unsupported(target);
    std::vector<Record> emitted;
    rx_error *error = nullptr;
    const int ok = rx_read(unsupported.doc, str("leaf-copy"), collect, &emitted, &error);
    const auto diagnostic = rx_error_message(error);
    const std::string text(diagnostic.data ? diagnostic.data : "", diagnostic.size);
    rx_error_free(error);
    require(!ok && text.find("hierarchy") != std::string::npos, "Actual hierarchy was not refused");
    require(emitted.empty(), "Hierarchy refusal emitted records");
    require(bytes(target) == before, "Hierarchy refusal changed the file");
    std::cout << "PASS new external leaf copy saves/reopens with fresh id; actual hierarchy refused unchanged\n";
}

// A cell holding a view this build does not know is refused on read, so a save cannot drop it.
void unknownViewRefused(const fs::path &dir)
{
    room::Database db;
    room::Cell cell("top");
    cell.contents().push_back(room::CellContent(room::ViewType::Layout));
    cell.contents().push_back(room::CellContent(room::ViewType::Schematic));
    db.lib().cells().push_back(std::move(cell));
    capnp::MallocMessageBuilder message;
    auto root = message.initRoot<room::schema::Database>();
    room::writeDatabase(root, db);
    root.getLib().getCells()[0].getContents()[0].setViewType(static_cast<room::schema::ViewType>(17));
    const auto path = dir / "unknown-view.room";
    const auto flat = capnp::messageToFlatArray(message);
    { std::ofstream out(path, std::ios::binary); const auto b = flat.asBytes(); out.write(reinterpret_cast<const char *>(b.begin()), b.size()); }
    Document doc(path); std::vector<Record> received; rx_error *e = nullptr;
    const int ok = rx_read(doc.doc, {nullptr, 0}, collect, &received, &e);
    const auto msg = rx_error_message(e); const std::string text(msg.data ? msg.data : "", msg.size); rx_error_free(e);
    require(!ok && text.find("view this build does not know") != std::string::npos, "Unknown view before the schematic: " + text);
    std::cout << "PASS a cell with a view this build does not know is refused on read\n";
}

// Xschem refuses a ROOM JSON file on open.
void jsonRefused(const fs::path &dir)
{
    const auto json = dir / "document.room";
    std::ofstream(json) << "{\"version\": \"1.0\"}\n";
    rx_document *doc = nullptr; rx_error *e = nullptr; const auto jsonPath = json.string();
    require(!rx_open(str(jsonPath), &doc, &e) && !doc, "ROOM JSON opened");
    const auto msg = rx_error_message(e);
    require(std::string(msg.data, msg.size).find("JSON") != std::string::npos, "Missing JSON refusal");
    rx_error_free(e);
    std::cout << "PASS ROOM JSON refused on open\n";

}

// Xschem as the converter models it, for a snapshot of records: wires carry the net names its
// save writes (room_resolve_net_names: a made-up name only where the wire had one, else as saved),
// and its instance pins come with the net its netlister gives them. Symbols are read from
// XSCHEM_LIBRARY_PATH and `folder`.
struct XschemSnapshot {
    std::vector<Record> records;
    std::vector<double> pins;
    std::vector<std::string> nets;
    std::vector<size_t> instances;
};
std::vector<std::string> libraryPath()
{
    const char *path = std::getenv("XSCHEM_LIBRARY_PATH");
    require(path && *path, "Set XSCHEM_LIBRARY_PATH to the test symbol folders");
    return room::xschem::XschemSymbols::splitLibraryPath(path);
}
std::vector<std::string> lines(const std::vector<Record> &records)
{
    std::vector<std::string> result;
    for (const auto &r : records) result.push_back(room::xschem::formatRecord(r));
    return result;
}
XschemSnapshot xschem(std::vector<Record> records, const fs::path &folder)
{
    room::xschem::XschemSymbols symbols(libraryPath(), folder.string());
    const auto nets = room::xschem::schematicNets(lines(records), symbols, room::kXschemDbuPerEditorUnit);
    size_t wire = 0;
    for (auto &r : records) if (r.kind == 'N') {
        const auto &node = nets.wires.at(wire++);
        auto props = room::xschem::parseAttributes(r.attributes);
        auto lab = std::find_if(props.begin(), props.end(), [](const auto &p) { return p.name == "lab"; });
        const std::string old = lab == props.end() ? "" : lab->value;
        if ((node.empty() || node[0] == '#') && (old.empty() || old[0] == '#')) continue;
        require(props.size() == (lab == props.end() ? 0u : 1u), "Wire attributes other than lab: " + r.attributes);
        r.attributes = "lab=" + node;
    }
    XschemSnapshot snapshot{std::move(records), {}, {}, {}};
    for (const auto &pin : nets.pins) {
        snapshot.pins.push_back(room::dbuToEditorUnits(pin.at.x, room::kXschemDbuPerEditorUnit));
        snapshot.pins.push_back(room::dbuToEditorUnits(pin.at.y, room::kXschemDbuPerEditorUnit));
        snapshot.nets.push_back(pin.net);
        snapshot.instances.push_back(pin.instance);
    }
    return snapshot;
}
// Nets as label names and point sets; a made-up name (#net3) counts as none, since the
// editor keeps the made-up names it saved while the converter numbers them anew.
using NetShape = std::multiset<std::pair<std::string, std::set<std::pair<int64_t, int64_t>>>>;
NetShape shapeOf(const std::vector<room::Net> &nets)
{
    NetShape result;
    for (const auto &n : nets) {
        std::set<std::pair<int64_t, int64_t>> points;
        for (const auto &t : n.terms()) points.insert({t.position().x, t.position().y});
        result.insert({room::xschem::generatedNetName(n.name()) ? "" : n.name(), points});
    }
    return result;
}
// The nets xschem_to_room --library-path stores for these records.
std::vector<room::Net> convertedNets(const std::vector<Record> &records, const fs::path &folder)
{
    room::xschem::XschemSymbols symbols(libraryPath(), folder.string());
    const auto text = lines(records);
    const auto nets = room::xschem::schematicNets(text, symbols, room::kXschemDbuPerEditorUnit);
    room::Cell cell("nets");
    room::CellContent content(room::ViewType::Schematic);
    std::vector<std::string> warnings;
    room::xschem::importRecords(text, cell, content, warnings, &nets);
    return content.block().nets();
}
std::vector<room::Net> storedNets(const fs::path &path)
{
    const auto db = room::Database::loadFromFile(path.string());
    return db.lib().cells().at(0).findContent(room::ViewType::Schematic)->block().nets();
}
// `source` converted with symbols (xschem_to_room --library-path) into `target`.
void convertWithSymbols(const fs::path &source, const fs::path &target)
{
    room::XschemImporter::Options options;
    options.libraryPath = libraryPath();
    room::XschemImporter importer(options);
    auto db = importer.importFile(source.string());
    require(importer.errors().empty(), "Cannot import " + source.string() + " with symbols");
    db.saveToFile(target.string(), room::ViewType::Schematic);
}

// A converted schematic reaches Xschem with its exact text sizes (also 0 and negative ones) and
// attributes, its G section and every box in source order (Xschem addresses graphs by position,
// `getprop rect 2 N`), each graph as an object. Edited graphs (also with attributes only Xschem's
// lenient reader takes: spaces around '=', a repeated key), a deleted and an added graph save and
// reopen as staged, and deleting every graph leaves none.
void convertedGraphs(const fs::path &source, const fs::path &dir)
{
    const auto path = dir / "graphs.room";
    room::XschemImporter importer;
    auto db = importer.importFile(source.string());
    require(importer.errors().empty(), "Cannot import " + source.string());
    db.saveToFile(path.string(), room::ViewType::Schematic);
    Document doc(path);
    auto records = read(doc);
    auto only = [&](char kind, const std::string &needle) -> Record & {
        auto it = std::find_if(records.begin(), records.end(), [&](const auto &r) {
            return r.kind == kind && (r.text + r.attributes).find(needle) != std::string::npos;
        });
        require(it != records.end(), std::string("No ") + kind + " record with " + needle);
        return *it;
    };
    require(only('G', "after").attributes == "\nY <= not (not A)  after delay ;", "G section changed: " + only('G', "after").attributes);
    const auto &hello = only('T', "Hello");
    require(hello.values == std::vector<double>{0, 0, 0.8, 0.8} && hello.attributes == "layer=11 font=Monospace",
            "Text changed: " + room::xschem::formatRecord(hello));
    require(only('T', "Big").values == std::vector<double>{0, 100, 1.5, 1.5}, "Large text size changed");
    require(only('T', "Zero").values == std::vector<double>{0, 200, 0, 0} &&
            only('T', "Negative").values == std::vector<double>{0, 300, -0.4, -0.4}, "Zero or negative text size changed");
    auto boxes = [](const std::vector<Record> &list) {
        std::vector<std::string> out;
        for (const auto &r : list) if (r.kind == 'B') out.push_back(r.attributes.substr(0, r.attributes.find(' ')) + " " + std::to_string(int(r.values[0])));
        return out;
    };
    const std::vector<std::string> sourceOrder{"flags=image 0", "flags=graph\ny1=0\ny2=2\nnode=\"out\nin\"\ncolor=\"4 0", "flags=graph 500", "flags=graph 0"};
    require(boxes(records) == sourceOrder, "Boxes reach Xschem in another order than the source");
    for (const auto &r : records) require(r.kind != 'B' || r.id, "Box without object id");

    only('B', "y2=2").attributes = "flags=graph\ny1=0\ny2=3\nnode=\"out\nin\"\ncolor=\"4 5\"";
    auto &moved = only('B', "node=a");
    moved.values = {600, -400, 1000, -100};
    moved.attributes = "flags=graph y1=-2 y2=2 node=a color=4";
    only('B', "v(b)").values = {10, 100, 410, 300};
    stage(doc, records);
    rx_error *e = nullptr; int ok = rx_commit(doc.doc, &e); checked(ok, e);
    Document reopened(path);
    auto again = read(reopened);
    require(formatted(again) == formatted(records), "Edited graphs do not reopen as staged");
    require(ids(again) == ids(records), "Edited graphs are no longer the same objects");
    auto exported = [&]() {
        const auto out = dir / "graphs.sch";
        auto saved = room::Database::loadFromFile(path.string());
        const auto &cell = saved.lib().cells().front();
        { std::ofstream file(out); room::xschem::exportRecords(file, cell, *cell.findContent(room::ViewType::Schematic)); }
        return bytes(out);
    };
    auto text = exported();
    size_t count = 0;
    for (auto at = text.find("flags=graph"); at != std::string::npos; at = text.find("flags=graph", at + 1)) ++count;
    const auto zoomed = text.find("y2=3"), second = text.find("B 2 600 -400 1000 -100 {flags=graph y1=-2 y2=2 node=a color=4}"),
               last = text.find("B 2 10 100 410 300 {flags=graph  y1 = 0 y2 = 1.6 color=4 color=5 node=\"v(b)\"}");
    require(count == 3 && zoomed < second && second < last && last != std::string::npos, "Export lost, duplicated or reordered a graph:\n" + text);

    // Delete the middle graph and draw a new one: Xschem appends it.
    std::vector<Record> edited;
    for (const auto &r : again) if (!(r.kind == 'B' && r.attributes.find("node=a") != std::string::npos)) edited.push_back(r);
    Record added = room::xschem::parseRecord("B 2 2000 0 2400 200 {flags=graph node=new}");
    edited.push_back(added);
    stage(reopened, edited);
    e = nullptr; ok = rx_commit(reopened.doc, &e); checked(ok, e);
    Document third(path);
    auto afterAdd = read(third);
    require(boxes(afterAdd) == std::vector<std::string>{"flags=image 0", boxes(again)[1], "flags=graph 10", "flags=graph 2000"},
            "Added graph is not the last box");

    std::vector<Record> withoutGraphs;
    for (const auto &r : afterAdd) if (!(r.kind == 'B' && r.attributes.find("flags=graph") != std::string::npos)) withoutGraphs.push_back(r);
    stage(third, withoutGraphs);
    e = nullptr; ok = rx_commit(third.doc, &e); checked(ok, e);
    Document fourth(path);
    require(formatted(read(fourth)) == formatted(withoutGraphs), "Deleting every graph does not reopen as staged");
    text = exported();
    require(text.find("flags=graph") == std::string::npos, "A deleted graph came back:\n" + text);
    std::cout << "PASS converted text, G section and boxes reach Xschem exactly and in order; graphs edit, delete, add and save\n";
}

// Boxes added or pasted in the native editor keep Xschem's order (graphs are addressed by
// position) when another ROOM tool later loads and saves the file compactly.
void addedBoxesKeepOrder(const fs::path &source, const fs::path &dir)
{
    const auto path = dir / "added_boxes.room";
    room::XschemImporter importer;
    auto db = importer.importFile(source.string());
    require(importer.errors().empty(), "Cannot import " + source.string());
    db.saveToFile(path.string(), room::ViewType::Schematic);
    auto starts = [](const std::vector<Record> &list) {
        std::vector<int> out;
        for (const auto &r : list) if (r.kind == 'B' && r.layer == 2) out.push_back(int(r.values[0]));
        return out;
    };
    std::vector<Record> records;
    {
        Document doc(path);
        records = read(doc);
        const auto source = std::find_if(records.begin(), records.end(), [](const auto &r) { return r.attributes.find("node=a") != std::string::npos; });
        require(source != records.end(), "No graph to paste");
        Record pasted = *source;
        pasted.values = {3000, -400, 3300, -100};
        pasted.id = RX_LOCAL_ID | 1;
        for (const auto &text : {"B 2 2000 0 2400 200 {flags=graph node=first}", "B 2 2500 0 2600 100 {flags=image image=new.png}"})
            records.push_back(room::xschem::parseRecord(text));
        records.push_back(pasted);
        records.push_back(room::xschem::parseRecord("B 2 3500 0 3900 200 {flags=graph node=last}"));
        stage(doc, records);
        rx_error *e = nullptr; const int ok = rx_commit(doc.doc, &e); checked(ok, e);
    }
    const std::vector<int> staged = starts(records);
    require(staged == std::vector<int>{0, 0, 500, 0, 2000, 2500, 3000, 3500}, "Unexpected staged boxes");
    {
        Document doc(path);
        require(starts(read(doc)) == staged, "Added boxes do not reopen in staged order");
    }
    room::Database::loadFromFile(path.string()).saveToFile(path.string(), room::ViewType::Schematic);
    Document doc(path);
    const auto reopened = read(doc);
    std::vector<int> exported;
    {
        const auto saved = room::Database::loadFromFile(path.string());
        const auto &cell = saved.lib().cells().front();
        std::ostringstream out;
        room::xschem::exportRecords(out, cell, *cell.findContent(room::ViewType::Schematic));
        std::istringstream lines(out.str());
        for (std::string line; std::getline(lines, line);)
            if (line.rfind("B 2 ", 0) == 0) exported.push_back(std::stoi(line.substr(4)));
    }
    require(starts(reopened) == staged && exported == staged,
            "A compact save by another tool reorders boxes added in the native editor: " + formatted(reopened));
    std::cout << "PASS boxes added or pasted natively keep their order through a compact save by another tool\n";
}

// All points of one label name are one net after a save, as the converter stores them: gnd.sym and
// vdd.sym on separate wires and on a pin without a wire. The net keeps its id when edits rebuild
// it, and a new label joins the net of its name.
void sharedNames(const fs::path &source, const fs::path &dir)
{
    const auto path = dir / "shared-names.room";
    convertWithSymbols(source, path);
    auto netNamed = [&](const std::string &name) {
        std::vector<room::Net> found;
        for (const auto &n : storedNets(path)) if (n.name() == name) found.push_back(n);
        require(found.size() == 1, "Expected one net " + name + ", found " + std::to_string(found.size()));
        return found[0];
    };
    auto save = [&](Document &doc, const std::vector<Record> &records, const std::string &what) {
        const auto x = xschem(records, source.parent_path());
        stage(doc, x.records, x.pins, x.nets, x.instances);
        std::string message;
        require(commitOrUnchanged(doc, path, message), what + ": refused: " + message);
    };
    require(netNamed("GND").terms().size() == 5 && netNamed("VCC").terms().size() == 4, "Converted GND or VCC has unexpected terms");
    std::vector<Record> records;
    { Document probe(path); records = read(probe); }
    const auto loaded = xschem(records, source.parent_path());
    Document doc(path);
    records = read(doc, loaded.pins, loaded.nets, loaded.instances);
    const auto opened = nets(doc); // the ids given at open, which the first save stores
    const uint64_t gnd = opened.at("GND"), vcc = opened.at("VCC");
    auto named = [&](const std::string &name) {
        return std::find_if(records.begin(), records.end(), [&](const Record &r) {
            return r.kind == 'C' && r.attributes.find("name=" + name + " ") == 0;
        });
    };
    // R3 deleted: its pin with gnd.sym was a term of GND; the nets are rebuilt.
    const auto r3 = *named("R3");
    records.erase(named("R3"));
    save(doc, records, "R3 deleted");
    auto now = netNamed("GND");
    require(now.id() == gnd && now.terms().size() == 4, "GND split or lost its id when R3 was deleted");
    require(netNamed("VCC").id() == vcc, "VCC lost its id when R3 was deleted");
    // R3 back with a new VCC label on its top pin: the label joins VCC.
    records.push_back(r3);
    Record label = room::xschem::parseRecord("C {lab_pin.sym} 200 -30 0 0 {name=p1 lab=VCC}");
    records.push_back(label);
    save(doc, records, "R3 back with a VCC label");
    now = netNamed("VCC");
    require(now.id() == vcc && now.terms().size() == 5, "A new VCC label did not join VCC");
    now = netNamed("GND");
    require(now.id() == gnd && now.terms().size() == 5, "GND split or lost its id when R3 came back");
    std::cout << "PASS one net per label name over saves: GND and VCC stay whole and keep their ids, a new label joins its net\n";
}

// Property: after a save, the nets the editor stores are the converter's nets for the schematic it
// saved (label names and points; made-up names aside). Each fixture, converted with symbols, is
// saved unchanged, with each instance deleted, with each wire deleted and with each label renamed.
void editorNetsAreConverterNets(const std::vector<fs::path> &sources, const fs::path &dir)
{
    size_t saves = 0, skipped = 0;
    for (const auto &source : sources) {
        const auto converted = dir / ("converter-" + source.stem().string() + ".room");
        convertWithSymbols(source, converted);
        std::vector<Record> original;
        { Document doc(converted); original = read(doc); }
        std::vector<std::pair<std::string, std::vector<Record>>> edits{{"unchanged", original}};
        for (size_t i = 0; i < original.size(); ++i) if (original[i].kind == 'C' || original[i].kind == 'N') {
            auto edited = original;
            edited.erase(edited.begin() + static_cast<std::ptrdiff_t>(i));
            edits.push_back({"without " + room::xschem::formatRecord(original[i]), edited});
        }
        // Each label renamed to another label name of the sheet.
        std::set<std::string> labels;
        for (const auto &r : original) if (r.kind == 'C') for (const auto &p : room::xschem::parseAttributes(r.attributes)) if (p.name == "lab") labels.insert(p.value);
        for (size_t i = 0; i < original.size(); ++i) if (original[i].kind == 'C') {
            const auto &attributes = original[i].attributes;
            for (const auto &from : labels) {
                const auto at = attributes.find("lab=" + from);
                const auto end = at + 4 + from.size();
                if (at == std::string::npos || (end < attributes.size() && attributes[end] != ' ')) continue;
                const auto to = std::find_if(labels.begin(), labels.end(), [&](const std::string &l) { return l != from; });
                if (to == labels.end()) break;
                auto edited = original;
                edited[i].attributes.replace(at, 4 + from.size(), "lab=" + *to);
                edits.push_back({"with " + room::xschem::formatRecord(edited[i]), edited});
                break;
            }
        }
        for (const auto &[what, records] : edits) {
            XschemSnapshot x;
            try {
                x = xschem(records, source.parent_path());
            } catch (const std::exception &e) {
                // The converter refuses this drawing (e.g. a short), so there is nothing to compare.
                std::cout << "SKIP " << source.filename() << " " << what << ": converter refuses: " << e.what() << '\n';
                ++skipped;
                continue;
            }
            const auto path = dir / "converter-edit.room";
            fs::copy_file(converted, path, fs::copy_options::overwrite_existing);
            const auto loaded = xschem(original, source.parent_path());
            Document doc(path);
            read(doc, loaded.pins, loaded.nets, loaded.instances);
            stage(doc, x.records, x.pins, x.nets, x.instances);
            std::string message;
            require(commitOrUnchanged(doc, path, message), source.filename().string() + " " + what + ": refused: " + message);
            require(shapeOf(storedNets(path)) == shapeOf(convertedNets(x.records, source.parent_path())),
                    source.filename().string() + " " + what + ": saved nets differ from the converter's");
            ++saves;
        }
    }
    require(saves > 0, "No save compared");
    std::cout << "PASS editor nets equal converter nets after " << saves << " saves (" << skipped << " edits the converter refuses)\n";
}

int main(int argc, char **argv)
{
    try {
        require(argc >= 3, "Usage: native_test output_dir input.sch ...");
        fs::create_directories(argv[1]);
        for (int i = 2; i < argc; ++i) oracle(argv[i], fs::path(argv[1]) / (std::to_string(i) + ".room"));
        for (int i = 2; i < argc; ++i) instanceAttributes(argv[i], fs::path(argv[1]) / ("attributes-" + std::to_string(i) + ".room"));
        for (int i = 2; i < argc; ++i) for (bool compact : {false, true})
            objectIds(argv[i], fs::path(argv[1]) / ("ids-" + std::to_string(i) + (compact ? "-compact" : "") + ".room"), compact);
        externalLeafCopies(fs::path(argv[1]));
        unknownViewRefused(fs::path(argv[1]));
        jsonRefused(fs::path(argv[1]));
        duplicateIds(fs::path(argv[1]) / "duplicate-ids.room");
        escapedValues(fs::path(argv[1]) / "escaped.room");
        lockedConflict(fs::path(argv[1]) / "locked.room");
        saves(fs::path(argv[1]) / "save.room", false, false);
        saves(fs::path(argv[1]) / "save-compact.room", true, false);
        saves(fs::path(argv[1]) / "save-roomz.room", false, true);
        saves(fs::path(argv[1]) / "save-compact-roomz.room", true, true);
        freeEdits(fs::path(argv[1]), false);
        freeEdits(fs::path(argv[1]), true);
        restoredObjects(fs::path(argv[1]), false);
        restoredObjects(fs::path(argv[1]), true);
        netIdentity(fs::path(argv[1]));
        netOwnership(fs::path(argv[1]));
        pinsOnWires(fs::path(argv[1]));
        pinNets(fs::path(argv[1]));
        pinOnCrossing(fs::path(argv[1]));
        pinsNamedAlike(fs::path(argv[1]));
        const fs::path fixtures = ROOM_NATIVE_FIXTURES;
        sharedNames(fixtures / "shared_names.sch", fs::path(argv[1]));
        convertedGraphs(fixtures / "graphs_text_vhdl.sch", fs::path(argv[1]));
        addedBoxesKeepOrder(fixtures / "graphs_text_vhdl.sch", fs::path(argv[1]));
        std::vector<fs::path> inputs(argv + 2, argv + argc);
        // Symbols with two pins of one name: Xschem joins wires through them (not pins touching).
        // Labels N$1 and net3 on separate wires: names like any other, joined as in Xschem.
        for (const auto *name : {"shared_names.sch", "doublepin_unlabelled.sch", "doublepin_labelled.sch", "doublepin_touching.sch",
                                 "user_labels.sch"})
            inputs.push_back(fixtures / name);
        editorNetsAreConverterNets(inputs, fs::path(argv[1]));
        for (int resistors : {1000, 5000}) for (bool compact : {false, true}) largeDesign(fs::path(argv[1]), resistors, compact);
        return 0;
    } catch (const kj::Exception &e) { std::cerr << e.getDescription().cStr() << '\n'; }
      catch (const std::exception &e) { std::cerr << e.what() << '\n'; }
    return 1;
}
