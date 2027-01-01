/*!****************************************************************************************
 * \file xschem_io.cpp
 * \brief Shared Xschem record parser and ROOM Block mapping (format-neutral model).
 *****************************************************************************************/

#include "xschem_io.h"

#include "coord_scale.h"
#include "net.h"
#include "net_name_propagation.h"
#include "pin_retarget.h"
#include "pulse_params.h"
#include "shape.h"
#include "xschem_format.h"
#include "xschem_symbols.h"

#include "block.h"
#include "em_model_netlist.h"
#include "primitive_resolver.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <optional>
#include <set>
#include <map>
#include <sstream>
#include <unordered_map>

namespace room::xschem {
namespace {

double g_dbuPerEditorUnit = kXschemDbuPerEditorUnit;

// A string stream that writes numbers as Xschem files need them in every locale: '.' decimals and
// no digit grouping (streams take the global C++ locale).
std::ostringstream numberStream()
{
    std::ostringstream stream;
    stream.imbue(std::locale::classic());
    return stream;
}

std::string trim(const std::string &value)
{
    std::size_t begin = 0;
    while (begin < value.size() && std::isspace(static_cast<unsigned char>(value[begin]))) {
        ++begin;
    }
    std::size_t end = value.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1]))) {
        --end;
    }
    return value.substr(begin, end - begin);
}

// Qucs .sch often stores "\\n" as two chars in ROOM; Xschem/ngspice then see mos_ttn.
std::string unescapeCStyle(const std::string &text)
{
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\\' && i + 1 < text.size()) {
            switch (text[i + 1]) {
            case 'n':
                out.push_back('\n');
                ++i;
                break;
            case 't':
                out.push_back('\t');
                ++i;
                break;
            case 'r':
                out.push_back('\r');
                ++i;
                break;
            case '\\':
                out.push_back('\\');
                ++i;
                break;
            case '"':
                out.push_back('"');
                ++i;
                break;
            default:
                out.push_back(text[i]);
                break;
            }
        } else {
            out.push_back(text[i]);
        }
    }
    return out;
}

std::string extractWriteRawFile(const std::string &spiceText)
{
    // "write test_inverter.raw" → test_inverter.raw
    const std::string key = "write ";
    const std::size_t pos = spiceText.find(key);
    if (pos == std::string::npos) {
        return {};
    }
    std::size_t i = pos + key.size();
    while (i < spiceText.size() && std::isspace(static_cast<unsigned char>(spiceText[i]))) {
        ++i;
    }
    std::size_t j = i;
    while (j < spiceText.size() && !std::isspace(static_cast<unsigned char>(spiceText[j])) && spiceText[j] != '\r'
           && spiceText[j] != '\n') {
        ++j;
    }
    return spiceText.substr(i, j - i);
}

// Qucs stores "1.2 V"; ngspice rejects "1.2 V" as unknown parameter (v).
std::string normalizeSpiceDeviceValue(const std::string &raw)
{
    std::string s;
    s.reserve(raw.size());
    for (char ch : raw) {
        if (!std::isspace(static_cast<unsigned char>(ch))) {
            s.push_back(ch);
        }
    }
    if (s.size() >= 2) {
        const char last = s.back();
        const char prev = s[s.size() - 2];
        // Strip trailing unit letter when preceded by a digit (1.2V, 10nF, 1kOhm → strip Ohm separately).
        if ((last == 'V' || last == 'v' || last == 'A' || last == 'a' || last == 'F' || last == 'f' || last == 'H'
             || last == 'h')
            && std::isdigit(static_cast<unsigned char>(prev))) {
            s.pop_back();
        } else if (s.size() >= 3 && (s.compare(s.size() - 3, 3, "Ohm") == 0 || s.compare(s.size() - 3, 3, "ohm") == 0)) {
            s.resize(s.size() - 3);
        }
    }
    return s;
}

int countBraceDelta(const std::string &line)
{
    int delta = 0;
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '\\') {
            ++i; // Escaped character, as in Xschem's load_ascii_string.
        } else if (line[i] == '{') {
            ++delta;
        } else if (line[i] == '}') {
            --delta;
        }
    }
    return delta;
}

bool extractBracedToken(const std::string &text, std::size_t &pos, std::string &out)
{
    while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
        ++pos;
    }
    if (pos >= text.size() || text[pos] != '{') {
        return false;
    }
    const std::size_t start = pos;
    int depth = 0;
    for (; pos < text.size(); ++pos) {
        if (text[pos] == '\\') {
            ++pos; // Escaped character, as in Xschem's load_ascii_string.
        } else if (text[pos] == '{') {
            ++depth;
        } else if (text[pos] == '}') {
            --depth;
            if (depth == 0) {
                out = text.substr(start, pos - start + 1);
                ++pos;
                return true;
            }
        }
    }
    return false;
}

bool readDoubleToken(const std::string &text, std::size_t &pos, double &value)
{
    while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos]))) {
        ++pos;
    }
    // Same number syntax as Xschem's %lf reads, including exponents (2e1).
    const char *start = text.c_str() + pos;
    char *end = nullptr;
    const double parsed = strtodC(start, &end);
    if (end == start || !std::isfinite(parsed)) {
        return false;
    }
    pos += static_cast<std::size_t>(end - start);
    value = parsed;
    return true;
}

bool readIntToken(const std::string &text, std::size_t &pos, int &value)
{
    double tmp = 0.0;
    if (!readDoubleToken(text, pos, tmp) || tmp < std::numeric_limits<int>::min() ||
        tmp > std::numeric_limits<int>::max()) {
        return false;
    }
    value = static_cast<int>(tmp);
    return true;
}

bool readCoordToken(const std::string &text, std::size_t &pos, std::int64_t &value)
{
    double coord = 0.0;
    if (!readDoubleToken(text, pos, coord)) {
        return false;
    }
    // Reject values whose database units do not fit in 64 bits.
    const double scale = g_dbuPerEditorUnit > 0.0 ? g_dbuPerEditorUnit : 1.0;
    if (std::fabs(coord * scale) >= 9.0e18) {
        return false;
    }
    value = editorUnitsToDbu(coord, g_dbuPerEditorUnit);
    return true;
}

void writeCoord(std::ostream &out, std::int64_t value, double dbuPerEditorUnit)
{
    const double coord = dbuToEditorUnits(value, dbuPerEditorUnit);
    if (std::fabs(coord - std::llround(coord)) < 1e-9) {
        out << static_cast<std::int64_t>(std::llround(coord));
    } else {
        out << std::setprecision(12) << coord;
    }
}

void writeCoord(std::ostream &out, std::int64_t value)
{
    writeCoord(out, value, g_dbuPerEditorUnit);
}

std::string mapQucsSymbol(const std::string &qucsType)
{
    static const std::unordered_map<std::string, std::string> kMap = {
        {"GND", "gnd.sym"},
        {"Vdc", "vsource.sym"},
        {"Vac", "vsource.sym"},
        {"Vpulse", "vsource.sym"},
        {"Vexp", "vsource.sym"},
        {"Vrect", "vsource.sym"},
        {"Vfile", "vsource_pwl.sym"},
        {"Vpwl", "vsource_pwl.sym"},
        {"Varith", "vsource_arith.sym"},
        {"Idc", "isource.sym"},
        {"Iac", "isource.sym"},
        {"Ipulse", "isource.sym"},
        {"Iexp", "isource.sym"},
        {"Irect", "isource.sym"},
        {"Ifile", "isource_pwl.sym"},
        {"Ipwl", "isource_pwl.sym"},
        {"Iarith", "isource_arith.sym"},
        {"vdd", "analogLib/vdd.sym"},
        {"vss", "analogLib/vss.sym"},
        {"R", "res.sym"},
        {"C", "capa.sym"},
        {"L", "ind.sym"},
        {"INDQ", "ind.sym"},
        {"IProbe", "IProbe.sym"},
        {"VProbe", "ngspice_probe.sym"},
        {"Port", "iopin.sym"},
        // EM / S-parameter TB (Qucs Pac + SP + equations → ngspice)
        {"Pac", "analogLib/Pac.sym"},
        {"NutmegEq", "devices/code_shown.sym"},
        {"SpicePar", "analogLib/SpicePar.sym"},
        {"SpGlobPar", "analogLib/SpGlobPar.sym"},
    };
    const auto it = kMap.find(qucsType);
    if (it != kMap.end()) {
        return it->second;
    }
    if (!qucsType.empty() && qucsType.front() == '.') {
        if (qucsType == ".TR") {
            return "analogLib/TR.sym";
        }
        if (qucsType == ".SP") {
            return "devices/code_shown.sym";
        }
        return "code_shown.sym";
    }
    if (qucsType == "TR") {
        return "analogLib/TR.sym";
    }
    if (qucsType == "INCLSCR" || qucsType == "SpiceLib") {
        return "analogLib/INCLSCR.sym";
    }
    if (qucsType == "launcher") {
        return "analogLib/launcher.sym";
    }
    if (qucsType == "Lib" || qucsType == "Sub") {
        return "qucs_blackbox.sym";
    }
    return "qucs_blackbox.sym";
}

std::string cellStem(const std::string &cellName)
{
    std::string type = cellName;
    const auto slash = type.find_last_of("/\\");
    if (slash != std::string::npos) {
        type = type.substr(slash + 1);
    }
    if (type.size() > 4 && type.compare(type.size() - 4, 4, ".sym") == 0) {
        type.resize(type.size() - 4);
    }
    return type;
}

void addProperty(std::vector<Property> &props, const std::string &name, const std::string &value)
{
    props.push_back({name, value});
}

void setProperty(std::vector<Property> &props, const std::string &name, const std::string &value)
{
    for (Property &prop : props) {
        if (prop.name == name) {
            prop.value = value;
            return;
        }
    }
    addProperty(props, name, value);
}

void replaceSingletonProperty(std::vector<Property> &props, const std::string &name, const std::string &value)
{
    props.erase(std::remove_if(props.begin(), props.end(),
                               [&](const Property &prop) { return prop.name == name; }),
                props.end());
    props.push_back({name, value});
}

const std::string *findProperty(const std::vector<Property> &props, const std::string &name)
{
    for (const Property &prop : props) {
        if (prop.name == name) {
            return &prop.value;
        }
    }
    return nullptr;
}

void setProperty(std::vector<Property> &props, const std::string &name, const std::string &value);

std::optional<std::string> analogLibControllerRef(const Instance &inst);
std::string analogLibControllerCellName(const std::string &primitiveRef);
bool isAnalogLibControllerSymbol(const std::string &cellName);
void annotatePrimitiveReference(Instance &inst);

std::string modelNameFromPrimitiveRef(const std::string &ref)
{
    std::string stem = cellStem(ref);
    for (const char *suffix : {".symbol.room", ".schematic.room", ".symbol.core", ".symbol", ".schematic"}) {
        const std::size_t len = std::strlen(suffix);
        if (stem.size() > len && stem.compare(stem.size() - len, len, suffix) == 0) {
            stem.resize(stem.size() - len);
            break;
        }
    }
    return stem;
}

// Native IHP Xschem uses C {sg13g2_pr/sg13_hv_pmos.sym}. Bare sg13_hv_pmos.sym does not
// resolve: xschemrc puts the PDK *parent* (…/libs.tech/xschem) on pathlist, not sg13g2_pr/.
std::string xschemSymRefFromPrimitiveRef(const std::string &ref)
{
    if (ref.empty()) {
        return {};
    }
    std::string path = ref;
    for (char &ch : path) {
        if (ch == '\\') {
            ch = '/';
        }
    }
    for (const char *suffix : {".symbol.core", ".symbol.room", ".schematic.core", ".schematic.room",
                               ".symbol", ".schematic", ".core"}) {
        const std::size_t len = std::strlen(suffix);
        if (path.size() > len && path.compare(path.size() - len, len, suffix) == 0) {
            path.resize(path.size() - len);
            break;
        }
    }
    if (path.size() < 4 || path.compare(path.size() - 4, 4, ".sym") != 0) {
        path += ".sym";
    }
    // Require lib/cell.sym — bare names stay on the resolvedModel+".sym" fallback.
    if (path.find('/') == std::string::npos) {
        return {};
    }
    return path;
}

bool isPlaceholderLibModel(const std::string &model)
{
    return model.empty() || model == "Lib" || model == "Sub" || model == "SpiceLib";
}

std::string resolveLibCompModel(const Instance &src, const std::string &logicalType)
{
    const std::string stem = cellStem(src.cellName());
    if (logicalType != "Lib" && logicalType != "SpiceLib" && stem != "qucs_blackbox") {
        return logicalType;
    }
    for (const char *key : {"param.1", "qucs.model", "symname"}) {
        if (const std::string *model = findProperty(src.properties(), key)) {
            if (!isPlaceholderLibModel(*model)) {
                return *model;
            }
        }
    }
    if (const std::string *prim = findProperty(src.properties(), "core.primitive"); prim && !prim->empty()) {
        const std::string fromPrim = modelNameFromPrimitiveRef(*prim);
        if (!isPlaceholderLibModel(fromPrim)) {
            return fromPrim;
        }
    }
    return logicalType;
}

bool instanceNeedsQucsExportRemap(const Instance &inst)
{
    if (findProperty(inst.properties(), "qucs.type") != nullptr) {
        return true;
    }
    const std::string stem = cellStem(inst.cellName());
    return stem == "Lib" || stem == "qucs_blackbox" || stem == "Sub" || stem == "Port" || stem == "GND"
        || stem == "Vdc" || stem == "Vpulse" || stem == "INCLSCR" || stem == ".TR" || stem == "TR";
}

Instance instanceForQucsExport(const Instance &src)
{
    std::string logicalType = cellStem(src.cellName());
    if (const std::string *qt = findProperty(src.properties(), "qucs.type"); qt && !qt->empty()) {
        logicalType = *qt;
    }
    // LibComp stores the real model in param.1 (library component name). After a Qucs ROOM
    // save, R/C/Vdc/GND/PDK devices often appear as cellName "Lib" — resolve before mapping.
    std::string resolvedModel = resolveLibCompModel(src, logicalType);

    std::string symbol;
    if (logicalType == ".TR" || logicalType == "TR") {
        // Xschem batch netlist needs a full .control block; analogLib/TR.sym only emits bare .tran.
        symbol = "devices/code_shown.sym";
    } else {
        symbol = mapQucsSymbol(logicalType);
    }
    if (resolvedModel == "Port") {
        // Qucs Port Type: param.1 = analog|in|out|inout → commonLib pin cells.
        // For top-level net naming in Xschem, lab_pin is what propagates lab= onto nets.
        std::string portType = "analog";
        if (const std::string *t = findProperty(src.properties(), "param.1"); t && !t->empty()) {
            portType = *t;
        }
        if (portType == "in") {
            symbol = "ipin.sym";
        } else if (portType == "out") {
            symbol = "opin.sym";
        } else {
            // Default analog Port → lab_pin so Vin/Vdd/Vout show as named nets in Xschem.
            symbol = "lab_pin.sym";
        }
    }
    bool remappedToNativePdk = false;
    if (symbol == "qucs_blackbox.sym" && !isPlaceholderLibModel(resolvedModel) && resolvedModel.front() != '.') {
        // Prefer lib/cell.sym from core.primitive so pathlist (PDK parent of sg13g2_pr)
        // matches native IHP: C {sg13g2_pr/sg13_hv_pmos.sym}. Bare cell.sym misses.
        symbol = resolvedModel + ".sym";
        if (const std::string *prim = findProperty(src.properties(), "core.primitive");
            prim && !prim->empty()) {
            const std::string prefixed = xschemSymRefFromPrimitiveRef(*prim);
            if (!prefixed.empty()) {
                symbol = prefixed;
            }
        }
        remappedToNativePdk = true;
    }

    Transform xf = src.transform();
    const bool hasQucsPlacement = findProperty(src.properties(), "rotate") != nullptr
        || findProperty(src.properties(), "mirror") != nullptr;
    if (hasQucsHistoricalSourceRotate(resolvedModel) && hasQucsPlacement) {
        const int mirror = findProperty(src.properties(), "mirror")
            ? std::stoi(*findProperty(src.properties(), "mirror"))
            : 0;
        const int rotateField = findProperty(src.properties(), "rotate")
            ? std::stoi(*findProperty(src.properties(), "rotate"))
            : 1;
        xf.orient = orientFromQucsSourcePlacement(mirror, rotateField);
    } else if (remappedToNativePdk && qucsLibNeedsEwToNsCompensate(resolvedModel) && hasQucsPlacement) {
        // Qucs IHP LibComp artwork is east–west; native Xschem/ROOM PDK symbols are north–south.
        // Only apply when Qucs rotate/mirror props are present. Xschem-origin ROOM already stores
        // native Orient — defaulting missing rotate to 0 was forcing R90 and breaking round-trip
        // (e.g. dantenna rot 2 → 1) whenever fromQucs was inferred from GND/Vdc on the same sheet.
        const int mirror = findProperty(src.properties(), "mirror")
            ? std::stoi(*findProperty(src.properties(), "mirror"))
            : 0;
        const int rotateField = findProperty(src.properties(), "rotate")
            ? std::stoi(*findProperty(src.properties(), "rotate"))
            : 0;
        xf.orient = orientFromQucsLibToNativePdk(mirror, rotateField);
    }
    Instance inst(symbol, xf);

    if (const std::string *name = findProperty(src.properties(), "name")) {
        addProperty(inst.properties(), "name", *name);
    }

    // Qucs Port net name lives in param.0; Xschem pins need lab=.
    if (resolvedModel == "Port") {
        std::string lab;
        if (const std::string *p0 = findProperty(src.properties(), "param.0"); p0 && !p0->empty()) {
            lab = *p0;
        }
        if (!lab.empty() && !isAnonymousNetLabel(lab)) {
            addProperty(inst.properties(), "lab", lab);
        }
        addProperty(inst.properties(), "sig_type", "std_logic");
    }

    if (symbol == "gnd.sym" || symbol == "GND.sym" || symbol == "analogLib/GND.sym"
        || resolvedModel == "GND") {
        // ngspice global ground is node 0 (stock devices/gnd.sym). Qucs lab "GND" is display-only.
        addProperty(inst.properties(), "lab", "0");
    }

    if (symbol == "Pac.sym" || symbol == "analogLib/Pac.sym" || resolvedModel == "Pac") {
        // Qucs Pac → ngspice RF VSRC port (manual 4.1.11): Vn n+ n- portnum n z0 R
        // Equals-form (portnum=1) is rejected by some builds; use space-separated tokens.
        std::string num = "1";
        std::string z0 = "50";
        if (const std::string *p0 = findProperty(src.properties(), "param.0"); p0 && !p0->empty()) {
            num = *p0;
        }
        if (const std::string *p1 = findProperty(src.properties(), "param.1"); p1 && !p1->empty()) {
            z0 = normalizeSpiceDeviceValue(*p1); // "50 Ohm" → "50"
        }
        addProperty(inst.properties(), "num", num);
        addProperty(inst.properties(), "z0", z0);
        // Port 1 driven (ac 1); other ports ac 0 — required for .sp.
        addProperty(inst.properties(), "ac", (num == "1") ? "1" : "0");
        if (!findProperty(inst.properties(), "name")) {
            addProperty(inst.properties(), "name", "P" + num);
        }
    } else if (symbol == "qucs_blackbox.sym") {
        addProperty(inst.properties(), "symname", resolvedModel);
    } else if (symbol == "qucs_directive.sym" || symbol == "code_shown.sym" || symbol == "devices/code_shown.sym") {
        // Xschem code_shown / directive: spice text via @value (type=netlist_commands).
        if (resolvedModel == "INCLSCR" || resolvedModel == "SpiceLib") {
            if (const std::string *code = findProperty(src.properties(), "param.0")) {
                std::string libLine = unescapeCStyle(*code);
                if (libLine.size() >= 4 && libLine.compare(0, 4, ".LIB") == 0) {
                    libLine.replace(1, 3, "lib");
                }
                while (!libLine.empty() && (libLine.back() == '\n' || libLine.back() == '\r' || libLine.back() == ' ')) {
                    libLine.pop_back();
                }
                addProperty(inst.properties(), "value", libLine);
            }
            addProperty(inst.properties(), "only_toplevel", "true");
        } else if (resolvedModel == ".SP" || logicalType == ".SP") {
            // Qucs .SP → ngspice `sp` (S-parameter sweep for Pac + lookalike DUT).
            std::string type = "lin";
            std::string start = "100Meg";
            std::string stop = "100G";
            std::string points = "101";
            if (const std::string *t = findProperty(src.properties(), "param.0"); t && !t->empty()) {
                type = *t;
                for (char &c : type) {
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                }
            }
            auto qucsFreqToSpice = [](std::string f) {
                // "100 MHz" → "100Meg", "100 GHz" → "100G"
                while (!f.empty() && (f.back() == ' ' || f.back() == '\t')) {
                    f.pop_back();
                }
                const auto sp = f.find(' ');
                std::string num = sp == std::string::npos ? f : f.substr(0, sp);
                std::string unit = sp == std::string::npos ? "" : f.substr(sp + 1);
                for (char &c : unit) {
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                }
                if (unit == "hz") {
                    return num;
                }
                if (unit == "khz") {
                    return num + "k";
                }
                if (unit == "mhz") {
                    return num + "Meg";
                }
                if (unit == "ghz") {
                    return num + "G";
                }
                return normalizeSpiceDeviceValue(f);
            };
            if (const std::string *s = findProperty(src.properties(), "param.1"); s && !s->empty()) {
                start = qucsFreqToSpice(*s);
            }
            if (const std::string *s = findProperty(src.properties(), "param.2"); s && !s->empty()) {
                stop = qucsFreqToSpice(*s);
            }
            if (const std::string *s = findProperty(src.properties(), "param.3"); s && !s->empty()) {
                points = *s;
            }
            if (type != "log" && type != "lin" && type != "dec" && type != "oct") {
                type = "lin";
            }
            // Qucs Type log/lin → ngspice .sp dec/lin (there is no `sp log`).
            // Qucs Points=N is TOTAL points across Start..Stop; ngspice `sp dec N`
            // is points *per decade*. Convert so LibMan matches Qucs density.
            if (type == "log") {
                type = "dec";
                try {
                    auto spiceToHz = [](std::string f) -> double {
                        while (!f.empty() && (f.back() == ' ' || f.back() == '\t')) {
                            f.pop_back();
                        }
                        double mult = 1.0;
                        auto ends = [&](const char *suf) {
                            const size_t n = std::strlen(suf);
                            return f.size() >= n
                                && f.compare(f.size() - n, n, suf) == 0;
                        };
                        if (ends("Meg") || ends("meg")) {
                            mult = 1e6;
                            f.resize(f.size() - 3);
                        } else if (ends("G") || ends("g")) {
                            mult = 1e9;
                            f.pop_back();
                        } else if (ends("k") || ends("K")) {
                            mult = 1e3;
                            f.pop_back();
                        } else if (ends("M") || ends("m")) {
                            // bare M = mega in SPICE for frequency contexts we emit
                            mult = 1e6;
                            f.pop_back();
                        }
                        return stodC(f) * mult;
                    };
                    const double f1 = spiceToHz(start);
                    const double f2 = spiceToHz(stop);
                    const int total = std::max(2, std::stoi(points));
                    if (f1 > 0.0 && f2 > f1) {
                        const double decades = std::log10(f2 / f1);
                        if (decades > 1e-9) {
                            const int perDec =
                                std::max(2, static_cast<int>(std::lround((total - 1) / decades)));
                            points = std::to_string(perDec);
                        }
                    }
                } catch (...) {
                    // keep Qucs Points as-is if parse fails
                }
            }
            addProperty(inst.properties(), "value",
                        std::string(".control\nsp ") + type + " " + points + " " + start + " " + stop
                            + "\nwrite testbench_sp.raw\n.endc");
            addProperty(inst.properties(), "only_toplevel", "true");
        } else if (resolvedModel == "NutmegEq" || logicalType == "NutmegEq") {
            // Post-process equations; keep as comments + let lines for ngspice.
            std::ostringstream eq = numberStream();
            eq << "* Qucs NutmegEq (S-param post)\n.control\n";
            for (int i = 1; i < 16; ++i) {
                const std::string key = "param." + std::to_string(i);
                const std::string *line = findProperty(src.properties(), key);
                if (!line || line->empty()) {
                    continue;
                }
                eq << "let " << *line << '\n';
            }
            eq << ".endc\n";
            addProperty(inst.properties(), "value", eq.str());
            addProperty(inst.properties(), "only_toplevel", "true");
        } else if (!resolvedModel.empty() && (resolvedModel.front() == '.' || resolvedModel == "TR")) {
            if (resolvedModel == ".TR" || resolvedModel == "TR") {
                std::string stop = "2u";
                if (const std::string *s = findProperty(src.properties(), "param.2"); s && !s->empty()) {
                    stop = *s;
                }
                addProperty(inst.properties(), "value",
                            std::string(".control\nsave all\ntran 50n ") + stop
                                + "\nwrite test_inverter.raw\n.endc");
            } else if (const std::string *code = findProperty(src.properties(), "param.0")) {
                addProperty(inst.properties(), "value", unescapeCStyle(*code));
            } else {
                addProperty(inst.properties(), "value", resolvedModel);
            }
            addProperty(inst.properties(), "only_toplevel", "true");
        }
    } else if (symbol == "vsource.sym" || symbol == "isource.sym" || symbol == "res.sym" || symbol == "capa.sym" ||
               symbol == "ind.sym" || symbol == "vsource_pwl.sym" || symbol == "isource_pwl.sym" ||
               symbol == "vsource_arith.sym" || symbol == "isource_arith.sym" || symbol == "gnd.sym") {
        if (logicalType == "Lib") {
            // LibComp device params start at param.2 (0=lib, 1=model).
            if (const std::string *value = findProperty(src.properties(), "param.2")) {
                addProperty(inst.properties(), "value", *value);
            }
        } else if (resolvedModel == "Vpulse" || resolvedModel == "Ipulse") {
            if (std::optional<std::string> pulse = buildPulseSpiceValue(src.properties())) {
                addProperty(inst.properties(), "value", std::move(*pulse));
            }
        } else if (const std::string *value = findProperty(src.properties(), "param.0")) {
            // Vdc "1.2 V" → "1.2" so ngspice does not see unknown parameter (v).
            if (symbol == "vsource.sym" || symbol == "isource.sym" || symbol == "res.sym" || symbol == "capa.sym"
                || symbol == "ind.sym") {
                addProperty(inst.properties(), "value", normalizeSpiceDeviceValue(*value));
            } else {
                addProperty(inst.properties(), "value", *value);
            }
        } else if (const std::string *value = findProperty(src.properties(), "value")) {
            addProperty(inst.properties(), "value", *value);
        } else if (logicalType == "Vdc" || resolvedModel == "Vdc") {
            if (const std::string *name = findProperty(src.properties(), "name"); name && *name == "Vdd") {
                addProperty(inst.properties(), "value", "1.2");
            }
        }
    } else if (symbol == "SpicePar.sym" || symbol == "analogLib/SpicePar.sym"
               || symbol == "SpGlobPar.sym" || symbol == "analogLib/SpGlobPar.sym") {
        if (const std::string *value = findProperty(src.properties(), "value")) {
            addProperty(inst.properties(), "value", *value);
        } else if (const std::string *code = findProperty(src.properties(), "param.0")) {
            addProperty(inst.properties(), "value", *code);
        }
        addProperty(inst.properties(), "only_toplevel", "true");
    } else if (symbol == "INCLSCR.sym" || symbol == "analogLib/INCLSCR.sym") {
        if (const std::string *value = findProperty(src.properties(), "value")) {
            addProperty(inst.properties(), "value", *value);
        } else if (const std::string *code = findProperty(src.properties(), "param.0")) {
            std::string libLine = unescapeCStyle(*code);
            if (libLine.size() >= 4 && libLine.compare(0, 4, ".LIB") == 0) {
                libLine.replace(1, 3, "lib");
            }
            while (!libLine.empty() && (libLine.back() == '\n' || libLine.back() == '\r' || libLine.back() == ' ')) {
                libLine.pop_back();
            }
            addProperty(inst.properties(), "value", libLine);
        }
        addProperty(inst.properties(), "only_toplevel", "true");
    } else if (symbol == "TR.sym" || symbol == "analogLib/TR.sym") {
        if (const std::string *value = findProperty(src.properties(), "value")) {
            addProperty(inst.properties(), "value", *value);
        } else if (logicalType == ".TR" || logicalType == "TR" || resolvedModel == ".TR" || resolvedModel == "TR") {
            std::string stop = "2u";
            if (const std::string *s = findProperty(src.properties(), "param.2"); s && !s->empty()) {
                stop = *s;
            }
            addProperty(inst.properties(), "value",
                        std::string(".control\nsave all\ntran 50n ") + stop + "\nwrite test_inverter.raw\n.endc");
        }
        addProperty(inst.properties(), "only_toplevel", "true");
    } else if (symbol == "launcher.sym" || symbol == "analogLib/launcher.sym") {
        for (const char *key : {"descr", "tclcommand"}) {
            if (const std::string *val = findProperty(src.properties(), key)) {
                addProperty(inst.properties(), key, *val);
            }
        }
    }

    addProperty(inst.properties(), "qucs.type", logicalType);
    if (resolvedModel != logicalType) {
        addProperty(inst.properties(), "qucs.model", resolvedModel);
    }
    if (const std::string *rot = findProperty(src.properties(), "rotate")) {
        addProperty(inst.properties(), "rotate", *rot);
    }
    if (const std::string *mir = findProperty(src.properties(), "mirror")) {
        addProperty(inst.properties(), "mirror", *mir);
    }
    if (const std::optional<std::string> controllerRef = analogLibControllerRef(src)) {
        Instance rebadged(analogLibControllerCellName(*controllerRef), inst.transform());
        rebadged.properties() = inst.properties();
        setProperty(rebadged.properties(), "core.primitive", *controllerRef);
        inst = std::move(rebadged);
    } else if (const std::string *corePrim = findProperty(src.properties(), "core.primitive")) {
        addProperty(inst.properties(), "core.primitive", *corePrim);
    } else {
        annotatePrimitiveReference(inst);
    }
    return inst;
}

// Xschem reads attribute text in two passes. Pass 1 (load_ascii_string) unescapes the
// whole {...} block: a backslash keeps the next character. Pass 2 (get_tok_value) splits
// the result into name=value pairs and unescapes each value: double quotes group, a
// backslash keeps the next character. Writing applies the same passes in reverse.

// Separators between Xschem attributes (token.c's SPACE).
bool isAttrSpace(char ch)
{
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == ';';
}

void skipAttrWhitespace(const std::string &body, std::size_t &pos)
{
    while (pos < body.size() && isAttrSpace(body[pos])) {
        ++pos;
    }
}

// Pass 1 when reading: undoes escapeAttrBlock.
std::string unescapeAttrBlock(const std::string &body)
{
    std::string out;
    for (std::size_t i = 0; i < body.size(); ++i) {
        if (body[i] == '\\' && i + 1 < body.size()) {
            ++i;
        }
        out.push_back(body[i]);
    }
    return out;
}

// Pass 1 when writing, as Xschem's save_ascii_string.
std::string escapeAttrBlock(const std::string &body)
{
    std::string out;
    for (const char ch : body) {
        if (ch == '\\' || ch == '{' || ch == '}') {
            out.push_back('\\');
        }
        out.push_back(ch);
    }
    return out;
}

// Pass 2 when reading: one value, as Xschem's get_tok_value without quotes.
std::string readAttrValue(const std::string &body, std::size_t &pos)
{
    skipAttrWhitespace(body, pos);
    std::string value;
    bool quote = false;
    bool escape = false;
    for (; pos < body.size(); ++pos) {
        const char ch = body[pos];
        if (isAttrSpace(ch) && !quote && !escape) {
            break;
        }
        if (escape || (ch != '\\' && ch != '"')) {
            value.push_back(ch);
        }
        if (ch == '"' && !escape) {
            quote = !quote;
        }
        escape = ch == '\\' && !escape;
    }
    return value;
}

bool attrValueNeedsQuotes(const std::string &value)
{
    return value.empty() || std::any_of(value.begin(), value.end(), [](char ch) {
               return isAttrSpace(ch) || ch == '"' || ch == '\\';
           });
}

// Pass 2 when writing: escapes what readAttrValue unescapes.
std::string quoteAttrValue(const std::string &value)
{
    std::string out = "\"";
    for (const char ch : value) {
        if (ch == '"' || ch == '\\') {
            out.push_back('\\');
        }
        out.push_back(ch);
    }
    out.push_back('"');
    return out;
}

void parseAttrBlock(const std::string &block, std::vector<Property> &props)
{
    if (block.size() < 2 || block.front() != '{' || block.back() != '}') {
        return;
    }
    std::string body = unescapeAttrBlock(block.substr(1, block.size() - 2));
    for (char &ch : body) {
        if (ch == '\r') {
            ch = '\n';
        }
    }
    std::size_t pos = 0;
    while (pos < body.size()) {
        skipAttrWhitespace(body, pos);
        if (pos >= body.size()) {
            break;
        }
        const std::size_t eq = body.find('=', pos);
        if (eq == std::string::npos) {
            break;
        }
        const std::string name = trim(body.substr(pos, eq - pos));
        pos = eq + 1;
        const std::string value = readAttrValue(body, pos);
        if (!name.empty()) {
            addProperty(props, name, value);
        }
    }
}

std::string formatAttrBlock(const std::vector<Property> &props)
{
    std::ostringstream oss;
    for (std::size_t i = 0; i < props.size(); ++i) {
        if (i > 0) {
            oss << ' ';
        }
        oss << props[i].name << '=';
        if (attrValueNeedsQuotes(props[i].value)) {
            oss << quoteAttrValue(props[i].value);
        } else {
            oss << props[i].value;
        }
    }
    return '{' + escapeAttrBlock(oss.str()) + '}';
}

struct PointKey {
    std::int64_t x = 0;
    std::int64_t y = 0;
    bool operator==(const PointKey &other) const { return x == other.x && y == other.y; }
};

struct PointKeyHash {
    std::size_t operator()(const PointKey &key) const
    {
        return std::hash<std::int64_t>{}(key.x) ^ (std::hash<std::int64_t>{}(key.y) << 1);
    }
};

class UnionFind {
public:
    PointKey find(PointKey key)
    {
        auto it = parent_.find(key);
        if (it == parent_.end()) {
            parent_[key] = key;
            return key;
        }
        if (it->second.x != key.x || it->second.y != key.y) {
            it->second = find(it->second);
        }
        return it->second;
    }
    void unite(PointKey a, PointKey b)
    {
        a = find(a);
        b = find(b);
        if (a.x == b.x && a.y == b.y) {
            return;
        }
        parent_[b] = a;
    }

private:
    std::unordered_map<PointKey, PointKey, PointKeyHash> parent_;
};

struct WireRec {
    std::int64_t x1 = 0;
    std::int64_t y1 = 0;
    std::int64_t x2 = 0;
    std::int64_t y2 = 0;
    std::string label;
};

std::uint32_t ensureLayer(CellContent &content, const std::string &name, LayerPurpose purpose)
{
    for (const LayerSpec &layer : content.layers()) {
        if (layer.name == name) {
            return layer.layerNum;
        }
    }
    LayerSpec spec;
    spec.layerNum = static_cast<std::uint16_t>(content.layers().size());
    spec.dataType = 0;
    spec.name = name;
    spec.purpose = purpose;
    content.layers().push_back(spec);
    return spec.layerNum;
}

LayerPurpose layerPurpose(const CellContent &content, std::uint32_t layerId)
{
    // Shapes store an index into content.layers() (see findOrAddViewLayer). Prefer that.
    // Fall back to layerNum match for older files that stored GDS layer numbers.
    if (layerId < content.layers().size()) {
        return content.layers()[layerId].purpose;
    }
    for (const LayerSpec &layer : content.layers()) {
        if (layer.layerNum == layerId) {
            return layer.purpose;
        }
    }
    return LayerPurpose::Drawing;
}

std::uint32_t shapeLayerId(const Shape &shape)
{
    switch (shape.type()) {
    case Shape::Type::Rect: return shape.rect()->layerId;
    case Shape::Type::Polygon: return shape.polygon()->layerId;
    case Shape::Type::Path: return shape.path()->layerId;
    case Shape::Type::Text: return shape.text()->layerId;
    case Shape::Type::Arc: return shape.arc()->layerId;
    }
    return 0;
}

// Xschem's touch rule: a point on the segment, ends included.
bool touches(const WireRec &wire, const PointKey &p)
{
    const __int128 cross = static_cast<__int128>(wire.x2 - wire.x1) * (p.y - wire.y1) -
                           static_cast<__int128>(wire.y2 - wire.y1) * (p.x - wire.x1);
    return cross == 0 && p.x >= std::min(wire.x1, wire.x2) && p.x <= std::max(wire.x1, wire.x2) &&
           p.y >= std::min(wire.y1, wire.y2) && p.y <= std::max(wire.y1, wire.y2);
}

// Calls hit(i, w) for each points[i] and one wire w it lies on, per line through the point: wires
// of one row (or column) that share a point overlap and are joined anyway. Horizontal and vertical
// wires are swept per line; diagonal ones are rare and checked one by one.
template <typename Hit>
void forEachTouch(const std::vector<WireRec> &wires, const std::vector<PointKey> &points, Hit hit)
{
    struct Span {
        std::int64_t from, to;
        std::size_t wire;
    };
    using Ends = std::vector<std::pair<std::int64_t, std::size_t>>;
    std::map<std::int64_t, std::vector<Span>> rows, columns;
    std::map<std::int64_t, Ends> rowPoints, columnPoints;
    std::vector<std::size_t> diagonals;
    for (std::size_t i = 0; i < wires.size(); ++i) {
        const WireRec &w = wires[i];
        if (w.y1 == w.y2) rows[w.y1].push_back({std::min(w.x1, w.x2), std::max(w.x1, w.x2), i});
        else if (w.x1 == w.x2) columns[w.x1].push_back({std::min(w.y1, w.y2), std::max(w.y1, w.y2), i});
        else diagonals.push_back(i);
    }
    for (std::size_t i = 0; i < points.size(); ++i) {
        rowPoints[points[i].y].push_back({points[i].x, i});
        columnPoints[points[i].x].push_back({points[i].y, i});
    }
    auto sweep = [&](std::vector<Span> &spans, Ends &ends) {
        std::sort(spans.begin(), spans.end(), [](const Span &a, const Span &b) { return a.from < b.from; });
        std::sort(ends.begin(), ends.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        std::size_t next = 0;
        const Span *reach = nullptr; // the started span reaching furthest
        for (const auto &[position, point] : ends) {
            for (; next < spans.size() && spans[next].from <= position; ++next)
                if (!reach || spans[next].to > reach->to) reach = &spans[next];
            if (reach && reach->to >= position) hit(point, reach->wire);
        }
    };
    for (auto &[y, spans] : rows) sweep(spans, rowPoints[y]);
    for (auto &[x, spans] : columns) sweep(spans, columnPoints[x]);
    for (const std::size_t d : diagonals)
        for (std::size_t i = 0; i < points.size(); ++i)
            if (touches(wires[d], points[i])) hit(i, d);
}

// "(x, y)" in editor units, for messages.
std::string pointText(const PointKey &p)
{
    std::ostringstream at = numberStream();
    writeCoord(at << '(', p.x);
    writeCoord(at << ", ", p.y);
    at << ')';
    return at.str();
}

// Nets of a schematic read without symbols: wires joined at shared endpoints.
void buildNetsFromWires(const std::vector<WireRec> &wires, Block &block)
{
    if (wires.empty()) {
        return;
    }
    UnionFind uf;
    std::unordered_map<PointKey, std::string, PointKeyHash> rootLabels;
    for (const WireRec &wire : wires) {
        uf.unite({wire.x1, wire.y1}, {wire.x2, wire.y2});
        if (!wire.label.empty()) {
            rootLabels[uf.find({wire.x1, wire.y1})] = wire.label;
        }
    }
    std::unordered_map<PointKey, std::vector<PointKey>, PointKeyHash> groups;
    for (const WireRec &wire : wires) {
        const PointKey root = uf.find({wire.x1, wire.y1});
        groups[root].push_back({wire.x1, wire.y1});
        groups[root].push_back({wire.x2, wire.y2});
    }
    int anonymous = 0;
    for (auto &entry : groups) {
        std::string netName = rootLabels.count(entry.first) ? rootLabels[entry.first]
                                                            : ("N$" + std::to_string(++anonymous));
        Net net(netName);
        std::unordered_map<PointKey, bool, PointKeyHash> seen;
        for (const PointKey &pt : entry.second) {
            if (seen[pt]) {
                continue;
            }
            seen[pt] = true;
            net.terms().emplace_back(netName, 0, Point{pt.x, pt.y});
        }
        block.nets().push_back(std::move(net));
    }
}

// Nets of a schematic read with symbols, as the netlister named them: per net its wire ends and the
// instance pins that connect. Nets come in order of first appearance (wires, then pins).
void buildNetsFromNetlist(const XschemNets &nets, const std::vector<WireRec> &wires, Block &block)
{
    std::vector<NamedPoint> points;
    for (std::size_t i = 0; i < wires.size(); ++i) {
        const std::string &net = nets.wires.at(i);
        if (net.empty()) continue; // spice_ignore: connects nothing
        points.push_back({Point{wires[i].x1, wires[i].y1}, net});
        points.push_back({Point{wires[i].x2, wires[i].y2}, net});
    }
    for (const XschemNets::Pin &pin : nets.pins) points.push_back({pin.at, pin.net});
    for (Net &net : netsByName(points)) block.nets().push_back(std::move(net));
}

bool labelOrPinType(const std::string &type) { return type == "label" || type == "ipin" || type == "opin" || type == "iopin"; }

// Xschem's netlister (netlist.c prepare_netlist_structs) on one schematic: labels and pins name
// what they touch, then unnamed wires and instance pins get #netN. A name meeting another name is a
// short (Xschem's signal_short) and throws, except a pin where wires cross and one of them is
// unnamed: like Xschem, it keeps the net that named it first, and Xschem reports the short when
// netlisting. Propagation uses a work stack, not recursion, so long wire chains do not overflow the
// call stack.
class Netlister {
public:
    struct Instance {
        std::string name, type, lab;
        std::vector<PointKey> at;
        std::vector<std::string> pinNames;
        std::vector<std::string> node; // empty = unnamed
        bool ignored = false, shorted = false, passThrough = false;
    };
    struct Wire {
        WireRec geometry;
        bool ignored = false; // spice_ignore: Xschem's netlister skips it (skip_wire)
        std::string node;
    };

    Netlister(std::vector<Instance> instances, std::vector<Wire> wires) : inst_(std::move(instances)), wire_(std::move(wires))
    {
        std::vector<PointKey> ends, pins;
        std::vector<std::pair<std::size_t, std::size_t>> pinOf;
        std::vector<WireRec> geometry;
        std::vector<std::size_t> wireOf; // geometry index -> wire index; skipped wires touch nothing
        for (std::size_t k = 0; k < wire_.size(); ++k) {
            if (wire_[k].ignored) continue;
            const WireRec &w = wire_[k].geometry;
            geometry.push_back(w);
            wireOf.push_back(k);
            ends.push_back({w.x1, w.y1});
            ends.push_back({w.x2, w.y2});
        }
        for (std::size_t i = 0; i < inst_.size(); ++i) {
            for (std::size_t p = 0; p < inst_[i].at.size(); ++p) {
                pinsAt_[inst_[i].at[p]].push_back({i, p});
                pins.push_back(inst_[i].at[p]);
                pinOf.push_back({i, p});
            }
        }
        wiresOf_.resize(inst_.size());
        for (std::size_t i = 0; i < inst_.size(); ++i) wiresOf_[i].resize(inst_[i].at.size());
        touching_.resize(wire_.size());
        pinsOn_.resize(wire_.size());
        forEachTouch(geometry, ends, [&](std::size_t end, std::size_t g) {
            const std::size_t a = wireOf[end / 2], b = wireOf[g];
            if (a == b) return;
            touching_[a].insert({b, ends[end]});
            touching_[b].insert({a, ends[end]});
        });
        forEachTouch(geometry, pins, [&](std::size_t pin, std::size_t g) {
            pinsOn_[wireOf[g]].push_back(pinOf[pin]);
            wiresOf_[pinOf[pin].first][pinOf[pin].second].push_back(wireOf[g]);
        });
    }

    // Names every wire and instance pin, in Xschem's order of naming.
    void run()
    {
        for (std::size_t i = 0; i < inst_.size(); ++i) {
            Instance &n = inst_[i];
            if (n.ignored || n.at.empty() || !labelOrPinType(n.type)) continue;
            if (n.lab.find("expr(") != std::string::npos || n.lab.find("expr_eng(") != std::string::npos)
                throw std::runtime_error("Label " + n.name + " names its net with an expression (" + n.lab + "), which only Xschem can evaluate");
            n.node[0] = n.lab;
            if (n.lab.empty()) continue;
            used_.insert(n.lab);
            propagate({{Step::AttachedNets, i, 0}, {Step::AttachedInst, i, 0}});
        }
        for (std::size_t k = 0; k < wire_.size(); ++k) {
            if (wire_[k].ignored || !wire_[k].node.empty()) continue;
            wire_[k].node = unnamed();
            propagate({{Step::WireCheck, k, 0}});
        }
        for (std::size_t i = 0; i < inst_.size(); ++i) {
            if (inst_[i].ignored) continue;
            for (std::size_t p = 0; p < inst_[i].at.size(); ++p) {
                if (!inst_[i].node[p].empty()) continue;
                setNode(i, p, unnamed());
                propagate({{Step::AttachedInst, i, p}});
            }
        }
    }

    // Whether pin p of instance i connects to anything: a wire, or a pin of another instance.
    bool connected(std::size_t i, std::size_t p) const
    {
        if (!wiresOf_[i][p].empty()) return true;
        const auto &here = pinsAt_.at(inst_[i].at[p]);
        return std::any_of(here.begin(), here.end(), [&](const auto &other) { return other.first != i; });
    }

    const std::vector<Instance> &instances() const { return inst_; }
    const std::vector<Wire> &wires() const { return wire_; }

private:
    // One of netlist.c's propagation calls, for a wire (a = wire) or an instance pin (a, b).
    struct Step {
        enum Kind { WireCheck, InstCheck, AttachedNets, AttachedInst } kind;
        std::size_t a, b;
    };

    // Runs `steps` (first one first) and every step they lead to, depth first as Xschem recurses.
    void propagate(std::initializer_list<Step> steps)
    {
        std::vector<Step> stack(std::rbegin(steps), std::rend(steps));
        const auto push = [&](std::initializer_list<Step> next) { stack.insert(stack.end(), std::rbegin(next), std::rend(next)); };
        while (!stack.empty()) {
            const Step s = stack.back();
            stack.pop_back();
            switch (s.kind) {
            case Step::WireCheck: wirecheck(s.a, push); break;
            case Step::InstCheck: instcheck(s.a, s.b, push); break;
            case Step::AttachedNets: nameAttachedNets(s.a, s.b, push); break;
            case Step::AttachedInst: nameAttachedInst(s.a, s.b, push); break;
            }
        }
    }

    // signal_short: Xschem reports it and goes on; ROOM cannot store one point on two nets.
    [[noreturn]] static void refuseShort(const std::string &a, const std::string &b, const PointKey &at)
    {
        throw std::runtime_error("Nets " + std::min(a, b) + " and " + std::max(a, b) + " are shorted at " + pointText(at) +
                                 ": a short Xschem also reports; rename a label or move a wire or pin");
    }

    std::string unnamed()
    {
        do ++counter_; while (used_.count("net" + std::to_string(counter_)));
        const std::string name = "#net" + std::to_string(counter_);
        used_.insert(name);
        return name;
    }

    // set_inst_node: a label or pin without a lab takes the name it gets (without '#'); run()'s label
    // loop reads it back when it reaches that label, as Xschem's does.
    void setNode(std::size_t i, std::size_t p, const std::string &name)
    {
        Instance &n = inst_[i];
        n.node[p] = name;
        used_.insert(name);
        if (p == 0 && labelOrPinType(n.type) && n.lab.empty()) n.lab = name[0] == '#' ? name.substr(1) : name;
    }

    // name_attached_nets: wires touching pin p of instance i take its name.
    template <typename Push>
    void nameAttachedNets(std::size_t i, std::size_t p, Push push)
    {
        const std::string &name = inst_[i].node[p];
        for (const std::size_t w : wiresOf_[i][p]) {
            if (!wire_[w].node.empty()) {
                if (wire_[w].node != name) refuseShort(wire_[w].node, name, inst_[i].at[p]);
                continue;
            }
            wire_[w].node = name;
            push({{Step::WireCheck, w, 0}});
        }
    }

    // name_attached_inst: pins of other instances on the point of pin p of instance i take its name.
    template <typename Push>
    void nameAttachedInst(std::size_t i, std::size_t p, Push push)
    {
        const std::string &name = inst_[i].node[p];
        for (const auto &[n, q] : pinsAt_.at(inst_[i].at[p])) {
            if (n == i) continue;
            if (!inst_[n].node[q].empty()) {
                if (inst_[n].node[q] != name) refuseShort(inst_[n].node[q], name, inst_[i].at[p]);
                continue;
            }
            setNode(n, q, name);
            push({{Step::InstCheck, n, q}});
        }
    }

    // wirecheck: the name of wire k reaches the pins on it and the wires touching it.
    template <typename Push>
    void wirecheck(std::size_t k, Push push)
    {
        const std::string &name = wire_[k].node;
        for (const auto &[n, q] : pinsOn_[k]) {
            if (!inst_[n].node[q].empty()) {
                // A pin where wires cross keeps the net that named it first (a label's before a made-up
                // one), as in Xschem; only two label names meeting there is a short we refuse.
                if (inst_[n].node[q] != name && !generatedNetName(inst_[n].node[q]) && !generatedNetName(name))
                    refuseShort(inst_[n].node[q], name, inst_[n].at[q]);
                continue;
            }
            setNode(n, q, name);
            push({{Step::InstCheck, n, q}});
        }
        for (const auto &[w, at] : touching_[k]) {
            if (!wire_[w].node.empty()) {
                if (wire_[w].node != name) refuseShort(wire_[w].node, name, at);
                continue;
            }
            wire_[w].node = name;
            push({{Step::WireCheck, w, 0}});
        }
    }

    // instcheck: a pass-through instance hands the name of pin p to its pins of the same name
    // (all its pins when shorted).
    template <typename Push>
    void instcheck(std::size_t i, std::size_t p, Push push)
    {
        Instance &n = inst_[i];
        if (n.ignored) return;
        if (n.type == "bus_tap" && n.at.size() > 1 && p == 1)
            throw std::runtime_error("Bus tap " + n.name + " is not supported: its net name depends on bus slicing only Xschem does");
        if (!n.shorted && !n.passThrough) return;
        for (std::size_t j = 0; j < n.at.size(); ++j) {
            if (j == p || (!n.shorted && n.pinNames[j] != n.pinNames[p])) continue;
            if (!n.node[j].empty()) {
                if (n.node[j] != n.node[p]) refuseShort(n.node[j], n.node[p], n.at[j]);
                continue;
            }
            setNode(i, j, n.node[p]);
            push({{Step::AttachedNets, i, j}, {Step::AttachedInst, i, j}});
        }
    }

    struct Touch {
        std::size_t wire;
        PointKey at; // a point where the two wires touch
        bool operator<(const Touch &other) const { return wire < other.wire; }
    };

    std::vector<Instance> inst_;
    std::vector<Wire> wire_;
    std::unordered_map<PointKey, std::vector<std::pair<std::size_t, std::size_t>>, PointKeyHash> pinsAt_;
    std::vector<std::vector<std::vector<std::size_t>>> wiresOf_; // per instance and pin: wires it lies on
    std::vector<std::set<Touch>> touching_;                       // per wire: wires touching it
    std::vector<std::vector<std::pair<std::size_t, std::size_t>>> pinsOn_; // per wire: (instance, pin) on it
    std::set<std::string> used_;
    int counter_ = 0;
};


void parseVersionRecord(const std::string &raw, SourceInfo &info)
{
    std::size_t pos = 1;
    std::string block;
    if (!extractBracedToken(raw, pos, block)) {
        return;
    }
    info.setFormat("xschem");
    if (block.size() < 2) {
        return;
    }
    const std::string body = block.substr(1, block.size() - 2);
    const std::size_t firstLineEnd = body.find('\n');
    const std::string firstLine = firstLineEnd == std::string::npos ? body : body.substr(0, firstLineEnd);
    std::istringstream header(firstLine);
    std::string token;
    while (header >> token) {
        const std::size_t eq = token.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string key = token.substr(0, eq);
        const std::string value = token.substr(eq + 1);
        if (key == "version") {
            info.setToolVersion(value);
        } else if (key == "file_version") {
            info.setFileVersion(value);
        }
    }
    if (firstLineEnd != std::string::npos && firstLineEnd + 1 < body.size()) {
        info.setComments(body.substr(firstLineEnd + 1));
    }
}

std::optional<std::string> analogLibControllerRef(const Instance &inst)
{
    std::string logical;
    if (const std::string *qt = findProperty(inst.properties(), "qucs.type"); qt && !qt->empty()) {
        logical = *qt;
    } else {
        logical = cellStem(inst.cellName());
    }
    if (logical == "INCLSCR" || logical == "SpiceLib") {
        return "analogLib/INCLSCR.symbol.room";
    }
    if (logical == ".TR" || logical == "TR") {
        return "analogLib/TR.symbol.room";
    }
    if (logical == "launcher" || cellStem(inst.cellName()) == "launcher") {
        return "analogLib/launcher.symbol.room";
    }
    // S-param / RF ports and grounds live in analogLib (same tier as Vdc/Vac).
    if (logical == "Pac") {
        return "analogLib/Pac.symbol.room";
    }
    if (logical == "GND" || logical == "gnd") {
        return "analogLib/GND.symbol.room";
    }
    if (logical == "Port") {
        return "analogLib/Port.symbol.room";
    }
    if (logical == "SpicePar") {
        return "analogLib/SpicePar.symbol.room";
    }
    if (logical == "SpGlobPar") {
        return "analogLib/SpGlobPar.symbol.room";
    }
    return std::nullopt;
}

std::string analogLibControllerCellName(const std::string &primitiveRef)
{
    const std::size_t slash = primitiveRef.find('/');
    const std::string stem = slash != std::string::npos ? primitiveRef.substr(slash + 1) : primitiveRef;
    const std::size_t dot = stem.find(".symbol");
    const std::string cell = dot != std::string::npos ? stem.substr(0, dot) : stem;
    const std::string lib = slash != std::string::npos ? primitiveRef.substr(0, slash) : std::string("analogLib");
    return lib + "/" + cell + ".sym";
}

bool isAnalogLibControllerSymbol(const std::string &cellName)
{
    const std::string stem = cellStem(cellName);
    return stem == "INCLSCR" || stem == "TR" || stem == ".TR" || stem == "launcher"
        || stem == "Pac" || stem == "GND" || stem == "gnd" || stem == "Port"
        || stem == "SpicePar" || stem == "SpGlobPar";
}

void normalizeAnalogLibController(Instance &inst)
{
    const std::optional<std::string> controllerRef = analogLibControllerRef(inst);
    if (!controllerRef) {
        return;
    }

    setProperty(inst.properties(), "core.primitive", *controllerRef);
    const std::string sym = analogLibControllerCellName(*controllerRef);
    if (inst.cellName() != sym) {
        Instance normalized(sym, inst.transform());
        normalized.properties() = inst.properties();
        inst = std::move(normalized);
    }
    if (!findProperty(inst.properties(), "qucs.type")) {
        if (*controllerRef == "analogLib/INCLSCR.symbol.room") {
            addProperty(inst.properties(), "qucs.type", "INCLSCR");
        } else if (*controllerRef == "analogLib/TR.symbol.room") {
            addProperty(inst.properties(), "qucs.type", ".TR");
        } else if (*controllerRef == "analogLib/SpicePar.symbol.room") {
            addProperty(inst.properties(), "qucs.type", "SpicePar");
        } else if (*controllerRef == "analogLib/SpGlobPar.symbol.room") {
            addProperty(inst.properties(), "qucs.type", "SpGlobPar");
        } else if (*controllerRef == "analogLib/GND.symbol.room") {
            addProperty(inst.properties(), "qucs.type", "GND");
        } else if (*controllerRef == "analogLib/Pac.symbol.room") {
            addProperty(inst.properties(), "qucs.type", "Pac");
        } else if (*controllerRef == "analogLib/Port.symbol.room") {
            addProperty(inst.properties(), "qucs.type", "Port");
        } else {
            addProperty(inst.properties(), "qucs.type", "launcher");
        }
    }
}

void annotatePrimitiveReference(Instance &inst)
{
    normalizeAnalogLibController(inst);
    if (findProperty(inst.properties(), "core.primitive") != nullptr) {
        return;
    }

    PrimitiveResolver resolver;
    resolver.loadFromEnvironment();
    const ResolvedPrimitive resolved = resolver.resolveReference(inst.cellName());
    if (!resolved.found) {
        return;
    }

    addProperty(inst.properties(), "core.primitive", resolved.logicalRef);
}

// `asXschem` (read with Xschem's symbols): the instance keeps the reference Xschem loads (see
// loadedReference) and exactly its attributes, without Qucs primitive annotation.
void parseComponentRecord(const std::string &raw, Block &block, std::vector<std::string> &warnings, bool asXschem,
                          bool oldFormat)
{
    if (raw.size() < 2 || raw[0] != 'C') {
        warnings.push_back("Skipping malformed component record");
        return;
    }
    std::size_t pos = 1;
    std::string symbol;
    if (!extractBracedToken(raw, pos, symbol)) {
        warnings.push_back("Component record missing symbol");
        return;
    }
    if (symbol.size() >= 2) {
        symbol = symbol.substr(1, symbol.size() - 2);
    }
    if (asXschem) {
        symbol = loadedReference(symbol, oldFormat);
    }
    std::int64_t x = 0;
    std::int64_t y = 0;
    int rotate = 0;
    int mirror = 0;
    if (!readCoordToken(raw, pos, x) || !readCoordToken(raw, pos, y) || !readIntToken(raw, pos, rotate) ||
        !readIntToken(raw, pos, mirror)) {
        warnings.push_back("Component record missing placement fields");
        return;
    }
    Transform xf;
    xf.x = x;
    xf.y = y;
    xf.orient = orientFromXschem(rotate, mirror);
    Instance inst(symbol, xf);
    std::string attrs;
    if (extractBracedToken(raw, pos, attrs)) {
        parseAttrBlock(attrs, inst.properties());
    }
    if (!asXschem) {
        annotatePrimitiveReference(inst);
    }
    block.instances().push_back(std::move(inst));
}

WireRec parseNetRecord(const std::string &raw, std::vector<std::string> &warnings)
{
    WireRec wire;
    if (raw.size() < 2 || raw[0] != 'N') {
        warnings.push_back("Skipping malformed net record");
        return wire;
    }
    std::size_t pos = 1;
    if (!readCoordToken(raw, pos, wire.x1) || !readCoordToken(raw, pos, wire.y1) ||
        !readCoordToken(raw, pos, wire.x2) || !readCoordToken(raw, pos, wire.y2)) {
        warnings.push_back("Net record missing coordinates");
    }
    std::string attrs;
    if (extractBracedToken(raw, pos, attrs)) {
        std::vector<Property> attrProps;
        parseAttrBlock(attrs, attrProps);
        if (const std::string *lab = findProperty(attrProps, "lab")) {
            wire.label = *lab;
        }
    }
    return wire;
}

void parseLineRecord(const std::string &raw, Block &block, std::uint32_t layerId)
{
    if (raw.size() < 2 || raw[0] != 'L') {
        return;
    }
    std::size_t pos = 1;
    int width = 0;
    std::int64_t x1 = 0;
    std::int64_t y1 = 0;
    std::int64_t x2 = 0;
    std::int64_t y2 = 0;
    if (!readIntToken(raw, pos, width) || !readCoordToken(raw, pos, x1) || !readCoordToken(raw, pos, y1) ||
        !readCoordToken(raw, pos, x2) || !readCoordToken(raw, pos, y2)) {
        return;
    }
    Shape::PathData path;
    path.layerId = layerId;
    path.width = static_cast<std::uint32_t>(width);
    path.points = {Point{x1, y1}, Point{x2, y2}};
    block.shapes().push_back(Shape(path));
}

// A text keeps Xschem's exact sizes and attributes as native fields (written back unchanged);
// height (X size), rotate, mirror and sizeY stay for other tools. A text record without all its
// fields is read as before and reported.
void parseTextRecord(const std::string &raw, Block &block, std::uint32_t layerId, std::vector<std::string> &warnings)
{
    if (raw.size() < 2 || raw[0] != 'T') {
        return;
    }
    std::size_t pos = 1;
    std::string textToken;
    if (!extractBracedToken(raw, pos, textToken)) {
        return;
    }
    const std::string text = textToken.size() >= 2 ? textToken.substr(1, textToken.size() - 2) : textToken;
    std::int64_t x = 0;
    std::int64_t y = 0;
    int rotate = 0;
    int mirror = 0;
    double sizeX = 0.2;
    double sizeY = 0.2;
    std::string attributes;
    bool complete = readCoordToken(raw, pos, x);
    complete = readCoordToken(raw, pos, y) && complete;
    complete = readIntToken(raw, pos, rotate) && complete;
    complete = readIntToken(raw, pos, mirror) && complete;
    complete = readDoubleToken(raw, pos, sizeX) && complete;
    complete = readDoubleToken(raw, pos, sizeY) && complete;
    complete = extractBracedToken(raw, pos, attributes) && complete;
    Shape::TextData textData;
    textData.layerId = layerId;
    textData.position = Point{x, y};
    textData.text = text;
    textData.height = static_cast<std::uint32_t>(editorUnitsToDbu(sizeX, g_dbuPerEditorUnit));
    Shape shape(textData);
    addProperty(shape.properties(), "rotate", std::to_string(rotate));
    addProperty(shape.properties(), "mirror", std::to_string(mirror));
    std::ostringstream size = numberStream(); // std::to_string's "%f", in every locale
    size << std::fixed << std::setprecision(6) << sizeY;
    addProperty(shape.properties(), "sizeY", size.str());
    if (complete) {
        addProperty(shape.properties(), "xschem.native.attributes", attributes.substr(1, attributes.size() - 2));
        addProperty(shape.properties(), "xschem.native.layer", "0");
        addProperty(shape.properties(), "xschem.native.rotate", std::to_string(rotate));
        addProperty(shape.properties(), "xschem.native.flip", std::to_string(mirror));
        addProperty(shape.properties(), "xschem.native.sizeX", exactNumber(sizeX));
        addProperty(shape.properties(), "xschem.native.sizeY", exactNumber(sizeY));
    } else {
        warnings.push_back("Incomplete Xschem text record, its sizes and attributes may change: " + raw.substr(0, 80));
    }
    block.shapes().push_back(std::move(shape));
}

void parsePolygonRecord(const std::string &raw, Block &block, std::uint32_t layerId)
{
    if (raw.size() < 2 || raw[0] != 'P') {
        return;
    }
    std::size_t pos = 1;
    int xschemLayer = 0;
    int count = 0;
    if (!readIntToken(raw, pos, xschemLayer) || !readIntToken(raw, pos, count) || count < 2) {
        return;
    }
    Shape::PolygonData polygon;
    polygon.layerId = layerId;
    for (int i = 0; i < count; ++i) {
        std::int64_t x = 0;
        std::int64_t y = 0;
        if (!readCoordToken(raw, pos, x)) {
            break;
        }
        if (!readCoordToken(raw, pos, y)) {
            if (polygon.points.empty()) {
                break;
            }
            // Xschem shorthand: a lone trailing coordinate closes the polygon to the first point.
            if (i == count - 1) {
                y = polygon.points.front().y;
            } else {
                y = polygon.points.back().y;
            }
        }
        polygon.points.push_back(Point{x, y});
    }
    if (polygon.points.size() < 2) {
        return;
    }
    Shape shape(polygon);
    addProperty(shape.properties(), "xschemLayer", std::to_string(xschemLayer));
    block.shapes().push_back(std::move(shape));
}

// A B record. A graph box (isGraphBox) becomes a drawing rectangle whose native fields keep it
// exactly, any other box a pin-layer rectangle with its attributes parsed; a layer 2 box (images,
// frames: Xschem's rect[2], which also holds graphs) keeps its native fields too, so it is written
// exactly and in order with the graphs. A box without all its coordinates is skipped and reported.
void parseBoxRecord(const std::string &raw, Block &block, std::uint32_t drawingLayer, std::uint32_t pinLayer,
                    std::vector<std::string> &warnings)
{
    std::size_t pos = 1;
    int layer = 0;
    std::int64_t x1 = 0;
    std::int64_t y1 = 0;
    std::int64_t x2 = 0;
    std::int64_t y2 = 0;
    if (!readIntToken(raw, pos, layer) || !readCoordToken(raw, pos, x1) || !readCoordToken(raw, pos, y1) ||
        !readCoordToken(raw, pos, x2) || !readCoordToken(raw, pos, y2)) {
        warnings.push_back("Skipping incomplete Xschem box: " + raw.substr(0, 80));
        return;
    }
    std::string attrs;
    const bool braced = extractBracedToken(raw, pos, attrs);
    Shape::RectData rect;
    rect.box = Box{x1, y1, x2, y2};
    if (braced && isGraphBox(layer, attrs.substr(1, attrs.size() - 2))) {
        rect.layerId = drawingLayer;
        Shape shape(rect);
        addProperty(shape.properties(), "xschem.native.attributes", attrs.substr(1, attrs.size() - 2));
        addProperty(shape.properties(), "xschem.native.layer", std::to_string(layer));
        block.shapes().push_back(std::move(shape));
        return;
    }
    rect.layerId = pinLayer;
    Shape shape(rect);
    addProperty(shape.properties(), "pinWidth", std::to_string(layer));
    if (braced) {
        parseAttrBlock(attrs, shape.properties());
    }
    if (layer == 2) {
        addProperty(shape.properties(), "xschem.native.attributes", braced ? attrs.substr(1, attrs.size() - 2) : "");
        addProperty(shape.properties(), "xschem.native.layer", "2");
    }
    block.shapes().push_back(std::move(shape));
}

void parseArcRecord(const std::string &raw, Block &block, std::uint32_t layerId)
{
    if (raw.size() < 2 || raw[0] != 'A') {
        return;
    }
    std::size_t pos = 1;
    int width = 0;
    double cx = 0.0;
    double cy = 0.0;
    double radius = 0.0;
    double startAngle = 0.0;
    double endAngle = 0.0;
    if (!readIntToken(raw, pos, width) || !readDoubleToken(raw, pos, cx) || !readDoubleToken(raw, pos, cy) ||
        !readDoubleToken(raw, pos, radius) || !readDoubleToken(raw, pos, startAngle) ||
        !readDoubleToken(raw, pos, endAngle)) {
        return;
    }
    Shape::ArcData arc;
    arc.layerId = layerId;
    arc.center = Point{editorUnitsToDbu(cx, g_dbuPerEditorUnit), editorUnitsToDbu(cy, g_dbuPerEditorUnit)};
    arc.radius = radius;
    arc.startAngle = startAngle;
    arc.endAngle = endAngle;
    arc.width = static_cast<std::uint32_t>(width);
    Shape shape(arc);
    std::string attrs;
    if (extractBracedToken(raw, pos, attrs)) {
        parseAttrBlock(attrs, shape.properties());
    }
    block.shapes().push_back(std::move(shape));
}

void parseMetadataRecord(char kind, const std::string &raw, Cell &cell, CellContent &content)
{
    std::size_t pos = 1;
    std::string block;
    if (!extractBracedToken(raw, pos, block)) {
        block = "{}";
    }
    std::vector<Property> props;
    parseAttrBlock(block, props);
    if (kind == 'G') {
        // Verbatim for the Xschem writer (VHDL code is no attribute list), which writes only this;
        // the parse into cell properties below is for other tools. The last G wins, as in Xschem.
        setProperty(content.properties(), std::string(kSectionPrefix) + "g", block.substr(1, block.size() - 2));
    }
    if (kind == 'G' || kind == 'K') {
        std::vector<Property> &target = (kind == 'G') ? cell.properties() : content.properties();
        for (Property &prop : props) {
            target.push_back(std::move(prop));
        }
        return;
    }
    addProperty(content.properties(), std::string(kSectionPrefix) + static_cast<char>(std::tolower(kind)),
                block.size() >= 2 ? block.substr(1, block.size() - 2) : "");
}

void writeVersionRecord(std::ostream &out, const SourceInfo &info)
{
    // Only emit stored versions when they look like Xschem's (e.g. 3.4.4).
    // Qucs→ROOM stores toolVersion from "<Qucs Schematic 24.3.0>" which used to
    // become `v {xschem version=Schematic 24.3.0 ...}` — space breaks the token and
    // Xschem opens an empty canvas with no error.
    auto isXschemVersionToken = [](const std::string &value) {
        if (value.empty() || value.find(' ') != std::string::npos) {
            return false;
        }
        return value.find_first_of("0123456789") == 0;
    };
    const bool fromXschem = info.format().empty() || info.format() == "xschem";
    const std::string version =
        (fromXschem && isXschemVersionToken(info.toolVersion())) ? info.toolVersion()
                                                                 : std::string("3.4.4");
    const std::string fileVersion =
        (fromXschem && isXschemVersionToken(info.fileVersion())) ? info.fileVersion()
                                                                 : std::string("1.2");

    out << "v {xschem";
    out << " version=" << version;
    out << " file_version=" << fileVersion;
    if (!info.comments().empty() && fromXschem) {
        out << '\n' << info.comments();
    }
    out << "}\n";
}

void normalizeSubcircuitMetadata(std::vector<Property> &props)
{
    // Layout-lookalike EM cells: pins + trailing gnd; .SUBCKT body from sibling .spice.
    applyLookalikeXschemNetlistProps(props);

    const std::string *type = findProperty(props, "type");
    if (!type || *type != "subcircuit") {
        return;
    }
    for (Property &prop : props) {
        if (prop.name != "format") {
            continue;
        }
        // "@@pin" lists the pins explicitly and fixes their netlist order; keep such formats.
        if (prop.value.find("@pinlist") == std::string::npos && prop.value.find("@@") == std::string::npos) {
            prop.value = "@name @pinlist @symname";
        }
        break;
    }
}

void writeSectionRecord(std::ostream &out, char kind, const std::string &body) { out << kind << " {" << body << "}\n"; }

void writeNetRecord(std::ostream &out, const Shape::PathData &path, const std::vector<Property> &props)
{
    out << 'N' << ' ';
    writeCoord(out, path.points[0].x);
    out << ' ';
    writeCoord(out, path.points[0].y);
    out << ' ';
    writeCoord(out, path.points[1].x);
    out << ' ';
    writeCoord(out, path.points[1].y);
    const std::string *lab = findProperty(props, "lab");
    if (!lab) {
        lab = findProperty(props, "label");
    }
    out << ' ' << formatAttrBlock(lab ? std::vector<Property>{Property("lab", *lab)} : std::vector<Property>{});
    out << '\n';
}

bool pointNear(const Point &a, std::int64_t x, std::int64_t y, std::int64_t tol)
{
    return std::llabs(a.x - x) <= tol && std::llabs(a.y - y) <= tol;
}

bool isAnonymousXschemNetLabel(const std::string &lab)
{
    return isAnonymousNetLabel(lab);
}

bool pointOnWireSegment(Point p, Point a, Point b, std::int64_t tol)
{
    if (pointNear(p, a.x, a.y, tol) || pointNear(p, b.x, b.y, tol)) {
        return true;
    }
    if (std::llabs(a.x - b.x) <= tol) {
        if (std::llabs(p.x - a.x) > tol) {
            return false;
        }
        const std::int64_t lo = std::min(a.y, b.y) - tol;
        const std::int64_t hi = std::max(a.y, b.y) + tol;
        return p.y >= lo && p.y <= hi;
    }
    if (std::llabs(a.y - b.y) <= tol) {
        if (std::llabs(p.y - a.y) > tol) {
            return false;
        }
        const std::int64_t lo = std::min(a.x, b.x) - tol;
        const std::int64_t hi = std::max(a.x, b.x) + tol;
        return p.x >= lo && p.x <= hi;
    }
    return false;
}

void setWireLabProperty(std::vector<Property> &props, const std::string &lab)
{
    for (Property &prop : props) {
        if (prop.name == "lab" || prop.name == "label") {
            prop.value = lab;
            return;
        }
    }
    addProperty(props, "lab", lab);
}

// Qucs→ROOM wires often lack lab=; without it xschem assigns net1/net2 and does not short
// separate gnd.sym pins to global GND — inverter floats and Vout stays 0.
void applyGndLabelsToWireProps(const Block &block, double dbuPerEditorUnit,
                               const std::vector<Shape::PathData> &wirePaths,
                               std::vector<std::vector<Property>> &mutableWireProps)
{
    const std::int64_t tol = editorUnitsToDbu(1.0, dbuPerEditorUnit);
    std::vector<Point> gndPins;
    for (const Instance &inst : block.instances()) {
        const std::string &cell = inst.cellName();
        bool isGnd = (cell == "GND" || cell == "gnd.sym" || cell == "gnd");
        if (!isGnd) {
            if (const std::string *qt = findProperty(inst.properties(), "qucs.type")) {
                isGnd = (*qt == "GND");
            }
        }
        if (!isGnd) {
            continue;
        }
        gndPins.push_back(Point{inst.transform().x, inst.transform().y});
    }
    if (gndPins.empty()) {
        return;
    }
    for (std::size_t i = 0; i < wirePaths.size() && i < mutableWireProps.size(); ++i) {
        const std::string *existing = findProperty(mutableWireProps[i], "lab");
        if (existing != nullptr && !existing->empty() && !isAnonymousXschemNetLabel(*existing)) {
            continue;
        }
        const auto &pts = wirePaths[i].points;
        if (pts.size() < 2) {
            continue;
        }
        for (const Point &g : gndPins) {
            if (pointNear(pts.front(), g.x, g.y, tol) || pointNear(pts.back(), g.x, g.y, tol)) {
                addProperty(mutableWireProps[i], "lab", "0");
                break;
            }
        }
    }
}

void writeLineRecord(std::ostream &out, const Shape::PathData &path)
{
    out << 'L' << ' ' << path.width << ' ';
    writeCoord(out, path.points[0].x);
    out << ' ';
    writeCoord(out, path.points[0].y);
    out << ' ';
    writeCoord(out, path.points[1].x);
    out << ' ';
    writeCoord(out, path.points[1].y);
    out << " {}\n";
}

int parseOptionalIntProperty(const std::vector<Property> &props, const char *name)
{
    if (const std::string *value = findProperty(props, name)) {
        try {
            return std::stoi(*value);
        } catch (...) {
            return 0;
        }
    }
    return 0;
}

void writeTextRecord(std::ostream &out, const Shape::TextData &text, const std::vector<Property> &props)
{
    const int rotate = parseOptionalIntProperty(props, "rotate");
    const int mirror = parseOptionalIntProperty(props, "mirror");
    auto qucsTextSize = [](const std::string &token) -> std::optional<double> {
        try {
            const double value = stodC(token);
            if (value > 0.0 && value <= 2.0) {
                return std::max(0.25, value * 0.7);
            }
        } catch (...) {
        }
        return std::nullopt;
    };
    double sizeX = 0.35;
    double sizeY = 0.35;
    if (const std::string *sx = findProperty(props, "sizeX")) {
        if (const std::optional<double> mapped = qucsTextSize(*sx)) {
            sizeX = *mapped;
        }
    } else {
        sizeX = dbuToEditorUnits(static_cast<std::int64_t>(text.height), g_dbuPerEditorUnit);
        if (sizeX > 1.0) {
            sizeX = 0.35;
        }
    }
    if (const std::string *sy = findProperty(props, "sizeY")) {
        if (const std::optional<double> mapped = qucsTextSize(*sy)) {
            sizeY = *mapped;
        } else {
            sizeY = sizeX;
        }
    } else {
        sizeY = sizeX;
    }
    out << 'T' << ' ' << '{' << text.text << '}' << ' ';
    writeCoord(out, text.position.x);
    out << ' ';
    writeCoord(out, text.position.y);
    out << ' ' << rotate << ' ' << mirror << ' ' << sizeX << ' ' << sizeY << " {}\n";
}

void writePolygonRecord(std::ostream &out, const Shape::PolygonData &polygon, const std::vector<Property> &props)
{
    const int layer = findProperty(props, "xschemLayer") ? std::stoi(*findProperty(props, "xschemLayer")) : 4;
    out << 'P' << ' ' << layer << ' ' << polygon.points.size();
    for (const Point &pt : polygon.points) {
        out << ' ';
        writeCoord(out, pt.x);
        out << ' ';
        writeCoord(out, pt.y);
    }
    out << " {}\n";
}

void writePinRecord(std::ostream &out, const Shape::RectData &rect, const std::vector<Property> &props)
{
    const int width = findProperty(props, "pinWidth") ? std::stoi(*findProperty(props, "pinWidth")) : 5;
    // Device/subckt pins use name= (+ optional pinnumber). Emitting lab= on those B-rects
    // makes xschem treat them as net labels on the parent and isolates Pac↔DUT wires.
    const bool devicePin = findProperty(props, "pinnumber") != nullptr
                           || findProperty(props, "name") != nullptr;
    std::vector<Property> pinProps;
    for (const Property &prop : props) {
        if (prop.name == "pinWidth" || prop.name.rfind("editor.", 0) == 0) {
            continue;
        }
        if (devicePin && prop.name == "lab") {
            continue;
        }
        // Lookalike / Qucs-era ROOM symbols stored direction=inout; Xschem wants dir=.
        // Door #34: rewrite so netlist pin checks see the pins.
        if (devicePin && prop.name == "direction") {
            const std::string &v = prop.value;
            if (v == "inout" || v == "in" || v == "out" || v == "input" || v == "output") {
                if (findProperty(props, "dir") == nullptr) {
                    const std::string mapped =
                        (v == "input") ? "in" : (v == "output") ? "out" : v;
                    pinProps.push_back(Property("dir", mapped));
                }
                continue;
            }
        }
        pinProps.push_back(prop);
    }
    // Snap the pin center to the integer editor-unit grid (xschem touch() is exact FP on
    // pin center) and keep the box size.
    auto snapOffset = [](std::int64_t low, std::int64_t high) -> std::int64_t {
        const std::int64_t center = low + (high - low) / 2;
        const double eu = dbuToEditorUnits(center, g_dbuPerEditorUnit);
        return editorUnitsToDbu(std::round(eu), g_dbuPerEditorUnit) - center;
    };
    const std::int64_t dx = snapOffset(rect.box.llx, rect.box.urx);
    const std::int64_t dy = snapOffset(rect.box.lly, rect.box.ury);
    out << 'B' << ' ' << width << ' ';
    writeCoord(out, rect.box.llx + dx);
    out << ' ';
    writeCoord(out, rect.box.lly + dy);
    out << ' ';
    writeCoord(out, rect.box.urx + dx);
    out << ' ';
    writeCoord(out, rect.box.ury + dy);
    out << ' ' << formatAttrBlock(pinProps) << '\n';
}

void normalizeArcAnglesForXschem(double &startAngle, double &endAngle)
{
    constexpr double kPi = 3.14159265358979323846;
    constexpr double kTwoPi = 2.0 * kPi;
    // Legacy Qucs import stored absolute end angles in radians; xschem expects degrees + span.
    if (startAngle <= kTwoPi && endAngle <= kTwoPi && endAngle >= startAngle) {
        const double startDeg = startAngle * 180.0 / kPi;
        const double spanDeg = (endAngle - startAngle) * 180.0 / kPi;
        startAngle = startDeg;
        endAngle = spanDeg;
    }
}

void writeArcRecord(std::ostream &out, const Shape::ArcData &arc, const std::vector<Property> &props)
{
    double startAngle = arc.startAngle;
    double endAngle = arc.endAngle;
    normalizeArcAnglesForXschem(startAngle, endAngle);
    const double cx = dbuToEditorUnits(arc.center.x, g_dbuPerEditorUnit);
    const double cy = dbuToEditorUnits(arc.center.y, g_dbuPerEditorUnit);
    std::vector<Property> arcProps;
    for (const Property &prop : props) {
        if (prop.name.rfind("arc.", 0) == 0 || prop.name == "geometry") {
            continue;
        }
        arcProps.push_back(prop);
    }
    out << 'A' << ' ' << arc.width << ' ' << cx << ' ' << cy << ' ' << arc.radius << ' ' << startAngle << ' '
        << endAngle << ' ' << formatAttrBlock(arcProps) << '\n';
}

void writeArcFromPath(std::ostream &out, const Shape::PathData &path, const std::vector<Property> &props)
{
    Shape::ArcData arc;
    arc.layerId = path.layerId;
    arc.width = path.width;
    if (const std::string *radius = findProperty(props, "arc.radius")) {
        arc.radius = storedNumberC(*radius);
    }
    if (const std::string *start = findProperty(props, "arc.startAngle")) {
        arc.startAngle = storedNumberC(*start);
    }
    if (const std::string *end = findProperty(props, "arc.endAngle")) {
        arc.endAngle = storedNumberC(*end);
    }
    if (const std::string *cx = findProperty(props, "arc.centerX")) {
        arc.center.x = std::stoll(*cx);
    }
    if (const std::string *cy = findProperty(props, "arc.centerY")) {
        arc.center.y = std::stoll(*cy);
    }
    // Never use path.points.front() as center: compact encoding tessellates arcs and the
    // first vertex is the arc start point, not the circle center.
    normalizeArcAnglesForXschem(arc.startAngle, arc.endAngle);
    writeArcRecord(out, arc, props);
}

void writeComponentRecord(std::ostream &out, const Instance &inst)
{
    int rotate = 0;
    int mirror = 0;
    Orient orient = inst.transform().orient;

    std::string typeKey = inst.cellName();
    if (const std::string *qucsType = findProperty(inst.properties(), "qucs.type")) {
        typeKey = *qucsType;
    }
    if (hasQucsHistoricalSourceRotate(typeKey) || hasQucsHistoricalSourceRotate(inst.cellName())) {
        // Prefer the original Qucs rotate field so default sources (rotate=1) become xschem rot=0.
        const int mirrorField =
            findProperty(inst.properties(), "mirror") ? std::stoi(*findProperty(inst.properties(), "mirror")) : 0;
        if (const std::string *rotateField = findProperty(inst.properties(), "rotate")) {
            orient = orientFromQucsSourcePlacement(mirrorField, std::stoi(*rotateField));
        }
    }

    xschemFromOrient(orient, rotate, mirror);
    out << 'C' << " {" << inst.cellName() << "} ";
    writeCoord(out, inst.transform().x);
    out << ' ';
    writeCoord(out, inst.transform().y);
    out << ' ' << rotate << ' ' << mirror << ' ' << formatAttrBlock(inst.properties()) << '\n';
}

// Native fields are a group: a missing companion is corrupt input, not a default.
const std::string &requiredNativeProperty(const std::vector<Property> &props, const char *name)
{
    const std::string *value = findProperty(props, name);
    if (value == nullptr) {
        throw std::runtime_error(std::string("Incomplete native Xschem fields: missing ") + name);
    }
    return *value;
}

void writeCoords(std::ostream &out, const std::vector<Point> &points)
{
    for (const Point &p : points) {
        out << ' ';
        writeCoord(out, p.x);
        out << ' ';
        writeCoord(out, p.y);
    }
}

// Writes a shape that carries native fields exactly as Xschem staged it; false when it has none.
bool writeNativeShapeRecord(std::ostream &out, const Shape &shape)
{
    const std::vector<Property> &props = shape.properties();
    const std::string *attributes = findProperty(props, "xschem.native.attributes");
    if (attributes == nullptr) {
        return false;
    }
    const std::string &layer = requiredNativeProperty(props, "xschem.native.layer");
    if (const Shape::PathData *path = shape.path(); path && findProperty(props, "geometry") == nullptr) {
        out << 'L' << ' ' << layer;
        writeCoords(out, path->points);
    } else if (const Shape::RectData *rect = shape.rect()) {
        out << 'B' << ' ' << layer;
        writeCoords(out, {Point{rect->box.llx, rect->box.lly}, Point{rect->box.urx, rect->box.ury}});
    } else if (const Shape::PolygonData *polygon = shape.polygon()) {
        out << 'P' << ' ' << layer << ' ' << polygon->points.size();
        writeCoords(out, polygon->points);
    } else if (const Shape::TextData *text = shape.text()) {
        out << 'T' << ' ' << '{' << text->text << '}';
        writeCoords(out, {text->position});
        out << ' ' << requiredNativeProperty(props, "xschem.native.rotate") << ' '
            << requiredNativeProperty(props, "xschem.native.flip") << ' '
            << requiredNativeProperty(props, "xschem.native.sizeX") << ' '
            << requiredNativeProperty(props, "xschem.native.sizeY");
    } else {
        Shape::ArcData arc;
        if (const Shape::ArcData *stored = shape.arc()) {
            arc = *stored;
        } else {
            arc.radius = storedNumberC(requiredNativeProperty(props, "arc.radius"));
            arc.startAngle = storedNumberC(requiredNativeProperty(props, "arc.startAngle"));
            arc.endAngle = storedNumberC(requiredNativeProperty(props, "arc.endAngle"));
            arc.center = {std::stoll(requiredNativeProperty(props, "arc.centerX")),
                          std::stoll(requiredNativeProperty(props, "arc.centerY"))};
        }
        if (findProperty(props, "xschem.native.angles") == nullptr) {
            normalizeArcAnglesForXschem(arc.startAngle, arc.endAngle);
        }
        out << 'A' << ' ' << layer;
        for (const double value : {dbuToEditorUnits(arc.center.x, g_dbuPerEditorUnit),
                                   dbuToEditorUnits(arc.center.y, g_dbuPerEditorUnit), arc.radius, arc.startAngle,
                                   arc.endAngle}) {
            out << ' ' << exactNumber(value);
        }
    }
    out << " {" << *attributes << "}\n";
    return true;
}

// The Xschem symbol reference of an instance: the one a native save kept, else its cell name.
const std::string &xschemSymbol(const Instance &inst)
{
    const std::string *native = findProperty(inst.properties(), "editor.xschem.symbol");
    return native ? *native : inst.cellName();
}

// An instance with native fields, exactly as Xschem staged it.
void writeNativeComponentRecord(std::ostream &out, const Instance &inst, const std::string &attributes)
{
    int rotate = 0;
    int mirror = 0;
    xschemFromOrient(inst.transform().orient, rotate, mirror);
    out << 'C' << " {" << xschemSymbol(inst) << '}';
    writeCoords(out, {Point{inst.transform().x, inst.transform().y}});
    out << ' ' << rotate << ' ' << mirror << " {" << attributes << "}\n";
}

// An instance as stored, without the fields the importer derives (core.primitive) or that only
// tools read (editor.*, xschem.native.*).
void writeStoredComponentRecord(std::ostream &out, const Instance &inst)
{
    Instance stored(xschemSymbol(inst), inst.transform());
    for (const Property &prop : inst.properties()) {
        if (prop.name != "core.primitive" && prop.name.rfind("editor.", 0) != 0 &&
            prop.name.rfind("xschem.native.", 0) != 0) {
            stored.properties().push_back(prop);
        }
    }
    writeComponentRecord(out, stored);
}

std::string toLowerAscii(std::string value)
{
    for (char &ch : value) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return value;
}

std::optional<std::string> outputProbeNodeFromBlock(const Block &block)
{
    auto probeFromName = [](std::string name) -> std::optional<std::string> {
        const std::string lower = toLowerAscii(std::move(name));
        if (lower.find("out") != std::string::npos) {
            return lower;
        }
        return std::nullopt;
    };

    for (const Instance &inst : block.instances()) {
        const std::string stem = cellStem(inst.cellName());
        const std::string *qucsType = findProperty(inst.properties(), "qucs.type");
        if (stem != "Port" && (!qucsType || *qucsType != "Port")) {
            continue;
        }
        if (const std::string *lab = findProperty(inst.properties(), "lab"); lab && !lab->empty()) {
            if (std::optional<std::string> probe = probeFromName(*lab)) {
                return probe;
            }
        }
        if (const std::string *num = findProperty(inst.properties(), "param.0"); num && !num->empty()) {
            if (std::optional<std::string> probe = probeFromName(*num)) {
                return probe;
            }
        }
    }
    return std::nullopt;
}

std::optional<double> transientStopSecondsFromBlock(const Block &block)
{
    for (const Instance &inst : block.instances()) {
        std::string logical = cellStem(inst.cellName());
        if (const std::string *qt = findProperty(inst.properties(), "qucs.type"); qt && !qt->empty()) {
            logical = *qt;
        }
        if (logical != ".TR" && logical != "TR") {
            continue;
        }
        if (const std::string *stop = findProperty(inst.properties(), "param.2"); stop && !stop->empty()) {
            return parseSpiceTimeValue(*stop);
        }
    }
    return std::nullopt;
}

std::string instanceLogicalType(const Instance &inst)
{
    if (const std::string *qt = findProperty(inst.properties(), "qucs.type"); qt && !qt->empty()) {
        return *qt;
    }
    return inst.cellName();
}

std::optional<double> supplyVoltageFromBlock(const Block &block)
{
    for (const Instance &inst : block.instances()) {
        const std::string logical = instanceLogicalType(inst);
        if (logical == "Vdc" || inst.cellName() == "Vdc") {
            if (const std::string *value = findProperty(inst.properties(), "param.0"); value && !value->empty()) {
                try {
                    return stodC(normalizeSpiceDeviceValue(*value));
                } catch (...) {
                    return std::nullopt;
                }
            }
        }
        if (inst.cellName() == "Lib") {
            if (const std::string *model = findProperty(inst.properties(), "param.1"); model && *model == "Vdc") {
                if (const std::string *value = findProperty(inst.properties(), "param.2"); value && !value->empty()) {
                    try {
                        return stodC(normalizeSpiceDeviceValue(*value));
                    } catch (...) {
                        return std::nullopt;
                    }
                }
            }
        }
    }
    return std::nullopt;
}

struct DiagramAxisLimits {
    double xMin = 0.0;
    double xMax = 2e-6;
    double yMin = -0.002;
    double yMax = 1.3;
    bool yManual = true;
};

std::optional<double> parseGraphAttrDouble(const std::string &graphRecord, const char *key)
{
    const std::string needle = std::string(key) + "=";
    const std::size_t pos = graphRecord.find(needle);
    if (pos == std::string::npos) {
        return std::nullopt;
    }
    char *end = nullptr;
    const double value = strtodC(graphRecord.c_str() + pos + needle.size(), &end);
    if (end == graphRecord.c_str() + pos + needle.size()) {
        return std::nullopt;
    }
    return value;
}

DiagramAxisLimits defaultDiagramAxisLimits(const Block &block)
{
    DiagramAxisLimits limits;
    if (const std::optional<double> tstop = transientStopSecondsFromBlock(block)) {
        limits.xMax = *tstop;
    }
    double yMax = 1.0;
    if (const std::optional<double> vdd = supplyVoltageFromBlock(block)) {
        yMax = *vdd * 1.08;
    }
    limits.yMax = yMax;
    limits.yMin = -0.002 * yMax;
    limits.yManual = true;
    return limits;
}

std::optional<DiagramAxisLimits> parseRectDiagramAxes(const std::string &line)
{
    const std::size_t pos = line.find(" 00 ");
    if (pos == std::string::npos) {
        return std::nullopt;
    }
    const char *cursor = line.c_str() + pos + 4;
    DiagramAxisLimits limits;
    int xAuto = 0;
    double xStep = 0.0;
    int yAuto = 0;
    double yStep = 0.0;
    // sscanf("%d %lf %lf %lf %d %lf %lf %lf"), with the doubles read as in the C locale.
    char *end = nullptr;
    const auto advanced = [&]() {
        if (end == cursor) return false;
        cursor = end;
        return true;
    };
    const auto integer = [&](int &value) {
        value = static_cast<int>(std::strtol(cursor, &end, 10));
        return advanced();
    };
    const auto real = [&](double &value) {
        value = strtodC(cursor, &end);
        return advanced();
    };
    if (!(integer(xAuto) && real(limits.xMin) && real(xStep) && real(limits.xMax) && integer(yAuto) && real(limits.yMin) &&
          real(yStep) && real(limits.yMax))) {
        return std::nullopt;
    }
    limits.yManual = yAuto == 0;
    return limits;
}

std::optional<DiagramAxisLimits> qucsDiagramAxisLimitsFromContent(const CellContent &content)
{
    for (const Property &prop : content.properties()) {
        if (prop.name != "section.Diagrams") {
            continue;
        }
        const std::size_t tag = prop.value.find("<Rect ");
        if (tag == std::string::npos) {
            continue;
        }
        const std::size_t end = prop.value.find('>', tag);
        if (end == std::string::npos) {
            continue;
        }
        return parseRectDiagramAxes(prop.value.substr(tag, end - tag + 1));
    }
    return std::nullopt;
}

DiagramAxisLimits axisLimitsFromGraphRecord(const std::string &graphRecord, const Block &block)
{
    DiagramAxisLimits limits = defaultDiagramAxisLimits(block);
    if (const std::optional<double> x2 = parseGraphAttrDouble(graphRecord, "x2")) {
        limits.xMax = *x2;
    }
    if (const std::optional<double> y1 = parseGraphAttrDouble(graphRecord, "y1")) {
        limits.yMin = *y1;
    }
    if (const std::optional<double> y2 = parseGraphAttrDouble(graphRecord, "y2")) {
        limits.yMax = *y2;
    }
    limits.yManual = true;
    return limits;
}

std::string formatRectDiagramOpening(int x, int bottomY, int w, int h, const DiagramAxisLimits &limits)
{
    const double xStep = limits.xMax > 0.0 ? limits.xMax / 4.0 : 0.5e-6;
    const double ySpan = limits.yMax - limits.yMin;
    const double yStep = ySpan > 0.0 ? ySpan / 10.0 : 0.1;
    std::ostringstream rect = numberStream();
    rect << std::setprecision(12);
    rect << "<Rect " << x << ' ' << bottomY << ' ' << w << ' ' << h << " 3 #c0c0c0 1 00 1 " << limits.xMin << ' '
         << xStep << ' ' << limits.xMax << ' ' << (limits.yManual ? 0 : 1) << ' ' << limits.yMin << ' ' << yStep
         << ' ' << limits.yMax << " 1 -1 0.2 1 315 0 225 1 0 0 \"\" \"\" \"\">";
    return rect.str();
}

bool diagramSectionHasSmith(const CellContent &content)
{
    for (const Property &prop : content.properties()) {
        if (prop.name == "section.Diagrams" && prop.value.find("<Smith ") != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::optional<std::array<int, 4>> qucsDiagramRectFromContent(const CellContent &content)
{
    for (const Property &prop : content.properties()) {
        if (prop.name != "section.Diagrams") {
            continue;
        }
        // Prefer Smith geometry when present (EM/S-param TBs); else Cartesian <Rect>.
        for (const char *tag : {"<Smith ", "<Rect "}) {
            const std::size_t pos = prop.value.find(tag);
            if (pos == std::string::npos) {
                continue;
            }
            int x = 0;
            int y = 0;
            int w = 0;
            int h = 0;
            if (std::sscanf(prop.value.c_str() + pos + std::strlen(tag), "%d %d %d %d", &x, &y, &w, &h) == 4
                && w > 0 && h > 0) {
                return std::array<int, 4>{x, y, w, h};
            }
        }
    }
    return std::nullopt;
}

std::optional<std::string> probeFromDiagramSection(const CellContent &content)
{
    for (const Property &prop : content.properties()) {
        if (prop.name != "section.Diagrams") {
            continue;
        }
        const std::string lower = toLowerAscii(prop.value);
        std::size_t search = 0;
        while (search < lower.size()) {
            std::size_t start = std::string::npos;
            if ((search = lower.find("ngspice/tran.v(", search)) != std::string::npos) {
                start = search + 15;
            } else if ((search = lower.find("ngspice/v(", search)) != std::string::npos) {
                start = search + 10;
            } else {
                break;
            }
            const std::size_t end = lower.find(')', start);
            if (end == std::string::npos) {
                break;
            }
            const std::string node = lower.substr(start, end - start);
            if (node.find("out") != std::string::npos) {
                return node;
            }
            search = end + 1;
        }
    }
    return std::nullopt;
}

bool diagramLooksFrequencyDomain(const CellContent &content)
{
    for (const Property &prop : content.properties()) {
        if (prop.name != "section.Diagrams") {
            continue;
        }
        const std::string lower = toLowerAscii(prop.value);
        if (lower.find("\"frequency\"") != std::string::npos || lower.find("ac.s") != std::string::npos
            || lower.find("s11") != std::string::npos || lower.find("s21") != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool blockHasSpAnalysis(const Block &block)
{
    for (const Instance &inst : block.instances()) {
        const std::string logical = instanceLogicalType(inst);
        if (logical == ".SP" || logical == "SP" || logical == "Pac") {
            return true;
        }
    }
    return false;
}

/*! Map Qucs diagram wave names (ac.s11_db / ngspice/ac.s_2_1) to ngspice/Xschem names. */
std::string mapDiagramWaveToNgspice(std::string wave)
{
    while (!wave.empty() && (wave.front() == '"' || wave.front() == '\'' || wave.front() == '<')) {
        wave.erase(wave.begin());
    }
    while (!wave.empty() && (wave.back() == '"' || wave.back() == '\'' || wave.back() == '>' || wave.back() == ' ')) {
        wave.pop_back();
    }
    std::string lower = toLowerAscii(wave);
    if (lower.rfind("ngspice/", 0) == 0) {
        lower = lower.substr(8);
    }
    if (lower.rfind("ac.", 0) == 0) {
        lower = lower.substr(3);
    }
    // Complex S-params for Smith: s_2_1 stays lowercase (raw vector name).
    if (lower.size() >= 5 && lower[0] == 's' && lower[1] == '_' && std::isdigit(static_cast<unsigned char>(lower[2]))) {
        return lower;
    }
    // s11_db / s21_db → S11_dB / S21_dB (matches NutmegEq let names).
    if (lower.size() >= 6 && lower[0] == 's' && std::isdigit(static_cast<unsigned char>(lower[1]))) {
        const std::size_t db = lower.find("_db");
        if (db != std::string::npos) {
            std::string out = lower;
            out[0] = 'S';
            out.replace(db, 3, "_dB");
            return out;
        }
    }
    return wave;
}

std::vector<std::string> waveformsFromDiagramSection(const CellContent &content)
{
    std::vector<std::string> waves;
    for (const Property &prop : content.properties()) {
        if (prop.name != "section.Diagrams") {
            continue;
        }
        std::size_t pos = 0;
        while (pos < prop.value.size()) {
            const std::size_t start = prop.value.find("<\"", pos);
            if (start == std::string::npos) {
                break;
            }
            const std::size_t end = prop.value.find('"', start + 2);
            if (end == std::string::npos) {
                break;
            }
            std::string mapped = mapDiagramWaveToNgspice(prop.value.substr(start + 2, end - (start + 2)));
            if (!mapped.empty()) {
                waves.push_back(std::move(mapped));
            }
            pos = end + 1;
        }
    }
    return waves;
}

std::optional<std::string> buildGraphRecordFromQucsDiagram(const Block &block, const CellContent &content)
{
    const std::optional<std::array<int, 4>> rect = qucsDiagramRectFromContent(content);
    if (!rect) {
        return std::nullopt;
    }

    DiagramAxisLimits limits = defaultDiagramAxisLimits(block);
    if (const std::optional<DiagramAxisLimits> fromDiagram = qucsDiagramAxisLimitsFromContent(content)) {
        if (fromDiagram->yManual && fromDiagram->yMax > fromDiagram->yMin) {
            limits.yMin = fromDiagram->yMin;
            limits.yMax = fromDiagram->yMax;
            limits.yManual = true;
        }
        if (fromDiagram->xMax > fromDiagram->xMin) {
            limits.xMin = fromDiagram->xMin;
            limits.xMax = fromDiagram->xMax;
        }
    }

    // Qucs <Rect cx cy w h>: (cx, cy) is the bottom-left corner; the plot extends upward by h.
    const int gx1 = (*rect)[0];
    const int gx2 = gx1 + (*rect)[2];
    const int gy2 = (*rect)[1];
    const int gy1 = gy2 - (*rect)[3];

    const bool freqDomain = diagramLooksFrequencyDomain(content) || blockHasSpAnalysis(block);
    const bool smith = diagramSectionHasSmith(content);
    if (freqDomain || smith) {
        std::vector<std::string> waves = waveformsFromDiagramSection(content);
        if (waves.empty()) {
            waves = smith ? std::vector<std::string>{"s_2_1"}
                          : std::vector<std::string>{"S11_dB", "S21_dB", "S22_dB"};
        }
        // Default SP sweep if diagram axes missing (ignored visually in Smith mode).
        if (!(limits.xMax > limits.xMin) || limits.xMax < 1e3) {
            limits.xMin = 1e8;
            limits.xMax = 1e11;
        }
        if (!(limits.yMax > limits.yMin)) {
            limits.yMin = smith ? -1.05 : -80.0;
            limits.yMax = smith ? 1.05 : 10.0;
            limits.yManual = true;
        }
        std::ostringstream nodeList;
        for (std::size_t i = 0; i < waves.size(); ++i) {
            if (i) {
                nodeList << ' ';
            }
            nodeList << waves[i];
        }
        std::ostringstream graph = numberStream();
        graph << std::setprecision(12);
        graph << "B 2 " << gx1 << ' ' << gy1 << ' ' << gx2 << ' ' << gy2 << " {flags=graph";
        if (smith) {
            // Xschem Mode=Smith (upstream PR #511); Z0 defaults to 50 Ω.
            graph << " mode=Smith z0=50";
        }
        graph << " y1=" << limits.yMin << " y2=" << limits.yMax
              << " ypos1=0 ypos2=2 divy=5 subdivy=1 unity=1 x1=" << limits.xMin << " x2=" << limits.xMax
              << " divx=5 subdivx=1 xlabmag=1.0 ylabmag=1.0 node=\"" << nodeList.str()
              << "\" color=4 dataset=-1 unitx=1 logx=" << (smith ? 0 : 1) << " logy=0}\n";
        return graph.str();
    }

    std::optional<std::string> probe = probeFromDiagramSection(content);
    if (!probe) {
        probe = outputProbeNodeFromBlock(block);
    }
    const std::optional<double> tstopSec = transientStopSecondsFromBlock(block);
    if (!probe || !tstopSec || *tstopSec <= 0.0) {
        return std::nullopt;
    }

    std::ostringstream graph = numberStream();
    graph << "B 2 " << gx1 << ' ' << gy1 << ' ' << gx2 << ' ' << gy2 << " {flags=graph y1=" << limits.yMin
          << " y2=" << limits.yMax
          << " ypos1=0 ypos2=2 divy=5 subdivy=1 unity=1 x1=0 x2=" << *tstopSec
          << " divx=5 subdivx=1 xlabmag=1.0 ylabmag=1.0 node=" << *probe
          << " color=4 dataset=-1 unitx=1 logx=0 logy=0}\n";
    return graph.str();
}

std::optional<std::string> buildTransientGraphRecord(const Block &block, double dbuPerEditorUnit)
{
    const std::optional<std::string> probe = outputProbeNodeFromBlock(block);
    const std::optional<double> tstopSec = transientStopSecondsFromBlock(block);
    if (!probe || !tstopSec || *tstopSec <= 0.0) {
        return std::nullopt;
    }

    const DiagramAxisLimits limits = defaultDiagramAxisLimits(block);

    const Box bbox = block.bbox();
    const int gx1 = static_cast<int>(std::llround(dbuToEditorUnits(bbox.urx, dbuPerEditorUnit))) + 40;
    const int gy2 = static_cast<int>(std::llround(dbuToEditorUnits(bbox.ury, dbuPerEditorUnit)));
    const int gx2 = gx1 + 800;
    const int gy1 = gy2 - 400;

    std::ostringstream graph = numberStream();
    graph << "B 2 " << gx1 << ' ' << gy1 << ' ' << gx2 << ' ' << gy2 << " {flags=graph y1=" << limits.yMin
          << " y2=" << limits.yMax
          << " ypos1=0 ypos2=2 divy=5 subdivy=1 unity=1 x1=0 x2=" << *tstopSec
          << " divx=5 subdivx=1 xlabmag=1.0 ylabmag=1.0 node=" << *probe
          << " color=4 dataset=-1 unitx=1 logx=0 logy=0}\n";
    return graph.str();
}

bool instanceLooksQucsNative(const Instance &inst)
{
    if (findProperty(inst.properties(), "qucs.type") != nullptr) {
        return true;
    }
    const std::string stem = cellStem(inst.cellName());
    return stem == "INCLSCR" || stem == ".TR" || stem == "TR" || stem == "GND" || stem == "Vdc" || stem == "Vpulse"
        || stem == "Port" || stem == "Lib" || stem == "Sub" || stem == "SpicePar" || stem == "SpGlobPar";
}

bool blockLooksQucsNative(const Block &block)
{
    for (const Instance &inst : block.instances()) {
        if (instanceLooksQucsNative(inst)) {
            return true;
        }
    }
    return false;
}

} // namespace

void annotateInstanceForStorage(Instance &inst)
{
    const std::string stem = cellStem(inst.cellName());
    if (!findProperty(inst.properties(), "qucs.type")) {
        if (stem == "INCLSCR" || stem == ".TR" || stem == "TR" || stem == "GND" || stem == "Vdc" || stem == "Vpulse"
            || stem == "Port" || stem == "Lib" || stem == "launcher" || stem == "SpicePar" || stem == "SpGlobPar") {
            addProperty(inst.properties(), "qucs.type", stem == "TR" ? ".TR" : stem);
        }
    }
    annotatePrimitiveReference(inst);
}

void annotateBlockForStorage(Block &block)
{
    for (Instance &inst : block.instances()) {
        annotateInstanceForStorage(inst);
    }
}

std::optional<std::string> graphRecordForContent(const Block &block, const CellContent &content)
{
    if (std::optional<std::string> fromDiagram = buildGraphRecordFromQucsDiagram(block, content)) {
        return fromDiagram;
    }
    return buildTransientGraphRecord(block, effectiveDbuPerEditorUnit(content));
}

std::vector<std::string> collectSectionLines(const std::vector<Property> &props, const std::string &name)
{
    std::vector<std::string> lines;
    for (const Property &prop : props) {
        if (prop.name == name) {
            lines.push_back(prop.value);
        }
    }
    return lines;
}

void replaceSectionLines(std::vector<Property> &props, const std::string &name, const std::vector<std::string> &lines)
{
    props.erase(std::remove_if(props.begin(), props.end(),
                               [&](const Property &prop) { return prop.name == name; }),
                props.end());
    for (const std::string &line : lines) {
        props.push_back({name, line});
    }
}

void copyAllSectionLinesIfMissing(std::vector<Property> &dest, const std::vector<Property> &src,
                                const std::string &name)
{
    for (const Property &prop : dest) {
        if (prop.name == name) {
            return;
        }
    }
    for (const Property &prop : src) {
        if (prop.name == name) {
            dest.push_back(prop);
        }
    }
}

bool isGraphBox(int layer, const std::string &attributes)
{
    if (layer != 2) {
        return false;
    }
    const std::vector<Property> props = parseAttributes(attributes);
    const std::string *flags = findProperty(props, "flags");
    return flags != nullptr && flags->find("graph") != std::string::npos;
}

bool isLayer2Box(const Shape &shape)
{
    const std::string *layer = findProperty(shape.properties(), "xschem.native.layer");
    return shape.rect() != nullptr && layer != nullptr &&
           findProperty(shape.properties(), "xschem.native.attributes") != nullptr &&
           integerField<int>("xschem.native.layer", *layer) == 2;
}

bool isGraphShape(const Shape &shape)
{
    return isLayer2Box(shape) && isGraphBox(2, *findProperty(shape.properties(), "xschem.native.attributes"));
}

bool isLayer5Box(const Shape &shape)
{
    if (shape.type() != Shape::Type::Rect || shape.rect() == nullptr) {
        return false;
    }
    const std::string *layer = findProperty(shape.properties(), "pinWidth");
    return layer != nullptr && *layer == "5";
}

bool isElectricalSymbolPin(const Shape &shape)
{
    if (shape.type() != Shape::Type::Rect || shape.rect() == nullptr) {
        return false;
    }
    if (const std::string *width = findProperty(shape.properties(), "pinWidth")) {
        if (*width != "5") {
            return false;
        }
    }
    const auto &props = shape.properties();
    return findProperty(props, "name") != nullptr || findProperty(props, "lab") != nullptr
        || findProperty(props, "pinName") != nullptr || findProperty(props, "pinnumber") != nullptr
        || findProperty(props, "sim_pinnumber") != nullptr || findProperty(props, "editor.pinnumber") != nullptr;
}

bool isValidGraphRecord(const std::string &record)
{
    const std::size_t open = record.find('{');
    const std::size_t close = record.rfind('}');
    return record.rfind("B 2 ", 0) == 0 && open != std::string::npos && close != std::string::npos && open < close &&
           isGraphBox(2, record.substr(open + 1, close - open - 1));
}

namespace {

// Sorts shapes by a stored position (kPropWireIndex, kPropBoxIndex, kPropPinIndex); shapes without one keep their
// order after the others. Throws on a position that is not a whole number.
void sortByPosition(std::vector<const Shape *> &shapes, const char *property)
{
    std::vector<std::pair<std::optional<std::uint64_t>, const Shape *>> keyed;
    for (const Shape *shape : shapes) {
        const std::string *value = findProperty(shape->properties(), property);
        keyed.emplace_back(value ? std::optional<std::uint64_t>(integerField<std::uint64_t>(property, *value))
                                 : std::nullopt,
                           shape);
    }
    std::stable_sort(keyed.begin(), keyed.end(), [](const auto &a, const auto &b) {
        return a.first && (!b.first || *a.first < *b.first);
    });
    for (std::size_t k = 0; k < shapes.size(); ++k) {
        shapes[k] = keyed[k].second;
    }
}

// Shapes in the order Xschem holds them: layer 2 boxes by their position (kPropBoxIndex), those
// without one (saved by an earlier native editor) after them; layer 5 boxes (pins) by kPropPinIndex or,
// in files saved before it existed, by editor.pinnumber; other shapes as stored.
std::vector<const Shape *> xschemOrder(const Block &block)
{
    std::vector<const Shape *> shapes;
    std::vector<const Shape *> boxes;
    std::vector<std::size_t> slots;
    for (const Shape &shape : block.shapes()) {
        if (isLayer2Box(shape)) {
            slots.push_back(shapes.size());
            boxes.push_back(&shape);
        }
        shapes.push_back(&shape);
    }
    sortByPosition(boxes, kPropBoxIndex);
    for (std::size_t k = 0; k < slots.size(); ++k) {
        shapes[slots[k]] = boxes[k];
    }

    std::vector<const Shape *> pins;
    std::vector<std::size_t> pinSlots;
    bool indexed = false;
    for (std::size_t k = 0; k < shapes.size(); ++k) {
        if (isLayer5Box(*shapes[k])) {
            pinSlots.push_back(k);
            pins.push_back(shapes[k]);
            indexed = indexed || findProperty(shapes[k]->properties(), kPropPinIndex) != nullptr;
        }
    }
    sortByPosition(pins, indexed ? kPropPinIndex : "editor.pinnumber");
    for (std::size_t k = 0; k < pinSlots.size(); ++k) {
        shapes[pinSlots[k]] = pins[k];
    }
    return shapes;
}

// The B record of the graph shape Xschem holds last, if the view has graph shapes.
std::optional<std::string> lastGraphRecord(const Block &block, double dbuPerEditorUnit)
{
    const std::vector<const Shape *> order = xschemOrder(block);
    const auto last = std::find_if(order.rbegin(), order.rend(), [](const Shape *shape) { return isGraphShape(*shape); });
    if (last == order.rend()) {
        return std::nullopt;
    }
    const Box &box = (*last)->rect()->box;
    std::ostringstream out = numberStream();
    out << "B 2";
    for (const std::int64_t value : {box.llx, box.lly, box.urx, box.ury}) {
        out << ' ';
        writeCoord(out, value, dbuPerEditorUnit);
    }
    out << " {" << *findProperty((*last)->properties(), "xschem.native.attributes") << '}';
    return out.str();
}

} // namespace

void removeInvalidGraphProperties(std::vector<Property> &props)
{
    props.erase(std::remove_if(props.begin(), props.end(),
                               [](const Property &prop) {
                                   return prop.name == "section.graph" && !isValidGraphRecord(prop.value);
                               }),
                props.end());
}

std::string stripGraphNodeToken(std::string token)
{
    while (!token.empty()
           && (token.front() == '"' || token.front() == '\'' || std::isspace(static_cast<unsigned char>(token.front())))) {
        token.erase(token.begin());
    }
    while (!token.empty()
           && (token.back() == '"' || token.back() == '\'' || std::isspace(static_cast<unsigned char>(token.back())))) {
        token.pop_back();
    }
    return token;
}

/*! Parse xschem graph node=… (may be quoted and span lines: node="out\\nin"). */
std::vector<std::string> parseGraphNodeNames(const std::string &graphRecord)
{
    std::vector<std::string> nodes;
    const std::size_t nodePos = graphRecord.find("node=");
    if (nodePos == std::string::npos) {
        return nodes;
    }
    std::size_t start = nodePos + 5;
    while (start < graphRecord.size()
           && std::isspace(static_cast<unsigned char>(graphRecord[start]))) {
        ++start;
    }
    std::string raw;
    if (start < graphRecord.size() && graphRecord[start] == '"') {
        ++start;
        const std::size_t end = graphRecord.find('"', start);
        if (end == std::string::npos) {
            return nodes;
        }
        raw = graphRecord.substr(start, end - start);
    } else {
        const std::size_t end = graphRecord.find_first_of(" \t}\n", start);
        raw = graphRecord.substr(start, end == std::string::npos ? std::string::npos : end - start);
    }
    std::string token;
    for (char ch : raw) {
        if (ch == '\n' || ch == '\r' || ch == '\t' || ch == ' ' || ch == ',') {
            token = stripGraphNodeToken(std::move(token));
            if (!token.empty()) {
                nodes.push_back(token);
            }
            token.clear();
            continue;
        }
        token.push_back(ch);
    }
    token = stripGraphNodeToken(std::move(token));
    if (!token.empty()) {
        nodes.push_back(token);
    }
    return nodes;
}

std::string portNetNameForGraph(const Instance &inst)
{
    if (const std::string *lab = findProperty(inst.properties(), "lab"); lab && !lab->empty()) {
        return stripGraphNodeToken(*lab);
    }
    if (const std::string *num = findProperty(inst.properties(), "param.0"); num && !num->empty()) {
        return stripGraphNodeToken(*num);
    }
    return {};
}

bool isPortInstance(const Instance &inst)
{
    const std::string stem = cellStem(inst.cellName());
    if (stem == "Port" || stem == "lab_pin" || stem == "iopin" || stem == "ipin" || stem == "opin") {
        return true;
    }
    if (const std::string *qt = findProperty(inst.properties(), "qucs.type"); qt && *qt == "Port") {
        return true;
    }
    return false;
}

void pickVinVoutFromNodes(const std::vector<std::string> &nodes, std::string &vin, std::string &vout)
{
    for (const std::string &net : nodes) {
        const std::string lower = toLowerAscii(net);
        if (lower.empty()) {
            continue;
        }
        if (lower.find("in") != std::string::npos && lower.find("out") == std::string::npos) {
            vin = lower;
        } else if (lower.find("out") != std::string::npos) {
            vout = lower;
        } else if (vout == "vout" || vout.empty()) {
            vout = lower;
        }
    }
}

std::vector<std::string> graphRecordToDiagramLines(const std::string &graphRecord, const Block &block)
{
    const std::size_t tag = graphRecord.find("B 2 ");
    if (tag == std::string::npos) {
        return {};
    }
    int gx1 = 0;
    int gy1 = 0;
    int gx2 = 0;
    int gy2 = 0;
    if (std::sscanf(graphRecord.c_str() + tag + 4, "%d %d %d %d", &gx1, &gy1, &gx2, &gy2) != 4) {
        return {};
    }
    const int w = std::abs(gx2 - gx1);
    const int h = std::abs(gy2 - gy1);
    if (w <= 0 || h <= 0) {
        return {};
    }
    const int x = std::min(gx1, gx2);
    const int bottomY = std::max(gy1, gy2);

    std::string vin = "vin";
    std::string vout = "vout";
    pickVinVoutFromNodes(parseGraphNodeNames(graphRecord), vin, vout);
    for (const Instance &inst : block.instances()) {
        if (!isPortInstance(inst)) {
            continue;
        }
        const std::string net = portNetNameForGraph(inst);
        if (net.empty()) {
            continue;
        }
        const std::string lower = toLowerAscii(net);
        if (lower.find("in") != std::string::npos && lower.find("out") == std::string::npos) {
            vin = lower;
        } else if (lower.find("out") != std::string::npos) {
            vout = lower;
        }
    }
    vin = stripGraphNodeToken(vin);
    vout = stripGraphNodeToken(vout);
    if (vin.empty()) {
        vin = "vin";
    }
    if (vout.empty()) {
        vout = "vout";
    }

    std::ostringstream rect = numberStream();
    rect << formatRectDiagramOpening(x, bottomY, w, h, axisLimitsFromGraphRecord(graphRecord, block)) << '\n';
    // Match AbstractSpiceKernel::normalizeVarsNames transient prefix used in .dat.ngspice.
    rect << "\t<\"ngspice/tran.v(" << vout << ")\" #0000ff 0 3 0 0 0 0>\n";
    rect << "\t<\"ngspice/tran.v(" << vin << ")\" #ff0000 0 3 0 0 0 0>\n";
    rect << "</Rect>";
    return {rect.str()};
}

std::optional<std::string> graphRecordToDiagramRectLine(const std::string &graphRecord, const Block &block)
{
    const std::size_t tag = graphRecord.find("B 2 ");
    if (tag == std::string::npos) {
        return std::nullopt;
    }
    int gx1 = 0;
    int gy1 = 0;
    int gx2 = 0;
    int gy2 = 0;
    if (std::sscanf(graphRecord.c_str() + tag + 4, "%d %d %d %d", &gx1, &gy1, &gx2, &gy2) != 4) {
        return std::nullopt;
    }
    const int w = std::abs(gx2 - gx1);
    const int h = std::abs(gy2 - gy1);
    if (w <= 0 || h <= 0) {
        return std::nullopt;
    }
    const int x = std::min(gx1, gx2);
    const int bottomY = std::max(gy1, gy2);
    return formatRectDiagramOpening(x, bottomY, w, h, axisLimitsFromGraphRecord(graphRecord, block));
}

void updateDiagramRectFromGraphRecord(std::vector<std::string> &diagramLines, const std::string &graphRecord,
                                    const Block &block)
{
    const std::optional<std::string> rectLine = graphRecordToDiagramRectLine(graphRecord, block);
    if (!rectLine) {
        return;
    }
    bool replaced = false;
    for (std::string &line : diagramLines) {
        if (line.rfind("<Rect ", 0) == 0) {
            line = *rectLine;
            replaced = true;
            break;
        }
    }
    if (!replaced) {
        diagramLines.insert(diagramLines.begin(), *rectLine);
    }
}

void syncDualToolGraphProperties(Block &block, CellContent &content, GraphSyncDirection direction)
{
    std::vector<Property> &properties = content.properties();
    removeInvalidGraphProperties(properties);
    const std::optional<std::string> shapeGraph = lastGraphRecord(block, effectiveDbuPerEditorUnit(content));
    const std::string *graphProp = findProperty(properties, "section.graph");
    const bool storedGraph = graphProp != nullptr && isValidGraphRecord(*graphProp);
    const bool hasGraph = shapeGraph || storedGraph;
    // Only a copy for older builds: derived from the graph shapes, dropped once none is left.
    const bool diagramsCopy = content.sourceInfo().format() == "xschem" && !storedGraph;
    if (diagramsCopy && !shapeGraph) {
        replaceSectionLines(properties, "section.Diagrams", {});
    }
    std::vector<std::string> diagramLines = collectSectionLines(properties, "section.Diagrams");
    const bool hasDiagrams = !diagramLines.empty();

    if (!hasGraph && !hasDiagrams) {
        return;
    }

    const bool updateGraphFromDiagrams =
        direction == GraphSyncDirection::FromQucsDiagram
        || (direction == GraphSyncDirection::DeriveMissing && hasDiagrams && !hasGraph);
    const bool updateDiagramsFromGraph =
        direction == GraphSyncDirection::FromXschemGraph
        || (direction == GraphSyncDirection::DeriveMissing && hasGraph && (!hasDiagrams || diagramsCopy));

    if (updateGraphFromDiagrams && hasDiagrams && !shapeGraph) {
        if (std::optional<std::string> graph = buildGraphRecordFromQucsDiagram(block, content)) {
            replaceSingletonProperty(properties, "section.graph", *graph);
        }
    }
    if (updateDiagramsFromGraph) {
        const std::string *graph = shapeGraph ? &*shapeGraph : findProperty(properties, "section.graph");
        if (graph != nullptr && !graph->empty()) {
            if (hasDiagrams && direction == GraphSyncDirection::FromXschemGraph) {
                updateDiagramRectFromGraphRecord(diagramLines, *graph, block);
            } else {
                diagramLines = graphRecordToDiagramLines(*graph, block);
            }
            if (!diagramLines.empty()) {
                replaceSectionLines(properties, "section.Diagrams", diagramLines);
            }
        }
    }
}

std::vector<std::string> readRecordsFromText(const std::string &text, std::vector<std::string> &errors)
{
    (void)errors;
    std::vector<std::string> records;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (trim(line).empty()) {
            continue;
        }
        std::string record = line;
        int braceBalance = countBraceDelta(line);
        while (braceBalance > 0 && std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            record.push_back('\n');
            record += line;
            braceBalance += countBraceDelta(line);
        }
        records.push_back(record);
    }
    return records;
}

std::vector<std::string> readRecords(const std::string &path, std::vector<std::string> &errors)
{
    std::ifstream in(path);
    if (!in) {
        errors.push_back("Cannot open Xschem file: " + path);
        return {};
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return readRecordsFromText(buffer.str(), errors);
}

Record parseRecord(const std::string &raw)
{
    Record r;
    std::size_t pos = 0;
    while (pos < raw.size() && std::isspace(static_cast<unsigned char>(raw[pos]))) {
        ++pos;
    }
    if (pos == raw.size()) {
        throw std::runtime_error("Empty Xschem record");
    }
    r.kind = raw[pos++];
    const auto braced = [&]() {
        std::string token;
        if (!extractBracedToken(raw, pos, token)) {
            throw std::runtime_error(std::string("Unterminated string in Xschem ") + r.kind +
                                     " record: an unescaped { in it is never closed (Xschem ends the string at the first unescaped })");
        }
        return token.substr(1, token.size() - 2);
    };
    const auto number = [&]() {
        double value = 0;
        if (!readDoubleToken(raw, pos, value)) {
            throw std::runtime_error(std::string("Missing number in Xschem ") + r.kind + " record");
        }
        return value;
    };
    const auto integer = [&]() {
        int value = 0;
        if (!readIntToken(raw, pos, value)) {
            throw std::runtime_error(std::string("Missing integer in Xschem ") + r.kind + " record");
        }
        return value;
    };
    if (std::string("vGKVSEF").find(r.kind) != std::string::npos) {
        r.attributes = braced();
        return r;
    }
    int count = 0;
    switch (r.kind) {
    case 'C': case 'T': r.text = braced(); count = 2; break;
    case 'N': count = 4; break;
    case 'L': case 'B': r.layer = integer(); count = 4; break;
    case 'A': r.layer = integer(); count = 5; break;
    case 'P':
        r.layer = integer();
        count = integer();
        if (count < 2 || count > 1000000) {
            throw std::runtime_error("Invalid Xschem polygon size");
        }
        count *= 2;
        break;
    default: throw std::runtime_error(std::string("Unsupported Xschem record ") + r.kind);
    }
    for (int i = 0; i < count; ++i) {
        r.values.push_back(number());
    }
    if (r.kind == 'C' || r.kind == 'T') {
        r.rotation = integer();
        r.flip = integer();
    }
    if (r.kind == 'T') {
        r.values.push_back(number());
        r.values.push_back(number());
    }
    r.attributes = braced();
    return r;
}

std::string decodeString(const std::string &value)
{
    std::string out;
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '\\' && i + 1 < value.size()) {
            ++i;
        }
        out += value[i];
    }
    return out;
}

std::vector<Property> parseAttributes(const std::string &encoded)
{
    std::vector<Property> props;
    parseAttrBlock('{' + encoded + '}', props);
    return props;
}

bool generatedNetName(const std::string &name) { return !name.empty() && name[0] == '#'; }

XschemNets schematicNets(const std::vector<std::string> &records, XschemSymbols &symbols, double dbuPerEditorUnit)
{
    auto value = [](const std::vector<Property> &props, const char *name) {
        const std::string *v = findProperty(props, name);
        return v ? *v : std::string();
    };
    auto ignored = [](const std::string &v) { return xschemTrue(v) || v == "open"; };
    auto dbu = [&](double units) { return editorUnitsToDbu(units, dbuPerEditorUnit); };
    bool oldFormat = true; // a file without file_version is 1.0 (read_xschem_file)
    std::vector<Record> components;
    std::vector<Netlister::Wire> wires;
    for (std::size_t i = 0; i < records.size(); ++i) {
        const std::string &raw = records[i];
        if (raw.empty()) continue;
        if (raw[0] == '[') { // a symbol embedded after its instance
            std::vector<std::string> body;
            for (++i; i < records.size() && records[i].rfind(']', 0) != 0; ++i) body.push_back(records[i]);
            if (i == records.size()) throw std::runtime_error("Embedded Xschem symbol without closing ]");
            if (components.empty()) continue; // Xschem skips a block with no instance before it
            symbols.addEmbedded(components.back().text, body, oldFormat);
            continue;
        }
        if (raw[0] == 'v') {
            const std::string version = value(parseAttributes(parseRecord(raw).attributes), "file_version");
            oldFormat = version.empty() || version == "1.0";
        } else if (raw[0] == 'C') {
            Record r = parseRecord(raw);
            r.text = decodeString(r.text);
            components.push_back(std::move(r));
        } else if (raw[0] == 'N') {
            const Record r = parseRecord(raw);
            const auto props = parseAttributes(r.attributes);
            wires.push_back({{dbu(r.values[0]), dbu(r.values[1]), dbu(r.values[2]), dbu(r.values[3]), value(props, "lab")},
                             ignored(value(props, "spice_ignore")), {}});
        }
    }
    std::vector<Netlister::Instance> instances;
    for (const Record &c : components) {
        Netlister::Instance n;
        const auto props = parseAttributes(c.attributes);
        n.name = value(props, "name");
        const XschemSymbol *symbol = nullptr;
        try {
            symbol = symbols.find(c.text, oldFormat);
        } catch (const std::exception &e) {
            throw std::runtime_error("Instance " + n.name + " (symbol " + c.text + "): " + e.what());
        }
        if (!symbol)
            throw std::runtime_error("Instance " + n.name + ": symbol " + c.text + " not found (" + symbols.searchDescription() + ")");
        n.type = value(symbol->attributes, "type");
        n.lab = value(props, "lab");
        const std::string own = value(props, "spice_ignore"), shared = value(symbol->attributes, "spice_ignore");
        n.ignored = ignored(own) || ignored(shared);
        n.shorted = own == "short" || shared == "short";
        std::set<std::string> names;
        for (const auto &pin : symbol->pins) {
            const auto [x, y] = placeSymbolPoint(pin.x, pin.y, c.values[0], c.values[1], c.rotation, c.flip);
            n.at.push_back({dbu(x), dbu(y)});
            n.pinNames.push_back(pin.name);
            n.passThrough = !names.insert(pin.name).second || n.passThrough;
        }
        n.node.resize(n.at.size());
        instances.push_back(std::move(n));
    }
    Netlister netlister(std::move(instances), std::move(wires));
    netlister.run();
    XschemNets nets;
    for (const auto &w : netlister.wires()) nets.wires.push_back(w.ignored ? std::string() : w.node);
    for (std::size_t i = 0; i < netlister.instances().size(); ++i) {
        const auto &n = netlister.instances()[i];
        for (std::size_t p = 0; p < n.at.size(); ++p)
            if (!n.node[p].empty() && netlister.connected(i, p)) nets.pins.push_back({Point{n.at[p].x, n.at[p].y}, n.node[p], i});
    }
    return nets;
}

std::vector<Net> netsByName(const std::vector<NamedPoint> &points)
{
    std::vector<Net> nets;
    std::map<std::pair<std::string, std::size_t>, std::size_t> index;
    std::vector<std::set<std::pair<std::int64_t, std::int64_t>>> seen;
    for (const NamedPoint &p : points) {
        auto [it, added] = index.try_emplace({p.net, generatedNetName(p.net) ? p.part : 0}, nets.size());
        if (added) {
            nets.emplace_back(p.net);
            seen.emplace_back();
        }
        if (seen[it->second].insert({p.at.x, p.at.y}).second) nets[it->second].terms().emplace_back(p.net, 0, p.at);
    }
    return nets;
}

void importRecords(const std::vector<std::string> &records, Cell &cell, CellContent &content,
                   std::vector<std::string> &warnings, const XschemNets *nets)
{
    Block &block = content.block();
    block.instances().clear();
    block.nets().clear();
    block.shapes().clear();
    content.properties().clear();
    cell.properties().clear();
    content.sourceInfo() = SourceInfo{};

    g_dbuPerEditorUnit = content.dbuPerEditorUnit() > 0.0 ? content.dbuPerEditorUnit() : kXschemDbuPerEditorUnit;

    const std::uint32_t wireLayer = ensureLayer(content, "wire", LayerPurpose::Wire);
    const std::uint32_t drawingLayer = ensureLayer(content, "drawing", LayerPurpose::Drawing);
    const std::uint32_t labelLayer = ensureLayer(content, "label", LayerPurpose::Label);
    const std::uint32_t pinLayer = ensureLayer(content, "pin", LayerPurpose::Pin);

    std::vector<WireRec> wires;
    bool oldFormat = true; // a file without file_version is 1.0 (read_xschem_file)
    for (const std::string &raw : records) {
        if (raw.empty()) {
            continue;
        }
        switch (raw[0]) {
        case 'v':
            parseVersionRecord(raw, content.sourceInfo());
            oldFormat = content.sourceInfo().fileVersion().empty() || content.sourceInfo().fileVersion() == "1.0";
            break;
        case 'G':
        case 'K':
        case 'V':
        case 'S':
        case 'E':
            parseMetadataRecord(raw[0], raw, cell, content);
            break;
        case 'C': {
            parseComponentRecord(raw, block, warnings, nets != nullptr, oldFormat);
            if (raw.find("launcher.sym") != std::string::npos || raw.find("{launcher.sym}") != std::string::npos) {
                setProperty(content.properties(), "section.launcher", raw);
            }
            break;
        }
        case 'N': {
            WireRec wire = parseNetRecord(raw, warnings);
            if (nets) {
                // The lab an Xschem save after netlisting writes, except that a wire without lab
                // gets no made-up one; a skipped (spice_ignore) wire keeps its own.
                const std::string &net = nets->wires.at(wires.size());
                if (!net.empty() && !(wire.label.empty() && net[0] == '#')) {
                    wire.label = net;
                }
            }
            wires.push_back(wire);
            Shape::PathData path;
            path.layerId = wireLayer;
            path.width = 1;
            path.points = {Point{wire.x1, wire.y1}, Point{wire.x2, wire.y2}};
            Shape shape(path);
            if (!wire.label.empty()) {
                addProperty(shape.properties(), "lab", wire.label);
            }
            block.shapes().push_back(std::move(shape));
            break;
        }
        case 'L':
            parseLineRecord(raw, block, drawingLayer);
            break;
        case 'T':
            parseTextRecord(raw, block, labelLayer, warnings);
            break;
        case 'P':
            parsePolygonRecord(raw, block, drawingLayer);
            break;
        case 'B':
            parseBoxRecord(raw, block, drawingLayer, pinLayer, warnings);
            break;
        case 'A':
            parseArcRecord(raw, block, drawingLayer);
            break;
        default:
            warnings.push_back("Skipping unsupported Xschem record: " + raw.substr(0, 1));
            break;
        }
    }
    if (nets) {
        buildNetsFromNetlist(*nets, wires, block);
        setProperty(content.properties(), kPropXschemSymbols, "1");
    } else {
        buildNetsFromWires(wires, block);
    }
    // Compact ROOM storage regroups pin rectangles, so the electrical order has to be
    // kept on the pin. sim_pinnumber wins when every pin has one; otherwise file order.
    // Store a synthesized order as editor.pinnumber so Xschem round-trip does not grow
    // a pinnumber= attribute the source file never had.
    {
        std::vector<Shape *> pins;
        bool allSim = true;
        for (Shape &shape : block.shapes()) {
            if (shape.type() != Shape::Type::Rect || shape.rect() == nullptr) {
                continue;
            }
            if (layerPurpose(content, shape.rect()->layerId) != LayerPurpose::Pin
                || !isElectricalSymbolPin(shape)) {
                continue;
            }
            pins.push_back(&shape);
            if (findProperty(shape.properties(), "sim_pinnumber") == nullptr) {
                allSim = false;
            }
        }
        int next = 1;
        for (Shape *pin : pins) {
            if (findProperty(pin->properties(), "pinnumber") != nullptr
                || findProperty(pin->properties(), "editor.pinnumber") != nullptr) {
                continue;
            }
            std::string number = std::to_string(next);
            if (allSim) {
                if (const std::string *sim = findProperty(pin->properties(), "sim_pinnumber")) {
                    number = *sim;
                }
            }
            pin->properties().push_back({"editor.pinnumber", number});
            ++next;
        }
    }
    block.recomputeBBox();
    if (content.dbuPerEditorUnit() <= 0.0) {
        content.setDbuPerEditorUnit(g_dbuPerEditorUnit);
    }
}

namespace {

// Writes the records of exportRecords (native: of collectRecords) and, per record, the id of the
// shape or instance it came from (0 for header and synthesized records).
void writeRecords(std::ostream &out, std::vector<std::uint64_t> &ids, const Cell &cell, const CellContent &content,
                  bool native)
{
    CellContent working = content;
    const std::string &format = working.sourceInfo().format();
    // Views read with Xschem's symbols are Xschem's (also file_version 1.0 ones without a v record);
    // they and native records are written as stored.
    const bool readWithSymbols = findProperty(working.properties(), kPropXschemSymbols) != nullptr;
    // Compact .schematic.room keeps format "xschem" after native attributes are gone.
    // One GND or qucs.type must not send that sheet through the Qucs exporter (Room #24).
    const bool fromXschem = format == "xschem" || readWithSymbols;
    const bool asStored = native || readWithSymbols;
    const bool fromQucs = format == "qucs" || format == "qucs_s" || (!fromXschem && blockLooksQucsNative(working.block()));
    if (fromQucs) {
        // Qucs diagram geometry is authoritative when opening in Xschem (fixes stale section.graph).
        syncDualToolGraphProperties(working.block(), working, GraphSyncDirection::FromQucsDiagram);
    } else {
        syncDualToolGraphProperties(working.block(), working, GraphSyncDirection::DeriveMissing);
    }

    const Block &block = working.block();
    g_dbuPerEditorUnit = effectiveDbuPerEditorUnit(working);

    PrimitiveResolver resolver;
    resolver.loadFromEnvironment();
    if (!fromXschem) {
        canonicalizeBlockPrimitives(working.block(), &resolver);
        propagateNetNames(working.block(), &resolver, g_dbuPerEditorUnit);
    }

    writeVersionRecord(out, working.sourceInfo());
    ids.push_back(0);
    if (working.viewType() == ViewType::Symbol && isAnalogLibControllerSymbol(cell.name())) {
        // Xschem applies type/format from K (not G) for netlist_commands.
        writeSectionRecord(out, 'G', "");
    } else if (const std::string *sectionG = findProperty(working.properties(), std::string(kSectionPrefix) + "g")) {
        writeSectionRecord(out, 'G', *sectionG);
    } else if (!cell.properties().empty()) {
        out << 'G' << ' ' << formatAttrBlock(cell.properties()) << '\n';
    } else {
        writeSectionRecord(out, 'G', "");
    }
    ids.push_back(0);

    std::vector<Property> kProps;
    for (const Property &prop : working.properties()) {
        if (prop.name.rfind(kSectionPrefix, 0) == 0 || prop.name.rfind("editor.", 0) == 0) {
            continue;
        }
        kProps.push_back(prop);
    }
    if (working.viewType() == ViewType::Symbol && isAnalogLibControllerSymbol(cell.name())) {
        replaceSingletonProperty(kProps, "type", "netlist_commands");
        replaceSingletonProperty(kProps, "template", "name=@name only_toplevel=true value=@value");
        replaceSingletonProperty(kProps, "format", "@value");
    }
    if (!kProps.empty()) {
        normalizeSubcircuitMetadata(kProps);
        out << 'K' << ' ' << formatAttrBlock(kProps) << '\n';
        ids.push_back(0);
    }

    const std::string *sectionV = findProperty(working.properties(), std::string(kSectionPrefix) + "v");
    const std::string *sectionS = findProperty(working.properties(), std::string(kSectionPrefix) + "s");
    const std::string *sectionE = findProperty(working.properties(), std::string(kSectionPrefix) + "e");
    writeSectionRecord(out, 'V', sectionV ? *sectionV : "");
    writeSectionRecord(out, 'S', sectionS ? *sectionS : "");
    writeSectionRecord(out, 'E', sectionE ? *sectionE : "");
    ids.insert(ids.end(), 3, 0);

    // Graph shapes are written with the other shapes; a Qucs diagram or section.graph only for views
    // without them.
    std::optional<std::string> graphRecord;
    const bool graphShapes = std::any_of(block.shapes().begin(), block.shapes().end(), isGraphShape);
    if (fromQucs && !graphShapes) {
        if (std::optional<std::string> fromDiagram = buildGraphRecordFromQucsDiagram(block, working)) {
            graphRecord = std::move(fromDiagram);
        }
    }
    if (!graphRecord && !graphShapes) {
        if (const std::string *storedGraph = findProperty(working.properties(), "section.graph")) {
            if (isValidGraphRecord(*storedGraph)) {
                graphRecord = *storedGraph;
            }
        }
    }

    std::vector<std::pair<Point, Point>> pinRetargets;
    if (fromQucs) {
        pinRetargets.reserve(block.instances().size() * 4);
        for (const Instance &inst : block.instances()) {
            appendQucsToXschemPinRetargets(inst, g_dbuPerEditorUnit, pinRetargets);
        }
    }

    std::vector<Shape::PathData> wirePaths;
    std::vector<std::vector<Property>> wirePropsOwned;
    std::vector<std::uint64_t> wireIds;
    std::vector<const Shape *> orderedShapes;
    for (const Shape &shape : block.shapes()) {
        orderedShapes.push_back(&shape);
    }
    // Wires in source order (kPropWireIndex): compact storage may have regrouped them.
    sortByPosition(orderedShapes, kPropWireIndex);
    for (const Shape *ordered : orderedShapes) {
        const Shape &shape = *ordered;
        if (layerPurpose(working, shapeLayerId(shape)) != LayerPurpose::Wire) {
            continue;
        }
        if (const Shape::PathData *path = shape.path()) {
            if (path->points.size() >= 2) {
                wirePaths.push_back(*path);
                wirePropsOwned.push_back(shape.properties());
                wireIds.push_back(shape.id());
            }
        }
    }
    std::vector<std::pair<Point, Point>> gndSnaps;
    if (!pinRetargets.empty() && !wirePaths.empty()) {
        std::vector<std::vector<Point>> polylines;
        polylines.reserve(wirePaths.size());
        for (const Shape::PathData &path : wirePaths) {
            polylines.push_back(path.points);
        }
        retargetWirePolylinesQucsToCore(polylines, pinRetargets, g_dbuPerEditorUnit);
        gndSnaps = snapGndOriginsToWireEnds(block.instances(), polylines, g_dbuPerEditorUnit);
        for (std::size_t i = 0; i < wirePaths.size(); ++i) {
            wirePaths[i].points = std::move(polylines[i]);
        }
    }
    for (std::size_t i = 0; i < wirePaths.size(); ++i) {
        if (const std::string *attributes = findProperty(wirePropsOwned[i], "xschem.native.attributes")) {
            out << 'N';
            writeCoords(out, {wirePaths[i].points[0], wirePaths[i].points[1]});
            out << " {" << *attributes << "}\n";
        } else {
            writeNetRecord(out, wirePaths[i], wirePropsOwned[i]);
        }
        ids.push_back(wireIds[i]);
    }

    for (const Shape *ordered : xschemOrder(working.block())) {
        const Shape &shape = *ordered;
        const LayerPurpose purpose = layerPurpose(working, shapeLayerId(shape));
        if (purpose == LayerPurpose::Wire) {
            continue;
        }
        if (writeNativeShapeRecord(out, shape)) {
            ids.push_back(shape.id());
            continue;
        }
        switch (shape.type()) {
        case Shape::Type::Path:
            if (findProperty(shape.properties(), "geometry") != nullptr) {
                writeArcFromPath(out, *shape.path(), shape.properties());
            } else {
                writeLineRecord(out, *shape.path());
            }
            ids.push_back(shape.id());
            break;
        case Shape::Type::Text:
            writeTextRecord(out, *shape.text(), shape.properties());
            ids.push_back(shape.id());
            break;
        case Shape::Type::Polygon:
            writePolygonRecord(out, *shape.polygon(), shape.properties());
            ids.push_back(shape.id());
            break;
        case Shape::Type::Rect:
            if (purpose == LayerPurpose::Pin) {
                writePinRecord(out, *shape.rect(), shape.properties());
                ids.push_back(shape.id());
            }
            break;
        case Shape::Type::Arc:
            writeArcRecord(out, *shape.arc(), shape.properties());
            ids.push_back(shape.id());
            break;
        default:
            break;
        }
    }

    bool hasLauncher = false;
    bool needWaveLauncher = false;
    std::string waveRawFile;

    for (const Instance &inst : block.instances()) {
        const std::string cell = inst.cellName();
        if (cell == "launcher.sym" || cell == "analogLib/launcher.sym" || cell == "launcher"
            || cell.find("launcher") != std::string::npos) {
            hasLauncher = true;
        }
        ids.push_back(inst.id());
        if (const std::string *attributes = findProperty(inst.properties(), "xschem.native.attributes")) {
            writeNativeComponentRecord(out, inst, *attributes);
        } else if (fromQucs || (!fromXschem && instanceNeedsQucsExportRemap(inst))) {
            Instance exported = instanceForQucsExport(inst);
            // FET pin X-lift moves vertical runs; snap GND C-records onto the new wire column.
            if (!gndSnaps.empty()) {
                const std::string gndStem = cellStem(exported.cellName());
                const std::string *gndType = findProperty(exported.properties(), "qucs.type");
                const bool isGnd = gndStem == "GND" || gndStem == "gnd"
                    || (gndType && (*gndType == "GND" || *gndType == "gnd"));
                if (isGnd) {
                    const Point origin{exported.transform().x, exported.transform().y};
                    for (const auto &snap : gndSnaps) {
                        const std::int64_t dx = origin.x - snap.first.x;
                        const std::int64_t dy = origin.y - snap.first.y;
                        if (dx * dx + dy * dy <= 4) {
                            Transform xf = exported.transform();
                            xf.x = snap.second.x;
                            xf.y = snap.second.y;
                            Instance moved(exported.cellName(), xf);
                            moved.properties() = exported.properties();
                            exported = std::move(moved);
                            break;
                        }
                    }
                }
            }
            if (const std::string *val = findProperty(exported.properties(), "value")) {
                const std::string raw = extractWriteRawFile(*val);
                if (!raw.empty()) {
                    needWaveLauncher = true;
                    waveRawFile = raw;
                }
            }
            // SP Analysis is loaded by xschem as sim_type=ac (save.c Plotname match).
            // "... raw sp" skips the dataset → empty graph + file picker.
            if (blockHasSpAnalysis(block)) {
                if (const std::string *cmd = findProperty(exported.properties(), "tclcommand");
                    cmd && cmd->find("raw_read") != std::string::npos) {
                    std::string fixed = *cmd;
                    const std::size_t tran = fixed.rfind(" tran");
                    if (tran != std::string::npos && tran + 5 == fixed.size()) {
                        fixed.replace(tran, 5, " ac");
                        setProperty(exported.properties(), "tclcommand", fixed);
                    }
                    const std::size_t sp = fixed.rfind(" sp");
                    if (sp != std::string::npos && sp + 3 == fixed.size()) {
                        fixed.replace(sp, 3, " ac");
                        setProperty(exported.properties(), "tclcommand", fixed);
                    }
                }
            }
            writeComponentRecord(out, exported);
        } else if (asStored) {
            writeStoredComponentRecord(out, inst);
        } else {
            writeComponentRecord(out, inst);
        }
    }

    if (!hasLauncher) {
        if (const std::string *storedLauncher = findProperty(working.properties(), "section.launcher")) {
            out << *storedLauncher;
            if (storedLauncher->empty() || storedLauncher->back() != '\n') {
                out << '\n';
            }
            ids.push_back(0);
            hasLauncher = true;
        }
    }

    // Qucs dual-tool TB uses .TR/.SP (no launcher). Restore launcher for Xschem when derivable from ROOM.
    if (fromQucs && needWaveLauncher && !hasLauncher && !waveRawFile.empty()) {
        const Box bbox = block.bbox();
        double launchX = dbuToEditorUnits(bbox.urx, g_dbuPerEditorUnit) + 100.0;
        double launchY = dbuToEditorUnits(bbox.ury, g_dbuPerEditorUnit) + 60.0;
        if (const std::optional<std::array<int, 4>> rect = qucsDiagramRectFromContent(content)) {
            launchX = static_cast<double>((*rect)[0] + std::min(170, (*rect)[2]));
            launchY = static_cast<double>((*rect)[1] + std::min(60, (*rect)[3] / 3));
        }
        Transform xf{editorUnitsToDbu(launchX, g_dbuPerEditorUnit), editorUnitsToDbu(launchY, g_dbuPerEditorUnit)};
        Instance launcher("analogLib/launcher.sym", xf);
        addProperty(launcher.properties(), "name", "h5");
        addProperty(launcher.properties(), "descr", "load waves");
        // xschem maps ngspice "SP Analysis" → ac (not a separate "sp" type).
        const std::string rawType =
            (waveRawFile.find("_sp") != std::string::npos || blockHasSpAnalysis(block)) ? "ac" : "tran";
        addProperty(launcher.properties(), "tclcommand",
                    "xschem raw_read $netlist_dir/" + waveRawFile + " " + rawType);
        writeComponentRecord(out, launcher);
        ids.push_back(0);
    }

    if (graphRecord) {
        out << *graphRecord;
        if (graphRecord->empty() || graphRecord->back() != '\n') {
            out << '\n';
        }
        ids.push_back(0);
    }
}

} // namespace

void exportRecords(std::ostream &out, const Cell &cell, const CellContent &content)
{
    std::ostringstream text = numberStream(); // `out` may write numbers in the process's locale
    std::vector<std::uint64_t> ids;
    writeRecords(text, ids, cell, content, false);
    out << text.str();
}

std::vector<Record> collectRecords(const Cell &cell, const CellContent &content)
{
    std::ostringstream text = numberStream();
    std::vector<std::uint64_t> ids;
    writeRecords(text, ids, cell, content, true);
    std::vector<std::string> errors;
    const std::vector<std::string> lines = readRecordsFromText(text.str(), errors);
    if (!errors.empty()) {
        throw std::runtime_error("Xschem export cannot be read back: " + errors.front());
    }
    if (lines.size() != ids.size()) {
        throw std::logic_error("Xschem export wrote " + std::to_string(lines.size()) + " records for " +
                               std::to_string(ids.size()) + " objects");
    }
    std::vector<Record> records;
    records.reserve(lines.size());
    for (std::size_t i = 0; i < lines.size(); ++i) {
        records.push_back(parseRecord(lines[i]));
        records.back().id = ids[i];
    }
    return records;
}

std::string exactNumber(double value)
{
    // libstdc++ before GCC 11 implements std::to_chars only for integers (RHEL8 / Rocky8 /
    // Qt MinGW 8.1). Prefer to_chars where doubles work; otherwise shortest classic-locale
    // text that strtodC reads back as the same value.
#if defined(__GNUC__) && !defined(__clang__) && (__GNUC__ < 11)
    if (!std::isfinite(value)) {
        throw std::runtime_error("Cannot format Xschem number");
    }
    for (int prec = 1; prec <= std::numeric_limits<double>::max_digits10; ++prec) {
        std::ostringstream out;
        out.imbue(std::locale::classic());
        out << std::defaultfloat << std::setprecision(prec) << value;
        const std::string text = out.str();
        char *end = nullptr;
        const double back = strtodC(text.c_str(), &end);
        if (end && *end == '\0' && back == value) {
            return text;
        }
    }
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::defaultfloat << std::setprecision(std::numeric_limits<double>::max_digits10) << value;
    return out.str();
#else
    char buffer[64];
    const auto [end, status] = std::to_chars(buffer, buffer + sizeof buffer, value);
    if (status != std::errc()) {
        throw std::runtime_error("Cannot format Xschem number");
    }
    return std::string(buffer, end);
#endif
}

std::string formatRecord(const Record &r)
{
    std::ostringstream out = numberStream();
    out << r.kind;
    if (std::string("vGKVSEF").find(r.kind) == std::string::npos) {
        if (r.kind == 'C' || r.kind == 'T') {
            out << " {" << r.text << '}';
        }
        if (std::string("LBAP").find(r.kind) != std::string::npos) {
            out << ' ' << r.layer;
        }
        if (r.kind == 'P') {
            out << ' ' << r.values.size() / 2;
        }
        for (std::size_t i = 0; i < r.values.size(); ++i) {
            if (i == 2 && r.kind == 'T') {
                out << ' ' << r.rotation << ' ' << r.flip;
            }
            out << ' ' << exactNumber(r.values[i]);
        }
        if (r.kind == 'C') {
            out << ' ' << r.rotation << ' ' << r.flip;
        }
    }
    out << " {" << r.attributes << '}';
    return out.str();
}

} // namespace room::xschem
