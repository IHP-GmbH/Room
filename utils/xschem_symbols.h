#pragma once

#include "property.h"

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace room::xschem {

// The symbol reference Xschem holds after loading an instance: load_inst replaces the extension
// of references read from a file_version 1.0 file with .sym.
std::string loadedReference(const std::string &reference, bool oldFormat);

// A symbol's attributes (K record, or G while empty) and pins: layer 5 box centers, ignoring
// symbol_ignore, in file order or by sim_pinnumber when every pin has one. Nested instance pins
// are not symbol pins (Xschem moves them to another layer).
struct XschemSymbol {
    struct Pin {
        double x = 0, y = 0;
        std::string name;
    };
    std::vector<Property> attributes;
    std::vector<Pin> pins;
};

// Finds and reads symbols as Xschem's abs_sym_path and load_sym_def do: an absolute reference as
// it is; one starting with ./ or ../ against the schematic's folder; any other in each library
// folder in order, then the schematic's folder. Symbols embedded in the schematic ([...] after an
// instance) come before files. References Xschem evaluates in Tcl (tcleval(...)) or runs as
// generators (name(args)) are refused: their result depends on Tcl, not on files.
//
// Deliberate difference: Xschem resolves ./, ../ and a "." library folder against the folder it
// was started in; this class uses the schematic's folder, so a conversion does not depend on where
// it runs. Relative library folders (e.g. "lib") resolve against the process's working directory,
// as in Xschem. Library folders that do not exist are skipped, as in Xschem.
class XschemSymbols {
public:
    XschemSymbols(std::vector<std::string> libraryPath, std::string schematicFolder);
#ifdef _WIN32
    static constexpr char pathSeparator = ';';
#else
    static constexpr char pathSeparator = ':';
#endif
    // Split the CLI/environment search path; separator can also describe another platform.
    static std::vector<std::string> splitLibraryPath(const std::string &path, char separator = pathSeparator);

    // `records` are the symbol's records as readRecords splits them. The first definition of a
    // name stays, as in Xschem.
    void addEmbedded(const std::string &reference, const std::vector<std::string> &records, bool oldFormat);
    // The symbol for an instance's reference, or nullptr when no file or embedded symbol has it.
    // `oldFormat`: the schematic is file_version 1.0, whose references name the cell (.sym added).
    const XschemSymbol *find(const std::string &reference, bool oldFormat);
    // Where find() looks, for error messages: every configured library folder (missing ones
    // marked) and the schematic's folder.
    std::string searchDescription() const;

private:
    std::string path(const std::string &reference) const;
    XschemSymbol read(const std::vector<std::string> &records, bool oldFormat);

    std::vector<std::string> m_libraryPath; // existing folders, searched in order
    std::string m_described;                // every configured folder, missing ones marked
    std::string m_schematicFolder;
    std::map<std::string, std::unique_ptr<XschemSymbol>> m_loaded; // by reference; null = not found
};

// Xschem's boolean attribute test (strboolcmp against "true"): a nonzero number, true, on or yes.
bool xschemTrue(const std::string &value);

} // namespace room::xschem
