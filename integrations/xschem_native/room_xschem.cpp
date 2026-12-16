#include "room_xschem.h"
#include "xschem_io.h"
#include "xschem_format.h"
#include "serialization.h"
#include "layer_utils.h"
#include "object_ids.h"
#include "compact_codec.h"
#include "coord_scale.h"
#include "safe_save.h"
#include "room_file_io.h"
#include "lib_index.h"
#include <capnp/serialize.h>
#include <capnp/dynamic.h>
#include <capnp/orphan.h>
#include <capnp/schema.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <limits>
#include <fstream>
#include <locale>
#include <memory>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <type_traits>

using room::xschem::Record;
struct rx_error { std::string message; };

// The last saved state of an object or net seen in this session. A deleted object that comes
// back (undo, cut and paste) is rebuilt from it, keeping what Xschem never saw: other
// properties and fields written by newer tools.
struct Remembered {
    char kind = 0;                          // Xschem record kind; 'n' for nets
    Record record;                          // what Xschem was given (not for nets)
    std::optional<room::Shape> shape;
    std::optional<room::Instance> instance;
    std::optional<room::Net> net;
    std::set<uint64_t> wires;               // nets: ids of the wires they connected
    kj::Array<capnp::word> raw;             // raw struct (flat message) if it holds fields unknown here
};

// An instance pin as Xschem sent it (Xschem units).
struct Pin { double x, y; size_t instance; std::string net; };

struct rx_document {
    std::string path, cell;
    std::vector<unsigned char> bytes;       // Cap'n Proto message (ROOMZ frames unwrapped)
    std::optional<room::FileRevision> revision; // of the file as opened or last saved; empty: unknown, not checked
    room::Database db;
    bool staging = false;
    enum class Framing { Plain, Zlib, Zstd } framing = Framing::Plain;  // kept by saves
    size_t ci = 0, vi = 0;
    std::vector<Record> staged, baseline;
    std::vector<Pin> pins;                  // staged instance pins
    // Xschem's instance pins with their nets as the read cell was loaded or last saved.
    std::optional<std::vector<Pin>> loadedPins;
    // Session ids: every object and net seen (deleted ones may come back), editor-local ids
    // already given a ROOM id, and the largest id seen, so new ids are never reused.
    std::map<uint64_t, Remembered> seen;
    std::map<uint64_t, uint64_t> local;
    uint64_t highest = 0;
};

namespace {
rx_error oom{"ROOM: cannot allocate error details"};

// Report context without allowing allocation failures to escape the C boundary.
void report(rx_error **out, const rx_document *doc, const char *message) noexcept
{
    if (!out) return;
    try { *out = new rx_error{(doc ? doc->path + " [" + doc->cell + "]" : "ROOM") + ": " + message}; }
    catch (...) { *out = &oom; }
}

template<class F> int boundary(rx_document *doc, rx_error **error, F &&fn) noexcept
{
    if (error) *error = nullptr;
    try { fn(); return 1; }
    catch (const kj::Exception &e) { report(error, doc, e.getDescription().cStr()); }
    catch (const std::exception &e) { report(error, doc, e.what()); }
    catch (...) { report(error, doc, "unknown C++ exception"); }
    return 0;
}

std::string string(rx_string value)
{
    if (!value.data && value.size) throw std::runtime_error("Null counted string");
    std::string s(value.data ? value.data : "", value.size);
    if (s.find('\0') != std::string::npos) throw std::runtime_error("Embedded NUL in string");
    return s;
}
rx_string borrowed(const std::string &s) { return {s.data(), s.size()}; }

// Keep Cap'n Proto readers scoped to the exact bytes whose revision was remembered. Same limits
// as Database::loadFromFile.
template<class F> auto decode(const std::vector<unsigned char> &bytes, F &&fn)
{
    if (bytes.size() < sizeof(capnp::word) || bytes.size() % sizeof(capnp::word))
        throw std::runtime_error("ROOM message is not a whole number of words");
    capnp::ReaderOptions options;
    options.traversalLimitInWords = (bytes.size() / sizeof(capnp::word)) * 2 + (1024 * 1024);
    capnp::FlatArrayMessageReader message(
        kj::arrayPtr(reinterpret_cast<const capnp::word *>(bytes.data()), bytes.size() / sizeof(capnp::word)), options);
    return fn(message.getRoot<room::schema::Database>());
}

room::Database readDatabase(const std::vector<unsigned char> &bytes)
{
    return decode(bytes, [](auto root) { return room::readDatabase(root); });
}

// Whether this build reads the view's type and payload (a newer schema may add kinds).
bool knownView(room::schema::CellContent::Reader content)
{
    switch (content.getPayload().which()) {
    case room::schema::ViewPayload::LAYOUT:
    case room::schema::ViewPayload::SCHEMATIC:
    case room::schema::ViewPayload::SYMBOL:
    case room::schema::ViewPayload::ABSTRACT:
    case room::schema::ViewPayload::OPAQUE:
    case room::schema::ViewPayload::EM_MODEL: break;
    default: return false;
    }
    switch (content.getViewType()) {
    case room::schema::ViewType::LAYOUT:
    case room::schema::ViewType::SCHEMATIC:
    case room::schema::ViewType::SYMBOL:
    case room::schema::ViewType::ABSTRACT:
    case room::schema::ViewType::EM_MODEL: return true;
    }
    return false;
}

// Formats with one placement per instance cannot store an array.
void requireSinglePlacement(const room::Instance &inst)
{
    if (inst.columns() > 1 || inst.rows() > 1 || !inst.offsets().empty())
        throw std::runtime_error("Instance arrays are unsupported in Xschem: " + inst.cellName());
}

void require(rx_document *doc)
{
    if (!doc) throw std::runtime_error("No open ROOM document");
}

void validate(const Record &r)
{
    size_t n;
    switch (r.kind) {
    case 'v': case 'G': case 'K': case 'V': case 'S': case 'E': case 'F': n = 0; break;
    case 'C': n = 2; break;
    case 'T': case 'N': case 'L': case 'B': n = 4; break;
    case 'A': n = 5; break;
    case 'P': if (r.values.size() < 4 || r.values.size() % 2) throw std::runtime_error("Invalid polygon points"); n = r.values.size(); break;
    default: throw std::runtime_error("Unsupported record kind");
    }
    if (n != r.values.size()) throw std::runtime_error("Wrong coordinate count");
    for (double v : r.values) if (!std::isfinite(v) || std::abs(v) > 1e12) throw std::runtime_error("Invalid or oversized coordinate");
    if (r.layer < 0 || r.layer > 32767 || r.rotation < 0 || r.rotation > 3 || r.flip < 0 || r.flip > 1)
        throw std::runtime_error("Invalid layer or orientation");
}

bool hasProperty(const std::vector<room::Property> &props, const char *name)
{
    return std::any_of(props.begin(), props.end(), [&](const auto &p) { return p.name == name; });
}

// A stored number field, read whole; throws naming the field and its value.
template <class T> T numberField(const room::Property &p)
{
    if constexpr (std::is_floating_point_v<T>) {
        // strtod in the C locale, not from_chars: Apple's libc++ before LLVM 20 has no floating-point
        // from_chars. Refuse what from_chars refuses but strtod reads: leading space, '+' and hex.
        const char *begin = p.value.c_str();
        char *end = nullptr;
        errno = 0;
        const double value = room::xschem::strtodC(begin, &end);
        if (p.value.empty() || std::isspace(static_cast<unsigned char>(p.value[0])) || p.value[0] == '+' ||
            p.value.find_first_of("xX") != std::string::npos || end != begin + p.value.size() || errno == ERANGE)
            throw std::runtime_error("Invalid number in " + p.name + ": '" + p.value + "'");
        return static_cast<T>(value);
    } else {
        return room::xschem::integerField<T>(p.name, p.value);
    }
}

// Refuse structures the flat exporter would omit or flatten silently.
void preflight(const room::Lib &lib, const room::CellContent &view)
{
    const auto &format = view.sourceInfo().format();
    if (!format.empty() && format != "xschem")
        throw std::runtime_error("Phase 1 supports Xschem-origin schematic views only: " + format);
    for (const auto &inst : view.block().instances()) {
        if (inst.transform().mag != 1.0) throw std::runtime_error("Instance magnification is unsupported");
        requireSinglePlacement(inst);
        const auto stem = std::filesystem::path(inst.cellName()).stem().string();
        for (const auto &cell : lib.cells()) {
            if (cell.name() == inst.cellName() || cell.name() == stem) {
                const auto native = std::find_if(inst.properties().begin(), inst.properties().end(),
                    [](const auto &p) { return p.name == "editor.xschem.symbol"; });
                if (native == inst.properties().end() || cell.findContent(room::ViewType::Schematic))
                    throw std::runtime_error("ROOM-local symbols/hierarchy are unsupported: " + inst.cellName());
            }
        }
    }
    for (const auto &s : view.block().shapes()) {
        const auto &props = s.properties();
        if (std::any_of(props.begin(), props.end(), [](const auto &p) { return p.name.rfind("xschem.native.", 0) == 0; })) {
            auto need = [&](const char *key) {
                if (!hasProperty(props, key)) throw std::runtime_error(std::string("Incomplete native metadata: missing ") + key);
            };
            need("xschem.native.attributes"); need("xschem.native.layer");
            if (s.text()) {
                need("xschem.native.sizeX"); need("xschem.native.sizeY");
                need("xschem.native.rotate"); need("xschem.native.flip");
            }
            std::set<std::string> keys;
            for (const auto &p : props) if (p.name.rfind("xschem.native.", 0) == 0) {
                if (!keys.insert(p.name).second) throw std::runtime_error("Duplicate native metadata: " + p.name);
                if (p.name == "xschem.native.layer" || p.name == "xschem.native.rotate" || p.name == "xschem.native.flip") {
                    const int value = numberField<int>(p);
                    const int max = p.name == "xschem.native.layer" ? 32767 : p.name == "xschem.native.rotate" ? 3 : 1;
                    if (value < 0 || value > max) throw std::runtime_error("Invalid native metadata: " + p.name + " = " + p.value);
                }
                if (p.name == "xschem.native.sizeX" || p.name == "xschem.native.sizeY") {
                    const double value = numberField<double>(p);
                    if (!std::isfinite(value)) throw std::runtime_error("Invalid native metadata: " + p.name + " = " + p.value);
                }
            }
        }

        for (const auto &p : props) if (p.name == room::xschem::kPropBoxIndex) {
            if (!room::xschem::isLayer2Box(s)) throw std::runtime_error(std::string("Shape property cannot be represented by Xschem: ") + p.name);
            numberField<std::uint64_t>(p);
        }
        const bool native = hasProperty(props, "xschem.native.attributes");
        if (!native) {
            for (const auto &p : props) {
                bool mapped = true;
                if (s.path() && !hasProperty(props, "geometry")) {
                    const auto id = s.path()->layerId;
                    const bool wire = id < view.layers().size() && view.layers()[id].purpose == room::LayerPurpose::Wire;
                    mapped = wire && (p.name == "lab" || p.name == "label" || p.name == "editor.xschem.wireIndex");
                    if (mapped && p.name == "editor.xschem.wireIndex") numberField<std::uint64_t>(p);
                } else if (s.text()) mapped = p.name == "rotate" || p.name == "mirror" || p.name == "sizeX" || p.name == "sizeY";
                else if (s.polygon()) mapped = p.name == "xschemLayer";
                if (!mapped) throw std::runtime_error("Shape property cannot be represented by Xschem: " + p.name);
            }
        }
        if (s.path() && (s.path()->bgnExt || s.path()->endExt || s.path()->round))
            throw std::runtime_error("Path cap/extension styles are unsupported");
        if (s.rect() && (((s.rect()->layerId < view.layers().size() ? view.layers()[s.rect()->layerId].purpose : room::LayerPurpose::Drawing) != room::LayerPurpose::Pin && !native)))
            throw std::runtime_error("Non-pin ROOM rectangles or arrays are unsupported");
        if (s.path() && ((s.path()->points.size() != 2 && !hasProperty(props, "geometry")))) throw std::runtime_error("Multi-point paths are unsupported");
    }
}


using Words = kj::Array<capnp::word>;
bool same(const Words &a, const Words &b)
{
    return a.size() == b.size() && !std::memcmp(a.begin(), b.begin(), a.size() * sizeof(capnp::word));
}

template<class View> bool rawBlockSelected(View view)
{
    auto block = view.getBlock();
    return block.getShapes().size() || block.getInstances().size() || block.getNets().size();
}

// The schematic payload of the selected view inside a whole message.
template<class Root> auto schematicOf(Root root, const rx_document &doc)
{
    return root.getLib().getCells()[doc.ci].getContents()[doc.vi].getPayload().getSchematic();
}

// Parse the exported attribute grammar strictly, keeping key order.
std::vector<std::pair<std::string, std::string>> attributeList(const std::string &encoded)
{
    const auto body = room::xschem::decodeString(encoded);
    std::vector<std::pair<std::string, std::string>> result;
    std::set<std::string> keys;
    size_t i = 0;
    while (i < body.size()) {
        while (i < body.size() && std::isspace(static_cast<unsigned char>(body[i]))) ++i;
        if (i == body.size()) break;
        const auto start = i;
        while (i < body.size() && body[i] != '=' && !std::isspace(static_cast<unsigned char>(body[i]))) ++i;
        if (i == start || i == body.size() || body[i] != '=') throw std::runtime_error("Malformed Xschem attributes: " + body.substr(0, 80));
        auto key = body.substr(start, i++ - start);
        std::string value;
        if (i < body.size() && body[i] == '"') {
            ++i;
            while (i < body.size() && body[i] != '"') {
                if (body[i] == '\\') {
                    if (++i == body.size()) throw std::runtime_error("Incomplete attribute escape");
                }
                value += body[i++];
            }
            if (i == body.size()) throw std::runtime_error("Unclosed attribute quote");
            ++i;
            if (i < body.size() && !std::isspace(static_cast<unsigned char>(body[i]))) throw std::runtime_error("Malformed quoted attribute");
        } else {
            while (i < body.size() && !std::isspace(static_cast<unsigned char>(body[i]))) value += body[i++];
        }
        if (!keys.insert(key).second) throw std::runtime_error("Duplicate Xschem attribute: " + key);
        result.emplace_back(std::move(key), std::move(value));
    }
    return result;
}

std::vector<uint64_t> objectIds(const room::Block &block)
{
    std::vector<uint64_t> ids;
    for (const auto &s : block.shapes()) ids.push_back(s.id());
    for (const auto &i : block.instances()) ids.push_back(i.id());
    for (const auto &n : block.nets()) ids.push_back(n.id());
    return ids;
}

bool isHeader(char kind) { return std::string("vGKVSEF").find(kind) != std::string::npos; }
bool hasObjectId(char kind) { return std::string("CNLBPAT").find(kind) != std::string::npos; }

// Xschem orders wire/line endpoints on load and may add trailing header whitespace.
Record normalized(Record r)
{
    if (r.kind == 'v') while (!r.attributes.empty() && std::isspace(static_cast<unsigned char>(r.attributes.back()))) r.attributes.pop_back();
    if ((r.kind == 'N' || r.kind == 'L') && std::make_pair(r.values[0], r.values[1]) > std::make_pair(r.values[2], r.values[3])) {
        std::swap(r.values[0], r.values[2]); std::swap(r.values[1], r.values[3]);
    }
    return r;
}

bool sameContent(const Record &a, const Record &b)
{
    const auto x = normalized(a), y = normalized(b);
    return x.kind == y.kind && x.layer == y.layer && x.rotation == y.rotation && x.flip == y.flip &&
        x.text == y.text && x.attributes == y.attributes && x.values == y.values;
}

// Header sections by kind; empty optional sections mean the same as absent ones.
std::map<char, std::string> headers(const std::vector<Record> &records)
{
    std::map<char, std::string> result;
    for (const auto &record : records) if (isHeader(record.kind)) {
        const auto r = normalized(record);
        if (r.kind != 'v' && r.attributes.empty()) continue;
        if (!result.emplace(r.kind, r.attributes).second) throw std::runtime_error(std::string("Duplicate header record ") + r.kind);
    }
    return result;
}

// Xschem keeps one array per object kind (and per layer for L, B, A, P); order matters within it.
std::pair<char, int> group(const Record &r)
{
    return {r.kind, std::string("LBAP").find(r.kind) != std::string::npos ? r.layer : 0};
}

std::string describe(const Record &r)
{
    const auto text = room::xschem::formatRecord(r);
    return text.size() > 160 ? text.substr(0, 160) + "..." : text;
}

void put(std::vector<room::Property> &props, const std::string &name, const std::string &value)
{
    auto it = std::find_if(props.begin(), props.end(), [&](const auto &p) { return p.name == name; });
    if (it != props.end()) it->value = value; else props.push_back({name, value});
}

uint32_t layerOf(const room::Shape &s)
{
    if (s.rect()) return s.rect()->layerId;
    if (s.polygon()) return s.polygon()->layerId;
    if (s.path()) return s.path()->layerId;
    if (s.text()) return s.text()->layerId;
    return s.arc()->layerId;
}

room::Shape withLayer(const room::Shape &s, uint32_t layer)
{
    auto make = [&]() {
        if (auto d = s.rect()) { auto v = *d; v.layerId = layer; return room::Shape(v); }
        if (auto d = s.polygon()) { auto v = *d; v.layerId = layer; return room::Shape(v); }
        if (auto d = s.path()) { auto v = *d; v.layerId = layer; return room::Shape(v); }
        if (auto d = s.text()) { auto v = *d; v.layerId = layer; return room::Shape(v); }
        auto v = *s.arc(); v.layerId = layer; return room::Shape(v);
    };
    auto out = make();
    out.properties() = s.properties(); out.setId(s.id());
    return out;
}

// One Xschem object converted the way xschem_to_room converts it, with exact attribute
// values; `withSymbols` for a view it read with a library path (instances as Xschem has them).
// The layer is named, since the scratch view's layer indices differ.
struct Fresh {
    std::optional<room::Shape> shape;
    std::optional<room::Instance> instance;
    room::LayerSpec layer;
};

Fresh convert(const Record &r, double dbuPerEditorUnit, bool withSymbols)
{
    room::Cell cell("scratch");
    room::CellContent content(room::ViewType::Schematic);
    content.setDbuPerEditorUnit(dbuPerEditorUnit);
    std::vector<std::string> warnings;
    if (withSymbols) {
        // Xschem sends references as it holds them, so no file_version 1.0 rule; a wire keeps its lab.
        room::xschem::XschemNets asRead;
        asRead.wires.assign(r.kind == 'N' ? 1 : 0, "");
        room::xschem::importRecords({"v {xschem version=3.4.5 file_version=1.2}", room::xschem::formatRecord(r)}, cell, content, warnings, &asRead);
    } else {
        room::xschem::importRecords({room::xschem::formatRecord(r)}, cell, content, warnings);
    }
    if (!warnings.empty()) throw std::runtime_error("Xschem object cannot be represented in ROOM: " + warnings.front());
    auto &block = content.block();
    Fresh out;
    if (r.kind == 'C') {
        if (block.instances().size() != 1 || !block.shapes().empty()) throw std::runtime_error("Xschem instance cannot be represented in ROOM: " + describe(r));
        out.instance = block.instances()[0];
    } else {
        if (block.shapes().size() != 1 || !block.instances().empty())
            throw std::runtime_error("Xschem object cannot be represented as one ROOM shape: " + describe(r));
        out.shape = block.shapes()[0];
        out.layer = content.layers().at(layerOf(*out.shape));
    }
    // Values from the strict attribute grammar: malformed or duplicate attributes refuse instead of
    // being read leniently by the converter. Graph boxes keep their attributes verbatim only, so
    // what Xschem reads (spaces around '=', repeated keys) is kept as it is.
    const bool graph = r.kind == 'B' && room::xschem::isGraphBox(r.layer, r.attributes);
    if (std::string("CNBA").find(r.kind) != std::string::npos && !graph) {
        auto &props = out.instance ? out.instance->properties() : out.shape->properties();
        for (const auto &[key, value] : attributeList(r.attributes))
            for (auto &p : props) if (p.name == key) p.value = value;
    }
    return out;
}

// Exact Xschem fields for the exporter, so a changed or new object reopens as staged.
std::vector<room::Property> nativeGroup(const Record &r)
{
    std::vector<room::Property> props{{"xschem.native.attributes", r.attributes}};
    if (r.kind == 'C') return props;
    props.push_back({"xschem.native.layer", std::to_string(r.layer)});
    if (r.kind == 'T') {
        props.push_back({"xschem.native.rotate", std::to_string(r.rotation)});
        props.push_back({"xschem.native.flip", std::to_string(r.flip)});
        props.push_back({"xschem.native.sizeX", room::xschem::exactNumber(r.values[2])});
        props.push_back({"xschem.native.sizeY", room::xschem::exactNumber(r.values[3])});
    }
    if (r.kind == 'A') props.push_back({"xschem.native.angles", "1"});
    return props;
}

bool isNative(const std::string &name) { return name.rfind("xschem.native.", 0) == 0; }

// Patch an object's properties: keys Xschem derives (from the old or new record) take the new
// values in place or disappear; every other property stays where it was; new keys go last.
std::vector<room::Property> merged(const std::vector<room::Property> &current, const std::vector<room::Property> &before,
                                   const std::vector<room::Property> &after, bool symbolChanged)
{
    std::set<std::string> derived;
    for (const auto &p : before) derived.insert(p.name);
    for (const auto &p : after) derived.insert(p.name);
    if (symbolChanged) derived.insert("core.primitive");
    std::vector<room::Property> result;
    std::set<std::string> written;
    for (const auto &p : current) {
        if (!derived.count(p.name) && !isNative(p.name)) { result.push_back(p); continue; }
        auto it = std::find_if(after.begin(), after.end(), [&](const auto &v) { return v.name == p.name; });
        if (it != after.end() && written.insert(p.name).second) result.push_back(*it);
    }
    for (const auto &p : after) if (written.insert(p.name).second) result.push_back(p);
    return result;
}

enum class Op { Keep, Update, Insert };
// One staged object: what the save does with it and where it comes from.
struct Item {
    size_t staged;
    Op op;
    uint64_t id;
    std::optional<size_t> original; // index into the opened view's shapes, instances or nets
    bool restored = false;          // rebuilt from the session's memory of a deleted object
};

// Everything rx_commit writes, computed and checked before any byte is published.
struct Plan {
    std::vector<uint64_t> stagedIds;          // ROOM id per staged record; 0 for headers
    std::vector<Item> shapes, instances;      // in saved list order
    std::set<uint64_t> frozen;                // unchanged objects that get exact metadata
    room::Block block;                        // the saved block (compact views: in codec order)
    std::vector<room::LayerSpec> layers;
    bool shapesChanged = false, instancesChanged = false, netsRebuilt = false;
    bool toBlock = false;                     // compact view rewritten in block form
    std::vector<Item> nets;                   // saved nets; original = the old net it continues
    std::optional<room::Box> bbox;            // new raw bbox when the geometry extent moved
    // The file-wide library index (as LibIndex::build gives it) before and after the save, when
    // that index describes schematic views.
    struct Index { room::LibIndex before, after; };
    std::optional<Index> index;
    std::map<uint64_t, uint64_t> newLocal;    // editor-local ids given a ROOM id by this save
    uint64_t highest = 0;
};

// Order the saved list so each Xschem group (kind/layer) reads back in staged order while
// moving as few raw elements as possible: when a group only appends, its survivors keep the
// positions survivors had (in staged order) and the new objects go last. Otherwise the whole
// group goes last in staged order.
std::vector<Item> arrange(const std::vector<Item> &items, const std::vector<Record> &staged)
{
    std::map<std::pair<char, int>, std::vector<const Item *>> groups;
    for (const auto &item : items) groups[group(staged[item.staged])].push_back(&item);
    std::vector<std::pair<size_t, Item>> placed;
    std::vector<Item> last;
    for (const auto &[g, list] : groups) {
        const auto firstNew = std::find_if(list.begin(), list.end(), [](const Item *i) { return !i->original; });
        const bool appendOnly = std::all_of(firstNew, list.end(), [](const Item *i) { return !i->original; });
        if (!appendOnly) { for (const auto *item : list) last.push_back(*item); continue; }
        std::vector<size_t> slots;
        for (auto it = list.begin(); it != firstNew; ++it) slots.push_back(*(*it)->original);
        std::sort(slots.begin(), slots.end());
        for (size_t k = 0; k < slots.size(); ++k) placed.emplace_back(slots[k], *list[k]);
        for (auto it = firstNew; it != list.end(); ++it) last.push_back(**it);
    }
    std::sort(placed.begin(), placed.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    std::sort(last.begin(), last.end(), [](const Item &a, const Item &b) { return a.staged < b.staged; });
    std::vector<Item> result;
    for (auto &[position, item] : placed) result.push_back(item);
    result.insert(result.end(), last.begin(), last.end());
    return result;
}

// Gives every layer 2 box (isLayer2Box) of the saved block a position (kPropBoxIndex) that keeps
// the staged order through any later compact save: a box keeps its stored position while those
// rise in staged order, the others (added, pasted, saved without one) get the next one. Boxes that
// left layer 2 lose theirs. Once a view has such boxes, unchanged layer 2 records without native
// fields (converted before boxes kept them) are written again with them, so they get a position
// too. `block` holds the shapes of `items`, in that order. Returns the ids of unchanged objects
// that change.
std::set<uint64_t> placeBoxes(const std::vector<Item> &items, const std::vector<Record> &staged, room::Block &block)
{
    std::vector<size_t> order(items.size());
    for (size_t k = 0; k < order.size(); ++k) order[k] = k;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return items[a].staged < items[b].staged; });
    const bool positioned = std::any_of(block.shapes().begin(), block.shapes().end(), room::xschem::isLayer2Box);
    std::set<uint64_t> changed;
    uint64_t next = 0;
    for (const size_t k : order) {
        auto &shape = block.shapes()[k];
        auto &props = shape.properties();
        const auto stored = std::find_if(props.begin(), props.end(), [](const auto &p) { return p.name == room::xschem::kPropBoxIndex; });
        const auto &r = staged[items[k].staged];
        if (!room::xschem::isLayer2Box(shape)) {
            if (positioned && r.kind == 'B' && r.layer == 2 && items[k].op == Op::Keep) changed.insert(items[k].id);
            if (stored == props.end()) continue;
            props.erase(stored);
        } else if (stored != props.end() && numberField<uint64_t>(*stored) >= next) {
            next = numberField<uint64_t>(*stored);
            if (next == std::numeric_limits<uint64_t>::max())
                throw std::runtime_error("No position left after " + stored->name + " = " + stored->value);
            ++next;
            continue;
        } else {
            put(props, room::xschem::kPropBoxIndex, std::to_string(next++));
        }
        if (items[k].op == Op::Keep) changed.insert(items[k].id);
    }
    return changed;
}

bool unchangedList(const std::vector<Item> &items, size_t originalCount)
{
    if (items.size() != originalCount) return false;
    for (size_t k = 0; k < items.size(); ++k) if (items[k].op != Op::Keep || items[k].original != k) return false;
    return true;
}

// Compare what reopening would give Xschem with what Xschem staged. Returns ids of objects
// that differ; throws for differences no per-object metadata can fix.
std::set<uint64_t> compareExport(const std::vector<Record> &exported, const std::vector<Record> &staged, const std::vector<uint64_t> &ids)
{
    if (headers(exported) != headers(staged)) throw std::runtime_error("Schematic header sections would reopen differently");
    std::map<uint64_t, const Record *> byId;
    std::map<std::pair<char, int>, std::vector<uint64_t>> exportedOrder, stagedOrder;
    for (const auto &r : exported) if (!isHeader(r.kind)) {
        if (!r.id || !byId.emplace(r.id, &r).second) throw std::runtime_error("ROOM export has an object without a unique id: " + describe(r));
        exportedOrder[group(r)].push_back(r.id);
    }
    std::set<uint64_t> differ;
    for (size_t i = 0; i < staged.size(); ++i) if (!isHeader(staged[i].kind)) {
        stagedOrder[group(staged[i])].push_back(ids[i]);
        auto it = byId.find(ids[i]);
        if (it == byId.end() || !sameContent(*it->second, staged[i])) differ.insert(ids[i]);
        if (it != byId.end()) byId.erase(it);
    }
    if (!byId.empty()) throw std::runtime_error("ROOM export has an object Xschem did not stage: " + describe(*byId.begin()->second));
    if (differ.empty() && exportedOrder != stagedOrder) throw std::runtime_error("Object order would change on reopen");
    return differ;
}

// Keep list elements this schema cannot fully see out of edits that replace them.
bool unknownContent(capnp::AnyStruct::Reader any, capnp::StructSchema schema)
{
    const auto proto = schema.getProto().getStruct();
    const auto data = any.getDataSection();
    for (size_t i = proto.getDataWordCount() * 8u; i < data.size(); ++i) if (data[i]) return true;
    const auto pointers = any.getPointerSection();
    for (size_t i = proto.getPointerCount(); i < pointers.size(); ++i) if (!pointers[i].isNull()) return true;
    return false;
}

bool unknownAnywhere(capnp::DynamicStruct::Reader r);
// Whether a struct below `r` holds fields this schema does not know.
bool unknownBelow(capnp::DynamicStruct::Reader r)
{
    auto visit = [&](capnp::StructSchema::Field field) {
        const auto type = field.getType();
        if (type.isStruct()) return unknownAnywhere(r.get(field).as<capnp::DynamicStruct>());
        if (type.isList() && type.asList().getElementType().isStruct())
            for (auto element : r.get(field).as<capnp::DynamicList>()) if (unknownAnywhere(element.as<capnp::DynamicStruct>())) return true;
        return false;
    };
    for (auto field : r.getSchema().getNonUnionFields()) if (r.has(field) && visit(field)) return true;
    KJ_IF_MAYBE(field, r.which()) { return visit(*field); }
    return false;
}
bool unknownAnywhere(capnp::DynamicStruct::Reader r)
{
    return unknownContent(r.as<capnp::AnyStruct>(), r.getSchema()) || unknownBelow(r);
}
// Refuse to rewrite an element whose sub-structs hold fields from a newer schema.
template<class Reader> void requireKnownBelow(Reader r)
{
    const capnp::DynamicStruct::Reader dynamic(r);
    if (unknownBelow(dynamic))
        throw std::runtime_error("This edit would drop ROOM fields written by a newer tool (inside " + std::string(dynamic.getSchema().getShortDisplayName().cStr()) + ")");
}

// Canonical bytes of the fields of a struct this schema does not know.
Words unknownTail(capnp::AnyStruct::Reader any, capnp::StructSchema schema)
{
    const auto proto = schema.getProto().getStruct();
    const auto data = any.getDataSection(); const auto pointers = any.getPointerSection();
    const size_t knownData = proto.getDataWordCount() * 8u, knownPointers = proto.getPointerCount();
    const size_t extraData = data.size() > knownData ? data.size() - knownData : 0;
    const size_t extraPointers = pointers.size() > knownPointers ? pointers.size() - knownPointers : 0;
    capnp::MallocMessageBuilder message;
    auto out = message.initRoot<capnp::AnyPointer>().initAsAnyStruct((extraData + 7) / 8, extraPointers);
    if (extraData) std::memcpy(out.getDataSection().begin(), data.begin() + knownData, extraData);
    for (size_t i = 0; i < extraPointers; ++i) out.getPointerSection()[i].set(pointers[knownPointers + i]);
    return out.asReader().canonicalize();
}
template<class T> Words tail(typename T::Reader r) { return unknownTail(capnp::AnyStruct::Reader(r), capnp::Schema::from<T>()); }

// Build a list from raw source elements (keeping fields this schema does not know) and zeroed
// new ones; post() then writes known fields. Elements are as wide as the widest of this schema,
// the old list and every source, so no source is truncated.
template<class T, class Post>
capnp::Orphan<capnp::List<T>> rebuilt(capnp::Orphanage orphanage, typename capnp::List<T>::Reader old,
                                     const std::vector<std::optional<typename T::Reader>> &sources, Post post)
{
    const auto proto = capnp::Schema::from<T>().getProto().getStruct();
    size_t dataWords = proto.getDataWordCount(), pointers = proto.getPointerCount();
    auto widen = [&](capnp::AnyStruct::Reader r) {
        dataWords = std::max(dataWords, (r.getDataSection().size() + 7) / 8);
        pointers = std::max(pointers, size_t(r.getPointerSection().size()));
    };
    if (old.size()) widen(old[0]);
    for (const auto &source : sources) if (source) widen(*source);
    capnp::MallocMessageBuilder scratch;
    scratch.initRoot<capnp::AnyPointer>().initAsListOfAnyStruct(dataWords, pointers, sources.size());
    auto orphan = orphanage.newOrphanCopy(scratch.getRoot<capnp::AnyPointer>().asReader().getAs<capnp::List<T>>());
    auto list = orphan.get();
    for (size_t i = 0; i < sources.size(); ++i) {
        list.setWithCaveats(i, sources[i] ? *sources[i] : typename T::Reader());
        post(i, list[i]);
    }
    return orphan;
}

// Raw source element per saved element: the opened one it continues, or the remembered raw
// struct of a restored object (if it held unknown fields). Readers live as long as `owner`.
template<class T> std::vector<std::optional<typename T::Reader>> sourcesOf(
    const std::vector<Item> &items, typename capnp::List<T>::Reader old, const rx_document &doc,
    std::deque<capnp::FlatArrayMessageReader> &owner)
{
    std::vector<std::optional<typename T::Reader>> result;
    for (const auto &item : items) {
        const auto *raw = item.restored ? &doc.seen.at(item.id).raw : nullptr;
        if (item.original) result.push_back(old[*item.original]);
        else if (raw && raw->size()) result.push_back(owner.emplace_back(*raw).getRoot<T>());
        else result.push_back(std::nullopt);
    }
    return result;
}

void writeBBox(room::schema::Box::Builder b, const room::Box &box)
{
    b.setLlx(box.llx); b.setLly(box.lly); b.setUrx(box.urx); b.setUry(box.ury);
}

bool sameNet(const room::Net &a, const room::Net &b)
{
    if (a.name() != b.name() || a.sigType() != b.sigType() || a.id() != b.id() || a.terms().size() != b.terms().size()) return false;
    for (size_t i = 0; i < a.terms().size(); ++i) {
        const auto &x = a.terms()[i], &y = b.terms()[i];
        if (x.name() != y.name() || x.layerId() != y.layerId() || x.position().x != y.position().x || x.position().y != y.position().y) return false;
    }
    return true;
}

Words canonicalBlock(const room::Block &source)
{
    // bbox is stored raw and checked separately.
    capnp::MallocMessageBuilder message;
    auto root = message.initRoot<room::schema::Block>();
    auto shapes = root.initShapes(source.shapes().size());
    for (size_t i = 0; i < source.shapes().size(); ++i) room::writeShape(shapes[i], source.shapes()[i]);
    auto instances = root.initInstances(source.instances().size());
    for (size_t i = 0; i < source.instances().size(); ++i) room::writeInstance(instances[i], source.instances()[i]);
    auto nets = root.initNets(source.nets().size());
    for (size_t i = 0; i < source.nets().size(); ++i) room::writeNet(nets[i], source.nets()[i]);
    return capnp::canonicalize(root.asReader());
}

bool sameLayers(const std::vector<room::LayerSpec> &a, const std::vector<room::LayerSpec> &b)
{
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](const auto &x, const auto &y) {
        return x.layerNum == y.layerNum && x.dataType == y.dataType && x.name == y.name && x.purpose == y.purpose;
    });
}

bool sameBox(const room::Box &a, const room::Box &b)
{
    return a.llx == b.llx && a.lly == b.lly && a.urx == b.urx && a.ury == b.ury;
}

// Index of a view layer by name, appended like the converter's ensureLayer when missing.
uint32_t layerIndex(std::vector<room::LayerSpec> &layers, const room::LayerSpec &wanted)
{
    for (size_t i = 0; i < layers.size(); ++i) if (layers[i].name == wanted.name) return static_cast<uint32_t>(i);
    layers.emplace_back(static_cast<uint16_t>(layers.size()), 0, wanted.name, wanted.purpose);
    return static_cast<uint32_t>(layers.size() - 1);
}

// The two endpoints (DBU) of each wire, by ROOM wire id.
using WireEnds = std::vector<std::pair<uint64_t, std::array<room::Point, 2>>>;

WireEnds viewWires(const room::CellContent &view)
{
    WireEnds wires;
    for (const auto &s : view.block().shapes()) {
        const auto *path = s.path();
        if (!path || path->points.size() < 2 || path->layerId >= view.layers().size() ||
            view.layers()[path->layerId].purpose != room::LayerPurpose::Wire) continue;
        wires.push_back({s.id(), {path->points.front(), path->points.back()}});
    }
    return wires;
}

// Ids of the wires each net connects: a wire belongs to a net with a term at one of its endpoints.
std::vector<std::set<uint64_t>> wiresOf(const std::vector<room::Net> &nets, const WireEnds &wires)
{
    std::map<std::pair<int64_t, int64_t>, std::vector<uint64_t>> at;
    for (const auto &[id, ends] : wires) for (const auto &p : ends) at[{p.x, p.y}].push_back(id);
    std::vector<std::set<uint64_t>> result;
    for (const auto &net : nets) {
        auto &ids = result.emplace_back();
        for (const auto &t : net.terms())
            if (const auto it = at.find({t.position().x, t.position().y}); it != at.end()) ids.insert(it->second.begin(), it->second.end());
    }
    return result;
}

using Position = std::pair<int64_t, int64_t>;
Position at(const room::Term &t) { return {t.position().x, t.position().y}; }
std::set<Position> positions(const room::Net &net)
{
    std::set<Position> result;
    for (const auto &t : net.terms()) result.insert(at(t));
    return result;
}


// What defines a net's connectivity as Xschem sees it: its points and its label name (made-up
// names count as none, since Xschem renumbers them on every netlist run).
using NetGroup = std::pair<std::set<Position>, std::string>;
NetGroup netGroup(const room::Net &n) { return {positions(n), room::xschem::generatedNetName(n.name()) ? "" : n.name()}; }

// An instance pin as Xschem's netlister sees it: where it connects (DBU), the instance it belongs
// to (Xschem's order) and the net the netlister gives it (empty when it skips the pin).
struct NetPin { room::Point at; size_t instance = 0; std::string net; };

// One wire (DBU) and its lab.
struct WireRec { int64_t x1, y1, x2, y2; std::string label; };

// Xschem's touch rule: a point on the segment, ends included.
bool touches(const WireRec &w, const Position &p)
{
    const __int128 cross = static_cast<__int128>(w.x2 - w.x1) * (p.second - w.y1) - static_cast<__int128>(w.y2 - w.y1) * (p.first - w.x1);
    return cross == 0 && p.first >= std::min(w.x1, w.x2) && p.first <= std::max(w.x1, w.x2) &&
           p.second >= std::min(w.y1, w.y2) && p.second <= std::max(w.y1, w.y2);
}

// Calls hit(i, w) for each points[i] and one wire w it lies on, per line through the point (wires of
// one row or column that share a point are joined anyway). Same sweep as the converter's netlister.
template<class Hit> void forEachTouch(const std::vector<WireRec> &wires, const std::vector<Position> &points, Hit hit)
{
    struct Span { int64_t from, to; size_t wire; };
    using Ends = std::vector<std::pair<int64_t, size_t>>;
    std::map<int64_t, std::vector<Span>> rows, columns;
    std::map<int64_t, Ends> rowPoints, columnPoints;
    std::vector<size_t> diagonals;
    for (size_t i = 0; i < wires.size(); ++i) {
        const auto &w = wires[i];
        if (w.y1 == w.y2) rows[w.y1].push_back({std::min(w.x1, w.x2), std::max(w.x1, w.x2), i});
        else if (w.x1 == w.x2) columns[w.x1].push_back({std::min(w.y1, w.y2), std::max(w.y1, w.y2), i});
        else diagonals.push_back(i);
    }
    for (size_t i = 0; i < points.size(); ++i) {
        rowPoints[points[i].second].push_back({points[i].first, i});
        columnPoints[points[i].first].push_back({points[i].second, i});
    }
    auto sweep = [&](std::vector<Span> &spans, Ends &ends) {
        std::sort(spans.begin(), spans.end(), [](const Span &a, const Span &b) { return a.from < b.from; });
        std::sort(ends.begin(), ends.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        size_t next = 0;
        const Span *reach = nullptr; // the started span reaching furthest
        for (const auto &[position, point] : ends) {
            for (; next < spans.size() && spans[next].from <= position; ++next)
                if (!reach || spans[next].to > reach->to) reach = &spans[next];
            if (reach && reach->to >= position) hit(point, reach->wire);
        }
    };
    for (auto &[y, spans] : rows) sweep(spans, rowPoints[y]);
    for (auto &[x, spans] : columns) sweep(spans, columnPoints[x]);
    for (const size_t d : diagonals)
        for (size_t i = 0; i < points.size(); ++i)
            if (touches(wires[d], points[i])) hit(i, d);
}

// "(x, y)" in Xschem units, for messages.
std::string pointText(const Position &p, double dbu)
{
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::setprecision(12) << '(' << room::dbuToEditorUnits(p.first, dbu) << ", " << room::dbuToEditorUnits(p.second, dbu) << ')';
    return out.str();
}

// Xschem's connectivity as nets: wires sharing an endpoint or ending on another wire (T junction)
// are one group; `pins` on a wire join the group of the first such wire (groups without a label or
// with a made-up #name last); named pins of two or more instances meeting on no wire are a group of
// their own. Groups whose pins Xschem's netlister names alike are one group, as Xschem joins nets
// through pins of one name on one instance (doublepin.sym, two GND pins). A group is named by a
// wire's lab (pins touching without a wire: by their name), else a made-up #netK; groups of one
// label name are one net (netsByName). Refuses shorts Xschem also reports: a pin on a crossing of two labelled nets, two
// label names on pins touching without a wire or on groups the netlister names alike.
std::vector<room::Net> connectivity(const std::vector<WireRec> &wires, const std::vector<NetPin> &pins, double dbu)
{
    using room::xschem::generatedNetName;
    std::map<Position, Position> parent;
    std::function<Position(Position)> find = [&](Position p) {
        auto it = parent.try_emplace(p, p).first;
        while (it->second != p) { it->second = parent.at(it->second); p = it->second; it = parent.find(p); }
        return p;
    };
    auto unite = [&](Position a, Position b) { a = find(a); b = find(b); if (a != b) parent[a] = b; };
    std::vector<Position> ends;
    for (const auto &w : wires) {
        unite({w.x1, w.y1}, {w.x2, w.y2});
        ends.push_back({w.x1, w.y1}); ends.push_back({w.x2, w.y2});
    }
    forEachTouch(wires, ends, [&](size_t end, size_t w) { unite({wires[w].x1, wires[w].y1}, ends[end]); });
    std::map<Position, std::string> rootLabels;
    for (const auto &w : wires) if (!w.label.empty()) rootLabels[find({w.x1, w.y1})] = w.label;
    std::map<Position, std::pair<bool, size_t>> order;          // per wire group: (unlabelled, first wire)
    for (size_t i = 0; i < wires.size(); ++i) {
        const auto &w = wires[i];
        auto &rank = order.try_emplace(find({w.x1, w.y1}), true, i).first->second;
        rank.first = rank.first && (w.label.empty() || generatedNetName(w.label));
    }
    std::vector<Position> pinAt;
    for (const auto &pin : pins) pinAt.push_back({pin.at.x, pin.at.y});
    std::vector<std::optional<Position>> pinNet(pins.size());
    std::vector<bool> onWire(pins.size());
    forEachTouch(wires, pinAt, [&](size_t pin, size_t w) {
        onWire[pin] = true;
        const Position root = find({wires[w].x1, wires[w].y1});
        if (pinNet[pin] && *pinNet[pin] != root) {
            const auto label = [&](const Position &r) { const auto l = rootLabels.find(r); return l == rootLabels.end() ? std::string() : l->second; };
            const std::string a = label(*pinNet[pin]), b = label(root);
            if (!a.empty() && !b.empty() && a != b && !generatedNetName(a) && !generatedNetName(b))
                throw std::runtime_error("A device pin at " + pointText(pinAt[pin], dbu) + " lies where wires of nets " + std::min(a, b) + " and " +
                                         std::max(a, b) + " cross: a short Xschem also reports; move the pin or a wire");
        }
        if (!pinNet[pin] || order.at(root) < order.at(*pinNet[pin])) pinNet[pin] = root;
    });
    // Named pins on no wire, per point (in pin order): their instances and net names.
    struct Meeting { std::set<size_t> instances; std::set<std::string> names; };
    std::vector<Position> meetingOrder;
    std::map<Position, Meeting> meetings;
    for (size_t i = 0; i < pins.size(); ++i) {
        if (onWire[i] || pins[i].net.empty()) continue;
        auto [it, added] = meetings.try_emplace(pinAt[i]);
        if (added) meetingOrder.push_back(pinAt[i]);
        it->second.instances.insert(pins[i].instance);
        it->second.names.insert(pins[i].net);
    }
    meetingOrder.erase(std::remove_if(meetingOrder.begin(), meetingOrder.end(),
                                      [&](const Position &point) { return meetings.at(point).instances.size() < 2; }),
                       meetingOrder.end());
    for (const auto &point : meetingOrder) {
        const auto &m = meetings.at(point);
        if (m.names.size() > 1)
            throw std::runtime_error("Device pins at " + pointText(point, dbu) + " touch without a wire but are on nets " + *m.names.begin() +
                                     " and " + *std::next(m.names.begin()) + ": a short Xschem also reports; move a pin or a label");
        rootLabels[find(point)] = *m.names.begin();
    }
    // Groups whose pins the netlister names alike are one. The joined group keeps a label name over
    // a made-up one; two label names are a short.
    std::map<std::string, Position> named;                      // pin net name -> a group with it
    auto join = [&](const std::string &name, const Position &at) {
        if (name.empty()) return;
        const auto [first, added] = named.try_emplace(name, at);
        const Position a = find(at), b = find(first->second);
        if (added || a == b) return;
        const auto la = rootLabels.find(a), lb = rootLabels.find(b);
        if (la != rootLabels.end() && lb != rootLabels.end() && la->second != lb->second &&
            !generatedNetName(la->second) && !generatedNetName(lb->second))
            throw std::runtime_error("Xschem names pins at " + pointText(at, dbu) + " and " + pointText(first->second, dbu) + " " + name +
                                     ", but their wires are labelled " + std::min(la->second, lb->second) + " and " +
                                     std::max(la->second, lb->second) + ": a short Xschem also reports; rename a label");
        if (la != rootLabels.end() && (lb == rootLabels.end() || generatedNetName(lb->second))) rootLabels[b] = la->second;
        if (la != rootLabels.end()) rootLabels.erase(la);
        parent[a] = b;
    };
    for (size_t i = 0; i < pins.size(); ++i) if (pinNet[i]) join(pins[i].net, *pinNet[i]);
    for (const auto &point : meetingOrder) join(*meetings.at(point).names.begin(), point);
    // Each group is a part named by its label (else a made-up #netK); the shared rule joins parts
    // of one label name, as the converter's netlist does.
    std::map<Position, size_t> part;                            // group -> part, in order of first point
    std::vector<std::string> partName;
    std::vector<room::xschem::NamedPoint> points;
    int unnamed = 0;
    auto add = [&](const Position &p, const Position &group) {
        const Position root = find(group);
        const auto [it, added] = part.try_emplace(root, partName.size());
        if (added) {
            const auto label = rootLabels.find(root);
            partName.push_back(label != rootLabels.end() ? label->second : "#net" + std::to_string(++unnamed));
        }
        points.push_back({room::Point{p.first, p.second}, partName[it->second], it->second});
    };
    for (const auto &w : wires) { add({w.x1, w.y1}, {w.x1, w.y1}); add({w.x2, w.y2}, {w.x1, w.y1}); }
    for (size_t i = 0; i < pins.size(); ++i) if (pinNet[i]) add(pinAt[i], *pinNet[i]);
    for (const auto &point : meetingOrder) add(point, point);
    return room::xschem::netsByName(points);
}

// Xschem's wires as nets (connectivity() above), with each net's wire ids. The records become
// ROOM paths the way the converter makes them.
struct WireNets {
    std::vector<room::Net> nets;
    std::vector<std::set<uint64_t>> wires;
    WireEnds ends;
};
WireNets wireNets(const std::vector<Record> &records, const std::vector<uint64_t> &ids, double dbu,
                  const std::vector<NetPin> &pins)
{
    room::Cell cell("nets");
    room::CellContent content(room::ViewType::Schematic);
    content.setDbuPerEditorUnit(dbu);
    std::vector<std::string> text, warnings;
    for (const auto &r : records) text.push_back(room::xschem::formatRecord(normalized(r)));
    room::xschem::importRecords(text, cell, content, warnings);
    if (!warnings.empty()) throw std::runtime_error("Wires cannot be represented in ROOM: " + warnings.front());
    auto &shapes = content.block().shapes();
    if (shapes.size() != records.size()) throw std::runtime_error("Wire conversion did not give one ROOM path per wire");
    std::vector<WireRec> wires;
    for (size_t k = 0; k < shapes.size(); ++k) {
        shapes[k].setId(ids[k]);
        const auto *path = shapes[k].path();
        if (!path || path->points.size() != 2) throw std::runtime_error("Wire conversion did not give a two-point ROOM path");
        std::string label;
        for (const auto &prop : shapes[k].properties()) if (prop.name == "lab") label = prop.value;
        wires.push_back({path->points[0].x, path->points[0].y, path->points[1].x, path->points[1].y, label});
    }
    auto nets = connectivity(wires, pins, dbu);
    auto ends = viewWires(content);
    auto byWire = wiresOf(nets, ends);
    return {std::move(nets), std::move(byWire), std::move(ends)};
}

// An earlier net a new net may continue: one of the opened view (index), or one deleted earlier
// in the session, which only its wires bring back (undo restores them with their ids).
struct NetCandidate {
    const room::Net *net;
    std::set<uint64_t> wires;               // wires with both ends on its terms
    std::optional<size_t> index;
    std::vector<room::Term> offWire;        // terms on no wire: connections other tools made
};

struct NetRebuild { std::vector<room::Net> nets; std::vector<Item> items; };

// Nets after a wire edit; each new net keeps the id, type, name and fields of the net it continues.
// 1. An opened net no changed wire group touches, or whose terms all sit on other nets' wires, stays.
//    Pins touching without a wire count as a group of their own.
// 2. Each earlier net goes to the new net sharing the most terminals (instance pins, other tools'
//    connections), then wires, then points, then its name. Points alone never count.
// 3. A new net continues the earlier nets it got that share wires with it or have none, else all it
//    got (redrawn over the same terminals). Its type comes from those nets and from nets whose wires
//    it holds in place, still ending on their old points (a split part); a wire moved or cut and
//    pasted onto another net carries no type there. Joins keep the typed net; two types refuse.
// 4. Terms on no wire move with their net (a point in two nets refuses); a net nobody continues
//    keeps only those. Unlabelled nets keep the old name unless a wire label or a label on pins
//    touching without a wire carried it; a made-up name new to its net that another saved net has
//    becomes a free #netK.
// 5. A net that continues an opened net keeps its position in the list; new nets go last.
NetRebuild rebuildNets(const std::vector<room::Net> &opened, const WireEnds &oldWires, const WireNets &before, WireNets after,
                       std::vector<NetCandidate> earlier, const std::set<Position> &pins,
                       const std::map<uint64_t, std::string> &labels, uint64_t &highest)
{
    std::set<NetGroup> groupsBefore, groupsAfter;
    for (const auto &n : before.nets) groupsBefore.insert(netGroup(n));
    for (const auto &n : after.nets) groupsAfter.insert(netGroup(n));
    std::set<Position> changed, kept, rebuilt;
    for (const auto &g : groupsBefore) if (!groupsAfter.count(g)) changed.insert(g.first.begin(), g.first.end());
    for (const auto &g : groupsAfter) if (!groupsBefore.count(g)) changed.insert(g.first.begin(), g.first.end());
    std::map<Position, std::vector<uint64_t>> wiresAt;
    for (const auto &[id, ends] : oldWires) for (const auto &p : ends) wiresAt[{p.x, p.y}].push_back(id);
    std::set<Position> onWire, pinsOnly; // saved points of Xschem's nets: wire ends and pins; points of pins on no wire
    std::set<std::pair<Position, std::string>> pinLabels; // label names of pins on no wire, as Xschem named them before
    for (size_t k = 0; k < before.nets.size(); ++k) for (const auto &t : before.nets[k].terms()) {
        onWire.insert(at(t));
        if (before.wires[k].empty()) pinsOnly.insert(at(t));
        if (before.wires[k].empty() && !room::xschem::generatedNetName(before.nets[k].name())) pinLabels.insert({at(t), before.nets[k].name()});
    }
    auto terminal = [&](const Position &p) { return pins.count(p) || !onWire.count(p); };
    auto rename = [](room::Net &net, const std::string &name) {
        const auto old = net.name();
        net.setName(name);
        for (auto &t : net.terms()) if (t.name() == old) t = room::Term(name, t.layerId(), t.position());
    };

    NetRebuild out;
    std::set<size_t> madeUp; // saved nets whose made-up name is new to them: renamed if taken
    auto add = [&](room::Net net, Op op, std::optional<size_t> index, bool restored = false) {
        out.items.push_back({0, op, net.id(), index, restored}); out.nets.push_back(std::move(net));
    };
    for (size_t j = 0; j < opened.size(); ++j) {
        const auto points = positions(opened[j]);
        NetCandidate c{&opened[j], {}, j};
        std::map<uint64_t, int> endsOn;
        for (const auto &p : points) if (const auto w = wiresAt.find(p); w != wiresAt.end())
            for (const auto id : w->second) if (++endsOn[id] == 2) c.wires.insert(id);
        for (const auto &t : opened[j].terms()) if (!onWire.count(at(t))) c.offWire.push_back(t);
        const bool ofPins = std::any_of(points.begin(), points.end(), [&](const auto &p) { return pinsOnly.count(p) > 0; });
        if ((!c.wires.empty() || !c.offWire.empty() || ofPins) && std::any_of(points.begin(), points.end(), [&](const auto &p) { return changed.count(p); }))
            { rebuilt.insert(points.begin(), points.end()); earlier.push_back(std::move(c)); }
        else { add(opened[j], Op::Keep, j); kept.insert(points.begin(), points.end()); }
    }
    // What each earlier net shares with each new net. Unchanged groups of kept nets take no part,
    // also with points the kept net lacks (a pin a converted file has no term for).
    std::vector<bool> fresh(after.nets.size());
    std::map<Position, size_t> netAt;
    std::map<uint64_t, size_t> netOfWire;
    for (size_t k = 0; k < after.nets.size(); ++k) {
        const auto g = netGroup(after.nets[k]);
        const bool inKept = std::any_of(g.first.begin(), g.first.end(), [&](const Position &p) { return kept.count(p) > 0; }) &&
                            std::none_of(g.first.begin(), g.first.end(), [&](const Position &p) { return rebuilt.count(p) > 0; });
        if (!(fresh[k] = !groupsBefore.count(g) || !inKept)) continue;
        for (const auto &p : g.first) netAt[p] = k;
        for (const auto id : after.wires[k]) netOfWire[id] = k;
    }
    struct Score {
        size_t terminals = 0, wires = 0, points = 0; bool sameName = false;
        bool operator<(const Score &o) const { return std::tie(terminals, wires, points, sameName) < std::tie(o.terminals, o.wires, o.points, o.sameName); }
    };
    std::map<std::pair<size_t, size_t>, Score> shared;      // (earlier, new) -> what they share
    const std::map<uint64_t, std::array<room::Point, 2>> endsAfter(after.ends.begin(), after.ends.end());
    std::vector<std::set<size_t>> holders(after.nets.size()); // per new net: earlier nets whose wires it holds in place
    for (size_t j = 0; j < earlier.size(); ++j) {
        const auto points = positions(*earlier[j].net);
        if (earlier[j].index) for (const auto &p : points) if (const auto k = netAt.find(p); k != netAt.end()) {
            auto &s = shared[{j, k->second}];
            s.terminals += terminal(p); ++s.points;
        }
        for (const auto id : earlier[j].wires) if (const auto k = netOfWire.find(id); k != netOfWire.end()) {
            ++shared[{j, k->second}].wires;
            const auto &ends = endsAfter.at(id);
            if (std::any_of(ends.begin(), ends.end(), [&](const room::Point &e) { return points.count({e.x, e.y}); })) holders[k->second].insert(j);
        }
    }
    std::map<size_t, size_t> successor;                     // earlier net -> its best new net
    std::vector<std::vector<size_t>> owners(after.nets.size());
    for (auto &[pair, s] : shared) {
        const auto [j, k] = pair;
        s.sameName = after.nets[k].name() == earlier[j].net->name();
        if ((s.terminals || s.wires) && (!successor.count(j) || shared[{j, successor[j]}] < s)) successor[j] = k;
    }
    for (const auto [j, k] : successor) owners[k].push_back(j);

    std::vector<bool> continued(earlier.size());
    // Another tool's connection a new wire reaches belongs to that wire's net only.
    auto claim = [&](const room::Term &t, size_t k, const room::Net &net) {
        if (const auto o = netAt.find(at(t)); o != netAt.end() && o->second != k)
            throw std::runtime_error("Wires would put point (" + std::to_string(t.position().x) + ", " + std::to_string(t.position().y) +
                                     ") into two nets: " + after.nets[o->second].name() + " and " + net.name() +
                                     "; another tool connects them there without a wire, so join them with a wire");
    };
    for (size_t k = 0; k < after.nets.size(); ++k) if (fresh[k]) {
        auto &net = after.nets[k];
        auto score = [&](size_t j) { return shared[{j, k}]; };
        std::vector<size_t> joined;
        for (const auto j : owners[k]) if (score(j).wires || earlier[j].wires.empty()) joined.push_back(j);
        if (joined.empty()) joined = owners[k];
        std::map<room::SigType, std::string> types;
        auto addType = [&](size_t j) { if (earlier[j].net->sigType() != room::SigType::Signal) types.emplace(earlier[j].net->sigType(), earlier[j].net->name()); };
        for (const auto j : joined) addType(j);
        for (const auto j : holders[k]) addType(j);
        if (types.size() > 1) {
            std::string names;
            for (const auto &[type, name] : types) names += (names.empty() ? "" : " and ") + name + " (" + room::sigTypeToString(type) + ")";
            throw std::runtime_error("Wires join nets of different signal types: " + names +
                                     "; Xschem cannot change signal types, so connect them in a tool that can");
        }
        if (!types.empty()) net.setSigType(types.begin()->first);
        std::optional<size_t> from; // the typed net, else the one sharing the most
        auto rank = [&](size_t j) { return std::make_tuple(earlier[j].net->sigType() == net.sigType(), score(j)); };
        for (const auto j : joined) { if (!from || rank(j) > rank(*from)) from = j; continued[j] = true; }
        const auto *c = from ? &earlier[*from] : nullptr;
        net.setId(c ? c->net->id() : ++highest);
        const bool named = c && (std::any_of(c->wires.begin(), c->wires.end(), [&](uint64_t id) {
            const auto l = labels.find(id); return l != labels.end() && l->second == c->net->name(); }) ||
            std::any_of(c->net->terms().begin(), c->net->terms().end(), [&](const room::Term &t) { return pinLabels.count({at(t), c->net->name()}) > 0; }));
        if (c && room::xschem::generatedNetName(net.name()) && !named) rename(net, c->net->name());
        auto points = positions(net);
        for (const auto j : joined) for (const auto &t : earlier[j].offWire) if (points.insert(at(t)).second) {
            claim(t, k, net); net.terms().push_back(t);
        }
        if (room::xschem::generatedNetName(net.name()) && !(c && net.name() == c->net->name())) madeUp.insert(out.nets.size());
        add(net, Op::Update, c ? c->index : std::nullopt, c && !c->index);
    }
    for (size_t j = 0; j < earlier.size(); ++j) if (!continued[j] && earlier[j].index && !earlier[j].offWire.empty()) {
        auto net = *earlier[j].net;
        net.terms() = earlier[j].offWire;
        for (const auto &t : net.terms()) claim(t, after.nets.size(), net);
        add(net, Op::Update, earlier[j].index);
    }
    // Names stay unique: a net whose new made-up name is taken gets the next free #netK.
    std::set<std::string> names;
    for (size_t k = 0; k < out.nets.size(); ++k) if (!madeUp.count(k)) names.insert(out.nets[k].name());
    size_t next = 0;
    for (const auto k : madeUp) if (!names.insert(out.nets[k].name()).second) {
        std::string name;
        do name = "#net" + std::to_string(++next); while (names.count(name));
        names.insert(name); rename(out.nets[k], name);
    }
    // A net continuing an opened one takes its place; new nets follow in the order made.
    std::vector<size_t> order(out.nets.size());
    for (size_t k = 0; k < order.size(); ++k) order[k] = k;
    const auto slot = [&](size_t k) { return out.items[k].original.value_or(opened.size()); };
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return slot(a) < slot(b); });
    NetRebuild sorted;
    for (const auto k : order) { sorted.nets.push_back(std::move(out.nets[k])); sorted.items.push_back(out.items[k]); }
    return sorted;
}

// Diff the staged snapshot against the opened view by id and build the saved block.
Plan plan(rx_document &doc)
{
    auto &cell = doc.db.lib().cells()[doc.ci];
    const auto &view = cell.contents()[doc.vi];
    const auto &old = view.block();
    const double dbu = room::effectiveDbuPerEditorUnit(view);
    const bool withSymbols = hasProperty(view.properties(), room::xschem::kPropXschemSymbols);
    const bool compact = decode(doc.bytes, [&](auto root) { return !rawBlockSelected(schematicOf(root, doc)); });
    if (headers(doc.staged) != headers(doc.baseline))
        throw std::runtime_error("Schematic properties (version header and G/K/V/S/E/F sections) cannot be saved yet");
    std::map<uint64_t, size_t> baseline;
    for (size_t i = 0; i < doc.baseline.size(); ++i) if (hasObjectId(doc.baseline[i].kind)) baseline[doc.baseline[i].id] = i;

    Plan p; p.highest = doc.highest; p.stagedIds.assign(doc.staged.size(), 0);
    std::set<uint64_t> used;
    std::vector<Item> shapes, instances;
    for (size_t i = 0; i < doc.staged.size(); ++i) {
        const auto &r = doc.staged[i];
        if (isHeader(r.kind)) {
            if (r.id) throw std::runtime_error("Header records have no ROOM id");
            continue;
        }
        uint64_t id = r.id;
        if (id & RX_LOCAL_ID) {
            const auto mapped = doc.local.find(id);
            if (mapped != doc.local.end()) id = mapped->second;
            else {
                if (p.newLocal.count(id)) throw std::runtime_error("Duplicate editor object id (copied objects need new ids): " + describe(r));
                p.newLocal[r.id] = id = ++p.highest;
            }
        } else if (!id) id = ++p.highest;
        else if (!doc.seen.count(id)) throw std::runtime_error("Unknown ROOM object id " + std::to_string(id) + ": " + describe(r));
        const auto memory = doc.seen.find(id);
        if (memory != doc.seen.end() && memory->second.kind != r.kind)
            throw std::runtime_error("ROOM object id " + std::to_string(id) + " changes kind: " + describe(r));
        if (!used.insert(id).second)
            throw std::runtime_error("Duplicate ROOM object id " + std::to_string(id) + " (copied objects need new ids): " + describe(r));
        p.stagedIds[i] = id;
        Item item{i, Op::Insert, id, std::nullopt};
        if (const auto b = baseline.find(id); b != baseline.end()) {
            const auto ref = room::findObjectById(old, id);
            if (!ref || (ref->kind == room::ObjectKind::Instance) != (r.kind == 'C'))
                throw std::runtime_error("ROOM id does not match the opened object: " + describe(r));
            item.original = ref->index;
            item.op = sameContent(r, doc.baseline[b->second]) ? Op::Keep : Op::Update;
        } else if (memory != doc.seen.end()) {
            item.op = Op::Update; item.restored = true;
        }
        (r.kind == 'C' ? instances : shapes).push_back(item);
    }
    p.shapes = arrange(shapes, doc.staged);
    p.instances = arrange(instances, doc.staged);

    // Nets follow the xschem_to_room rule and change only when Xschem's wires, the pins on them or
    // the pins touching without a wire (points or label name) changed.
    std::vector<Record> wiresBefore, wiresAfter;
    std::vector<uint64_t> wireIdsBefore, wireIdsAfter;
    for (const auto &r : doc.baseline) if (r.kind == 'N') { wiresBefore.push_back(r); wireIdsBefore.push_back(r.id); }
    for (size_t i = 0; i < doc.staged.size(); ++i) if (doc.staged[i].kind == 'N') {
        wiresAfter.push_back(doc.staged[i]); wireIdsAfter.push_back(p.stagedIds[i]);
    }
    // Like with like: Xschem's pins as loaded (or last saved) against Xschem's pins now. A saved term
    // that is neither a wire end nor such a pin was made by another tool; it rides with its net.
    // Loaded pins count only where the file stores a net, with the name Xschem gave them on load:
    // pins touching without a wire that the file lacks (an older converted file) are then added,
    // and a stored name changes only when Xschem's label name there changes.
    if (!doc.loadedPins) throw std::runtime_error("Xschem did not report its pins as loaded (rx_set_loaded_pins); reload the document");
    std::set<Position> stored;
    for (const auto &net : old.nets()) for (const auto &t : net.terms()) stored.insert(at(t));
    auto toPins = [&](const std::vector<Pin> &sent, bool loaded) {
        std::vector<NetPin> result;
        for (const auto &pin : sent) {
            const room::Point p{room::editorUnitsToDbu(pin.x, dbu), room::editorUnitsToDbu(pin.y, dbu)};
            result.push_back({p, pin.instance, !loaded || stored.count({p.x, p.y}) ? pin.net : std::string()});
        }
        return result;
    };
    const auto loadedPins = toPins(*doc.loadedPins, true), stagedPins = toPins(doc.pins, false);
    std::set<Position> pins;
    for (const auto &p : stagedPins) pins.insert({p.at.x, p.at.y});
    auto before = wireNets(wiresBefore, wireIdsBefore, dbu, loadedPins);
    auto after = wireNets(wiresAfter, wireIdsAfter, dbu, stagedPins);
    auto groups = [](const WireNets &w) {
        std::multiset<NetGroup> result;
        for (const auto &n : w.nets) result.insert(netGroup(n));
        return result;
    };
    std::vector<room::Net> nets;
    p.netsRebuilt = wiresBefore.size() != wiresAfter.size() ||
        !std::equal(wiresBefore.begin(), wiresBefore.end(), wiresAfter.begin(), sameContent) || groups(before) != groups(after);
    if (p.netsRebuilt) {
        // Labels of the opened wires and of wires deleted earlier in the session.
        std::map<uint64_t, std::string> labels;
        for (const auto &[id, memory] : doc.seen) if (memory.shape)
            for (const auto &prop : memory.shape->properties()) if (prop.name == "lab" || prop.name == "label") labels[id] = prop.value;
        std::set<uint64_t> current;
        for (const auto &net : old.nets()) current.insert(net.id());
        std::vector<NetCandidate> deleted;
        for (const auto &[id, memory] : doc.seen)
            if (memory.net && !current.count(id) && !memory.wires.empty()) deleted.push_back({&*memory.net, memory.wires, std::nullopt});
        auto rebuilt = rebuildNets(old.nets(), viewWires(view), before, std::move(after), std::move(deleted), pins, labels, p.highest);
        nets = std::move(rebuilt.nets); p.nets = std::move(rebuilt.items);
    } else {
        nets = old.nets();
        for (size_t j = 0; j < nets.size(); ++j) p.nets.push_back({0, Op::Keep, nets[j].id(), j});
    }

    auto converted = [&](const Item &item) {
        const auto &r = doc.staged[item.staged];
        if (item.restored) {
            const auto &memory = doc.seen.at(item.id);
            // Undo of the saved object restores its exact representation, including endpoint
            // direction and metadata Xschem does not display, rather than reconverting it.
            if (sameContent(r, memory.record))
                return Fresh{memory.shape, memory.instance,
                             memory.shape ? view.layers().at(layerOf(*memory.shape)) : room::LayerSpec{}};
        }
        auto now = convert(r, dbu, withSymbols);
        auto &props = now.instance ? now.instance->properties() : now.shape->properties();
        // Source wires already retain their order separately. Canonical lab attributes need
        // no native override; dropping a prior override lets disk undo restore their properties.
        bool needsNative = true;
        if (r.kind == 'N' && (item.original || item.restored) &&
            hasProperty(doc.seen.at(item.id).shape->properties(), "editor.xschem.wireIndex")) {
            const auto label = std::find_if(props.begin(), props.end(), [](const auto &p) { return p.name == "lab"; });
            needsNative = r.attributes != (label == props.end() ? "" : "lab=" + label->value);
        }
        if (needsNative) for (const auto &n : nativeGroup(r)) put(props, n.name, n.value);
        if (item.original || item.restored) {
            // The object as last saved: Xschem-derived keys follow the edit, all others stay.
            const auto &memory = doc.seen.at(item.id);
            const auto before = convert(memory.record, dbu, withSymbols);
            const auto &current = now.instance ? memory.instance->properties() : memory.shape->properties();
            const auto &derived = before.instance ? before.instance->properties() : before.shape->properties();
            const bool symbolChanged = now.instance && r.text != memory.record.text;
            props = merged(current, derived, props, symbolChanged);
            if (now.instance && (hasProperty(current, "editor.xschem.symbol") ||
                                 (symbolChanged && std::filesystem::path(r.text).extension() == ".sym")))
                put(props, "editor.xschem.symbol", r.text);
        } else if (now.instance && std::filesystem::path(r.text).extension() == ".sym") {
            // New and pasted external references need provenance; value edits keep existing properties.
            put(props, "editor.xschem.symbol", r.text);
        }
        return now;
    };
    // Rebuild until every object reopens exactly as staged: an unchanged object whose export
    // depends on its neighbours (converter label propagation) gets exact metadata.
    for (;;) {
        p.shapesChanged = !unchangedList(p.shapes, old.shapes().size());
        p.instancesChanged = !unchangedList(p.instances, old.instances().size());
        room::Block block;
        p.layers = view.layers();
        for (const auto &item : p.shapes) {
            if (item.op == Op::Keep) { block.shapes().push_back(old.shapes()[*item.original]); continue; }
            auto now = converted(item);
            block.shapes().push_back(withLayer(*now.shape, layerIndex(p.layers, now.layer)));
            block.shapes().back().setId(item.id);
        }
        for (const auto &item : p.instances) {
            if (item.op == Op::Keep) { block.instances().push_back(old.instances()[*item.original]); continue; }
            block.instances().push_back(*converted(item).instance);
            block.instances().back().setId(item.id);
        }
        // An unchanged box whose position or native fields change is written again.
        if (const auto moved = placeBoxes(p.shapes, doc.staged, block); !moved.empty()) {
            for (auto &item : p.shapes) if (moved.count(item.id)) item.op = Op::Update;
            continue;
        }
        block.nets() = nets;
        p.block = std::move(block);
        room::CellContent content = view;
        content.block() = p.block; content.layers() = p.layers;
        const auto differ = compareExport(room::xschem::collectRecords(cell, content), doc.staged, p.stagedIds);
        if (differ.empty()) break;
        for (const auto id : differ) {
            auto *item = [&]() -> Item * {
                for (auto *list : {&p.shapes, &p.instances}) for (auto &i : *list) if (i.id == id) return &i;
                return nullptr;
            }();
            if (!item || item->op != Op::Keep)
                throw std::runtime_error("Object would reopen differently in Xschem: " + (item ? describe(doc.staged[item->staged]) : std::to_string(id)));
            item->op = Op::Update;
            p.frozen.insert(id);
        }
    }
    // The compact encoding regroups shapes by geometry, losing Xschem's object order, so a
    // compact view whose shapes change is stored in block form.
    p.toBlock = compact && p.shapesChanged;
    const auto extent = room::Block::computeBBox(p.block);
    if (!sameBox(extent, room::Block::computeBBox(old))) p.bbox = extent;
    if (doc.db.fileView() == room::ViewType::Schematic) {
        // The index of the library as it is and, with the saved block swapped in, as it will be.
        p.index = Plan::Index{room::LibIndex::build(doc.db.lib(), room::ViewType::Schematic), {}};
        struct Swapped {
            room::Block &a, &b;
            Swapped(room::Block &x, room::Block &y) : a(x), b(y) { std::swap(a, b); }
            ~Swapped() { std::swap(a, b); }
        } swapped(cell.contents()[doc.vi].block(), p.block);
        p.index->after = room::LibIndex::build(doc.db.lib(), room::ViewType::Schematic);
    }
    return p;
}

// Write the library index fields the save changes, in place: the stored index keeps every value
// the edit does not change (even a stale one) and fields from newer schemas.
void writeIndex(room::schema::LibIndex::Builder b, const Plan::Index &index)
{
    const auto &[before, after] = index;
    if (before.placementCount != after.placementCount) b.setPlacementCount(after.placementCount);
    if (before.topCells != after.topCells) {
        auto top = b.initTopCells(after.topCells.size());
        for (size_t i = 0; i < top.size(); ++i) top.set(i, after.topCells[i]);
    }
    auto entries = b.getEntries();
    for (size_t e = 0; e < entries.size(); ++e) {
        const std::string name = entries[e].getName().cStr();
        if (!after.cellBboxes.count(name)) continue; // not a cell of this library
        auto entry = entries[e];
        const auto &box = after.cellBboxes.at(name);
        if (!sameBox(before.cellBboxes.at(name), box)) writeBBox(entry.getBbox(), box);
        const auto &refs = after.childRefs.at(name);
        if (before.childRefs.at(name) != refs) {
            auto list = entry.initChildRefs(refs.size());
            for (size_t i = 0; i < list.size(); ++i) list.set(i, refs[i]);
        }
        const auto count = after.referenceCount.at(name);
        if (before.referenceCount.at(name) != count) entry.setRefCount(static_cast<uint32_t>(count));
    }
}

// Copy the original message and write the plan into the selected view only.
void patch(capnp::MallocMessageBuilder &patched, room::schema::Database::Reader root, const rx_document &doc, const Plan &p)
{
    patched.setRoot(root);
    auto view = schematicOf(patched.getRoot<room::schema::Database>(), doc);
    const auto old = schematicOf(root, doc);
    const auto &model = doc.db.lib().cells()[doc.ci].contents()[doc.vi].block();
    auto orphanage = capnp::Orphanage::getForMessageContaining(view);
    const auto oldLayers = old.getLayers();
    if (p.layers.size() != oldLayers.size()) {
        std::vector<std::optional<room::schema::LayerSpec::Reader>> sources;
        for (size_t i = 0; i < p.layers.size(); ++i) sources.push_back(i < oldLayers.size() ? std::optional(oldLayers[i]) : std::nullopt);
        view.adoptLayers(rebuilt<room::schema::LayerSpec>(orphanage, oldLayers, sources, [&](size_t i, auto b) {
            if (!sources[i]) room::writeLayerSpec(b, p.layers[i]);
        }));
    }
    const bool compactIn = !rawBlockSelected(old);
    const bool inBlock = !compactIn || p.toBlock;
    if (p.toBlock) {
        if (unknownContent(capnp::AnyStruct::Reader(old.getCompact()), capnp::Schema::from<room::schema::CompactBlock>()))
            throw std::runtime_error("This edit would drop ROOM fields written by a newer tool (CompactBlock)");
        for (auto layer : old.getCompact().getLayerShapes())
            if (unknownAnywhere(capnp::DynamicStruct::Reader(layer))) throw std::runtime_error("This edit would drop ROOM fields written by a newer tool (CompactLayerShapes)");
    }
    std::deque<capnp::FlatArrayMessageReader> remembered;
    auto block = view.getBlock();
    if (inBlock && p.shapesChanged) {
        // Compact shapes have no raw structs to keep; block shapes keep theirs.
        const auto oldShapes = old.getBlock().getShapes();
        auto sources = compactIn
            ? std::vector<std::optional<room::schema::Shape::Reader>>(p.shapes.size())
            : sourcesOf<room::schema::Shape>(p.shapes, oldShapes, doc, remembered);
        block.adoptShapes(rebuilt<room::schema::Shape>(orphanage, oldShapes, sources, [&](size_t k, auto b) {
            if (sources[k] && p.shapes[k].op == Op::Keep) { b.setId(p.shapes[k].id); return; }
            if (sources[k]) requireKnownBelow(*sources[k]);
            room::writeShape(b, p.block.shapes()[k]);
        }));
    } else if (inBlock) {
        auto list = block.getShapes();
        for (size_t k = 0; k < p.shapes.size(); ++k) list[k].setId(p.shapes[k].id);
    } else {
        std::vector<uint64_t> ids;
        for (const auto &shape : p.block.shapes()) ids.push_back(shape.id());
        room::setCompactShapeIds(view.getCompact(), ids);
    }

    const auto oldInstances = compactIn ? old.getCompact().getInstances() : old.getBlock().getInstances();
    if (p.instancesChanged || p.toBlock) {
        const auto sources = sourcesOf<room::schema::Instance>(p.instances, oldInstances, doc, remembered);
        auto list = rebuilt<room::schema::Instance>(orphanage, oldInstances, sources, [&](size_t k, auto b) {
            const auto &item = p.instances[k];
            if (item.op == Op::Keep) { b.setId(item.id); return; }
            if (sources[k]) requireKnownBelow(*sources[k]);
            room::writeInstance(b, p.block.instances()[k]);
        });
        if (inBlock) block.adoptInstances(kj::mv(list)); else view.getCompact().adoptInstances(kj::mv(list));
    } else {
        auto list = inBlock ? block.getInstances() : view.getCompact().getInstances();
        for (size_t k = 0; k < p.instances.size(); ++k) list[k].setId(p.instances[k].id);
    }

    const auto oldNets = compactIn ? old.getCompact().getNets() : old.getBlock().getNets();
    if (p.netsRebuilt || p.toBlock) {
        const auto sources = sourcesOf<room::schema::Net>(p.nets, oldNets, doc, remembered);
        auto list = rebuilt<room::schema::Net>(orphanage, oldNets, sources, [&](size_t k, auto b) {
            const auto &net = p.block.nets()[k];
            const auto &original = p.nets[k].original;
            if (original && sameNet(net, model.nets()[*original])) { b.setId(net.id()); return; }
            if (sources[k]) requireKnownBelow(*sources[k]);
            room::writeNet(b, net);
        });
        if (inBlock) block.adoptNets(kj::mv(list)); else view.getCompact().adoptNets(kj::mv(list));
    } else {
        auto list = inBlock ? block.getNets() : view.getCompact().getNets();
        for (size_t k = 0; k < p.block.nets().size(); ++k) list[k].setId(p.block.nets()[k].id());
    }
    if (p.toBlock) view.disownCompact();
    if (block.getHighestId() != p.highest) block.setHighestId(p.highest);
    if (p.bbox) {
        writeBBox(block.getBbox(), *p.bbox);
        if (!inBlock) writeBBox(view.getCompact().getBbox(), *p.bbox);
    }
    if (p.index) writeIndex(patched.getRoot<room::schema::Database>().getLib().getIndex(), *p.index);
}

template<class T> void requireTails(typename capnp::List<T>::Reader saved,
                                    const std::vector<std::optional<typename T::Reader>> &sources, const char *what)
{
    if (saved.size() != sources.size()) throw std::runtime_error(std::string("Saved ROOM ") + what + " count differs from the plan");
    for (size_t k = 0; k < sources.size(); ++k)
        if (sources[k] && !same(tail<T>(saved[k]), tail<T>(*sources[k])))
            throw std::runtime_error(std::string("Fields unknown to this tool changed on a surviving or restored ROOM ") + what);
}

// Inside the writer lock: the temporary file must be exactly the plan, reopen as staged,
// and leave everything else, including fields this tool does not know, unchanged.
void validateSaved(const rx_document &doc, const Plan &p, const std::vector<unsigned char> &bytes, const room::Database &check,
                   const std::vector<Record> &exported)
{
    const auto &cell = check.lib().cells().at(doc.ci);
    const auto &view = cell.contents().at(doc.vi);
    preflight(check.lib(), view);
    if (!same(canonicalBlock(view.block()), canonicalBlock(p.block)) || !sameLayers(view.layers(), p.layers))
        throw std::runtime_error("Saved ROOM objects differ from the planned save");
    if (!compareExport(exported, doc.staged, p.stagedIds).empty())
        throw std::runtime_error("Saved ROOM file would reopen differently in Xschem");
    decode(doc.bytes, [&](auto original) {
        return decode(bytes, [&](auto saved) {
            capnp::MallocMessageBuilder masked; masked.setRoot(saved);
            auto m = schematicOf(masked.getRoot<room::schema::Database>(), doc);
            const auto o = schematicOf(original, doc);
            if (o.hasLayers()) m.setLayers(o.getLayers()); else m.disownLayers();
            if (o.hasBlock()) m.setBlock(o.getBlock()); else m.disownBlock();
            if (o.hasCompact()) m.setCompact(o.getCompact()); else m.disownCompact();
            // Outside the view, the file must be the original plus the planned library index.
            capnp::MallocMessageBuilder expected; expected.setRoot(original);
            if (p.index) writeIndex(expected.getRoot<room::schema::Database>().getLib().getIndex(), *p.index);
            if (!same(capnp::canonicalize(expected.getRoot<room::schema::Database>().asReader()), capnp::canonicalize(masked.getRoot<room::schema::Database>().asReader())))
                throw std::runtime_error("ROOM data outside the edited schematic objects and the library index changed");
            const auto s = schematicOf(saved, doc);
            if (!same(tail<room::schema::Block>(s.getBlock()), tail<room::schema::Block>(o.getBlock())) ||
                !same(tail<room::schema::CompactBlock>(s.getCompact()), tail<room::schema::CompactBlock>(o.getCompact())))
                throw std::runtime_error("Fields unknown to this tool changed on the schematic block");
            const auto oldLayers = o.getLayers(), newLayers = s.getLayers();
            for (size_t i = 0; i < oldLayers.size(); ++i)
                if (i >= newLayers.size() || !same(capnp::canonicalize(oldLayers[i]), capnp::canonicalize(newLayers[i])))
                    throw std::runtime_error("Existing schematic layers changed");
            const bool compactIn = !rawBlockSelected(o), inBlock = !compactIn || p.toBlock;
            std::deque<capnp::FlatArrayMessageReader> remembered;
            if (!compactIn) requireTails<room::schema::Shape>(s.getBlock().getShapes(),
                sourcesOf<room::schema::Shape>(p.shapes, o.getBlock().getShapes(), doc, remembered), "shape");
            requireTails<room::schema::Instance>(inBlock ? s.getBlock().getInstances() : s.getCompact().getInstances(),
                sourcesOf<room::schema::Instance>(p.instances, compactIn ? o.getCompact().getInstances() : o.getBlock().getInstances(), doc, remembered), "instance");
            requireTails<room::schema::Net>(inBlock ? s.getBlock().getNets() : s.getCompact().getNets(),
                sourcesOf<room::schema::Net>(p.nets, compactIn ? o.getCompact().getNets() : o.getBlock().getNets(), doc, remembered), "net");
            return 0;
        });
    });
}

// The session memory of every object and net of the selected view of `db` (parsed from `bytes`,
// exported to Xschem as `baseline`), as just read or saved.
std::map<uint64_t, Remembered> memoryOf(const rx_document &doc, const room::Database &db, const std::vector<unsigned char> &bytes,
                                        const std::vector<Record> &baseline)
{
    const auto &view = db.lib().cells().at(doc.ci).contents().at(doc.vi);
    const auto &block = view.block();
    std::map<uint64_t, const Record *> records;
    for (const auto &r : baseline) if (hasObjectId(r.kind)) records[r.id] = &r;
    std::map<uint64_t, Remembered> memory;
    auto entry = [&](uint64_t id) -> Remembered & { return memory[id] = Remembered{}; };
    auto record = [&](Remembered &m, uint64_t id) {
        const auto it = records.find(id);
        if (it == records.end()) throw std::runtime_error("ROOM object " + std::to_string(id) + " has no Xschem record");
        m.record = *it->second; m.kind = m.record.kind;
    };
    for (const auto &shape : block.shapes()) { auto &m = entry(shape.id()); m.shape = shape; record(m, shape.id()); }
    for (const auto &inst : block.instances()) { auto &m = entry(inst.id()); m.instance = inst; record(m, inst.id()); }
    const auto wires = wiresOf(block.nets(), viewWires(view));
    for (size_t k = 0; k < block.nets().size(); ++k) {
        auto &m = entry(block.nets()[k].id());
        m.kind = 'n'; m.net = block.nets()[k]; m.wires = wires[k];
    }
    // Raw structs only for elements holding fields this schema does not know (compact shapes have none).
    // Each list is read once: Cap'n Proto charges a list's whole size against the traversal limit
    // on every get, so a get per element is quadratic and fails on large views.
    decode(bytes, [&](auto root) {
        const auto raw = schematicOf(root, doc);
        const bool compact = !rawBlockSelected(raw);
        auto keep = [&](uint64_t id, auto element) {
            if (!unknownAnywhere(capnp::DynamicStruct::Reader(element))) return;
            capnp::MallocMessageBuilder copy; copy.setRoot(element);
            memory.at(id).raw = capnp::messageToFlatArray(copy);
        };
        if (!compact) {
            const auto shapes = raw.getBlock().getShapes();
            for (size_t k = 0; k < block.shapes().size(); ++k) keep(block.shapes()[k].id(), shapes[k]);
        }
        const auto instances = compact ? raw.getCompact().getInstances() : raw.getBlock().getInstances();
        for (size_t k = 0; k < block.instances().size(); ++k) keep(block.instances()[k].id(), instances[k]);
        const auto nets = compact ? raw.getCompact().getNets() : raw.getBlock().getNets();
        for (size_t k = 0; k < block.nets().size(); ++k) keep(block.nets()[k].id(), nets[k]);
        return 0;
    });
    return memory;
}

// Pins as Xschem sent them; refuses non-finite coordinates.
std::vector<Pin> pinsOf(const rx_pin *pins, size_t count)
{
    if ((!pins && count) || count > 1000000) throw std::runtime_error("Invalid counted pins");
    std::vector<Pin> result;
    for (size_t i = 0; i < count; ++i) {
        if (!std::isfinite(pins[i].x) || !std::isfinite(pins[i].y)) throw std::runtime_error("Pin coordinates must be finite");
        result.push_back({pins[i].x, pins[i].y, pins[i].instance, string(pins[i].net)});
    }
    return result;
}

} // namespace

extern "C" {
int rx_open(rx_string path, rx_document **out, rx_error **error)
{
    if (out) *out = nullptr;
    return boundary(nullptr, error, [&] {
        if (!out) throw std::runtime_error("Null document output");
        auto doc = std::make_unique<rx_document>();
        doc->path = std::filesystem::canonical(string(path)).string();
        room::FileRevision revision;
        const auto raw = room::readFile(doc->path, revision);
        doc->revision = revision;
        const auto first = std::find_if_not(raw.begin(), raw.end(), [](unsigned char c) { return std::isspace(c); });
        if (first != raw.end() && *first == '{')
            throw std::runtime_error("ROOM JSON files cannot be opened in Xschem; convert to .room first");
        doc->framing = room::isRoomZstdPayload(raw.data(), raw.size()) ? rx_document::Framing::Zstd
            : room::isRoomZPayload(raw.data(), raw.size()) ? rx_document::Framing::Zlib : rx_document::Framing::Plain;
        doc->bytes = room::decodeRoomFileBytes(raw.data(), raw.size());
        doc->db = readDatabase(doc->bytes);
        *out = doc.release();
    });
}

int rx_list_cells(rx_document *doc, rx_cell_callback callback, void *user, rx_error **error)
{
    return boundary(doc, error, [&] {
        require(doc); if (!callback) throw std::runtime_error("Null cell callback");
        for (const auto &cell : doc->db.lib().cells()) if (cell.findContent(room::ViewType::Schematic))
            if (!callback(user, borrowed(cell.name()))) throw std::runtime_error("Cell callback refused data");
    });
}

int rx_read(rx_document *doc, rx_string requested, rx_record_callback callback, void *user, rx_error **error)
{
    return boundary(doc, error, [&] {
        require(doc); if (!callback) throw std::runtime_error("Null record callback");
        std::string selected = string(requested), names;
        std::vector<size_t> candidates;
        const auto &cells = doc->db.lib().cells();
        for (size_t i = 0; i < cells.size(); ++i) if (cells[i].findContent(room::ViewType::Schematic)) {
            candidates.push_back(i); names += " " + cells[i].name();
        }
        if (selected.empty() && candidates.size() == 1) selected = cells[candidates[0]].name();
        if (selected.empty()) {
            const auto filename = std::filesystem::path(doc->path).filename().string();
            for (auto i : candidates) if (filename == cells[i].name() + ".schematic.room") selected = cells[i].name();
        }
        auto it = std::find_if(candidates.begin(), candidates.end(), [&](size_t i) { return cells[i].name() == selected; });
        if (it == candidates.end()) throw std::runtime_error("Choose one schematic cell; available:" + names);
        const auto ci = *it;
        decode(doc->bytes, [&](auto root) {
            for (const auto content : root.getLib().getCells()[ci].getContents())
                if (!knownView(content))
                    throw std::runtime_error("Cell " + selected + " has a view this build does not know; saving would drop it");
            return 0;
        });
        auto &view = *doc->db.lib().cells()[ci].findContent(room::ViewType::Schematic);
        room::assignMissingObjectIds(view.block());
        preflight(doc->db.lib(), view);
        const uint64_t highest = view.block().highestId();  // ids of deleted objects included
        std::set<uint64_t> objects;
        if (highest & RX_LOCAL_ID) throw std::runtime_error("ROOM object ids with the top bit set are reserved for editor-local objects");
        for (const auto &s : view.block().shapes()) objects.insert(s.id());
        for (const auto &i : view.block().instances()) objects.insert(i.id());
        auto records = room::xschem::collectRecords(cells[ci], view);
        std::set<uint64_t> delivered;
        for (const auto &r : records) {
            if (r.kind == 'B' && !r.id && room::xschem::isGraphBox(r.layer, r.attributes))
                throw std::runtime_error("This graph box has no ROOM object id (ROOM files converted before graphs were objects); "
                                         "convert the .sch again: " + describe(r));
            if (hasObjectId(r.kind) ? (!r.id || !delivered.insert(r.id).second) : r.id != 0)
                throw std::runtime_error(std::string("Exported record has no unique ROOM object id: ") + r.kind);
        }
        if (delivered != objects) throw std::runtime_error("Exporter omitted or synthesized ROOM objects; Xschem cannot edit them safely");
        for (size_t i = 0; i < records.size(); ++i) {
            const auto &r = records[i]; validate(r);
            rx_record c{r.kind, r.layer, r.rotation, r.flip, r.values.data(), r.values.size(), borrowed(r.text), borrowed(r.attributes), r.id};
            if (!callback(user, &c)) throw std::runtime_error("Record callback refused object " + std::to_string(i));
        }
        // A read ends any staging a failed commit left behind.
        doc->ci = ci; doc->vi = &view - cells[ci].contents().data(); doc->cell.clear();
        doc->staging = false; doc->staged.clear(); doc->pins.clear();
        auto memory = memoryOf(*doc, doc->db, doc->bytes, records);
        doc->baseline = std::move(records); doc->seen = std::move(memory);
        doc->local.clear(); doc->highest = highest; doc->cell = selected; doc->loadedPins.reset();
    });
}

int rx_read_nets(rx_document *doc, rx_net_callback callback, void *user, rx_error **error)
{
    return boundary(doc, error, [&] {
        require(doc); if (!callback) throw std::runtime_error("Null net callback");
        if (doc->cell.empty()) throw std::runtime_error("Read a cell before its nets");
        for (const auto &net : doc->db.lib().cells()[doc->ci].contents()[doc->vi].block().nets()) {
            rx_net n{borrowed(net.name()), net.id()};
            if (!callback(user, &n)) throw std::runtime_error("Net callback refused net " + net.name());
        }
    });
}

int rx_begin(rx_document *doc, rx_error **error)
{
    return boundary(doc, error, [&] {
        require(doc); if (doc->cell.empty()) throw std::runtime_error("Read a cell before staging");
        doc->staged.clear(); doc->pins.clear(); doc->staging = true;
    });
}
int rx_append(rx_document *doc, const rx_record *r, rx_error **error)
{
    return boundary(doc, error, [&] {
        require(doc); if (!doc->staging || !r) throw std::runtime_error("No staging operation");
        if ((!r->values && r->value_count) || r->value_count > 2000000) throw std::runtime_error("Invalid counted coordinates");
        Record v; v.kind = r->kind; v.layer = r->layer; v.rotation = r->rotation; v.flip = r->flip;
        if (r->value_count) v.values.assign(r->values, r->values + r->value_count);
        v.text = string(r->text); v.attributes = string(r->attributes); v.id = r->id; validate(v);
        if (v.text.find('\r') != std::string::npos || v.attributes.find('\r') != std::string::npos)
            throw std::runtime_error("Carriage returns are unsupported: native Xschem cannot reload them exactly; editor edits retained");
        doc->staged.push_back(std::move(v));
    });
}

int rx_append_pins(rx_document *doc, const rx_pin *pins, size_t count, rx_error **error)
{
    return boundary(doc, error, [&] {
        require(doc); if (!doc->staging) throw std::runtime_error("No staging operation");
        auto more = pinsOf(pins, count);
        doc->pins.insert(doc->pins.end(), more.begin(), more.end());
    });
}

int rx_set_loaded_pins(rx_document *doc, const rx_pin *pins, size_t count, rx_error **error)
{
    return boundary(doc, error, [&] {
        require(doc); if (doc->cell.empty()) throw std::runtime_error("Read a cell before its pins");
        if (doc->staging) throw std::runtime_error("Pins as loaded cannot change while staging");
        auto loaded = pinsOf(pins, count);
        doc->loadedPins = std::move(loaded);
    });
}

int rx_commit(rx_document *doc, rx_error **error)
{
    return boundary(doc, error, [&] {
        require(doc);
        if (!doc->staging) throw std::runtime_error("No staged view");
        if (doc->revision && room::fileRevision(doc->path) != *doc->revision) throw std::runtime_error("Save conflict: ROOM file changed since open; editor edits retained");
        const auto p = [&] {
            try { return plan(*doc); }
            catch (const std::exception &e) { throw std::runtime_error(std::string(e.what()) + "; editor edits retained, file unchanged"); }
        }();
        capnp::MallocMessageBuilder patched;
        decode(doc->bytes, [&](auto root) { patch(patched, root, *doc, p); return 0; });
        std::vector<unsigned char> bytes;
        room::Database check;
        std::vector<Record> baseline;
        std::map<uint64_t, Remembered> memory;
        std::map<uint64_t, uint64_t> local = doc->local;
        local.insert(p.newLocal.begin(), p.newLocal.end());
        // A compressed file stays compressed, in the same frame.
        const int level = room::SaveOptions{}.compressLevel;
        std::vector<std::uint8_t> framed;
        switch (doc->framing) {
        case rx_document::Framing::Zlib: framed = room::compressRoomMessage(patched, level); break;
        case rx_document::Framing::Zstd: framed = room::compressRoomMessageZstd(patched, level); break;
        case rx_document::Framing::Plain: {
            const auto flat = capnp::messageToFlatArray(patched);
            framed.assign(flat.asBytes().begin(), flat.asBytes().end());
            break;
        }
        }
        // Decode and check exactly the bytes about to be written and compute the document's
        // next state first, so nothing but publishing can fail. The core publisher holds the
        // writer lock and rechecks the revision.
        bytes = room::decodeRoomFileBytes(framed.data(), framed.size());
        check = readDatabase(bytes);
        const auto &cell = check.lib().cells().at(doc->ci);
        baseline = room::xschem::collectRecords(cell, cell.contents().at(doc->vi));
        validateSaved(*doc, p, bytes, check, baseline);
        memory = memoryOf(*doc, check, bytes, baseline);
        // Published: only moves from here on. Objects deleted earlier stay remembered.
        const auto published = [&](std::optional<room::FileRevision> revision) {
            memory.merge(doc->seen); doc->seen.swap(memory);
            doc->revision = revision; doc->bytes = std::move(bytes); doc->db = std::move(check);
            doc->baseline = std::move(baseline); doc->local.swap(local); doc->loadedPins = doc->pins;
            doc->highest = std::max(doc->highest, p.highest);
            doc->staging = false;
        };
        const auto write = [&](kj::OutputStream &out) { out.write(framed.data(), framed.size()); };
        try {
            published(room::safeSave(doc->path, write, doc->revision));
        } catch (const room::SavedWithError &e) {
            // The file holds the staged view. Without its revision the next save cannot be checked.
            published(e.revision);
            throw;
        }
    });
}
int rx_saved_attributes(const rx_document *doc, uint64_t id, rx_string *attributes)
{
    if (!doc || !attributes) return 0;
    if (id & RX_LOCAL_ID) {
        const auto local = doc->local.find(id);
        if (local == doc->local.end()) return 0;
        id = local->second;
    }
    const auto it = doc->seen.find(id);
    if (it == doc->seen.end() || it->second.kind == 'n') return 0;
    *attributes = borrowed(it->second.record.attributes);
    return 1;
}
void rx_close(rx_document *doc) { delete doc; }
rx_string rx_error_message(const rx_error *error) { return error ? borrowed(error->message) : rx_string{nullptr, 0}; }
void rx_error_free(rx_error *error) { if (error != &oom) delete error; }
}
