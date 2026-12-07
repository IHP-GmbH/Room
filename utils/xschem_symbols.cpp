#include "xschem_symbols.h"

#include "xschem_io.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <optional>
#include <regex>
#include <stdexcept>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace room::xschem {
namespace {

bool pathExists(const std::string &path)
{
#ifdef _WIN32
    return _access(path.c_str(), 0) == 0;
#else
    return access(path.c_str(), F_OK) == 0;
#endif
}

bool isRegularFile(const std::string &path)
{
    struct stat st;
    return stat(path.c_str(), &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG;
}

bool isAbsolutePath(const std::string &path)
{
    if (path.empty()) return false;
    if (path[0] == '/' || path[0] == '\\') return true;
    return path.size() >= 3 && std::isalpha(static_cast<unsigned char>(path[0])) && path[1] == ':' &&
           (path[2] == '/' || path[2] == '\\');
}

std::string parentPath(std::string path)
{
    while (path.size() > 1 && (path.back() == '/' || path.back() == '\\')) path.pop_back();
    const std::size_t slash = path.find_last_of("/\\");
    if (slash == std::string::npos) return ".";
    if (slash == 0) return path.substr(0, 1);
    if (slash == 2 && path[1] == ':') return path.substr(0, 3);
    return path.substr(0, slash);
}

std::string withSymExtension(std::string path)
{
    const std::size_t slash = path.find_last_of("/\\");
    const std::size_t dot = path.find_last_of('.');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash))
        path.resize(dot);
    return path + ".sym";
}

const std::string *attribute(const std::vector<Property> &props, const std::string &name)
{
    for (const Property &p : props) {
        if (p.name == name) return &p.value;
    }
    return nullptr;
}

// abs_sym_path's clean-up of a relative reference: one slash per run, no "/./", "a/../" folded.
std::string cleaned(std::string name)
{
    name = std::regex_replace(name, std::regex("/+"), "/");
    while (name.find("/./") != std::string::npos) name = std::regex_replace(name, std::regex("/\\./"), "/");
    const std::regex up("([^/]*\\.*[^./]+[^/]*)/\\.\\./?");
    for (std::string next; (next = std::regex_replace(name, up, "", std::regex_constants::format_first_only)) != name;) name = next;
    for (std::string next; (next = std::regex_replace(name, std::regex("/\\.?$"), "")) != name;) name = next;
    return name;
}

} // namespace

bool xschemTrue(const std::string &value)
{
    if (!value.empty() && value.find_first_not_of("0123456789") == std::string::npos)
        return value.find_first_not_of('0') != std::string::npos;
    std::string lower;
    for (const char c : value) lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return lower == "true" || lower == "on" || lower == "yes";
}

XschemSymbol XschemSymbols::read(const std::vector<std::string> &records, bool oldFormat)
{
    XschemSymbol symbol;
    std::vector<std::optional<int>> numbers;
    auto addPin = [&](double x, double y, const std::vector<Property> &props, const std::string &name) {
        const std::string *number = attribute(props, "sim_pinnumber");
        symbol.pins.push_back({x, y, name});
        numbers.push_back(number && !number->empty() ? std::optional<int>(std::atoi(number->c_str())) : std::nullopt);
    };
    for (std::size_t i = 0; i < records.size(); ++i) {
        const std::string &raw = records[i];
        if (raw.rfind('[', 0) == 0) { // a nested instance's embedded symbol: not this symbol's records
            while (i + 1 < records.size() && records[i + 1].rfind(']', 0) != 0) ++i;
            ++i;
            continue;
        }
        if (raw.empty() || std::string("KGBC").find(raw[0]) == std::string::npos) continue;
        const Record r = parseRecord(raw);
        const auto props = parseAttributes(r.attributes);
        const std::string *ignore = attribute(props, "symbol_ignore");
        if (r.kind == 'K' || (r.kind == 'G' && symbol.attributes.empty())) {
            symbol.attributes = props;
        } else if (r.kind == 'B' && r.layer == 5 && !(ignore && xschemTrue(*ignore))) {
            const std::string *name = attribute(props, "name");
            addPin((r.values[0] + r.values[2]) / 2, (r.values[1] + r.values[3]) / 2, props, name ? *name : std::string());
        } else if (r.kind == 'C' && !(ignore && xschemTrue(*ignore))) {
            // A schematic used as symbol: its ipin/opin/iopin instances are its pins, named by lab
            // (add_pinlayer_boxes). A nested symbol Xschem cannot find gives no type, so no pin.
            const XschemSymbol *nested = find(decodeString(r.text), oldFormat);
            const std::string *type = nested ? attribute(nested->attributes, "type") : nullptr;
            if (type && (*type == "ipin" || *type == "opin" || *type == "iopin")) {
                const std::string *lab = attribute(props, "lab");
                addPin(r.values[0], r.values[1], props, lab ? *lab : std::string());
            }
        }
    }
    // Pins all carrying sim_pinnumber are ordered by it (sort_symbol_pins).
    if (!numbers.empty() && std::all_of(numbers.begin(), numbers.end(), [](const auto &n) { return n.has_value(); })) {
        std::vector<std::size_t> order(numbers.size());
        for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return *numbers[a] < *numbers[b]; });
        std::vector<XschemSymbol::Pin> sorted;
        for (const std::size_t i : order) sorted.push_back(symbol.pins[i]);
        symbol.pins = std::move(sorted);
    }
    return symbol;
}

XschemSymbols::XschemSymbols(std::vector<std::string> libraryPath, std::string schematicFolder)
    : m_libraryPath(std::move(libraryPath)), m_schematicFolder(std::move(schematicFolder))
{
    std::vector<std::string> folders;
    for (std::string folder : m_libraryPath) {
        if (folder.empty() || folder.front() == '#') continue;
        if (folder == "~" || folder.rfind("~/", 0) == 0) {
            const char *home = std::getenv("HOME");
            if (!home) throw std::runtime_error("HOME is required to expand an Xschem library path: " + folder);
            folder.replace(0, 1, home);
        }
        folder = cleaned(folder);
        if (folder.find('|') != std::string::npos)
            throw std::runtime_error("XSCHEM_LIBRARY_PATH entry with a library alias is not supported: " + folder);
        const bool exists = pathExists(folder);
        m_described += (m_described.empty() ? "" : std::string(1, pathSeparator)) + folder + (exists ? "" : " (missing)");
        if (exists) folders.push_back(std::move(folder));
    }
    m_libraryPath = std::move(folders);
}

std::vector<std::string> XschemSymbols::splitLibraryPath(const std::string &list, char separator)
{
    std::vector<std::string> folders;
    for (std::size_t start = 0; start <= list.size();) {
        const std::size_t end = std::min(list.find(separator, start), list.size());
        if (end > start) folders.push_back(list.substr(start, end - start));
        start = end + 1;
    }
    return folders;
}

void XschemSymbols::addEmbedded(const std::string &reference, const std::vector<std::string> &records, bool oldFormat)
{
    const std::string name = loadedReference(reference, oldFormat);
    if (!m_loaded.count(name)) m_loaded[name] = std::make_unique<XschemSymbol>(read(records, oldFormat));
}

std::string XschemSymbols::path(const std::string &reference) const
{
    if (isAbsolutePath(reference)) return reference;
    std::string name = cleaned(reference);
    bool relative = false;
    while (name.rfind("./", 0) == 0) { name.erase(0, 2); relative = true; }
    if (name.empty()) name = ".";
    if (name == ".") return m_schematicFolder;
    std::string folder = m_schematicFolder, rest = name;
    while (rest.rfind("../", 0) == 0) { rest.erase(0, 3); relative = true; folder = parentPath(folder); }
    if (rest == "..") return parentPath(folder);
    // A ./ or ../ reference whose file, or at least folder, exists is taken as it is.
    if (relative) {
        const std::string candidate = folder + "/" + rest;
        if (pathExists(candidate) || pathExists(parentPath(candidate))) return candidate;
    }
    for (std::string entry : m_libraryPath) {
        if (entry == ".") entry = m_schematicFolder;
        while (!entry.empty() && entry.back() == '/') entry.pop_back();
        const std::string candidate = entry + "/" + name;
        if (pathExists(candidate)) return candidate;
    }
    return m_schematicFolder + "/" + name;
}

std::string loadedReference(const std::string &reference, bool oldFormat)
{
    return oldFormat ? withSymExtension(reference) : reference;
}

const XschemSymbol *XschemSymbols::find(const std::string &reference, bool oldFormat)
{
    if (reference.rfind("tcleval(", 0) == 0)
        throw std::runtime_error("symbol reference is a Tcl expression, which only Xschem can evaluate");
    if (std::regex_match(reference, std::regex("[^ \t()]+\\([^()]*\\)[ \t]*")))
        throw std::runtime_error("symbol reference is a generator command, which only Xschem can run");
    const std::string name = loadedReference(reference, oldFormat);
    auto [it, added] = m_loaded.try_emplace(name);
    if (added) {
        const std::string file = path(name);
        if (isRegularFile(file)) {
            std::vector<std::string> errors;
            const auto records = readRecords(file, errors);
            if (!errors.empty()) throw std::runtime_error(errors.front());
            it->second = std::make_unique<XschemSymbol>(read(records, oldFormat));
        }
    }
    return it->second.get();
}

std::string XschemSymbols::searchDescription() const
{
    return "XSCHEM_LIBRARY_PATH " + (m_described.empty() ? std::string("(not set)") : m_described) + ", schematic folder " + m_schematicFolder +
           "; set XSCHEM_LIBRARY_PATH or use xschem_to_room --library-path folders";
}

} // namespace room::xschem
