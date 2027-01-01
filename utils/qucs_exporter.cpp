/*!****************************************************************************************
 * \file qucs_exporter.cpp
 * \brief Qucs .sch exporter from ROOM schematic views.
 *****************************************************************************************/

#include "qucs_exporter.h"

#include "cell_content.h"
#include "coord_scale.h"
#include "enums.h"
#include "layer_spec.h"
#include "net.h"
#include "net_name_propagation.h"
#include "pin_retarget.h"
#include "primitive_resolver.h"
#include "room_json_io.h"
#include "property.h"
#include "pulse_params.h"
#include "qucs_lib_catalog.h"
#include "shape.h"
#include "xschem_format.h"
#include "xschem_io.h"
#include "xschem_symbols.h"

#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <optional>
#include <sstream>
#include <stdexcept>

namespace room {
namespace {

std::string sanitizeSingleLineProperty(std::string text)
{
    for (char &ch : text) {
        if (ch == '\r' || ch == '\n') {
            ch = ' ';
        }
    }
    return text;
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

std::vector<std::string> collectProperties(const std::vector<Property> &props, const std::string &prefix)
{
    std::vector<std::string> lines;
    for (const Property &prop : props) {
        if (prop.name == prefix) {
            lines.push_back(prop.value);
        }
    }
    return lines;
}

void ensureDataSetProperties(std::vector<std::string> &propertyLines, const std::string &cellName)
{
    if (cellName.empty()) {
        return;
    }
    bool hasDataSet = false;
    bool hasDataDisplay = false;
    for (const std::string &line : propertyLines) {
        if (line.find("DataSet=") != std::string::npos) {
            hasDataSet = true;
        }
        if (line.find("DataDisplay=") != std::string::npos) {
            hasDataDisplay = true;
        }
    }
    if (!hasDataSet) {
        propertyLines.push_back("<DataSet=" + cellName + ".dat>");
    }
    if (!hasDataDisplay) {
        propertyLines.push_back("<DataDisplay=" + cellName + ".dpl>");
    }
}

std::vector<std::string> normalizeDiagramLines(const std::vector<std::string> &lines)
{
    // Ngspice datasets store probes as "tran.v(node)" / "ac.v(node)".
    // Dual-tool ROOM graphs historically used bare "ngspice/v(node)"; rewrite on export
    // so Qucs Graph::loadDatFile can resolve them against .dat.ngspice.
    auto rewriteProbe = [](std::string &line, const char *bare, const char *withSim) {
        for (;;) {
            const std::size_t pos = line.find(bare);
            if (pos == std::string::npos) {
                break;
            }
            // Skip if already has a simulation prefix after "ngspice/".
            line.replace(pos, std::char_traits<char>::length(bare), withSim);
        }
    };

    // Repair probes broken by quoting graph node="out\\nin" as v("out) instead of v(out).
    auto stripEmbeddedQuotesInProbes = [](std::string &line) {
        for (const char *prefix : {"ngspice/tran.v(\"", "ngspice/tran.i(\"", "ngspice/v(\"", "ngspice/i(\"",
                                   "ngspice/ac.v(\"", "ngspice/ac.i(\"", "ngspice/dc.v(\"", "ngspice/dc.i(\""}) {
            for (;;) {
                const std::size_t pos = line.find(prefix);
                if (pos == std::string::npos) {
                    break;
                }
                // Drop the quote right after '('.
                line.erase(pos + std::char_traits<char>::length(prefix) - 1, 1);
            }
        }
        // Also drop a stray quote before ')': v(out") → v(out)
        for (const char *needle : {"\")\" #", "\")\"\t", "\")\"\n", "\")\">"}) {
            for (;;) {
                const std::size_t pos = line.find(needle);
                if (pos == std::string::npos) {
                    break;
                }
                line.erase(pos, 1); // remove the quote before )
            }
        }
    };

    std::vector<std::string> normalized;
    normalized.reserve(lines.size());
    for (std::string line : lines) {
        // Only rewrite bare ngspice/v( and ngspice/i( — leave existing tran./ac./dc. alone.
        rewriteProbe(line, "ngspice/v(", "ngspice/tran.v(");
        rewriteProbe(line, "ngspice/i(", "ngspice/tran.i(");
        // Undo double-prefix if a previous pass already had tran.
        for (;;) {
            const std::size_t pos = line.find("ngspice/tran.tran.");
            if (pos == std::string::npos) {
                break;
            }
            line.replace(pos, 17, "ngspice/tran.");
        }
        stripEmbeddedQuotesInProbes(line);
        normalized.push_back(std::move(line));
    }
    return normalized;
}

std::string normalizeQucsViewPropertyLine(const std::string &line, const std::string &cellName)
{
    if (cellName.empty()) {
        return line;
    }
    std::string normalized = line;
    const std::string schematicStem = cellName + ".schematic";
    const std::string replacement = cellName;
    for (const char *key : {"DataSet=", "DataDisplay="}) {
        const std::string marker = std::string(key) + schematicStem;
        std::size_t pos = 0;
        while ((pos = normalized.find(marker, pos)) != std::string::npos) {
            normalized.replace(pos, marker.size(), std::string(key) + replacement);
            pos += std::string(key).size() + replacement.size();
        }
    }
    return normalized;
}

bool xschemOriginPlacement(const Instance &inst)
{
    return findProperty(inst.properties(), "rotate") == nullptr
        && findProperty(inst.properties(), "mirror") == nullptr;
}

bool isQucsCurrentSource(const std::string &type)
{
    return type == "Idc" || type == "Iac" || type == "Ipulse" || type == "Iexp" || type == "Irect"
        || type == "Ifile" || type == "Ipwl" || type == "Iarith" || type == "isource";
}

// Xschem draws capa, ind and diode with the pins above each other, Qucs with the pins side by side.
bool isVerticalXschemTwoPin(const std::string &stem)
{
    return stem == "capa" || stem == "capa-2" || stem == "ind" || stem == "diode";
}

int orientToQucsRotate(Orient orient)
{
    int mirror = 0;
    int rotate = 0;
    orientToQucsPlacement(orient, mirror, rotate);
    return rotate;
}

int orientToQucsMirror(Orient orient)
{
    int mirror = 0;
    int rotate = 0;
    orientToQucsPlacement(orient, mirror, rotate);
    return mirror;
}

// Qucs schematic lines are single-line; keep embedded newlines as the two-character
// escape `\n` so .CUSTOMSIM / INCLSCR scripts survive Qucs→ROOM→Qucs.
std::string escapeQucsQuoted(const std::string &value)
{
    std::string out;
    out.reserve(value.size());
    for (char ch : value) {
        if (ch == '\n') {
            out += "\\n";
        } else if (ch != '\r') {
            out.push_back(ch);
        }
    }
    return out;
}

std::string quote(const std::string &value)
{
    return '"' + escapeQucsQuoted(value) + '"';
}

std::string xschemCellStem(const std::string &cellName)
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

std::string qucsComponentType(const std::string &cellName);
std::string qucsComponentTypeForInstance(const Instance &inst);
bool isNativeQucsComponentType(const std::string &type);

bool isAttachedHelperLibrary(const std::string &techLibrary)
{
    return techLibrary == "analogLib" || techLibrary == "commonLib";
}

bool shouldUseLibPrimitiveExport(const ResolvedPrimitive &resolved)
{
    const std::string stem = xschemCellStem(resolved.cellName);
    // analogLib and commonLib are attached by the user. Their cells become native
    // Qucs components or stay out of the netlist; they are not Qucs .lib parts.
    if (isAttachedHelperLibrary(resolved.techLibrary)) {
        return false;
    }
    if (stem.rfind("title", 0) == 0 || stem.rfind("annotate_", 0) == 0) {
        return false;
    }
    if (isQucsSchematicDecoration(resolved.cellName)) {
        return false;
    }
    const std::string mapped = qucsComponentType(resolved.cellName);
    // Remapped (vsource→Vpulse, res→R, …) or identity-but-built-in (Vdc, INCLSCR, .TR).
    if (mapped != stem || isNativeQucsComponentType(mapped)) {
        return false;
    }
    // Xschem global labels and no-connect markers are not Qucs library parts.
    if (stem == "sub" || stem == "noconn") {
        return false;
    }
    // Use <Lib> only for cells without a built-in Qucs component mapping (PDK, hierarchy).
    return true;
}

std::string qucsComponentType(const std::string &cellName)
{
    const std::string type = xschemCellStem(cellName);
    // Fallback only when commonLib is not attached: keep native Qucs Port.
    if (type == "iopin" || type == "ipin" || type == "opin" || type == "Port") {
        return "Port";
    }
    if (type == "gnd" || type == "GND") {
        return "GND";
    }
    // Prefer Qucs-native source cell names (analogLib) over legacy commonLib vsource.
    if (type == "Vdc" || type == "Vac" || type == "Vpulse" || type == "Vexp" || type == "Vrect" ||
        type == "Vfile" || type == "Vpwl" || type == "Varith") {
        return type;
    }
    if (type == "Idc" || type == "Iac" || type == "Ipulse" || type == "Iexp" || type == "Irect" ||
        type == "Ifile" || type == "Ipwl" || type == "Iarith") {
        return type;
    }
    if (type == "INCLSCR" || type == "SpiceLib" || type == ".TR" || type == "TR" || type == ".DC" || type == ".SW" ||
        type == ".AC" || type == ".SP" || type == ".HB" || type == "Pac" || type == "NutmegEq" || type == "SpicePar"
        || type == "SpGlobPar" || type == "SpiceCSPar") {
        return type == "TR" ? ".TR" : type;
    }
    if (type == "vsource") {
        return "Vpulse";
    }
    if (type == "isource") {
        return "Idc";
    }
    if (type == "res") {
        return "R";
    }
    if (type == "capa" || type == "capa-2") {
        return "C";
    }
    if (type == "ind") {
        return "L";
    }
    if (type == "diode") {
        return "DIODE_SPICE";
    }
    if (type == "lab_pin") {
        return "Port";
    }
    // lab_wire is Xschem-only routing aid; controllers use analogLib (INCLSCR, .TR, launcher).
    if (type == "lab_wire") {
        return "Sub";
    }
    if (type.rfind("title", 0) == 0) {
        return "Sub";
    }
    if (type == "parax_cap" || type == "capa") {
        return "C";
    }
    return type;
}

// Prefer explicit qucs.type on the instance (analogLib controllers in ROOM).
std::string qucsComponentTypeForInstance(const Instance &inst)
{
    if (const std::string *qt = findProperty(inst.properties(), "qucs.type"); qt && !qt->empty()) {
        if (*qt == "TR") {
            return ".TR";
        }
        return *qt;
    }
    const std::string stem = xschemCellStem(inst.cellName());
    if (stem == "vsource" || stem == "isource") {
        const std::string *value = findProperty(inst.properties(), "value");
        const std::string v = value ? *value : std::string{};
        std::string lower = v;
        for (char &ch : lower) {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        if (lower.find("portnum") != std::string::npos) {
            return stem == "vsource" ? "Pac" : "Iac";
        }
        if (lower.find("sin(") != std::string::npos || lower.find(" ac ") != std::string::npos
            || lower.rfind("ac ", 0) == 0 || lower.find("dc ") != std::string::npos && lower.find("ac") != std::string::npos) {
            return stem == "vsource" ? "Vac" : "Iac";
        }
        if (lower.find("exp(") != std::string::npos) {
            return stem == "vsource" ? "Vexp" : "Iexp";
        }
        if (lower.find("pulse") != std::string::npos) {
            return stem == "vsource" ? "Vpulse" : "Ipulse";
        }
        return stem == "vsource" ? "Vdc" : "Idc";
    }
    return qucsComponentType(inst.cellName());
}

bool isNativeQucsComponentType(const std::string &type)
{
    // Pac/NutmegEq/SpicePar live as analogLib *.symbol.room for Xschem, but must stay
    // built-in Qucs components on export — otherwise they become <Lib> or <Sub>.
    return type == "Port" || type == "GND" || type == "R" || type == "C" || type == "L" || type == "INDQ"
        || type == "Vdc" || type == "Vac" || type == "Vpulse" || type == "Vexp" || type == "Vrect"
        || type == "Vfile" || type == "Vpwl" || type == "Varith" || type == "Idc" || type == "Iac"
        || type == "Ipulse" || type == "Iexp" || type == "Irect" || type == "Ifile" || type == "Ipwl"
        || type == "Iarith" || type == "IProbe" || type == "VProbe" || type == "INCLSCR" || type == "SpiceLib"
        || type == ".TR" || type == "TR" || type == ".DC" || type == ".SW" || type == ".AC" || type == ".SP"
        || type == ".HB" || type == "vdd" || type == "vss" || type == "Sub"
        || type == "Pac" || type == "NutmegEq" || type == "Eqn"
        || type == "SpicePar" || type == "SpGlobPar" || type == "SpiceCSPar" || type == "SpiceOptions"
        || type == "SpiceIC" || type == "SpiceNodeset" || type == "SpiceFunc" || type == "SpiceInclude"
        || type == "SpiceModel" || type == ".CUSTOMSIM" || type == ".XYCESCR" || type == ".NOISE"
        || type == ".DISTO" || type == ".FOURIER" || type == ".PZ" || type == ".SENS" || type == ".MC"
        || type == "S4Q_V" || type == "S4Q_I" || type == "S4Q_S" || type == "S4Q_W" || type == "DIODE_SPICE";
}

bool keepImportedQucsComponentType(const Instance &inst, const std::string &sourceFormat)
{
    if (sourceFormat == "qucs" || sourceFormat == "qucs_s") {
        return true;
    }
    if (const std::string *qt = findProperty(inst.properties(), "qucs.type"); qt && !qt->empty()) {
        return true;
    }
    return false;
}

// Collect param.N values already stored on the instance.
std::vector<std::string> collectParamValues(const std::vector<Property> &props)
{
    std::vector<std::string> values;
    for (std::size_t i = 0;; ++i) {
        const std::string *prop = findProperty(props, "param." + std::to_string(i));
        if (!prop) {
            break;
        }
        values.push_back(*prop);
    }
    return values;
}

// When ROOM came from Xschem (value=…) rather than Qucs (param.N), synthesize Qucs props.
namespace {

std::vector<std::pair<std::string, std::string>> synthesizePulseParamsFromSpice(const std::vector<std::string> &toks)
{
    if (toks.size() < 3) {
        return {};
    }
    const std::string u1 = toks[0];
    const std::string u2 = toks[1];
    const std::string t1 = toks[2];
    const std::string tr = toks.size() > 3 ? toks[3] : std::string{};
    const std::string tf = toks.size() > 4 ? toks[4] : std::string{};
    const std::string pw = toks.size() > 5 ? toks[5] : std::string{};
    const std::string t2 =
        !pw.empty() ? "{" + t1 + "+" + tr + "+" + tf + "+" + pw + "}" : t1;
    std::vector<std::pair<std::string, std::string>> out = {
        {u1, "1"}, {u2, "1"}, {t1, "1"}, {t2, "1"}, {tr, "1"}, {tf, "1"}};
    if (toks.size() > 6) {
        out.push_back({toks[6], "0"});
    }
    return out;
}

std::vector<std::pair<std::string, std::string>> synthesizePulseParamsFromStored(
    const std::vector<std::string> &existing, const std::vector<Property> &props)
{
    const std::string u1 = existing[0];
    const std::string u2 = existing[1];
    const std::string t1 = existing[2];
    const std::string perOrEnd = existing[3];
    const std::string tr = existing[4];
    const std::string tf = existing[5];
    std::string pw;
    std::string per;
    if (const std::string *value = findProperty(props, "value")) {
        const std::string lower = *value;
        if (lower.find("PULSE") != std::string::npos || lower.find("pulse") != std::string::npos) {
            const std::vector<std::string> toks = tokenizePulseBody(*value);
            if (toks.size() > 5) {
                pw = toks[5];
            }
            if (toks.size() > 6) {
                per = toks[6];
            }
        }
    }
    if (existing.size() >= 7 && per.empty()) {
        per = existing[6];
    }
    // Legacy ROOM round-trip stored SPICE PER in Qucs param.3 (T2) instead of end time.
    if (per.empty() && !looksLikeQucsEndTimeExpr(perOrEnd)) {
        per = perOrEnd;
    }
    if (pw.empty()) {
        if (looksLikeQucsEndTimeExpr(perOrEnd)) {
            pw = "{" + perOrEnd + "-(" + t1 + ")-(" + tr + ")-(" + tf + ")}";
        } else if (!per.empty()) {
            pw = pulseWidthFromLegacyPeriod(per, t1);
        }
    }
    std::string t2;
    if (!pw.empty()) {
        if (!per.empty() && !looksLikeQucsEndTimeExpr(perOrEnd)) {
            t2 = "{" + t1 + "+" + tr + "+" + tf + "+" + per + "-2*(" + t1 + ")}";
        } else {
            t2 = "{" + t1 + "+" + tr + "+" + tf + "+" + pw + "}";
        }
    } else {
        t2 = perOrEnd;
    }
    std::vector<std::pair<std::string, std::string>> out = {
        {u1, "1"}, {u2, "1"}, {t1, "1"}, {t2, "1"}, {tr, "1"}, {tf, "1"}};
    if (!per.empty()) {
        out.push_back({per, "0"});
    }
    return out;
}

std::string expandXschemNgspiceModels(std::string script)
{
    std::string models;
    if (const char *root = std::getenv("PDK_ROOT"); root != nullptr && root[0] != '\0') {
        const char *pdk = std::getenv("PDK");
        const std::string name = (pdk != nullptr && pdk[0] != '\0') ? pdk : "ihp-sg13g2";
        models = std::string(root) + "/" + name + "/libs.tech/ngspice/models";
        for (char &ch : models) {
            if (ch == '\\') {
                ch = '/';
            }
        }
    }
    const char *vars[] = {"$::MODELS_NGSPICE", "${MODELS_NGSPICE}", "$MODELS_NGSPICE"};
    for (const char *var : vars) {
        const std::string from = var;
        const std::string to = models.empty() ? std::string() : models;
        for (std::size_t pos = 0; (pos = script.find(from, pos)) != std::string::npos;) {
            std::size_t cut = from.size();
            if (models.empty() && pos + cut < script.size() && (script[pos + cut] == '/' || script[pos + cut] == '\\')) {
                ++cut;
            }
            script.replace(pos, cut, to);
            pos += to.size();
        }
    }
    return script;
}

} // namespace

std::vector<std::pair<std::string, std::string>> synthesizeQucsParams(const std::string &type,
                                                                      const std::vector<Property> &props)
{
    std::vector<std::pair<std::string, std::string>> out; // value, visible
    const std::string *value = findProperty(props, "value");
    const std::string val = value ? *value : "";

    if (type == "Vpulse" || type == "Ipulse") {
        if (val.find("PULSE") != std::string::npos || val.find("pulse") != std::string::npos) {
            return synthesizePulseParamsFromSpice(tokenizePulseBody(val));
        }
    }

    if (type == ".TR") {
        // Prefer parsing NGSPICE/.control blocks over stale param.N left from Xschem code_shown.
        std::string body = val;
        for (char &ch : body) {
            if (ch >= 'A' && ch <= 'Z') {
                ch = static_cast<char>(ch - 'A' + 'a');
            }
        }
        if (body.find("tran") != std::string::npos) {
            std::string start = "0";
            std::string stop = "2u";
            std::string points = "41";
            std::istringstream iss(body);
            std::string tok;
            std::vector<std::string> toks;
            while (iss >> tok) {
                toks.push_back(tok);
            }
            std::size_t tranIdx = toks.size();
            for (std::size_t j = 0; j < toks.size(); ++j) {
                if (toks[j] == ".tran" || toks[j] == "tran") {
                    tranIdx = j;
                    break;
                }
            }
            if (tranIdx + 2 < toks.size()) {
                stop = toks[tranIdx + 2];
            }
            if (tranIdx + 3 < toks.size()) {
                const std::string &maybeStart = toks[tranIdx + 3];
                if (!maybeStart.empty() && (std::isdigit(static_cast<unsigned char>(maybeStart[0])) || maybeStart[0] == '.')) {
                    start = maybeStart;
                }
            }
            return {{"lin", "1"}, {start, "1"}, {stop, "1"}, {points, "0"}};
        }
    }

    const auto existing = collectParamValues(props);
    if (!existing.empty()) {
        if ((type == "Vpulse" || type == "Ipulse") && existing.size() >= 6) {
            return synthesizePulseParamsFromStored(existing, props);
        }
        for (const std::string &v : existing) {
            out.push_back({v, "1"});
        }
        // Preserve visibility flags when present.
        for (std::size_t i = 0; i < out.size(); ++i) {
            if (const std::string *vis = findProperty(props, "visible." + std::to_string(i))) {
                out[i].second = *vis;
            }
        }
        return out;
    }

    if (type == "Vdc" || type == "Idc" || type == "R" || type == "C" || type == "L") {
        out.push_back({val.empty() ? "1" : val, "1"});
        return out;
    }
    if (type == "DIODE_SPICE") {
        // Everything after the nodes, as in the format of Xschem's diode.sym.
        const std::string *model = findProperty(props, "model");
        const std::string *area = findProperty(props, "area");
        std::string spec = model ? *model : std::string{};
        if (area != nullptr && !area->empty()) {
            spec += " area=" + *area;
        }
        out.push_back({std::move(spec), "1"});
        return out;
    }
    if (type == "Vpulse" || type == "Ipulse") {
        return synthesizePulseParamsFromSpice(tokenizePulseBody(val));
    }
    if (type == "INCLSCR") {
        std::string script = val.empty() ? ".LIB cornerMOSlv.lib mos_tt" : val;
        script = expandXschemNgspiceModels(std::move(script));
        out.push_back({std::move(script), "1"});
        out.push_back({"", "0"});
        out.push_back({"", "0"});
        return out;
    }
    if (type == "Vac" || type == "Iac") {
        std::string dc = "0";
        std::string ac = val.empty() ? "1" : val;
        std::string freq = "1 GHz";
        std::string lower = val;
        for (char &ch : lower) {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        const auto sinPos = lower.find("sin(");
        if (sinPos != std::string::npos) {
            const auto close = val.find(')', sinPos);
            const std::string body = val.substr(sinPos + 4, close == std::string::npos ? std::string::npos : close - sinPos - 4);
            std::istringstream tok(body);
            std::string offset;
            std::string amp;
            std::string hz;
            tok >> offset >> amp >> hz;
            if (!offset.empty()) {
                dc = offset;
            }
            if (!amp.empty()) {
                ac = amp;
            }
            if (!hz.empty()) {
                freq = hz;
            }
        } else {
            std::istringstream tok(val);
            std::string word;
            while (tok >> word) {
                std::string key = word;
                for (char &ch : key) {
                    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                }
                std::string next;
                if ((key == "dc" || key == "ac") && tok >> next) {
                    if (key == "dc") {
                        dc = next;
                    } else {
                        ac = next;
                    }
                }
            }
        }
        out.push_back({ac, "1"});
        out.push_back({freq, "1"});
        out.push_back({"0", "0"});
        out.push_back({"0", "0"});
        out.push_back({dc, "0"});
        out.push_back({"0", "0"});
        return out;
    }
    if (type == "Pac") {
        std::string num = "1";
        std::string z0 = "50 Ohm";
        std::istringstream tok(val);
        std::string word;
        while (tok >> word) {
            std::string key = word;
            for (char &ch : key) {
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            }
            std::string next;
            if (key == "portnum" && tok >> next) {
                num = next;
            } else if (key == "z0" && tok >> next) {
                z0 = next;
            }
        }
        out.push_back({num, "1"});
        out.push_back({z0, "1"});
        out.push_back({"0 dBm", "0"});
        out.push_back({"1 GHz", "0"});
        return out;
    }
    if (!val.empty()) {
        out.push_back({val, "1"});
    }
    return out;
}

std::string qucsPortDirection(const std::string &cellName)
{
    std::string type = cellName;
    const auto slash = type.find_last_of("/\\");
    if (slash != std::string::npos) {
        type = type.substr(slash + 1);
    }
    if (type.size() > 4 && type.compare(type.size() - 4, 4, ".sym") == 0) {
        type.resize(type.size() - 4);
    }
    if (type == "ipin") {
        return "in";
    }
    if (type == "opin") {
        return "out";
    }
    return "analog";
}

bool isReservedPropertyName(const std::string &name)
{
    return name == "name" || name == "active" || name == "textX" || name == "textY" || name == "mirror" || name == "rotate"
        || name.rfind("param.", 0) == 0 || name.rfind("visible.", 0) == 0 || name.rfind("core.", 0) == 0
        || name == "qucs.type" || name == "symname" || name == "model" || name == "spiceprefix";
}

std::optional<std::string> formatLibPrimitiveLine(const Instance &inst, double dbuPerEditorUnit,
                                                  const ResolvedPrimitive &resolved, const std::string &qucsLibrary)
{
    const std::string instName = findProperty(inst.properties(), "name") ? *findProperty(inst.properties(), "name")
                                                                         : resolved.cellName;
    const int active = findProperty(inst.properties(), "active") ? std::stoi(*findProperty(inst.properties(), "active")) : 1;
    const std::int64_t textX = findProperty(inst.properties(), "textX")
                                   ? static_cast<std::int64_t>(std::llround(dbuToEditorUnits(
                                         std::stoll(*findProperty(inst.properties(), "textX")), dbuPerEditorUnit)))
                                   : 0;
    const std::int64_t textY = findProperty(inst.properties(), "textY")
                                   ? static_cast<std::int64_t>(std::llround(dbuToEditorUnits(
                                         std::stoll(*findProperty(inst.properties(), "textY")), dbuPerEditorUnit)))
                                   : 0;
    // Prefer ROOM transform over possibly stale Qucs mirror/rotate props so LibComp pins
    // align with retargeted wire endpoints (Xschem-origin schematics).
    const int mirror = orientToQucsMirror(inst.transform().orient);
    int rotate = orientToQucsRotate(inst.transform().orient);

    std::string compName = resolved.cellName;
    if (const std::string *model = findProperty(inst.properties(), "model")) {
        compName = *model;
    }
    // Xschem-origin ROOM stores native N–S Orient. Qucs IHP LibComp artwork for these cells is
    // E–W, so undo the +1 used on Qucs→Xschem remap. Qucs-origin instances keep rotate/mirror
    // props and already store Orient matching the LibComp field — leave those alone.
    if (qucsLibNeedsEwToNsCompensate(compName)
        && findProperty(inst.properties(), "rotate") == nullptr
        && findProperty(inst.properties(), "mirror") == nullptr) {
        rotate = (rotate + 3) & 3;
    }
    // Xschem rot 1/3 is clockwise. Qucs rotate 1/3 is counter-clockwise.
    if (xschemOriginPlacement(inst)) {
        rotate = qucsRotateFromXschemOrient(rotate);
    }

    // PDK symbols netlist via the .lib that declares the component. Design hierarchies keep techLibrary.
    std::string libName;
    QucsLibComponent qucsLib;
    const bool haveQucsLib = lookupQucsLibComponent(compName, qucsLib);
    if (haveQucsLib) {
        libName = qucsLib.library;
    } else if (!resolved.techLibrary.empty() && !isAttachedHelperLibrary(resolved.techLibrary)) {
        libName = resolved.techLibrary;
    } else {
        libName = qucsLibrary;
    }

    // Qucs <Lib> import stores library/component as param.0/1 and values as param.2… (Room #20).
    // Prefer those over resolved names when present so round-trip keeps w/l/m.
    if (const std::string *p0 = findProperty(inst.properties(), "param.0"); p0 && !p0->empty()) {
        if (const std::string *p1 = findProperty(inst.properties(), "param.1"); p1 && !p1->empty()) {
            libName = *p0;
            compName = *p1;
        }
    }

    std::ostringstream oss;
    oss << "<Lib " << instName << ' ' << active << ' '
        << static_cast<std::int64_t>(std::llround(dbuToEditorUnits(inst.transform().x, dbuPerEditorUnit))) << ' '
        << static_cast<std::int64_t>(std::llround(dbuToEditorUnits(inst.transform().y, dbuPerEditorUnit))) << ' '
        << textX << ' ' << textY << ' ' << mirror << ' ' << rotate << ' ' << quote(libName) << " 0 "
        << quote(compName) << " 0";

    const bool hasQucsLibValueParams = findProperty(inst.properties(), "param.2") != nullptr;
    if (hasQucsLibValueParams) {
        for (int i = 2;; ++i) {
            const std::string key = "param." + std::to_string(i);
            const std::string *val = findProperty(inst.properties(), key);
            if (val == nullptr) {
                break;
            }
            std::string vis = "1";
            if (const std::string *v = findProperty(inst.properties(), "visible." + std::to_string(i))) {
                vis = *v;
            }
            oss << ' ' << quote(*val) << ' ' << vis;
        }
    } else if (haveQucsLib && !qucsLib.params.empty()) {
        for (const QucsLibParam &param : qucsLib.params) {
            const std::string *val = findProperty(inst.properties(), param.name);
            if (val == nullptr && param.name == "mismatch") {
                val = findProperty(inst.properties(), "mm_ok");
            }
            const std::string text = (val && !val->empty()) ? *val : param.defaultValue;
            oss << ' ' << quote(text) << " 1";
        }
    } else {
        static const char *kParamOrder[] = {"l", "w", "ng", "m", "nf", "nr", "lab"};
        for (const char *key : kParamOrder) {
            if (const std::string *val = findProperty(inst.properties(), key)) {
                if (!val->empty()) {
                    oss << ' ' << quote(*val) << " 1";
                }
            }
        }
        // Xschem iopin stores net name as "lab"; Port import may use param.0 (not a Lib path).
        if (!findProperty(inst.properties(), "lab")) {
            if (const std::string *lab = findProperty(inst.properties(), "param.0")) {
                if (!lab->empty() && findProperty(inst.properties(), "param.1") == nullptr) {
                    oss << ' ' << quote(*lab) << " 1";
                }
            }
        }
    }
    oss << '>';
    return oss.str();
}

std::optional<std::string> maybeFormatPrimitiveLine(const Instance &inst, double dbuPerEditorUnit,
                                                    const PrimitiveResolver &resolver, const std::string &qucsLibrary)
{
    // Xschem stores analogLib controllers (INCLSCR, .TR, …) as code_shown.sym in ROOM; keep Qucs-native export.
    // Also keep Pac/NutmegEq/.SP native even when analogLib/*.symbol.room is indexed as a primitive.
    if (const std::string *qt = findProperty(inst.properties(), "qucs.type"); qt && !qt->empty()) {
        std::string logical = *qt;
        if (logical == "TR") {
            logical = ".TR";
        }
        if (isNativeQucsComponentType(logical)) {
            return std::nullopt;
        }
    }
    {
        const std::string stem = xschemCellStem(inst.cellName());
        if (isNativeQucsComponentType(stem) || isNativeQucsComponentType(qucsComponentType(stem))) {
            return std::nullopt;
        }
    }

    std::string ref = inst.cellName();
    if (const std::string *coreRef = findProperty(inst.properties(), "core.primitive")) {
        ref = *coreRef;
    }

    const ResolvedPrimitive resolved = resolver.resolveReference(ref);
    if (!resolved.found) {
        // PDK cells netlist via the Qucs .lib that declares them, even when the
        // schematic was converted without a *.symbol.room index.
        const std::string model = pinRetargetModelName(inst);
        QucsLibComponent declared;
        if (lookupQucsLibComponent(model, declared)) {
            ResolvedPrimitive synthetic;
            synthetic.found = true;
            synthetic.cellName = model;
            const std::size_t slash = ref.find('/');
            synthetic.techLibrary = slash != std::string::npos ? ref.substr(0, slash) : declared.library;
            return formatLibPrimitiveLine(inst, dbuPerEditorUnit, synthetic, qucsLibrary);
        }
        return std::nullopt;
    }
    // commonLib/analogLib and xschem devices must not become <Lib> in Qucs.
    if (!shouldUseLibPrimitiveExport(resolved)) {
        return std::nullopt;
    }

    return formatLibPrimitiveLine(inst, dbuPerEditorUnit, resolved, qucsLibrary);
}

std::string formatComponentLine(const Instance &inst, double dbuPerEditorUnit, const PrimitiveResolver *resolver,
                                const std::string &qucsLibrary, const std::string &sourceFormat)
{
    if (resolver != nullptr) {
        if (const std::optional<std::string> primitive = maybeFormatPrimitiveLine(inst, dbuPerEditorUnit, *resolver, qucsLibrary)) {
            return *primitive;
        }
    }

    std::string type = qucsComponentTypeForInstance(inst);
    const std::string instName = findProperty(inst.properties(), "name") ? *findProperty(inst.properties(), "name")
                                                                         : inst.cellName();
    const int active = findProperty(inst.properties(), "active") ? std::stoi(*findProperty(inst.properties(), "active")) : 1;
    const std::int64_t textX = findProperty(inst.properties(), "textX")
                                   ? static_cast<std::int64_t>(std::llround(dbuToEditorUnits(
                                         std::stoll(*findProperty(inst.properties(), "textX")), dbuPerEditorUnit)))
                                   : 0;
    const std::int64_t textY = findProperty(inst.properties(), "textY")
                                   ? static_cast<std::int64_t>(std::llround(dbuToEditorUnits(
                                         std::stoll(*findProperty(inst.properties(), "textY")), dbuPerEditorUnit)))
                                   : 0;
    int mirror = 0;
    int rotate = 0;
    if (hasQucsHistoricalSourceRotate(inst.cellName()) || hasQucsHistoricalSourceRotate(xschemCellStem(inst.cellName()))
        || hasQucsHistoricalSourceRotate(type)) {
        if (findProperty(inst.properties(), "mirror") && findProperty(inst.properties(), "rotate")) {
            mirror = std::stoi(*findProperty(inst.properties(), "mirror"));
            rotate = std::stoi(*findProperty(inst.properties(), "rotate"));
        } else {
            orientToQucsSourcePlacement(inst.transform().orient, mirror, rotate);
        }
    } else {
        mirror = findProperty(inst.properties(), "mirror") ? std::stoi(*findProperty(inst.properties(), "mirror"))
                                                           : orientToQucsMirror(inst.transform().orient);
        rotate = findProperty(inst.properties(), "rotate") ? std::stoi(*findProperty(inst.properties(), "rotate"))
                                                           : orientToQucsRotate(inst.transform().orient);
        // Same E–W LibComp vs N–S native remap as formatLibPrimitiveLine (fallback when not exported as <Lib>).
        if (qucsLibNeedsEwToNsCompensate(type)
            && findProperty(inst.properties(), "rotate") == nullptr
            && findProperty(inst.properties(), "mirror") == nullptr) {
            rotate = (rotate + 3) & 3;
        }
    }
    if (xschemOriginPlacement(inst) && sourceFormat != "qucs" && sourceFormat != "qucs_s") {
        const bool historical = hasQucsHistoricalSourceRotate(inst.cellName())
            || hasQucsHistoricalSourceRotate(xschemCellStem(inst.cellName()))
            || hasQucsHistoricalSourceRotate(type);
        if (historical) {
            // Source placement already added the constructor +1. Swap the Xschem quarter first.
            // Qucs turns the constructor quarter around when it mirrors, so it counts -1 there.
            int base = (rotate + 3) & 3;
            base = qucsRotateFromXschemOrient(base);
            rotate = (base + (mirror != 0 ? 3 : 1)) & 3;
        } else {
            rotate = qucsRotateFromXschemOrient(rotate);
            if (isVerticalXschemTwoPin(xschemCellStem(inst.cellName()))) {
                // The first Xschem pin (top) is the first Qucs pin (left).
                rotate = (rotate + (mirror != 0 ? 1 : 3)) & 3;
            }
        }
        // Qucs Idc/Iac take the plus node from the port opposite the Xschem "p" pin.
        if (isQucsCurrentSource(type) || isQucsCurrentSource(xschemCellStem(inst.cellName()))) {
            rotate = (rotate + 2) & 3;
        }
    }

    if (type == "Port") {
        std::string portNum = findProperty(inst.properties(), "lab") ? *findProperty(inst.properties(), "lab")
            : (findProperty(inst.properties(), "param.0") ? *findProperty(inst.properties(), "param.0") : instName);
        std::string portType = qucsPortDirection(inst.cellName());
        if (const std::string *t = findProperty(inst.properties(), "param.1"); t && !t->empty()) {
            portType = *t;
        }
        std::ostringstream oss;
        oss << "<Port " << instName << ' ' << active << ' '
            << static_cast<std::int64_t>(std::llround(dbuToEditorUnits(inst.transform().x, dbuPerEditorUnit))) << ' '
            << static_cast<std::int64_t>(std::llround(dbuToEditorUnits(inst.transform().y, dbuPerEditorUnit))) << ' '
            << textX << ' ' << textY << ' ' << mirror << ' ' << rotate << ' ' << quote(portNum) << " 1 "
            << quote(portType) << " 0 " << quote("v") << " 0 \"\" 0>";
        return oss.str();
    }

    if (type == "Lib") {
        std::string libName;
        std::string compName;
        if (const std::string *p0 = findProperty(inst.properties(), "param.0")) {
            libName = *p0;
        }
        if (const std::string *p1 = findProperty(inst.properties(), "param.1")) {
            compName = *p1;
        }
        if (compName.empty()) {
            if (const std::string *model = findProperty(inst.properties(), "qucs.model")) {
                compName = *model;
            } else {
                compName = xschemCellStem(inst.cellName());
            }
        }
        if (libName.empty()) {
            if (const std::string *corePrim = findProperty(inst.properties(), "core.primitive")) {
                const std::string &path = *corePrim;
                const std::size_t slash = path.find('/');
                if (slash != std::string::npos) {
                    libName = path.substr(0, slash);
                }
            }
        }
        if (!compName.empty()) {
            ResolvedPrimitive synthetic;
            synthetic.found = true;
            synthetic.cellName = compName;
            synthetic.techLibrary = libName;
            if (const std::optional<std::string> line =
                    formatLibPrimitiveLine(inst, dbuPerEditorUnit, synthetic, qucsLibrary)) {
                return *line;
            }
        }
    }

    // Qucs Schematic::loadComponents aborts on unknown Module-Names when QucsMain is null
    // (ROOM bridge). Map Xschem code_shown → INCLSCR. Qucs-origin / qucs.type instances keep
    // their original type (SpicePar, cmomi, S4Q_V, sg13g2_*, …). Other opaque masters → Sub.
    if (type == "code_shown") {
        type = "INCLSCR";
    } else if (type == "ammeter" || type.rfind("title", 0) == 0 || type.rfind("annotate_", 0) == 0) {
        return {};
    } else if (!keepImportedQucsComponentType(inst, sourceFormat) && !isNativeQucsComponentType(type)
               && type != "Lib" && type != "SpiceCode") {
        type = "Sub";
    }

    std::ostringstream oss;
    oss << '<' << type << ' ' << instName << ' ' << active << ' '
        << static_cast<std::int64_t>(std::llround(dbuToEditorUnits(inst.transform().x, dbuPerEditorUnit))) << ' '
        << static_cast<std::int64_t>(std::llround(dbuToEditorUnits(inst.transform().y, dbuPerEditorUnit)))
        << ' ' << textX << ' ' << textY << ' ' << mirror << ' ' << rotate;

    const auto params = synthesizeQucsParams(type, inst.properties());
    for (const auto &pv : params) {
        oss << ' ' << quote(pv.first) << ' ' << pv.second;
    }
    oss << '>';
    return oss.str();
}

void appendWireSegment(std::vector<std::string> &lines, const Point &a, const Point &b, const std::string &label,
                       std::int64_t labelX, std::int64_t labelY, std::int64_t dist, double dbuPerEditorUnit,
                       const std::string &nodeSet = "")
{
    // Qucs draws a magenta leader from the wire to (labelX,labelY). Defaulting both to 0
    // parks every label at the origin and creates a "spider" across the schematic.
    std::int64_t lx = labelX;
    std::int64_t ly = labelY;
    if (!label.empty() && lx == 0 && ly == 0) {
        lx = (a.x + b.x) / 2 + static_cast<std::int64_t>(std::llround(10.0 * (dbuPerEditorUnit > 0.0 ? dbuPerEditorUnit : 1.0)));
        ly = (a.y + b.y) / 2 - static_cast<std::int64_t>(std::llround(10.0 * (dbuPerEditorUnit > 0.0 ? dbuPerEditorUnit : 1.0)));
    }
    std::ostringstream oss;
    oss << '<' << static_cast<std::int64_t>(std::llround(dbuToEditorUnits(a.x, dbuPerEditorUnit))) << ' '
        << static_cast<std::int64_t>(std::llround(dbuToEditorUnits(a.y, dbuPerEditorUnit))) << ' '
        << static_cast<std::int64_t>(std::llround(dbuToEditorUnits(b.x, dbuPerEditorUnit))) << ' '
        << static_cast<std::int64_t>(std::llround(dbuToEditorUnits(b.y, dbuPerEditorUnit))) << ' ' << quote(label)
        << ' ' << static_cast<std::int64_t>(std::llround(dbuToEditorUnits(lx, dbuPerEditorUnit))) << ' '
        << static_cast<std::int64_t>(std::llround(dbuToEditorUnits(ly, dbuPerEditorUnit))) << ' ' << dist << ' '
        << quote(nodeSet) << '>';
    lines.push_back(oss.str());
}

void connectPoints(std::vector<std::string> &lines, const Point &a, const Point &b, const std::string &label,
                   double dbuPerEditorUnit)
{
    if (a.x == b.x && a.y == b.y) {
        return;
    }
    if (a.x == b.x || a.y == b.y) {
        appendWireSegment(lines, a, b, label, 0, 0, 0, dbuPerEditorUnit);
        return;
    }
    appendWireSegment(lines, a, {b.x, a.y}, label, 0, 0, 0, dbuPerEditorUnit);
    appendWireSegment(lines, {b.x, a.y}, b, "", 0, 0, 0, dbuPerEditorUnit);
}

std::string wireLabelFromProps(const std::vector<Property> &props)
{
    if (const std::string *label = findProperty(props, "label")) {
        return *label;
    }
    if (const std::string *lab = findProperty(props, "lab")) {
        return *lab;
    }
    return {};
}

bool isGroundNetLabel(const std::string &label)
{
    return label == "GND" || label == "gnd" || label == "0";
}

// Qucs maps only lowercase "gnd" to SPICE node 0 (see Ground::giveNodeNames and
// vPulse::spice_netlist). ROOM/Xschem often labels ground wires "GND".
std::string qucsWireLabel(const std::string &label)
{
    if (isGroundNetLabel(label)) {
        return "gnd";
    }
    // Xschem names unnamed nets #netN. Qucs will not merge two differently
    // labelled wires, so an ammeter short between #netN and a real name
    // would leave the circuit open. Leave those nets unnamed and let Qucs
    // take the neighbouring label.
    if (!label.empty() && label.front() == '#') {
        return {};
    }
    return label;
}

bool pointsNear(const Point &a, const Point &b, std::int64_t tolDbu)
{
    return std::llabs(a.x - b.x) <= tolDbu && std::llabs(a.y - b.y) <= tolDbu;
}

std::optional<std::string> namedNetAtPoint(const Block &block, const Point &pt, double dbuPerEditorUnit)
{
    const double tolD = std::max(1.0, static_cast<double>(editorUnitsToDbu(2.0, dbuPerEditorUnit)));
    const std::int64_t tol = static_cast<std::int64_t>(std::llround(tolD));
    for (const Net &net : block.nets()) {
        if (net.name().empty() || net.name().rfind("N$", 0) == 0 || isAnonymousNetLabel(net.name())) {
            continue;
        }
        for (const Term &term : net.terms()) {
            if (pointsNear(term.position(), pt, tol)) {
                return net.name();
            }
        }
    }
    return std::nullopt;
}

std::string wireLabelForSegment(const Block &block, const Point &a, const Point &b,
                                const std::vector<Property> &props, double dbuPerEditorUnit)
{
    std::string label = qucsWireLabel(wireLabelFromProps(props));
    if (!label.empty()) {
        return label;
    }
    if (const std::optional<std::string> net = namedNetAtPoint(block, a, dbuPerEditorUnit)) {
        return qucsWireLabel(*net);
    }
    if (const std::optional<std::string> net = namedNetAtPoint(block, b, dbuPerEditorUnit)) {
        return qucsWireLabel(*net);
    }
    return {};
}

Point orientLocal(Point local, Orient orient)
{
    switch (orient) {
    case Orient::R90:
        return {-local.y, local.x};
    case Orient::R180:
        return {-local.x, -local.y};
    case Orient::R270:
        return {local.y, -local.x};
    case Orient::MX:
        return {local.x, -local.y};
    case Orient::MX90:
        return {local.y, local.x};
    case Orient::MY:
        return {-local.x, local.y};
    case Orient::MY90:
        return {-local.y, -local.x};
    case Orient::R0:
    default:
        return local;
    }
}

std::vector<Point> symbolPinCentersDbu(const std::string &roomPath)
{
    std::vector<Point> pins;
    Database db;
    const RoomJsonIo::Result loaded = RoomJsonIo::loadRoomOrJson(roomPath, db);
    if (!loaded.ok || db.lib().cells().empty()) {
        return pins;
    }
    const Cell &cell = db.lib().cells().front();
    const CellContent *content = cell.findContent(ViewType::Symbol);
    if (content == nullptr) {
        return pins;
    }
    for (const Shape &shape : content->block().shapes()) {
        if (shape.type() != Shape::Type::Rect || shape.rect() == nullptr) {
            continue;
        }
        const std::uint32_t layerId = shape.rect()->layerId;
        LayerPurpose purpose = LayerPurpose::Drawing;
        if (layerId < content->layers().size()) {
            purpose = content->layers()[layerId].purpose;
        }
        if (purpose != LayerPurpose::Pin || !room::xschem::isElectricalSymbolPin(shape)) {
            continue;
        }
        const Box &box = shape.rect()->box;
        pins.push_back({(box.llx + box.urx) / 2, (box.lly + box.ury) / 2});
    }
    return pins;
}

std::vector<Point> instancePinPoints(const Block &block, double dbuPerEditorUnit)
{
    std::vector<Point> points;
    PrimitiveResolver resolver;
    resolver.loadFromEnvironment();
    for (const Instance &inst : block.instances()) {
        std::string ref = inst.cellName();
        if (const std::string *coreRef = findProperty(inst.properties(), "core.primitive")) {
            ref = *coreRef;
        }
        const ResolvedPrimitive resolved = resolver.resolveReference(ref);
        std::vector<Point> locals;
        if (resolved.found) {
            locals = symbolPinCentersDbu(resolved.roomPath);
        }
        const std::string model = pinRetargetModelName(inst);
        QucsLibComponent lib;
        if (findProperty(inst.properties(), "body") != nullptr && lookupQucsLibComponent(model, lib)) {
            for (const QucsLibPort &port : lib.ports) {
                if (port.name == "bn") {
                    locals.push_back({editorUnitsToDbu(port.x, dbuPerEditorUnit > 0.0 ? dbuPerEditorUnit : 1.0),
                                      editorUnitsToDbu(port.y, dbuPerEditorUnit > 0.0 ? dbuPerEditorUnit : 1.0)});
                }
            }
        }
        for (const Point &local : locals) {
            const Point rotated = orientLocal(local, inst.transform().orient);
            points.push_back({inst.transform().x + rotated.x, inst.transform().y + rotated.y});
        }
    }
    return points;
}

bool pointOnOpenSegment(const Point &p, const Point &a, const Point &b, std::int64_t tol)
{
    if (a.x == b.x) {
        if (std::llabs(p.x - a.x) > tol) {
            return false;
        }
        const std::int64_t lo = std::min(a.y, b.y);
        const std::int64_t hi = std::max(a.y, b.y);
        return p.y > lo + tol && p.y < hi - tol;
    }
    if (a.y == b.y) {
        if (std::llabs(p.y - a.y) > tol) {
            return false;
        }
        const std::int64_t lo = std::min(a.x, b.x);
        const std::int64_t hi = std::max(a.x, b.x);
        return p.x > lo + tol && p.x < hi - tol;
    }
    return false;
}

void splitPolylineAtPins(std::vector<Point> &pts, const std::vector<Point> &pins, std::int64_t tol)
{
    if (pts.size() < 2 || pins.empty()) {
        return;
    }
    std::vector<Point> out;
    out.push_back(pts.front());
    for (std::size_t i = 1; i < pts.size(); ++i) {
        const Point a = pts[i - 1];
        const Point b = pts[i];
        std::vector<Point> hits;
        for (const Point &pin : pins) {
            if (pointOnOpenSegment(pin, a, b, tol)) {
                hits.push_back(pin);
            }
        }
        std::sort(hits.begin(), hits.end(), [&](const Point &lhs, const Point &rhs) {
            const std::int64_t dl = std::llabs(lhs.x - a.x) + std::llabs(lhs.y - a.y);
            const std::int64_t dr = std::llabs(rhs.x - a.x) + std::llabs(rhs.y - a.y);
            return dl < dr;
        });
        for (const Point &hit : hits) {
            if (out.back().x != hit.x || out.back().y != hit.y) {
                out.push_back(hit);
            }
        }
        if (out.back().x != b.x || out.back().y != b.y) {
            out.push_back(b);
        }
    }
    pts.swap(out);
}

std::vector<std::string> formatWiresFromBlock(const Block &block, const std::vector<LayerSpec> &layers,
                                              double dbuPerEditorUnit,
                                              const std::vector<std::pair<Point, Point>> &pinRetargets)
{
    std::vector<std::vector<Point>> polylines;
    std::vector<std::vector<Property>> propSets;

    for (const Shape &shape : block.shapes()) {
        if (shape.type() != Shape::Type::Path) {
            continue;
        }
        const Shape::PathData *path = shape.path();
        if (path == nullptr || path->points.size() < 2) {
            continue;
        }
        const LayerSpec *layer = nullptr;
        if (path->layerId < layers.size()) {
            layer = &layers[path->layerId];
        }
        if (layer != nullptr && layer->purpose != LayerPurpose::Wire) {
            continue;
        }
        polylines.push_back(path->points);
        propSets.push_back(shape.properties());
    }

    if (!pinRetargets.empty() && !polylines.empty()) {
        retargetWirePolylinesQucsToCore(polylines, pinRetargets, dbuPerEditorUnit);
    }
    const std::vector<Point> pinPoints = instancePinPoints(block, dbuPerEditorUnit);
    const std::int64_t pinTol =
        std::max<std::int64_t>(1, static_cast<std::int64_t>(std::llround(2.0 * (dbuPerEditorUnit > 0.0 ? dbuPerEditorUnit : 1.0))));
    for (auto &pts : polylines) {
        splitPolylineAtPins(pts, pinPoints, pinTol);
    }

    std::vector<std::string> lines;
    for (std::size_t i = 0; i < polylines.size(); ++i) {
        const auto &pts = polylines[i];
        if (pts.size() < 2) {
            continue;
        }
        const auto &props = propSets[i];
        const std::string label = wireLabelForSegment(block, pts[0], pts[1], props, dbuPerEditorUnit);
        const std::int64_t labelX = findProperty(props, "labelX") ? std::stoll(*findProperty(props, "labelX")) : 0;
        const std::int64_t labelY = findProperty(props, "labelY") ? std::stoll(*findProperty(props, "labelY")) : 0;
        const std::int64_t dist = findProperty(props, "dist") ? std::stoll(*findProperty(props, "dist")) : 0;
        const std::string nodeSet = findProperty(props, "nodeSet") ? *findProperty(props, "nodeSet") : "";
        for (std::size_t p = 1; p < pts.size(); ++p) {
            appendWireSegment(lines, pts[p - 1], pts[p], p == 1 ? label : "", labelX, labelY, dist, dbuPerEditorUnit,
                              nodeSet);
        }
    }
    if (!lines.empty()) {
        return lines;
    }

    std::vector<std::vector<Point>> netPolylines;
    struct NetWireMeta {
        std::string label;
        std::int64_t labelX = 0;
        std::int64_t labelY = 0;
        std::int64_t dist = 0;
        std::string nodeSet;
    };
    std::vector<NetWireMeta> netMeta;
    for (const Net &net : block.nets()) {
        if (net.terms().empty()) {
            continue;
        }
        const std::string label =
            net.name().rfind("N$", 0) == 0 ? "" : qucsWireLabel(net.name());
        for (std::size_t i = 1; i < net.terms().size(); ++i) {
            netPolylines.push_back({net.terms()[i - 1].position(), net.terms()[i].position()});
            netMeta.push_back({i == 1 ? label : "", 0, 0, 0, ""});
        }
    }
    if (!netPolylines.empty() && !pinRetargets.empty()) {
        retargetWirePolylinesQucsToCore(netPolylines, pinRetargets, dbuPerEditorUnit);
    }
    for (std::size_t i = 0; i < netPolylines.size(); ++i) {
        const auto &pts = netPolylines[i];
        if (pts.size() < 2) {
            continue;
        }
        const NetWireMeta &meta = netMeta[i];
        connectPoints(lines, pts[0], pts[1], meta.label, dbuPerEditorUnit);
    }
    return lines;
}

void writeSection(std::ostream &out, const std::string &name, const std::vector<std::string> &lines)
{
    if (lines.empty()) {
        return;
    }
    out << '<' << name << ">\n";
    for (const std::string &line : lines) {
        out << line << '\n';
    }
    out << "</" << name << ">\n";
}

LayerPurpose layerPurpose(const CellContent &content, std::uint32_t layerId)
{
    // Shapes store an index into content.layers() (see findOrAddViewLayer). Prefer that.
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
    case Shape::Type::Rect:
        return shape.rect()->layerId;
    case Shape::Type::Polygon:
        return shape.polygon()->layerId;
    case Shape::Type::Path:
        return shape.path()->layerId;
    case Shape::Type::Text:
        return shape.text()->layerId;
    case Shape::Type::Arc:
        return shape.arc()->layerId;
    }
    return 0;
}

std::int64_t toQucsCoord(std::int64_t dbu, double dbuPerEditorUnit)
{
    return static_cast<std::int64_t>(std::llround(dbuToEditorUnits(dbu, dbuPerEditorUnit)));
}

void appendQucsLine(std::vector<std::string> &lines, std::int64_t x1, std::int64_t y1, std::int64_t x2, std::int64_t y2)
{
    std::ostringstream oss;
    oss << "<Line " << x1 << ' ' << y1 << ' ' << (x2 - x1) << ' ' << (y2 - y1) << " #000000 0 1>";
    lines.push_back(oss.str());
}

void arcAnglesToQucsDegrees(const Shape::ArcData &arc, double &startDeg, double &spanDeg)
{
    constexpr double kPi = 3.14159265358979323846;
    // Xschem stores start/span in degrees (endAngle field is the span parameter).
    if (arc.startAngle > 2.0 * kPi || arc.endAngle > 2.0 * kPi) {
        startDeg = arc.startAngle;
        spanDeg = arc.endAngle;
        return;
    }
    // Qucs import stores absolute angles in radians.
    startDeg = arc.startAngle * 180.0 / kPi;
    spanDeg = (arc.endAngle - arc.startAngle) * 180.0 / kPi;
}

void appendQucsArc(std::vector<std::string> &lines, const Shape::ArcData &arc, double dbuPerEditorUnit)
{
    double startDeg = 0.0;
    double spanDeg = 0.0;
    arcAnglesToQucsDegrees(arc, startDeg, spanDeg);

    const double cx = dbuToEditorUnits(arc.center.x, dbuPerEditorUnit);
    const double cy = dbuToEditorUnits(arc.center.y, dbuPerEditorUnit);
    const double diameter = std::max(arc.radius * 2.0, 1.0);
    const std::int64_t x = static_cast<std::int64_t>(std::llround(cx - arc.radius));
    const std::int64_t y = static_cast<std::int64_t>(std::llround(cy - arc.radius));
    const std::int64_t size = static_cast<std::int64_t>(std::llround(diameter));
    const std::int64_t startQt = static_cast<std::int64_t>(std::llround(startDeg * 16.0));
    const std::int64_t spanQt = static_cast<std::int64_t>(std::llround(spanDeg * 16.0));

    std::ostringstream oss;
    oss << "<EArc " << x << ' ' << y << ' ' << size << ' ' << size << ' ' << startQt << ' ' << spanQt
        << " #000000 0 1>";
    lines.push_back(oss.str());
}

bool appendQucsArcFromProperties(std::vector<std::string> &lines, const std::vector<Property> &props,
                                 double dbuPerEditorUnit)
{
    if (const std::string *geometry = findProperty(props, "geometry"); geometry == nullptr || *geometry != "arc") {
        return false;
    }
    Shape::ArcData arc;
    arc.radius = 1.0;
    if (const std::string *radius = findProperty(props, "arc.radius")) {
        arc.radius = xschem::storedNumberC(*radius);
    }
    if (const std::string *start = findProperty(props, "arc.startAngle")) {
        arc.startAngle = xschem::storedNumberC(*start);
    }
    if (const std::string *end = findProperty(props, "arc.endAngle")) {
        arc.endAngle = xschem::storedNumberC(*end);
    }
    if (const std::string *cx = findProperty(props, "arc.centerX")) {
        arc.center.x = std::stoll(*cx);
    }
    if (const std::string *cy = findProperty(props, "arc.centerY")) {
        arc.center.y = std::stoll(*cy);
    }
    appendQucsArc(lines, arc, dbuPerEditorUnit);
    return true;
}

int pinDirectionToAngle(const std::vector<Property> &props)
{
    const std::string *direction = findProperty(props, "direction");
    if (!direction) {
        return 0;
    }
    if (*direction == "0" || *direction == "right" || *direction == "R") {
        return 0;
    }
    if (*direction == "1" || *direction == "up" || *direction == "U") {
        return 90;
    }
    if (*direction == "2" || *direction == "left" || *direction == "L") {
        return 180;
    }
    if (*direction == "3" || *direction == "down" || *direction == "D") {
        return 270;
    }
    return 0;
}

std::string pinNameFromProperties(const std::vector<Property> &props)
{
    if (const std::string *lab = findProperty(props, "lab")) {
        return *lab;
    }
    if (const std::string *name = findProperty(props, "name")) {
        return *name;
    }
    if (const std::string *pinName = findProperty(props, "pinName")) {
        return *pinName;
    }
    return "p";
}

std::string pinNumberFromProperties(const std::vector<Property> &props)
{
    if (const std::string *number = findProperty(props, "pinnumber")) {
        return *number;
    }
    if (const std::string *number = findProperty(props, "editor.pinnumber")) {
        return *number;
    }
    return "1";
}

void appendQucsPort(std::vector<std::string> &lines, std::int64_t cx, std::int64_t cy, const std::vector<Property> &props)
{
    std::ostringstream oss;
    oss << "<.PortSym " << cx << ' ' << cy << ' ' << pinNumberFromProperties(props) << ' '
        << pinDirectionToAngle(props) << ' ' << pinNameFromProperties(props) << '>';
    lines.push_back(oss.str());
}

void appendQucsText(std::vector<std::string> &lines, const Shape::TextData &text, const std::vector<Property> &props,
                    double dbuPerEditorUnit)
{
    if (text.text.empty()) {
        return;
    }
    // Skip Xschem attribute templates (@lab, @spice_get_voltage, …) — they are not Qucs labels.
    if (text.text.front() == '@') {
        return;
    }
    const int rotate = findProperty(props, "rotate") ? std::stoi(*findProperty(props, "rotate")) : 0;
    const std::int64_t x = toQucsCoord(text.position.x, dbuPerEditorUnit);
    const std::int64_t y = toQucsCoord(text.position.y, dbuPerEditorUnit);
    const int fontSize = static_cast<int>(std::llround(dbuToEditorUnits(static_cast<std::int64_t>(text.height), dbuPerEditorUnit)));
    std::ostringstream oss;
    oss << "<Text " << x << ' ' << y << ' ' << std::max(fontSize, 8) << " #000000 " << rotate << " \"" << text.text
        << "\">";
    lines.push_back(oss.str());
}

void appendPolygonLines(std::vector<std::string> &lines, const Shape::PolygonData &polygon, double dbuPerEditorUnit)
{
    if (polygon.points.size() < 2) {
        return;
    }
    for (std::size_t i = 1; i < polygon.points.size(); ++i) {
        appendQucsLine(lines, toQucsCoord(polygon.points[i - 1].x, dbuPerEditorUnit),
                       toQucsCoord(polygon.points[i - 1].y, dbuPerEditorUnit),
                       toQucsCoord(polygon.points[i].x, dbuPerEditorUnit),
                       toQucsCoord(polygon.points[i].y, dbuPerEditorUnit));
    }
    const Point &first = polygon.points.front();
    const Point &last = polygon.points.back();
    if (first.x != last.x || first.y != last.y) {
        appendQucsLine(lines, toQucsCoord(last.x, dbuPerEditorUnit), toQucsCoord(last.y, dbuPerEditorUnit),
                       toQucsCoord(first.x, dbuPerEditorUnit), toQucsCoord(first.y, dbuPerEditorUnit));
    }
}

int electricalPinNumber(const std::vector<Property> &props, int fallback)
{
    if (const std::string *number = findProperty(props, "pinnumber"); number && !number->empty()) {
        return std::atoi(number->c_str());
    }
    if (const std::string *number = findProperty(props, "editor.pinnumber"); number && !number->empty()) {
        return std::atoi(number->c_str());
    }
    if (const std::string *number = findProperty(props, "sim_pinnumber"); number && !number->empty()) {
        return std::atoi(number->c_str());
    }
    return fallback;
}

std::vector<std::string> symbolLinesFromBlock(const CellContent &content, double dbuPerEditorUnit,
                                              const std::string &cellName)
{
    std::vector<std::string> lines;
    const Block &block = content.block();
    int portSymCount = 0;
    int nextPinNumber = 1;

    struct PinEmit {
        std::int64_t cx = 0;
        std::int64_t cy = 0;
        int number = 0;
        std::vector<Property> props;
    };
    std::vector<PinEmit> pins;

    auto emitPort = [&](std::int64_t cx, std::int64_t cy, std::vector<Property> props) {
        PinEmit pin;
        pin.cx = cx;
        pin.cy = cy;
        pin.number = electricalPinNumber(props, nextPinNumber);
        pin.props = std::move(props);
        pins.push_back(std::move(pin));
        ++nextPinNumber;
        ++portSymCount;
    };

    for (const Shape &shape : block.shapes()) {
        const LayerPurpose purpose = layerPurpose(content, shapeLayerId(shape));
        if (purpose == LayerPurpose::Wire) {
            continue;
        }

        switch (shape.type()) {
        case Shape::Type::Path: {
            const Shape::PathData *path = shape.path();
            if (path == nullptr) {
                break;
            }
            if (appendQucsArcFromProperties(lines, shape.properties(), dbuPerEditorUnit)) {
                break;
            }
            if (path->points.size() < 2) {
                break;
            }
            for (std::size_t i = 1; i < path->points.size(); ++i) {
                appendQucsLine(lines, toQucsCoord(path->points[i - 1].x, dbuPerEditorUnit),
                               toQucsCoord(path->points[i - 1].y, dbuPerEditorUnit),
                               toQucsCoord(path->points[i].x, dbuPerEditorUnit),
                               toQucsCoord(path->points[i].y, dbuPerEditorUnit));
            }
            break;
        }
        case Shape::Type::Polygon: {
            const Shape::PolygonData *polygon = shape.polygon();
            if (polygon != nullptr) {
                appendPolygonLines(lines, *polygon, dbuPerEditorUnit);
            }
            break;
        }
        case Shape::Type::Rect: {
            const Shape::RectData *rect = shape.rect();
            if (rect == nullptr) {
                break;
            }
            if (room::xschem::isGraphShape(shape)) {
                break;
            }
            if (purpose == LayerPurpose::Pin && room::xschem::isElectricalSymbolPin(shape)) {
                const std::int64_t cx = toQucsCoord((rect->box.llx + rect->box.urx) / 2, dbuPerEditorUnit);
                const std::int64_t cy = toQucsCoord((rect->box.lly + rect->box.ury) / 2, dbuPerEditorUnit);
                emitPort(cx, cy, shape.properties());
                break;
            }
            appendQucsLine(lines, toQucsCoord(rect->box.llx, dbuPerEditorUnit), toQucsCoord(rect->box.lly, dbuPerEditorUnit),
                           toQucsCoord(rect->box.urx, dbuPerEditorUnit), toQucsCoord(rect->box.lly, dbuPerEditorUnit));
            appendQucsLine(lines, toQucsCoord(rect->box.urx, dbuPerEditorUnit), toQucsCoord(rect->box.lly, dbuPerEditorUnit),
                           toQucsCoord(rect->box.urx, dbuPerEditorUnit), toQucsCoord(rect->box.ury, dbuPerEditorUnit));
            appendQucsLine(lines, toQucsCoord(rect->box.urx, dbuPerEditorUnit), toQucsCoord(rect->box.ury, dbuPerEditorUnit),
                           toQucsCoord(rect->box.llx, dbuPerEditorUnit), toQucsCoord(rect->box.ury, dbuPerEditorUnit));
            appendQucsLine(lines, toQucsCoord(rect->box.llx, dbuPerEditorUnit), toQucsCoord(rect->box.ury, dbuPerEditorUnit),
                           toQucsCoord(rect->box.llx, dbuPerEditorUnit), toQucsCoord(rect->box.lly, dbuPerEditorUnit));
            break;
        }
        case Shape::Type::Text:
            appendQucsText(lines, *shape.text(), shape.properties(), dbuPerEditorUnit);
            break;
        case Shape::Type::Arc: {
            const Shape::ArcData *arc = shape.arc();
            if (arc != nullptr) {
                appendQucsArc(lines, *arc, dbuPerEditorUnit);
            }
            break;
        }
        default:
            break;
        }
    }

    // Only fall back to net terms when the symbol has no explicit pin geometry.
    if (portSymCount == 0) {
        for (const Net &net : block.nets()) {
            for (const Term &term : net.terms()) {
                emitPort(toQucsCoord(term.position().x, dbuPerEditorUnit),
                         toQucsCoord(term.position().y, dbuPerEditorUnit), {Property{"lab", net.name()}});
            }
        }
    }

    bool numbered = !pins.empty();
    for (const PinEmit &pin : pins) {
        if (findProperty(pin.props, "pinnumber") == nullptr
            && findProperty(pin.props, "editor.pinnumber") == nullptr
            && findProperty(pin.props, "sim_pinnumber") == nullptr) {
            numbered = false;
        }
    }
    if (!numbered) {
        if (const std::string *source = findProperty(content.properties(), "editor.sourcePath")) {
            const auto slash = source->find_last_of("/\\");
            const std::string folder = slash == std::string::npos ? std::string(".") : source->substr(0, slash);
            room::xschem::XschemSymbols symbols({}, folder);
            if (const room::xschem::XschemSymbol *sym = symbols.find(*source, false)) {
                for (PinEmit &pin : pins) {
                    const std::string name = pinNameFromProperties(pin.props);
                    for (std::size_t i = 0; i < sym->pins.size(); ++i) {
                        if (sym->pins[i].name == name) {
                            pin.number = static_cast<int>(i + 1);
                            break;
                        }
                    }
                }
            }
        }
    }
    std::stable_sort(pins.begin(), pins.end(), [](const PinEmit &a, const PinEmit &b) { return a.number < b.number; });
    bool haveBulk = false;
    int maxNumber = 0;
    for (const PinEmit &pin : pins) {
        std::vector<Property> props = pin.props;
        if (const std::string *number = findProperty(props, "pinnumber"); number == nullptr) {
            props.push_back({"pinnumber", std::to_string(pin.number)});
        }
        const std::string pinName = pinNameFromProperties(props);
        if (pinName == "bn" || pinName == "S") {
            haveBulk = true;
        }
        maxNumber = std::max(maxNumber, pin.number);
        appendQucsPort(lines, pin.cx, pin.cy, props);
    }

    QucsLibComponent qucsLib;
    if (!cellName.empty() && lookupQucsLibComponent(cellName, qucsLib)) {
        // Xschem resistors expose the bulk as property body, not as a pin. The Qucs
        // .lib subcircuit still needs that port, placed where the .lib symbol has it.
        if (!haveBulk) {
            for (const QucsLibPort &port : qucsLib.ports) {
                if (port.name == "bn" && port.number > maxNumber) {
                    std::vector<Property> props = {Property{"name", "bn"}, Property{"pinnumber", std::to_string(port.number)}};
                    appendQucsPort(lines, port.x, port.y, props);
                    break;
                }
            }
        }
        if (!qucsLib.idLine.empty()) {
            std::string id = qucsLib.idLine;
            if (id.front() != '<') {
                id.insert(id.begin(), '<');
            }
            if (id.back() != '>') {
                id.push_back('>');
            }
            lines.push_back(id);
        }
    }

    return lines;
}

} // namespace

bool isLauncherInstance(const Instance &inst)
{
    if (const std::string *qt = findProperty(inst.properties(), "qucs.type"); qt && *qt == "launcher") {
        return true;
    }
    return xschemCellStem(inst.cellName()) == "launcher";
}

void appendLauncherPainting(std::vector<std::string> &lines, const Instance &inst, double dbuPerEditorUnit)
{
    const std::string name =
        findProperty(inst.properties(), "name") ? *findProperty(inst.properties(), "name") : "launcher";
    const std::string descr =
        findProperty(inst.properties(), "descr") ? *findProperty(inst.properties(), "descr") : "load waves";
    const std::int64_t x =
        static_cast<std::int64_t>(std::llround(dbuToEditorUnits(inst.transform().x, dbuPerEditorUnit)));
    const std::int64_t y =
        static_cast<std::int64_t>(std::llround(dbuToEditorUnits(inst.transform().y, dbuPerEditorUnit)));
    std::ostringstream oss;
    oss << "<Text " << x << ' ' << y << " 10 #000080 0 \"[" << name << "] " << descr << "\">";
    lines.push_back(oss.str());
}

bool isQucsSchematicDecoration(const std::string &cellName)
{
    std::string type = cellName;
    const auto slash = type.find_last_of("/\\");
    if (slash != std::string::npos) {
        type = type.substr(slash + 1);
    }
    if (type.size() > 4 && type.compare(type.size() - 4, 4, ".sym") == 0) {
        type.resize(type.size() - 4);
    }
    return type == "lab_wire";
}

/*!****************************************************************************************
 * \brief Constructs a QucsExporter with default options.
 *****************************************************************************************/
QucsExporter::QucsExporter() = default;

/*!****************************************************************************************
 * \brief Constructs a QucsExporter with custom export options.
 * \param options    Qucs version string written into the output file.
 *****************************************************************************************/
QucsExporter::QucsExporter(const Options &options) : m_options(options) {}

/*!****************************************************************************************
 * \brief Exports one schematic cell to a Qucs .sch file.
 * \param db         Source database.
 * \param cellName   Name of the cell to export.
 * \param schPath    Output .sch path.
 *****************************************************************************************/
void QucsExporter::exportCell(const Database &db, const std::string &cellName, const std::string &schPath) const
{
    std::ofstream out(schPath);
    if (!out) {
        m_warnings.clear();
        m_errors.clear();
        m_errors.push_back("Cannot open file for writing: " + schPath);
        return;
    }
    exportCell(db, cellName, out);
}

void QucsExporter::exportCell(const Database &db, const std::string &cellName, std::ostream &out) const
{
    m_warnings.clear();
    m_errors.clear();

    const Cell *cell = db.lib().findCell(cellName);
    if (!cell) {
        m_errors.push_back("Cell not found: " + cellName);
        return;
    }

    const CellContent *content = cell->findContent(ViewType::Schematic);
    if (!content) {
        m_errors.push_back("No schematic view for cell: " + cellName);
        return;
    }

    CellContent working = *content;
    room::xschem::syncDualToolGraphProperties(working.block(), working, room::xschem::GraphSyncDirection::DeriveMissing);

    PrimitiveResolver resolver;
    resolver.setTechLibrary(m_options.techLibrary);
    if (!m_options.qucsPrimitiveLib.empty()) {
        resolver.setQucsLibrary(m_options.qucsPrimitiveLib);
    }
    for (const std::string &path : m_options.primitiveCorePaths) {
        resolver.addCorePath(path);
    }
    if (m_options.primitiveCorePaths.empty()) {
        resolver.loadFromEnvironment();
    }

    canonicalizeBlockPrimitives(working.block(), &resolver);
    const double dbuPerEditorUnit = effectiveDbuPerEditorUnit(working);
    propagateNetNames(working.block(), &resolver, dbuPerEditorUnit);
    const CellContent &exportContent = working;
    std::string effectiveQucsLib = m_options.qucsPrimitiveLib;
    if (effectiveQucsLib.empty()) {
        effectiveQucsLib = "IHP_PDK_nonlinear_components";
    }

    const auto headers = collectProperties(exportContent.properties(), "schematic.header");
    if (!headers.empty()) {
        out << headers.front() << '\n';
    } else if (!exportContent.sourceInfo().toolVersion().empty()) {
        out << "<Qucs Schematic " << exportContent.sourceInfo().toolVersion() << ">\n";
    } else {
        out << "<Qucs Schematic " << m_options.qucsVersion << ">\n";
    }

    auto propertyLines = collectProperties(exportContent.properties(), "schematic.view");
    if (propertyLines.empty()) {
        propertyLines = {"<View=0,0,800,600,1,0,0>", "<Grid=10,10,1>"};
    }
    for (std::string &line : propertyLines) {
        line = normalizeQucsViewPropertyLine(line, cellName);
    }
    ensureDataSetProperties(propertyLines, cellName);
    writeSection(out, "Properties", propertyLines);

    for (const char *sectionName : {"Symbol", "Components", "Wires", "Diagrams", "Paintings"}) {
        if (std::string(sectionName) == "Components") {
            std::vector<std::string> lines;
            const std::string sourceFormat =
                exportContent.sourceInfo().format().empty() ? "xschem" : exportContent.sourceInfo().format();
            for (const Instance &inst : exportContent.block().instances()) {
                if (isQucsSchematicDecoration(inst.cellName())) {
                    continue;
                }
                if (isLauncherInstance(inst)) {
                    continue;
                }
                const std::string stem = xschemCellStem(inst.cellName());
                if (stem.rfind("title", 0) == 0 || stem.rfind("annotate_", 0) == 0 || stem == "ammeter"
                    || stem == "noconn" || stem == "sub") {
                    continue;
                }
                if (const std::string *type = findProperty(inst.properties(), "type"); type && *type == "label") {
                    continue;
                }
                const std::string line =
                    formatComponentLine(inst, dbuPerEditorUnit, &resolver, effectiveQucsLib, sourceFormat);
                if (!line.empty()) {
                    lines.push_back(line);
                }
            }
            writeSection(out, "Components", lines);
            continue;
        }
        if (std::string(sectionName) == "Diagrams") {
            writeSection(out, "Diagrams",
                         normalizeDiagramLines(collectProperties(exportContent.properties(),
                                                                 std::string("section.") + sectionName)));
            continue;
        }
        if (std::string(sectionName) == "Paintings") {
            std::vector<std::string> lines =
                collectProperties(exportContent.properties(), std::string("section.") + sectionName);
            for (const Instance &inst : exportContent.block().instances()) {
                if (isLauncherInstance(inst)) {
                    appendLauncherPainting(lines, inst, dbuPerEditorUnit);
                }
            }
            writeSection(out, "Paintings", lines);
            continue;
        }
        if (std::string(sectionName) == "Wires") {
            const std::string sourceFormat =
                exportContent.sourceInfo().format().empty() ? "xschem" : exportContent.sourceInfo().format();
            writeSection(out, "Wires",
                         exportBlockWiresAsLines(exportContent.block(), exportContent.layers(), dbuPerEditorUnit,
                                                 sourceFormat));
            continue;
        }
        writeSection(out, sectionName,
                     collectProperties(exportContent.properties(), std::string("section.") + sectionName));
    }
}

void QucsExporter::exportSymbolCell(const Database &db, const std::string &cellName, const std::string &schPath) const
{
    std::ofstream out(schPath);
    if (!out) {
        m_warnings.clear();
        m_errors.clear();
        m_errors.push_back("Cannot open file for writing: " + schPath);
        return;
    }
    exportSymbolCell(db, cellName, out);
}

void QucsExporter::exportSymbolCell(const Database &db, const std::string &cellName, std::ostream &out) const
{
    m_warnings.clear();
    m_errors.clear();

    const std::vector<std::string> symbolLines = symbolLinesForCell(db, cellName);
    if (!m_errors.empty()) {
        return;
    }
    if (symbolLines.empty()) {
        m_errors.push_back("Symbol view has no geometry to export");
        return;
    }

    const Cell *cell = db.lib().findCell(cellName);
    if (!cell) {
        m_errors.push_back("Cell not found: " + cellName);
        return;
    }

    const CellContent *content = cell->findContent(ViewType::Symbol);
    if (!content) {
        m_errors.push_back("No symbol view for cell: " + cellName);
        return;
    }

    const auto headers = collectProperties(content->properties(), "schematic.header");
    if (!headers.empty()) {
        out << headers.front() << '\n';
    } else if (!content->sourceInfo().toolVersion().empty()) {
        out << "<Qucs Schematic " << content->sourceInfo().toolVersion() << ">\n";
    } else {
        out << "<Qucs Schematic " << m_options.qucsVersion << ">\n";
    }

    writeSection(out, "Symbol", symbolLines);
}

std::vector<std::string> QucsExporter::symbolLinesForCell(const Database &db, const std::string &cellName) const
{
    m_warnings.clear();
    m_errors.clear();

    const Cell *cell = db.lib().findCell(cellName);
    if (!cell) {
        m_errors.push_back("Cell not found: " + cellName);
        return {};
    }

    const CellContent *content = cell->findContent(ViewType::Symbol);
    if (!content) {
        m_errors.push_back("No symbol view for cell: " + cellName);
        return {};
    }

    const double dbuPerEditorUnit = effectiveDbuPerEditorUnit(*content);
    auto symbolLines = collectProperties(content->properties(), "section.Symbol");
    if (symbolLines.empty()) {
        symbolLines = symbolLinesFromBlock(*content, dbuPerEditorUnit, cellName);
    }
    if (symbolLines.empty()) {
        m_errors.push_back("Symbol view has no geometry to export");
    }
    return symbolLines;
}

std::string QucsExporter::exportCellToString(const Database &db, const std::string &cellName) const
{
    std::ostringstream out;
    exportCell(db, cellName, out);
    return out.str();
}

std::string QucsExporter::exportSymbolCellToString(const Database &db, const std::string &cellName) const
{
    std::ostringstream out;
    exportSymbolCell(db, cellName, out);
    return out.str();
}

std::string QucsExporter::exportInstanceAsLine(const Instance &inst, double dbuPerEditorUnit,
                                               const std::string &sourceFormat) const
{
    PrimitiveResolver resolver;
    resolver.setTechLibrary(m_options.techLibrary);
    if (!m_options.qucsPrimitiveLib.empty()) {
        resolver.setQucsLibrary(m_options.qucsPrimitiveLib);
    }
    for (const std::string &path : m_options.primitiveCorePaths) {
        resolver.addCorePath(path);
    }
    if (m_options.primitiveCorePaths.empty()) {
        resolver.loadFromEnvironment();
    }
    std::string effectiveQucsLib = m_options.qucsPrimitiveLib;
    if (effectiveQucsLib.empty()) {
        effectiveQucsLib = "IHP_PDK_nonlinear_components";
    }
    return formatComponentLine(inst, dbuPerEditorUnit, &resolver, effectiveQucsLib, sourceFormat);
}

namespace {

bool corePrimitiveLibsConfigured()
{
    if (const char *netlistLibPins = std::getenv("LIBMAN_NETLIST_LIBPINS");
        netlistLibPins != nullptr && *netlistLibPins != '\0' && std::strcmp(netlistLibPins, "0") != 0) {
        return false;
    }
    if (const char *listFile = std::getenv("CORE_PRIMITIVE_LIBS_FILE"); listFile != nullptr && *listFile != '\0') {
        return true;
    }
    if (const char *libs = std::getenv("CORE_PRIMITIVE_LIBS"); libs != nullptr && *libs != '\0') {
        return true;
    }
    if (const char *single = std::getenv("CORE_PRIMITIVE_LIB"); single != nullptr && *single != '\0') {
        return true;
    }
    return false;
}

} // namespace

std::vector<std::string> QucsExporter::exportBlockWiresAsLines(const Block &block,
                                                               const std::vector<LayerSpec> &layers,
                                                               double dbuPerEditorUnit,
                                                               const std::string &sourceFormat,
                                                               std::int64_t coordDivisor) const
{
    std::vector<std::pair<Point, Point>> pinRetargets;
    pinRetargets.reserve(block.instances().size() * 4);
    const bool netlistLibPins = [] {
        if (const char *v = std::getenv("LIBMAN_NETLIST_LIBPINS"); v != nullptr && *v != '\0' && std::strcmp(v, "0") != 0) {
            return true;
        }
        return false;
    }();
    const std::int64_t divisor = coordDivisor > 0 ? coordDivisor : 1;
    for (const Instance &inst : block.instances()) {
        if (netlistLibPins) {
            continue;
        }
        if (sourceFormat == "qucs" || sourceFormat == "qucs_s") {
            // Qucs→ROOM keeps wires on Qucs LibComp pin offsets. Writing back for Qucs
            // must not move them to Xschem artwork (Room #23: FET/isolbox disconnect).
            continue;
        } else if (!corePrimitiveLibsConfigured()) {
            // No ROOM primitive symbols in Qucs → LibComp uses legacy .lib pin artwork.
            appendXschemToQucsPinRetargets(inst, dbuPerEditorUnit, pinRetargets);
        }
    }
    std::vector<std::string> lines = formatWiresFromBlock(block, layers, dbuPerEditorUnit, pinRetargets);
    if (sourceFormat == "qucs" || sourceFormat == "qucs_s") {
        return lines;
    }
    PrimitiveResolver resolver;
    resolver.loadFromEnvironment();
    for (const Instance &inst : block.instances()) {
        const std::string stem = xschemCellStem(inst.cellName());
        if (stem == "ammeter") {
            std::string ref = inst.cellName();
            if (const std::string *coreRef = findProperty(inst.properties(), "core.primitive")) {
                ref = *coreRef;
            }
            const ResolvedPrimitive resolved = resolver.resolveReference(ref);
            if (!resolved.found) {
                continue;
            }
            const std::vector<Point> locals = symbolPinCentersDbu(resolved.roomPath);
            if (locals.size() < 2) {
                continue;
            }
            Point a = orientLocal(locals[0], inst.transform().orient);
            Point b = orientLocal(locals[1], inst.transform().orient);
            a.x += inst.transform().x;
            a.y += inst.transform().y;
            b.x += inst.transform().x;
            b.y += inst.transform().y;
            appendWireSegment(lines, a, b, "", 0, 0, 0, dbuPerEditorUnit);
            continue;
        }
        const std::string *body = findProperty(inst.properties(), "body");
        if (body == nullptr || body->empty()) {
            continue;
        }
        QucsLibComponent lib;
        if (!lookupQucsLibComponent(pinRetargetModelName(inst), lib)) {
            continue;
        }
        for (const QucsLibPort &port : lib.ports) {
            if (port.name != "bn") {
                continue;
            }
            const double scale = dbuPerEditorUnit > 0.0 ? dbuPerEditorUnit : 1.0;
            Point local{editorUnitsToDbu(port.x, scale), editorUnitsToDbu(port.y, scale)};
            Point world = orientLocal(local, inst.transform().orient);
            world.x += inst.transform().x;
            world.y += inst.transform().y;
            Point stub = world;
            stub.x -= editorUnitsToDbu(10.0, scale);
            std::string net = *body;
            if (net == "sub!" || net == "0" || net == "GND" || net == "gnd") {
                net = "gnd";
            }
            appendWireSegment(lines, world, stub, net, 0, 0, 0, dbuPerEditorUnit);
            break;
        }
    }
    return lines;
}

} // namespace room
