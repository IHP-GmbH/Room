#include "qucs_lib_catalog.h"

#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#endif

namespace room {
namespace {

std::string trim(std::string text)
{
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.erase(text.begin());
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.pop_back();
    }
    return text;
}

std::string joinPath(const std::string &dir, const std::string &name)
{
    if (dir.empty()) {
        return name;
    }
    const char last = dir.back();
    if (last == '/' || last == '\\') {
        return dir + name;
    }
    return dir + "/" + name;
}

#ifdef _WIN32
std::wstring utf8ToWide(const std::string &utf8)
{
    if (utf8.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), needed);
    return wide;
}

std::string wideToUtf8(const wchar_t *wide)
{
    if (!wide || !*wide) {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) {
        return {};
    }
    std::string utf8(static_cast<std::size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, utf8.data(), needed, nullptr, nullptr);
    return utf8;
}
#endif

bool isDirectory(const std::string &dir)
{
#ifdef _WIN32
    const DWORD attr = GetFileAttributesW(utf8ToWide(dir).c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st {};
    return ::stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

void addDir(std::vector<std::string> &dirs, const std::string &dir)
{
    if (dir.empty() || !isDirectory(dir)) {
        return;
    }
    for (const auto &known : dirs) {
        if (known == dir) {
            return;
        }
    }
    dirs.push_back(dir);
}

std::vector<std::string> libraryDirs()
{
    std::vector<std::string> dirs;
    if (const char *home = std::getenv("HOME"); home && *home) {
        addDir(dirs, joinPath(joinPath(home, ".qucs"), "user_lib"));
    }
    if (const char *profile = std::getenv("USERPROFILE"); profile && *profile) {
        addDir(dirs, joinPath(joinPath(profile, ".qucs"), "user_lib"));
    }
    if (const char *root = std::getenv("PDK_ROOT"); root && *root) {
        const char *pdk = std::getenv("PDK");
        if (pdk && *pdk) {
            addDir(dirs, joinPath(joinPath(joinPath(joinPath(root, pdk), "libs.tech"), "qucs-s"), "user_lib"));
        }
        addDir(dirs, joinPath(joinPath(joinPath(joinPath(root, "ihp-sg13g2"), "libs.tech"), "qucs-s"), "user_lib"));
    }
    return dirs;
}

std::string readFile(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

bool endsWithLib(const std::string &name)
{
    if (name.size() < 4) {
        return false;
    }
    const std::string ext = name.substr(name.size() - 4);
    return ext == ".lib" || ext == ".LIB";
}

std::string stemName(const std::string &fileName)
{
    const auto dot = fileName.find_last_of('.');
    if (dot == std::string::npos) {
        return fileName;
    }
    return fileName.substr(0, dot);
}

template <typename Fn>
void forEachLibFile(const std::string &dir, Fn &&fn)
{
#ifdef _WIN32
    const std::wstring pattern = utf8ToWide(joinPath(dir, "*.lib"));
    WIN32_FIND_DATAW data {};
    const HANDLE handle = FindFirstFileW(pattern.c_str(), &data);
    if (handle == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            continue;
        }
        const std::string name = wideToUtf8(data.cFileName);
        if (!endsWithLib(name)) {
            continue;
        }
        if (fn(joinPath(dir, name), stemName(name))) {
            FindClose(handle);
            return;
        }
    } while (FindNextFileW(handle, &data));
    FindClose(handle);
#else
    DIR *stream = ::opendir(dir.c_str());
    if (!stream) {
        return;
    }
    while (const dirent *entry = ::readdir(stream)) {
        const std::string name = entry->d_name;
        if (!endsWithLib(name)) {
            continue;
        }
        const std::string path = joinPath(dir, name);
        struct stat st {};
        if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        if (fn(path, stemName(name))) {
            break;
        }
    }
    ::closedir(stream);
#endif
}

std::string componentSection(const std::string &text, const std::string &component)
{
    const std::string open = "<Component " + component + ">";
    const auto start = text.find(open);
    if (start == std::string::npos) {
        return {};
    }
    const auto end = text.find("</Component>", start);
    if (end == std::string::npos) {
        return {};
    }
    return text.substr(start, end - start);
}

void parseIdLine(const std::string &line, QucsLibComponent &out)
{
    out.idLine = trim(line);
    std::size_t pos = 0;
    while (pos < line.size()) {
        const auto quote = line.find('"', pos);
        if (quote == std::string::npos) {
            break;
        }
        const auto end = line.find('"', quote + 1);
        if (end == std::string::npos) {
            break;
        }
        const std::string field = line.substr(quote + 1, end - quote - 1);
        // "visible=name=default=description"
        const auto first = field.find('=');
        const auto second = first == std::string::npos ? std::string::npos : field.find('=', first + 1);
        if (first != std::string::npos && second != std::string::npos) {
            QucsLibParam param;
            param.name = field.substr(first + 1, second - first - 1);
            const auto third = field.find('=', second + 1);
            param.defaultValue = third == std::string::npos ? field.substr(second + 1)
                                                            : field.substr(second + 1, third - second - 1);
            if (!param.name.empty()) {
                out.params.push_back(std::move(param));
            }
        }
        pos = end + 1;
    }
}

void parsePorts(const std::string &section, QucsLibComponent &out)
{
    std::istringstream in(section);
    std::string line;
    while (std::getline(in, line)) {
        const std::string trimmed = trim(line);
        if (trimmed.rfind("<.PortSym ", 0) != 0 && trimmed.rfind("<PortSym ", 0) != 0) {
            continue;
        }
        std::string body = trimmed;
        if (!body.empty() && body.front() == '<') {
            body.erase(body.begin());
        }
        if (!body.empty() && body.back() == '>') {
            body.pop_back();
        }
        std::istringstream tok(body);
        std::string tag;
        QucsLibPort port;
        tok >> tag >> port.x >> port.y >> port.number;
        int angle = 0;
        tok >> angle;
        tok >> port.name;
        if (port.number > 0) {
            out.ports.push_back(port);
        }
    }
    // `.lib` PortSym lines often omit the port name. Fill names from `.Def:` order,
    // which matches the SPICE port numbers.
    const auto def = section.find(".Def:");
    if (def == std::string::npos) {
        return;
    }
    const auto lineEnd = section.find('\n', def);
    std::string defLine = section.substr(def, lineEnd == std::string::npos ? std::string::npos : lineEnd - def);
    std::istringstream defIn(defLine);
    std::string token;
    defIn >> token; // .Def:name
    std::vector<std::string> names;
    while (defIn >> token) {
        if (token.find('=') != std::string::npos) {
            break;
        }
        names.push_back(token);
    }
    for (QucsLibPort &port : out.ports) {
        if (port.name.empty() && port.number >= 1 && static_cast<std::size_t>(port.number) <= names.size()) {
            port.name = names[static_cast<std::size_t>(port.number - 1)];
        }
    }
}

bool parseComponent(const std::string &text, const std::string &library, const std::string &component,
                    QucsLibComponent &out)
{
    const std::string section = componentSection(text, component);
    if (section.empty()) {
        return false;
    }
    out = {};
    out.library = library;
    std::istringstream in(section);
    std::string line;
    while (std::getline(in, line)) {
        const std::string trimmed = trim(line);
        if (trimmed.rfind("<.ID ", 0) == 0) {
            parseIdLine(trimmed, out);
            break;
        }
    }
    parsePorts(section, out);
    return !out.library.empty();
}

} // namespace

std::string qucsPortNameForXschemPin(const std::string &pinName)
{
    if (pinName == "S" || pinName == "bn" || pinName == "BN") {
        return "bn";
    }
    if (pinName == "P" || pinName == "c0" || pinName == "P1") {
        return "P1";
    }
    if (pinName == "M" || pinName == "c1" || pinName == "P2") {
        return "P2";
    }
    return pinName;
}

bool lookupQucsLibComponent(const std::string &component, QucsLibComponent &out)
{
    if (component.empty()) {
        return false;
    }
    for (const auto &dir : libraryDirs()) {
        bool found = false;
        forEachLibFile(dir, [&](const std::string &path, const std::string &library) {
            const std::string text = readFile(path);
            if (text.find("<Component " + component + ">") == std::string::npos) {
                return false;
            }
            if (!parseComponent(text, library, component, out)) {
                return false;
            }
            found = true;
            return true;
        });
        if (found) {
            return true;
        }
    }
    return false;
}

} // namespace room
