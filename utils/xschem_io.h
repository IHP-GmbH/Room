#pragma once



#include "block.h"

#include "cell.h"

#include "cell_content.h"

#include "source_info.h"



#include <optional>
#include <ostream>
#include <string>
#include <vector>



namespace room::xschem {



std::vector<std::string> readRecords(const std::string &path, std::vector<std::string> &errors);
std::vector<std::string> readRecordsFromText(const std::string &text, std::vector<std::string> &errors);

// One Xschem record split into its fields: coordinates in Xschem units, the symbol reference (C)
// or text (T) and the attributes still escaped and without their braces.
struct Record {
    char kind = 0;
    int layer = 0, rotation = 0, flip = 0;
    std::vector<double> values;
    std::string text, attributes;
};
// Throws on a record that is not complete.
Record parseRecord(const std::string &record);

// Remove the backslash escapes of an Xschem string (load_ascii_string).
std::string decodeString(const std::string &value);

// Attributes of an Xschem record (Record::attributes: escaped, no enclosing braces).
std::vector<Property> parseAttributes(const std::string &encoded);

// An instance pin: where it connects (DBU) and the instance it belongs to (file order).
struct XschemPin {
    Point at;
    std::size_t instance = 0;
};

class XschemSymbols;
// Pins of every instance in a schematic's records, placed from its symbol with the instance's
// rotation and flip. Throws, naming instance and symbol, when a symbol is not found or is a Tcl
// expression or generator (only Xschem can evaluate those).
std::vector<XschemPin> instancePins(const std::vector<std::string> &records, XschemSymbols &symbols,
                                    double dbuPerEditorUnit);

// Converts Xschem records into `content`. `pins` that lie on a wire become terms of its net.
void importRecords(const std::vector<std::string> &records, Cell &cell, CellContent &content,
                   std::vector<std::string> &warnings, const std::vector<XschemPin> &pins = {});

void exportRecords(std::ostream &out, const Cell &cell, const CellContent &content);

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

// Keep section.graph (Xschem) and section.Diagrams (Qucs) in sync for dual-tool cells.
void syncDualToolGraphProperties(Block &block, CellContent &content,
                                 GraphSyncDirection direction = GraphSyncDirection::DeriveMissing);

bool isValidGraphRecord(const std::string &record);
void replaceSectionLines(std::vector<Property> &props, const std::string &name, const std::vector<std::string> &lines);
void copyAllSectionLinesIfMissing(std::vector<Property> &dest, const std::vector<Property> &src,
                                  const std::string &name);
void removeInvalidGraphProperties(std::vector<Property> &props);

} // namespace room::xschem

