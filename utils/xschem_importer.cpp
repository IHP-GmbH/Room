/*!****************************************************************************************
 * \file xschem_importer.cpp
 * \brief Import Xschem schematics/symbols into ROOM Block/Instance/Net/Shape model.
 *****************************************************************************************/

#include "xschem_importer.h"

#include "cell.h"
#include "lib.h"
#include "coord_scale.h"
#include "safe_save.h"
#include "xschem_format.h"
#include "xschem_io.h"
#include "xschem_symbols.h"

#include <cctype>
#include <stdexcept>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <climits>
#include <unistd.h>
#endif

namespace room {
namespace {

std::string stemFromPath(const std::string &path)
{
    const std::size_t slash = path.find_last_of("/\\");
    const std::size_t dot = path.find_last_of('.');
    const std::size_t start = (slash == std::string::npos) ? 0 : slash + 1;
    const std::size_t end = (dot == std::string::npos || dot < start) ? path.size() : dot;
    return path.substr(start, end - start);
}

std::string extensionFromPath(const std::string &path)
{
    const std::size_t slash = path.find_last_of("/\\");
    const std::size_t dot = path.find_last_of('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) {
        return ".sch";
    }
    std::string ext = path.substr(dot);
    for (char &ch : ext) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return ext;
}

} // namespace

XschemImporter::XschemImporter() = default;

XschemImporter::XschemImporter(const Options &options) : m_options(options) {}

Database XschemImporter::importFile(const std::string &path) const
{
    Database db;
    db.lib() = Lib(m_options.libName);
    return importFileInto(std::move(db), path);
}

Database XschemImporter::importFileInto(Database db, const std::string &path) const
{
    m_warnings.clear();
    m_errors.clear();

    const std::string extension = extensionFromPath(path);
    if (extension != ".sch" && extension != ".sym") {
        m_errors.push_back("Unsupported Xschem extension: " + extension);
        return db;
    }

    const std::vector<std::string> records = xschem::readRecords(path, m_errors);
    if (!m_errors.empty()) {
        return db;
    }

    const std::string cellName = m_options.cellName.empty() ? stemFromPath(path) : m_options.cellName;
    return importTextInto(std::move(db), records, extension, cellName, path);
}

Database XschemImporter::importText(const std::string &text, const std::string &extension,
                                    const std::string &cellName) const
{
    Database db;
    db.lib() = Lib(m_options.libName);
    return importTextInto(std::move(db), text, extension, cellName);
}

Database XschemImporter::importTextInto(Database db, const std::string &text, const std::string &extension,
                                        const std::string &cellName) const
{
    m_warnings.clear();
    m_errors.clear();

    if (extension != ".sch" && extension != ".sym") {
        m_errors.push_back("Unsupported Xschem extension: " + extension);
        return db;
    }

    const std::vector<std::string> records = xschem::readRecordsFromText(text, m_errors);
    if (!m_errors.empty()) {
        return db;
    }

    const std::string resolvedCellName = cellName.empty()
        ? (m_options.cellName.empty() ? std::string("cell") : m_options.cellName)
        : cellName;
    return importTextInto(std::move(db), records, extension, resolvedCellName, {});
}

Database XschemImporter::importTextInto(Database db, const std::vector<std::string> &records,
                                          const std::string &extension, const std::string &cellName,
                                          const std::string &sourcePath) const
{
    m_warnings.clear();
    m_errors.clear();

    const ViewType viewType = xschem::viewTypeForExtension(extension);

    Cell *existing = db.lib().findCell(cellName);
    if (existing != nullptr && existing->findContent(viewType) != nullptr && !m_options.updateExisting) {
        m_errors.push_back("Cell already has " + viewTypeToString(viewType) + " view: " + cellName);
        return db;
    }

    Cell &cell = db.lib().getOrCreateCell(cellName);
    CellContent &content = cell.getOrCreateContent(viewType, kXschemDbuPerEditorUnit);
    content.setDbuPerMicron(kXschemDbuPerEditorUnit);
    content.setDbuPerEditorUnit(kXschemDbuPerEditorUnit);
    content.clearOpaquePayload();

    const bool readSymbols = m_options.libraryPath && viewType == ViewType::Schematic;
    try {
        std::optional<xschem::XschemNets> nets;
        if (readSymbols) {
            std::string folder;
            if (sourcePath.empty()) {
#ifdef _WIN32
                wchar_t wide[MAX_PATH];
                const DWORD n = GetCurrentDirectoryW(MAX_PATH, wide);
                if (!n || n >= MAX_PATH) throw std::runtime_error("Get current directory failed");
                const int needed = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
                folder.assign(static_cast<std::size_t>(needed > 0 ? needed - 1 : 0), '\0');
                WideCharToMultiByte(CP_UTF8, 0, wide, -1, folder.data(), needed, nullptr, nullptr);
#else
                char buffer[PATH_MAX];
                if (!getcwd(buffer, sizeof buffer)) throw std::runtime_error("Get current directory failed");
                folder = buffer;
#endif
            } else {
                folder = savedFileParent(savedFile(sourcePath));
            }
            xschem::XschemSymbols symbols(*m_options.libraryPath, folder);
            nets = xschem::schematicNets(records, symbols, content.dbuPerEditorUnit());
        }
        xschem::importRecords(records, cell, content, m_warnings, nets ? &*nets : nullptr);
    } catch (const std::exception &error) {
        m_errors.push_back(error.what());
        return db;
    }
    // Compact geometry can reorder shapes. Xschem addresses layer 2 boxes by position (graphs:
    // `getprop rect 2 0`), so the exporter writes them back in source order.
    std::size_t boxIndex = 0;
    for (Shape &shape : content.block().shapes()) {
        if (xschem::isLayer2Box(shape)) {
            shape.properties().push_back({xschem::kPropBoxIndex, std::to_string(boxIndex++)});
        }
    }
    // The order of the layer 5 boxes is the pin order of a symbol, so the exporter writes them back in
    // source order too.
    std::size_t pinIndex = 0;
    for (Shape &shape : content.block().shapes()) {
        if (xschem::isLayer5Box(shape)) {
            shape.properties().push_back({xschem::kPropPinIndex, std::to_string(pinIndex++)});
        }
    }
    // Wire order decides the netlister's #netN numbers, so the exporter writes wires back in source order.
    if (readSymbols) {
        std::size_t wireIndex = 0;
        for (Shape &shape : content.block().shapes()) {
            const Shape::PathData *wire = shape.path();
            if (wire && content.layers().at(wire->layerId).purpose == LayerPurpose::Wire) {
                shape.properties().push_back({xschem::kPropWireIndex, std::to_string(wireIndex++)});
            }
        }
    }
    if (!sourcePath.empty()) {
        content.properties().push_back({xschem::kPropSourcePath, sourcePath});
    }
    content.properties().push_back({xschem::kPropSourceExt, extension});
    // Builds that read no graph shapes find the Qucs diagram of the last graph where they stored it.
    if (content.sourceInfo().format() == "xschem") {
        xschem::syncDualToolGraphProperties(content.block(), content, xschem::GraphSyncDirection::FromXschemGraph);
    }

    for (const LayerSpec &layer : content.layers()) {
        bool found = false;
        for (const LayerSpec &libLayer : db.lib().layers()) {
            if (libLayer.name == layer.name) {
                found = true;
                break;
            }
        }
        if (!found) {
            db.lib().layers().push_back(layer);
        }
    }

    db.setGenerator("ROOM XschemImporter");
    db.setTechnology("xschem");
    db.lib().recomputeAllBBoxes(viewType);
    return db;
}

} // namespace room
