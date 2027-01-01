#pragma once



#include "block.h"

#include "cell.h"

#include "cell_content.h"

#include "source_info.h"



#include <charconv>
#include <cstdint>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <vector>



namespace room::xschem {



std::vector<std::string> readRecords(const std::string &path, std::vector<std::string> &errors);
std::vector<std::string> readRecordsFromText(const std::string &text, std::vector<std::string> &errors);

// One Xschem record split into its fields: coordinates in Xschem units, the symbol reference (C)
// or text (T) and the attributes still escaped and without their braces. `id` is the ROOM shape or
// instance the record came from (collectRecords); 0 for header and synthesized records.
struct Record {
    char kind = 0;
    int layer = 0, rotation = 0, flip = 0;
    std::vector<double> values;
    std::string text, attributes;
    std::uint64_t id = 0;
};
// Throws on a record that is not complete.
Record parseRecord(const std::string &record);

// Remove the backslash escapes of an Xschem string (load_ascii_string).
std::string decodeString(const std::string &value);

// Attributes of an Xschem record (Record::attributes: escaped, no enclosing braces).
std::vector<Property> parseAttributes(const std::string &encoded);

class XschemSymbols;
// The nets Xschem's netlister (netlist.c, top level, SPICE mode, lvs_ignore off) gives a
// schematic's records; one name is one net. Pins are placed from each instance's symbol with its
// rotation and flip. Throws, naming instance and symbol, when a symbol is not found or is a Tcl
// expression or generator (only Xschem can evaluate those), and, naming both nets and a point, on
// a short: two names meeting on one net.
struct XschemNets {
    struct Pin {
        Point at; // DBU
        std::string net;
        std::size_t instance = 0; // its C record, counted from 0
    };
    std::vector<std::string> wires; // per N record: its net; empty when the netlister skips it (spice_ignore)
    std::vector<Pin> pins;          // instance pins that touch a wire or another instance's pin
};
// Whether a net name is made up ("#net3", as Xschem's netlister and the native editor name nets
// without a label) rather than a label name: only made-up names may meet a labelled net at a pin
// without a short, and they join only connected points. Xschem's rule: any other name, also N$1
// or net3, is a label.
bool generatedNetName(const std::string &name);

XschemNets schematicNets(const std::vector<std::string> &records, XschemSymbols &symbols, double dbuPerEditorUnit);

// A point of a net and the name a netlister gave it. `part` tells apart connected parts that carry
// the same made-up name; a netlister that names each net once leaves it 0.
struct NamedPoint {
    Point at; // DBU
    std::string net;
    std::size_t part = 0;
};
// The nets of named points, as Xschem's netlister joins them: all points of one label name are one
// net (also on wires that do not touch); a made-up name (generatedNetName) joins only points of one part.
// Nets in order of their first point, each point once per net, terms named like their net.
std::vector<Net> netsByName(const std::vector<NamedPoint> &points);

// Converts Xschem records into `content`. Without `nets`, nets are wires joined at shared ends,
// named by a wire's lab or N$n. With `nets` (from schematicNets on the same records), each net
// holds its wires' ends and pins, and a wire's lab becomes its net's name (a made-up #netN only
// where the wire had a lab).
void importRecords(const std::vector<std::string> &records, Cell &cell, CellContent &content,
                   std::vector<std::string> &warnings, const XschemNets *nets = nullptr);

void exportRecords(std::ostream &out, const Cell &cell, const CellContent &content);

// The records a native Xschem editor shows for `content`, each with the id of its shape or
// instance. They are exportRecords' records, except that a view from Xschem (source format
// "xschem") skips the Qucs conversions: no primitive canonicalization, no label propagation,
// and instances keep their stored attributes (without the importer's core.primitive and
// editor.* / xschem.native.* fields). Both honour the exact Xschem fields a native save stores
// as xschem.native.* properties.
std::vector<Record> collectRecords(const Cell &cell, const CellContent &content);
// Shortest text that reads back as the same double.
std::string exactNumber(double value);
// One record as an Xschem file line, without the newline; numbers as exactNumber writes them.
std::string formatRecord(const Record &record);

// Normalize instances written by Qucs ROOM save so Xschem can resolve symbols.
void annotateInstanceForStorage(Instance &inst);
void annotateBlockForStorage(Block &block);

// Build Xschem graph B-record from Qucs diagram properties when available.
std::optional<std::string> graphRecordForContent(const Block &block, const CellContent &content);

// Convert Xschem graph B-record to Qucs <Diagrams> lines (ngspice probe names).
std::vector<std::string> graphRecordToDiagramLines(const std::string &graphRecord, const Block &block);

enum class GraphSyncDirection {
    FromQucsDiagram,  // Qucs save/import: diagrams geometry is authoritative
    FromXschemGraph,  // Xschem save/import: graph geometry is authoritative
    DeriveMissing,    // Export/open: only create the missing representation
};

// Keep section.graph (Xschem) and section.Diagrams (Qucs) in sync for dual-tool cells. A view with
// graph shapes keeps its graphs only there: the Xschem graph is then the last one in Xschem's order,
// and section.graph is neither read nor written. In a view converted from Xschem without
// section.graph, section.Diagrams is only a copy for builds that read no graph shapes: it follows
// the last graph shape and goes with it.
void syncDualToolGraphProperties(Block &block, CellContent &content,
                                 GraphSyncDirection direction = GraphSyncDirection::DeriveMissing);

// Whether Xschem draws a box as a graph: layer 2 with "graph" in its flags (set_rect_flags).
// `attributes` as in Record::attributes.
bool isGraphBox(int layer, const std::string &attributes);
// Whether a shape is a box of Xschem's layer 2 (graphs, images, frames) with native fields: the
// boxes that keep their position (kPropBoxIndex).
bool isLayer2Box(const Shape &shape);
// Whether a shape is a box of Xschem's layer 5 (pins).
bool isLayer5Box(const Shape &shape);
// Whether a shape is a graph box (a layer 2 box that isGraphBox accepts).
bool isGraphShape(const Shape &shape);
// A symbol pin is a named box on Xschem layer 5. Layer-4 rectangles and unnamed
// layer-5 boxes are drawings; numbering them shifts every real pin.
bool isElectricalSymbolPin(const Shape &shape);
// A stored whole integer (a layer or a position), read as the native editor reads it: no spaces, no
// sign on unsigned types. Throws "Invalid number in <name>: '<value>'".
template <class T> T integerField(const std::string &name, const std::string &value)
{
    T result{};
    const auto [end, status] = std::from_chars(value.data(), value.data() + value.size(), result);
    if (status != std::errc() || end != value.data() + value.size()) {
        throw std::runtime_error("Invalid number in " + name + ": '" + value + "'");
    }
    return result;
}
// A stored section.graph record: a layer 2 graph box (files converted before graphs were shapes).
bool isValidGraphRecord(const std::string &record);
void replaceSectionLines(std::vector<Property> &props, const std::string &name, const std::vector<std::string> &lines);
void copyAllSectionLinesIfMissing(std::vector<Property> &dest, const std::vector<Property> &src,
                                  const std::string &name);
void removeInvalidGraphProperties(std::vector<Property> &props);

} // namespace room::xschem

