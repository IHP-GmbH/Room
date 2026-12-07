#include "xschem_format.h"

#include <cctype>
#include <cerrno>
#include <clocale>
#include <cstdlib>
#include <locale.h>
#include <stdexcept>
#if defined(__APPLE__) || defined(__FreeBSD__)
#include <xlocale.h>
#endif

namespace room::xschem {

ViewType viewTypeForExtension(const std::string &extension)
{
    if (extension == ".sym") {
        return ViewType::Symbol;
    }
    return ViewType::Schematic;
}

std::string extensionForViewType(ViewType viewType)
{
    if (viewType == ViewType::Symbol) {
        return ".sym";
    }
    return ".sch";
}

Orient orientFromXschem(int rotate, int mirror)
{
    Orient base = Orient::R0;
    switch (rotate & 3) {
    case 1: base = Orient::R90; break;
    case 2: base = Orient::R180; break;
    case 3: base = Orient::R270; break;
    default: base = Orient::R0; break;
    }
    if (mirror != 0) {
        switch (base) {
        case Orient::R0: return Orient::MX;
        case Orient::R90: return Orient::MX90;
        case Orient::R180: return Orient::MY;
        case Orient::R270: return Orient::MY90;
        default: return base;
        }
    }
    return base;
}

void xschemFromOrient(Orient orient, int &rotate, int &mirror)
{
    mirror = 0;
    switch (orient) {
    case Orient::R90:
    case Orient::MX90:
        rotate = 1;
        break;
    case Orient::R180:
    case Orient::MY:
        rotate = 2;
        break;
    case Orient::R270:
    case Orient::MY90:
        rotate = 3;
        break;
    default:
        rotate = 0;
        break;
    }
    switch (orient) {
    case Orient::MX:
    case Orient::MX90:
    case Orient::MY:
    case Orient::MY90:
        mirror = 1;
        break;
    default:
        mirror = 0;
        break;
    }
}

std::pair<double, double> placeSymbolPoint(double x, double y, double x0, double y0, int rotate, int mirror)
{
    const double mx = mirror ? -x : x;
    switch (rotate & 3) {
    case 1: return {x0 - y, y0 + mx};
    case 2: return {x0 - mx, y0 - y};
    case 3: return {x0 + y, y0 - mx};
    default: return {x0 + mx, y0 + y};
    }
}

namespace {
#ifdef _WIN32
using CLocale = _locale_t;
CLocale makeCLocale() { return _create_locale(LC_ALL, "C"); }
#else
using CLocale = locale_t;
CLocale makeCLocale() { return newlocale(LC_ALL_MASK, "C", static_cast<locale_t>(0)); }
#endif

CLocale cLocale()
{
    static const CLocale locale = makeCLocale();
    if (!locale) {
        throw std::runtime_error("Cannot create the C locale for reading numbers");
    }
    return locale;
}
} // namespace

double strtodC(const char *text, char **end)
{
#ifdef _WIN32
    return _strtod_l(text, end, cLocale());
#else
    return strtod_l(text, end, cLocale());
#endif
}

double stodC(const std::string &text)
{
    char *end = nullptr;
    errno = 0;
    const double value = strtodC(text.c_str(), &end);
    if (end == text.c_str()) {
        throw std::invalid_argument("stodC: no number in '" + text + "'");
    }
    if (errno == ERANGE) {
        throw std::out_of_range("stodC: '" + text + "' does not fit a double");
    }
    return value;
}

double storedNumberC(const std::string &text)
{
    char *end = nullptr;
    errno = 0;
    const double value = strtodC(text.c_str(), &end);
    if (text.empty() || end != text.c_str() + text.size() || errno == ERANGE) {
        throw std::invalid_argument("Invalid stored number '" + text + "'");
    }
    return value;
}

} // namespace room::xschem
