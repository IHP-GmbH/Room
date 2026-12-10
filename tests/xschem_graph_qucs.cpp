// Xschem graph boxes are shapes in ROOM; the Qucs exporter gives the output it gave when the
// converter kept only the last graph (section.graph): a schematic's diagram follows the last graph
// in Xschem's order, also after a compact save regrouped the boxes, and a graph in a symbol draws
// nothing. The diagram stored for older builds is ignored: edits of the graph shapes reach Qucs,
// and without graph shapes there is no diagram.
// Usage: xschem_graph_qucs <scratch folder>

#include "database.h"
#include "xschem_format.h"
#include "xschem_io.h"
#include "qucs_exporter.h"
#include "xschem_importer.h"
#include "property.h"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

int g_failures = 0;

void check(bool ok, const std::string &what, const std::string &detail)
{
    std::cout << (ok ? "PASS " : "FAIL ") << what << '\n';
    if (!ok) {
        std::cout << detail << '\n';
        ++g_failures;
    }
}

room::Database convert(const std::string &text, const std::string &extension, const std::string &cell)
{
    room::XschemImporter importer;
    room::Database db = importer.importText(text, extension, cell);
    if (!importer.errors().empty()) {
        throw std::runtime_error("import: " + importer.errors().front());
    }
    return db;
}

// The first view of a converted file.
room::CellContent &viewOf(room::Database &db)
{
    return db.lib().cells().front().contents().front();
}

// The graph shape whose attributes contain `needle`.
room::Shape &graphShape(room::Database &db, const std::string &needle)
{
    for (room::Shape &shape : viewOf(db).block().shapes()) {
        for (const room::Property &p : shape.properties()) {
            if (p.name == "xschem.native.attributes" && p.value.find(needle) != std::string::npos) {
                return shape;
            }
        }
    }
    throw std::runtime_error("no graph shape with " + needle);
}

void setProperty(room::Shape &shape, const std::string &name, const std::string &value)
{
    for (room::Property &p : shape.properties()) {
        if (p.name == name) {
            p.value = value;
        }
    }
}

// The view as converters before graph shapes stored it: no graph shapes, the last graph in
// section.graph (the diagram is derived from it).
room::Database lastGraphOnly(room::Database db, const std::string &lastGraph)
{
    room::CellContent &view = db.lib().cells().front().contents().front();
    auto &shapes = view.block().shapes();
    shapes.erase(std::remove_if(shapes.begin(), shapes.end(),
                                [](const room::Shape &s) {
                                    return s.rect() && std::any_of(s.properties().begin(), s.properties().end(), [](const room::Property &p) {
                                               return p.name == "xschem.native.attributes";
                                           });
                                }),
                 shapes.end());
    auto &properties = view.properties();
    properties.erase(std::remove_if(properties.begin(), properties.end(),
                                    [](const room::Property &p) { return p.name == "section.Diagrams"; }),
                     properties.end());
    properties.push_back({"section.graph", lastGraph});
    return db;
}

} // namespace

int main(int argc, char *argv[])
{
    if (argc != 2) {
        std::cerr << "usage: xschem_graph_qucs <scratch folder>\n";
        return 2;
    }
    const fs::path scratch = argv[1];
    fs::create_directories(scratch);
    room::QucsExporter exporter;

    // The last graph differs in size from the others: the compact save groups same-size boxes, so it is
    // not last in storage.
    const std::string last = "B 2 -500 -400 -200 -100 {flags=graph y1=0 y2=4 node=\"v(out)\"}";
    const std::string schematic = "v {xschem version=3.4.5 file_version=1.2}\n"
                                  "B 2 0 -400 400 -200 {flags=graph y1=0 y2=1 node=\"v(in)\"}\n"
                                  "B 2 500 -400 900 -200 {flags=graph y1=0 y2=2 node=a}\n"
                                  "B 2 1000 -400 1400 -200 {flags=graph y1=0 y2=3 node=b}\n" + last + "\n";
    const fs::path saved = scratch / "graphs.room";
    convert(schematic, ".sch", "graphs").saveToFile(saved.string(), room::ViewType::Schematic);
    room::Database reloaded = room::Database::loadFromFile(saved.string());
    const std::string actual = exporter.exportCellToString(reloaded, "graphs");
    const std::string expected = exporter.exportCellToString(lastGraphOnly(convert(schematic, ".sch", "graphs"), last), "graphs");
    check(actual == expected && actual.find("<Diagrams>\n</Diagrams>") == std::string::npos,
          "schematic diagram follows the last graph", "expected:\n" + expected + "actual:\n" + actual);

    std::vector<std::string> stored;
    for (const room::Property &p : viewOf(reloaded).properties()) {
        if (p.name == "section.Diagrams") {
            stored.push_back(p.value);
        }
    }
    check(!stored.empty() && expected.find(stored.front()) != std::string::npos,
          "the diagram of the last graph is stored for builds that read no graph shapes", "stored lines: " + std::to_string(stored.size()));

    const std::string zoomedLast = "B 2 -500 -400 -200 -100 {flags=graph y1=0 y2=9 node=\"v(out)\"}";
    room::Database zoomed = reloaded;
    setProperty(graphShape(zoomed, "y2=4"), "xschem.native.attributes", "flags=graph y1=0 y2=9 node=\"v(out)\"");
    const std::string zoomedExpected =
        exporter.exportCellToString(lastGraphOnly(convert(schematic, ".sch", "graphs"), zoomedLast), "graphs");
    check(exporter.exportCellToString(zoomed, "graphs") == zoomedExpected && zoomedExpected != expected,
          "an edited graph reaches the Qucs diagram, not the stored one", exporter.exportCellToString(zoomed, "graphs"));

    room::Database withoutGraphs = reloaded;
    auto &shapes = viewOf(withoutGraphs).block().shapes();
    shapes.erase(std::remove_if(shapes.begin(), shapes.end(), [](const room::Shape &s) { return room::xschem::isGraphShape(s); }),
                 shapes.end());
    const std::string none = exporter.exportCellToString(withoutGraphs, "graphs");
    check(none == exporter.exportCellToString(convert("v {xschem version=3.4.5 file_version=1.2}\n", ".sch", "graphs"), "graphs"),
          "no graph shapes, no diagram", none);

    room::Database badPosition = reloaded;
    setProperty(graphShape(badPosition, "y2=4"), room::xschem::kPropBoxIndex, "-1");
    std::string message;
    try {
        exporter.exportCellToString(badPosition, "graphs");
    } catch (const std::exception &error) {
        message = error.what();
    }
    check(message.find("Invalid number in editor.xschem.boxIndex: '-1'") != std::string::npos,
          "a box position that is not a whole number fails by name", message);

    const std::string symbol = "v {xschem version=3.4.5 file_version=1.2}\nK {type=subcircuit}\n"
                               "L 4 0 0 100 0 {}\nB 5 -2.5 -2.5 2.5 2.5 {name=a dir=in}\n";
    const std::string withGraph = symbol + "B 2 0 -100 100 0 {flags=graph node=a}\n";
    check(exporter.exportSymbolCellToString(convert(withGraph, ".sym", "sym"), "sym") ==
              exporter.exportSymbolCellToString(convert(symbol, ".sym", "sym"), "sym"),
          "a graph in a symbol draws nothing in Qucs", exporter.exportSymbolCellToString(convert(withGraph, ".sym", "sym"), "sym"));
    return g_failures == 0 ? 0 : 1;
}
