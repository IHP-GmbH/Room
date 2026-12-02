// Object ids: assignment, lookup, the id rules, and survival through both codecs and room-json.
#include "block.h"
#include "compact_codec.h"
#include "database.h"
#include "object_ids.h"
#include "room_json_io.h"
#include "serialization.h"
#include "varint_codec.h"

#include <capnp/message.h>
#include <capnp/serialize.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>

namespace {

void require(bool value, const std::string &message)
{
    if (!value) {
        throw std::runtime_error(message);
    }
}

void requireThrows(const std::function<void()> &fn, const std::string &needle, const std::string &label)
{
    try {
        fn();
    } catch (const std::exception &e) {
        require(std::string(e.what()).find(needle) != std::string::npos,
                label + ": unexpected error: " + e.what());
        return;
    }
    throw std::runtime_error(label + ": no error");
}

std::string fileBytes(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

constexpr std::uint32_t kArcLayer = 5;

room::Shape withId(room::Shape shape, std::uint64_t id)
{
    shape.setId(id);
    return shape;
}

room::Shape rect(std::uint32_t layer, std::int64_t x, std::int64_t y, std::uint64_t id, std::int64_t width = 100,
                 std::int64_t height = 200)
{
    room::Shape::RectData data;
    data.layerId = layer;
    data.box = room::Box{x, y, x + width, y + height};
    return withId(room::Shape(data), id);
}

// Every optimizer path of the compact writer: rect array, rect group, polygon and
// path repeats, plain shapes, texts and arcs.
room::Block mixedBlock()
{
    room::Block block;
    std::uint64_t id = 100;
    // 2x2 grid of equal rectangles, listed out of grid order: becomes one rect array.
    for (auto [x, y] : {std::pair{500, 300}, {0, 0}, {0, 300}, {500, 0}}) {
        block.shapes().push_back(rect(1, x, y, id++));
    }
    // Two equal rectangles of another size: becomes a rect group.
    block.shapes().push_back(rect(1, 5000, 0, id++, 150));
    block.shapes().push_back(rect(1, 7000, 0, id++, 150));
    block.shapes().push_back(rect(1, 9000, 9000, id++, 100, 207));
    for (int i = 0; i < 2; ++i) {
        room::Shape::PolygonData polygon;
        polygon.layerId = 2;
        polygon.points = {{0, 0}, {10, 5}, {0, 10}}; // Exact duplicates become one repeat.
        block.shapes().push_back(withId(room::Shape(polygon), id++));
    }
    room::Shape::PolygonData single;
    single.layerId = 2;
    single.points = {{0, 0}, {40, 0}, {40, 40}, {0, 40}};
    block.shapes().push_back(withId(room::Shape(single), id++));
    for (int i = 0; i < 2; ++i) {
        room::Shape::PathData path;
        path.layerId = 3;
        path.width = 10;
        path.points = {{0, 100}, {500, 100}};
        block.shapes().push_back(withId(room::Shape(path), id++));
    }
    room::Shape::PathData lonePath;
    lonePath.layerId = 3;
    lonePath.width = 20;
    lonePath.points = {{0, 0}, {0, 900}, {900, 900}};
    block.shapes().push_back(withId(room::Shape(lonePath), id++));
    room::Shape::TextData text;
    text.layerId = 3;
    text.text = "label";
    text.position = {7, 8};
    block.shapes().push_back(withId(room::Shape(text), id++));
    room::Shape::ArcData arc;
    arc.layerId = kArcLayer;
    arc.center = {0, 0};
    arc.radius = 1.0;
    arc.endAngle = 90.0;
    block.shapes().push_back(withId(room::Shape(arc), id++));
    // Unassigned shapes mixed in keep id 0.
    block.shapes().push_back(rect(4, 0, 0, 0));
    return block;
}

// Geometry summary that is stable when compact storage reorders shapes. Properties are left
// out: compact storage can shift them between shapes of a layer that also holds texts.
// Compact storage turns arcs into paths, so the arc layer holds nothing else.
std::string describe(const room::Shape &shape)
{
    std::ostringstream out;
    if (const auto *r = shape.rect()) {
        out << "rect " << r->layerId << ' ' << r->box.llx << ' ' << r->box.lly << ' ' << r->box.urx << ' '
            << r->box.ury;
    } else if (const auto *p = shape.polygon()) {
        out << "polygon " << p->layerId;
        for (const auto &pt : p->points) {
            out << ' ' << pt.x << ',' << pt.y;
        }
    } else if (const auto *p = shape.path()) {
        if (p->layerId == kArcLayer) {
            return "arc";
        }
        out << "path " << p->layerId;
        for (const auto &pt : p->points) {
            out << ' ' << pt.x << ',' << pt.y;
        }
    } else if (const auto *t = shape.text()) {
        out << "text " << t->layerId << ' ' << t->text;
    } else if (shape.arc()) {
        return "arc";
    }
    return out.str();
}

std::map<std::uint64_t, std::string> shapesById(const room::Block &block)
{
    std::map<std::uint64_t, std::string> result;
    for (const auto &shape : block.shapes()) {
        if (shape.id() != 0) {
            require(result.emplace(shape.id(), describe(shape)).second, "Duplicate id after read");
        }
    }
    return result;
}

void assignFindValidate()
{
    room::Block block;
    block.shapes().push_back(rect(1, 0, 0, 0));
    block.shapes().push_back(rect(1, 0, 0, 10));
    block.instances().emplace_back("cell", room::Transform{});
    block.nets().emplace_back("n", room::SigType::Signal);
    require(room::assignMissingObjectIds(block) == 3, "Expected three assigned ids");
    require(block.shapes()[0].id() == 11 && block.shapes()[1].id() == 10, "Shape ids not max + 1");
    require(block.instances()[0].id() == 12 && block.nets()[0].id() == 13, "Instance/net ids not in traversal order");
    require(room::assignMissingObjectIds(block) == 0, "Assignment is not idempotent");
    require(block.highestId() == 13, "Highest id not recorded");
    room::Block afterDelete;
    afterDelete.setHighestId(13);
    afterDelete.instances().emplace_back("cell", room::Transform{});
    room::assignMissingObjectIds(afterDelete);
    require(afterDelete.instances()[0].id() == 14 && afterDelete.highestId() == 14, "Id of a deleted object given out again");
    const auto net = room::findObjectById(block, 13);
    require(net && net->kind == room::ObjectKind::Net && net->index == 0, "Net lookup failed");
    const auto shape = room::findObjectById(block, 10);
    require(shape && shape->kind == room::ObjectKind::Shape && shape->index == 1, "Shape lookup failed");
    require(!room::findObjectById(block, 0) && !room::findObjectById(block, 99), "Lookup invented an object");

    block.nets()[0].setId(10);
    requireThrows([&] { room::validateObjectIds(block); }, "Duplicate object id 10", "validate");
    requireThrows([&] { room::assignMissingObjectIds(block); }, "Duplicate object id 10", "assign");
    std::cout << "PASS assign above the highest id ever given in traversal order, find by id, duplicates rejected\n";
}

void compactCodec()
{
    const auto block = mixedBlock();
    capnp::MallocMessageBuilder message;
    room::writeCompactBlock(message.initRoot<room::schema::CompactBlock>(), block);
    const auto reader = message.getRoot<room::schema::CompactBlock>().asReader();
    // Layers 1..5 are stored at indices 0..4.
    require(reader.getLayerShapes()[0].getRectArrays().size() == 1 && reader.getLayerShapes()[0].getRectGroups().size() == 1,
            "Fixture no longer exercises rect arrays and groups");
    require(reader.getLayerShapes()[1].getPolygonRepeats().size() == 1 && reader.getLayerShapes()[2].getPathRepeats().size() == 1,
            "Fixture no longer exercises polygon and path repeats");
    require(!reader.getLayerShapes()[3].hasShapeIdsPacked(), "Layer without ids wrote an id list");
    const auto read = room::readCompactBlock(reader, 0);
    require(read.shapes().size() == block.shapes().size(), "Shape count changed");
    require(shapesById(read) == shapesById(block), "Compact ids do not follow their shapes");

    // Damaged id data is refused: one byte short (truncated varint) or one byte too many.
    auto layer = message.getRoot<room::schema::CompactBlock>().getLayerShapes()[0];
    const auto packed = layer.getShapeIdsPacked();
    const std::vector<capnp::byte> good(packed.begin(), packed.end());
    const auto readWith = [&](std::vector<capnp::byte> bytes) {
        message.getRoot<room::schema::CompactBlock>().getLayerShapes()[0].setShapeIdsPacked(
            capnp::Data::Reader(bytes.data(), bytes.size()));
        room::readCompactBlock(message.getRoot<room::schema::CompactBlock>().asReader(), 0);
    };
    requireThrows([&] { readWith({good.begin(), good.end() - 1}); }, "more shapes than shape ids", "truncated ids");
    std::vector<capnp::byte> overLong = good;
    overLong.push_back(0);
    requireThrows([&] { readWith(overLong); }, "fewer shapes than shape ids", "over-long ids");
    std::cout << "PASS compact ids follow their shapes through arrays, groups and repeats; damaged id data is refused\n";
}

// Ids at both ends of the 64-bit range survive the delta packing.
void compactExtremeIds()
{
    room::Block block;
    const std::uint64_t max = std::numeric_limits<std::uint64_t>::max();
    for (const std::uint64_t id : {max, std::uint64_t(1), std::uint64_t(1) << 63, max - 1}) {
        block.shapes().push_back(rect(1, static_cast<std::int64_t>(block.shapes().size()) * 1000, 0, id, 100 + block.shapes().size()));
    }
    capnp::MallocMessageBuilder message;
    room::writeCompactBlock(message.initRoot<room::schema::CompactBlock>(), block);
    const auto read = room::readCompactBlock(message.getRoot<room::schema::CompactBlock>().asReader(), 0);
    require(shapesById(read) == shapesById(block), "Extreme compact ids changed");
    // Zigzag bytes of the extremes, as written before the encoder shifted unsigned.
    const std::int64_t low = std::numeric_limits<std::int64_t>::min(), high = std::numeric_limits<std::int64_t>::max();
    const std::vector<std::uint8_t> expected = {0x01, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01,
                                                0xfe, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01};
    const auto bytes = room::encodeVarint64({-1, low, high});
    require(bytes == expected, "Zigzag bytes of -1, INT64_MIN or INT64_MAX changed");
    require(room::decodeVarint64(bytes.data(), bytes.size()) == std::vector<std::int64_t>{-1, low, high}, "Zigzag extremes did not round-trip");
    std::cout << "PASS compact ids at both ends of the 64-bit range survive\n";
}

// Rectangles on repeated positions are not taken for a grid, so each keeps its own id.
void repeatedPositions()
{
    room::Block block;
    std::uint64_t id = 1;
    for (auto [x, y] : {std::pair{0, 0}, {0, 0}, {500, 0}, {500, 300}}) {
        block.shapes().push_back(rect(1, x, y, id++));
    }
    capnp::MallocMessageBuilder message;
    room::writeCompactBlock(message.initRoot<room::schema::CompactBlock>(), block);
    const auto read = room::readCompactBlock(message.getRoot<room::schema::CompactBlock>().asReader(), 0);
    std::multiset<std::string> before, after;
    for (const auto &shape : block.shapes()) before.insert(describe(shape) + " #" + std::to_string(shape.id()));
    for (const auto &shape : read.shapes()) after.insert(describe(shape) + " #" + std::to_string(shape.id()));
    require(before == after, "Rectangles on repeated positions changed");
    std::cout << "PASS rectangles on repeated positions keep geometry and ids\n";
}

// One id cannot name every shape a shape with repetitions decodes into, so every save refuses it.
void repetitionRefused(const std::filesystem::path &dir)
{
    room::Block block;
    room::Shape::RectData data;
    data.layerId = 1;
    data.box = room::Box{0, 0, 10, 10};
    data.columns = 2;
    data.rows = 2;
    data.stepX = 20;
    data.stepY = 20;
    block.shapes().push_back(withId(room::Shape(data), 5));
    capnp::MallocMessageBuilder message;
    requireThrows([&] { room::writeCompactBlock(message.initRoot<room::schema::CompactBlock>(), block); },
                  "has repetitions", "id on a shape with repetitions");
    room::Database db;
    db.lib().getOrCreateCell("top").getOrCreateContent(room::ViewType::Layout).block() = block;
    for (bool compact : {false, true}) {
        requireThrows([&] { db.saveToFile((dir / "repetition.room").string(), room::ViewType::Layout, {compact}); },
                      "has repetitions", "verbose and compact save of an id on a shape with repetitions");
    }
    std::cout << "PASS an id on a shape with repetitions is refused by verbose and compact saves\n";

    // Assigning ids must not create the state a save refuses.
    room::Block unassigned;
    data.columns = 3;
    unassigned.shapes().push_back(room::Shape(data));
    room::assignMissingObjectIds(unassigned);
    room::validateObjectIds(unassigned);
    std::cout << "PASS assigning ids leaves a shape with repetitions saveable\n";
}

// A file whose ids repeat is refused on read (verbose and compact).
void duplicateOnRead()
{
    room::Block block;
    block.shapes().push_back(rect(1, 0, 0, 1));
    block.nets().emplace_back("n", room::SigType::Signal);
    block.nets().back().setId(2);
    capnp::MallocMessageBuilder message;
    room::writeCompactBlock(message.initRoot<room::schema::CompactBlock>(), block);
    message.getRoot<room::schema::CompactBlock>().getNets()[0].setId(1);
    requireThrows([&] { room::readCompactBlock(message.getRoot<room::schema::CompactBlock>().asReader(), 0); },
                  "Duplicate object id 1", "duplicate in a compact block");
    std::cout << "PASS a compact block whose ids repeat is refused on read\n";
}

// A highest id below an id in the block would let that id be given out again: refused on read.
void highestIdBelowRefused()
{
    room::Block block;
    block.shapes().push_back(rect(1, 0, 0, 7));
    block.setHighestId(5);
    requireThrows([&] { room::validateObjectIds(block); }, "Highest id 5 is below object id 7", "validate");
    for (bool compact : {false, true}) {
        room::Database db;
        auto &view = db.lib().getOrCreateCell("top").getOrCreateContent(room::ViewType::Layout);
        view.block().shapes().push_back(rect(1, 0, 0, 7));
        view.block().setHighestId(7);
        capnp::MallocMessageBuilder message;
        room::writeDatabase(message.initRoot<room::schema::Database>(), db, {compact});
        auto root = message.getRoot<room::schema::Database>();
        root.getLib().getCells()[0].getContents()[0].getPayload().getLayout().getBlock().setHighestId(5);
        requireThrows([&] { room::readDatabase(root.asReader()); }, "Highest id 5 is below object id 7",
                      compact ? "compact read" : "verbose read");
    }
    std::cout << "PASS a highest id below an object id is refused on read (verbose and compact)\n";
}

void databaseRoundTrip(const std::filesystem::path &dir)
{
    for (bool compact : {false, true}) {
        room::Database db;
        auto &view = db.lib().getOrCreateCell("top").getOrCreateContent(room::ViewType::Layout);
        view.block() = mixedBlock();
        view.block().instances().emplace_back("child", room::Transform{});
        view.block().instances().back().setArray(2, 3, 1000, 2000);
        view.block().instances().back().setId(7);
        view.block().nets().emplace_back("vdd", room::SigType::Power);
        view.block().nets().back().setId(8);
        const auto path = (dir / (compact ? "ids-compact.room" : "ids.room")).string();
        db.saveToFile(path, room::ViewType::Layout, {compact});
        const auto loaded = room::Database::loadFromFile(path);
        const auto &block = loaded.lib().cells()[0].contents()[0].block();
        require(shapesById(block) == shapesById(view.block()), "Shape ids lost on save/reopen");
        require(block.instances()[0].id() == 7 && block.nets()[0].id() == 8, "Instance or net id lost on save/reopen");
        view.block().setHighestId(500);
        db.saveToFile(path, room::ViewType::Layout, {compact});
        require(room::Database::loadFromFile(path).lib().cells()[0].contents()[0].block().highestId() == 500,
                "Highest id lost on save/reopen");

        view.block().nets().back().setId(100);
        const std::string saved = fileBytes(path);
        requireThrows([&] { db.saveToFile(path, room::ViewType::Layout, {compact}); }, "Duplicate object id 100", "duplicate on save");
        require(fileBytes(path) == saved, "Refused save changed the file");
        std::cout << "PASS ids and the highest id survive save/reopen and duplicates fail the save (compact=" << compact << ")\n";
    }
}

// room-json is the on-disk format of schematic and symbol views the Xschem bridge saves
// and loads, so ids must survive it too.
void jsonRoundTrip(const std::filesystem::path &dir)
{
    room::Database db;
    auto &view = db.lib().getOrCreateCell("top").getOrCreateContent(room::ViewType::Schematic);
    view.block().shapes().push_back(rect(1, 0, 0, 0));
    view.block().instances().emplace_back("res", room::Transform{});
    view.block().nets().emplace_back("n1", room::SigType::Signal);
    view.block().setHighestId(9);
    room::assignMissingObjectIds(view.block());
    const auto path = (dir / "top.schematic.json").string();
    require(room::RoomJsonIo::exportToFile(db, "top", room::ViewType::Schematic, path).ok, "JSON export failed");
    room::Database back;
    require(room::RoomJsonIo::importFromFile(path, back).ok, "JSON import failed");
    const auto &block = back.lib().cells()[0].contents()[0].block();
    require(block.shapes()[0].id() == 10 && block.instances()[0].id() == 11 && block.nets()[0].id() == 12,
            "Ids lost through room-json");
    require(block.highestId() == 12, "Highest id lost through room-json");

    // Ids above 2^53 stay exact; a view without ids writes no id keys.
    view.block().setHighestId(9223372036854775813ull);
    require(room::RoomJsonIo::exportToFile(db, "top", room::ViewType::Schematic, path).ok, "JSON export failed");
    require(room::RoomJsonIo::importFromFile(path, back).ok, "JSON import failed");
    require(back.lib().cells()[0].contents()[0].block().highestId() == 9223372036854775813ull, "Large id not exact");
    room::Database plain;
    auto &plainView = plain.lib().getOrCreateCell("top").getOrCreateContent(room::ViewType::Schematic);
    plainView.block().shapes().push_back(rect(1, 0, 0, 0));
    plainView.block().nets().emplace_back("n1", room::SigType::Signal);
    require(room::RoomJsonIo::exportToFile(plain, "top", room::ViewType::Schematic, path).ok, "JSON export failed");
    const std::string plainText = fileBytes(path);
    require(plainText.find("\"id\"") == std::string::npos && plainText.find("highestId") == std::string::npos,
            "A view without ids wrote id keys");

    // Invalid ids and a highest id below an id are refused.
    const auto withShapeId = [&](const std::string &id) {
        return std::string(plainText).replace(plainText.find("\"type\""), 0, "\"id\": " + id + ", ");
    };
    const std::string highestBelow = withShapeId("7").replace(withShapeId("7").find("\"bbox\""), 0, "\"highestId\": 3, ");
    for (const auto &[text, needle] : {std::pair{withShapeId("-1"), "Invalid id"},
                                       {withShapeId("1.5"), "Invalid id"},
                                       {withShapeId("\"7\""), "Invalid id"},
                                       {highestBelow, "Highest id 3 is below object id 7"}}) {
        std::ofstream(path, std::ios::binary) << text;
        const auto result = room::RoomJsonIo::importFromFile(path, back);
        require(!result.ok && result.message.find(needle) != std::string::npos,
                "Bad room-json ids not refused: " + result.message);
    }

    // A save must refuse what a read refuses, or it writes a file that cannot be opened again.
    room::Database bad;
    auto &badView = bad.lib().getOrCreateCell("top").getOrCreateContent(room::ViewType::Schematic);
    for (const char *name : {"a", "b"}) {
        badView.block().nets().emplace_back(name, room::SigType::Signal);
        badView.block().nets().back().setId(5);
    }
    const auto badPath = (dir / "duplicate.json").string();
    std::filesystem::remove(badPath);
    const auto saved = room::RoomJsonIo::exportToFile(bad, "top", room::ViewType::Schematic, badPath);
    require(!saved.ok && saved.message.find("Duplicate object id 5") != std::string::npos,
            "room-json save wrote duplicate ids: " + saved.message);
    require(!std::filesystem::exists(badPath), "Refused room-json save left a file");
    std::cout << "PASS ids survive room-json exactly; files without ids carry no id keys; bad ids are refused\n";
}

// visitLayoutFile (the KLayout reader uses it) ignores ids: a file with ids gives the same calls
// as the same file without, rect arrays included.
void visitorIgnoresIds(const std::filesystem::path &dir)
{
    const auto visitLog = [&](bool withIds) {
        room::Database db;
        auto &view = db.lib().getOrCreateCell("top").getOrCreateContent(room::ViewType::Layout);
        std::uint64_t nextId = 1;
        const auto id = [&] { return withIds ? nextId++ : 0; };
        view.block().shapes().push_back(rect(1, 0, 0, id()));
        // A 2x2 grid on another layer: stored as one rect array.
        for (auto [x, y] : {std::pair{0, 0}, {500, 0}, {0, 300}, {500, 300}}) {
            view.block().shapes().push_back(rect(2, x, y, id()));
        }
        const auto path = (dir / (withIds ? "visit-ids.room" : "visit-no-ids.room")).string();
        db.saveToFile(path, room::ViewType::Layout);
        std::vector<std::string> log;
        room::LayoutVisitHandlers handlers;
        handlers.onShape = [&](const std::string &, room::Shape shape) {
            const room::Box &box = shape.rect()->box;
            log.push_back("rect " + std::to_string(shape.rect()->layerId) + " " + std::to_string(box.llx) + " " +
                          std::to_string(box.lly) + " id " + std::to_string(shape.id()));
        };
        handlers.onRectArray = [&](const std::string &, const room::CompactRectArrayRef &array) {
            log.push_back("array " + std::to_string(array.layerId) + " " + std::to_string(array.columns) + "x" +
                          std::to_string(array.rows));
        };
        room::visitLayoutFile(path, handlers);
        return log;
    };
    const auto withoutIds = visitLog(false);
    require(withoutIds == visitLog(true), "visitLayoutFile changed its calls for a file with ids");
    require(std::find(withoutIds.begin(), withoutIds.end(), "array 2 2x2") != withoutIds.end(),
            "visitLayoutFile did not hand over the rect array");
    std::cout << "PASS visitLayoutFile gives the same calls with and without ids\n";
}

} // namespace

int main(int argc, char **argv)
{
    try {
        require(argc == 2, "Usage: object_ids_unit output_dir");
        std::filesystem::create_directories(argv[1]);
        assignFindValidate();
        compactCodec();
        compactExtremeIds();
        repeatedPositions();
        repetitionRefused(argv[1]);
        highestIdBelowRefused();
        duplicateOnRead();
        databaseRoundTrip(argv[1]);
        jsonRoundTrip(argv[1]);
        visitorIgnoresIds(argv[1]);
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "FAIL " << e.what() << '\n';
    }
    return 1;
}
