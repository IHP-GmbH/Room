/*!****************************************************************************************
 * \file gds_importer.cpp
 * \brief GDSII reader: parses records into a ROOM Database with layout views.
 *****************************************************************************************/

#include "gds_importer.h"

#include "cell.h"
#include "gds_property_codec.h"
#include "layer_utils.h"
#include "text_geom.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <vector>

namespace room {
namespace {

constexpr std::uint16_t GDS_UNITS    = 0x0305;
constexpr std::uint16_t GDS_ENDLIB   = 0x0400;
constexpr std::uint16_t GDS_STRNAME  = 0x0606;
constexpr std::uint16_t GDS_ENDSTR   = 0x0700;
constexpr std::uint16_t GDS_BOUNDARY = 0x0800;
constexpr std::uint16_t GDS_PATH     = 0x0900;
constexpr std::uint16_t GDS_SREF     = 0x0A00;
constexpr std::uint16_t GDS_AREF     = 0x0B00;
constexpr std::uint16_t GDS_TEXT     = 0x0C00;
constexpr std::uint16_t GDS_TEXTTYPE = 0x1602;
constexpr std::uint16_t GDS_PRESENTATION = 0x1701;
constexpr std::uint16_t GDS_LAYER    = 0x0D02;
constexpr std::uint16_t GDS_DATATYPE = 0x0E02;
constexpr std::uint16_t GDS_WIDTH    = 0x0F03;
constexpr std::uint16_t GDS_XY       = 0x1003;
constexpr std::uint16_t GDS_ENDEL    = 0x1100;
constexpr std::uint16_t GDS_SNAME    = 0x1206;
constexpr std::uint16_t GDS_COLROW   = 0x1302;
constexpr std::uint16_t GDS_STRANS   = 0x1A01;
constexpr std::uint16_t GDS_MAG      = 0x1B05;
constexpr std::uint16_t GDS_ANGLE    = 0x1C05;
constexpr std::uint16_t GDS_STRING   = 0x1906;
constexpr std::uint16_t GDS_PATHTYPE = 0x2102;
constexpr std::uint16_t GDS_BGNEXTN  = 0x3003;
constexpr std::uint16_t GDS_ENDEXTN  = 0x3103;
constexpr std::uint16_t GDS_PROPATTR = 0x2B02;
constexpr std::uint16_t GDS_PROPVALUE_I2 = 0x2C02;
constexpr std::uint16_t GDS_PROPVALUE_I4 = 0x2C03;
constexpr std::uint16_t GDS_PROPVALUE_REAL = 0x2C05;
constexpr std::uint16_t GDS_PROPVALUE_STRING = 0x2C06;
constexpr std::uint16_t GDS_BOX      = 0x2D00;
constexpr std::uint16_t GDS_BOXTYPE  = 0x2E02;

std::uint16_t be16(const std::uint8_t *p)
{
    return (static_cast<std::uint16_t>(p[0]) << 8) | p[1];
}

std::int32_t be32(const std::uint8_t *p)
{
    return (static_cast<std::int32_t>(p[0]) << 24) |
           (static_cast<std::int32_t>(p[1]) << 16) |
           (static_cast<std::int32_t>(p[2]) << 8) |
           static_cast<std::int32_t>(p[3]);
}

double readGdsReal(const std::uint8_t *p)
{
    const std::uint8_t sign = (p[0] & 0x80) ? 1 : 0;
    const int exp = static_cast<int>(p[0] & 0x7F) - 64;
    double mant = 0.0;
    for (int i = 1; i < 8; ++i) {
        mant += static_cast<double>(p[i]) * std::pow(256.0, -(i));
    }
    double value = mant * std::pow(16.0, exp);
    return sign ? -value : value;
}

std::string decodeGdsString(const std::uint8_t *payload, int len)
{
    while (len > 0 && payload[len - 1] == 0) {
        --len;
    }
    return std::string(reinterpret_cast<const char *>(payload), static_cast<std::size_t>(len));
}

Orient orientFromAngle(double degrees, bool reflect)
{
    int quadrant = static_cast<int>(std::lround(degrees / 90.0)) % 4;
    if (quadrant < 0) {
        quadrant += 4;
    }
    // Match KLayout/OASIS ROOM Orient (Room #21): reflect+0° → MY (m0), not MX.
    if (reflect) {
        switch (quadrant) {
        case 0: return Orient::MY;
        case 1: return Orient::MY90;
        case 2: return Orient::MX;
        default: return Orient::MX90;
        }
    }
    switch (quadrant) {
    case 0: return Orient::R0;
    case 1: return Orient::R90;
    case 2: return Orient::R180;
    default: return Orient::R270;
    }
}

/*!
 * \brief Map GDS STRANS + ANGLE to ROOM Orient.
 *
 * Real GDS stores rotation in the ANGLE record; STRANS bit 15 is reflection
 * about X. Older ROOM exporters packed the quadrant into STRANS low bits and
 * omitted ANGLE — keep a fallback so those files still round-trip.
 */
Orient orientFromStransAndAngle(std::uint16_t strans, double angleDegrees)
{
    const bool reflect = (strans & 0x8000) != 0;
    double degrees = angleDegrees;
    if (degrees == 0.0) {
        const int packed = strans & 0x0003;
        if (packed != 0) {
            degrees = packed * 90.0;
        }
    }
    return orientFromAngle(degrees, reflect);
}

struct LayerKey {
    std::uint16_t layer = 0;
    std::uint16_t dataType = 0;

    bool operator==(const LayerKey &other) const
    {
        return layer == other.layer && dataType == other.dataType;
    }
};

struct LayerKeyHash {
    std::size_t operator()(const LayerKey &k) const
    {
        return (static_cast<std::size_t>(k.layer) << 16) | k.dataType;
    }
};

std::int16_t be16s(const std::uint8_t *p)
{
    return static_cast<std::int16_t>(be16(p));
}

std::string hexEncode(const std::uint8_t *bytes, std::size_t len)
{
    static const char *digits = "0123456789ABCDEF";
    std::string out(len * 2, '\0');
    for (std::size_t i = 0; i < len; ++i) {
        out[i * 2] = digits[bytes[i] >> 4];
        out[i * 2 + 1] = digits[bytes[i] & 0x0F];
    }
    return out;
}

std::string encodePropValue(std::uint16_t recType, const std::uint8_t *payload, int payloadLen)
{
    switch (recType) {
    case GDS_PROPVALUE_I2:
        if (payloadLen >= 2) {
            return "i2:" + std::to_string(be16s(payload));
        }
        break;
    case GDS_PROPVALUE_I4:
        if (payloadLen >= 4) {
            return "i4:" + std::to_string(be32(payload));
        }
        break;
    case GDS_PROPVALUE_REAL:
        if (payloadLen >= 8) {
            return "rhex:" + hexEncode(payload, 8);
        }
        break;
    case GDS_PROPVALUE_STRING:
        return "s:" + decodeGdsString(payload, payloadLen);
    default:
        break;
    }
    return {};
}

void applyProperties(std::vector<Property> &target, const std::vector<Property> &props)
{
    target = props;
}

/*! \brief True when points form an axis-aligned rectangle (optional closed duplicate). */
bool asAxisAlignedRect(const std::vector<Point> &points, Box &box)
{
    std::size_t n = points.size();
    if (n >= 2 && points.front().x == points.back().x && points.front().y == points.back().y) {
        --n;
    }
    if (n != 4) {
        return false;
    }
    std::int64_t llx = points[0].x;
    std::int64_t lly = points[0].y;
    std::int64_t urx = points[0].x;
    std::int64_t ury = points[0].y;
    for (std::size_t i = 1; i < n; ++i) {
        llx = std::min(llx, points[i].x);
        lly = std::min(lly, points[i].y);
        urx = std::max(urx, points[i].x);
        ury = std::max(ury, points[i].y);
    }
    // Zero-width / zero-height boxes are valid (EM edge/port markers). Keep them
    // as Rect rather than falling through to Polygon (Room #17).
    if (llx > urx || lly > ury) {
        return false;
    }
    bool sawLowerLeft = false;
    bool sawLowerRight = false;
    bool sawUpperLeft = false;
    bool sawUpperRight = false;
    for (std::size_t i = 0; i < n; ++i) {
        const Point &here = points[i];
        const Point &next = points[(i + 1) % n];
        if (here.x != next.x && here.y != next.y) {
            return false;
        }
        const bool onLeft = here.x == llx;
        const bool onRight = here.x == urx;
        const bool onBottom = here.y == lly;
        const bool onTop = here.y == ury;
        if ((!onLeft && !onRight) || (!onBottom && !onTop)) {
            return false;
        }
        sawLowerLeft = sawLowerLeft || (onLeft && onBottom);
        sawLowerRight = sawLowerRight || (onRight && onBottom);
        sawUpperLeft = sawUpperLeft || (onLeft && onTop);
        sawUpperRight = sawUpperRight || (onRight && onTop);
    }
    if (!(sawLowerLeft && sawLowerRight && sawUpperLeft && sawUpperRight)) {
        return false;
    }
    box = Box{llx, lly, urx, ury};
    return true;
}

struct ElementDraft {
    enum class Type { None, Boundary, Path, Text, Box, Sref, Aref };

    Type type = Type::None;
    std::uint16_t layer = 0;
    std::uint16_t dataType = 0;
    std::uint32_t width = 0;
    std::int32_t signedWidth = 0;
    std::int32_t bgnExt = 0;
    std::int32_t endExt = 0;
    bool hasBgnExt = false;
    bool hasEndExt = false;
    std::uint16_t pathType = 0;
    std::uint32_t columns = 1;
    std::uint32_t rows = 1;
    std::vector<Point> points;
    std::string text;
    std::string sname;
    Transform transform{};
    std::uint16_t strans = 0;
    double mag = 1.0;
    bool hasMag = false;
    bool hasWidth = false;
    double angle = 0.0;
    std::uint16_t presentation = 0;
    bool hasPresentation = false;
    std::vector<Property> properties;
};

class GdsParser {
public:
    GdsParser(const std::string &path, GdsImporter::Options options,
                std::vector<std::string> &warnings, std::vector<std::string> &errors)
        : m_path(path), m_options(std::move(options)), m_warnings(warnings), m_errors(errors) {}

    Database parse()
    {
        std::ifstream in(m_path, std::ios::binary);
        if (!in) {
            m_errors.push_back("Cannot open GDS file: " + m_path);
            return Database{};
        }

        in.seekg(0, std::ios::end);
        const auto fileSize = in.tellg();
        in.seekg(0, std::ios::beg);
        if (fileSize < 4) {
            m_errors.push_back("GDS file too small: " + m_path);
            return Database{};
        }

        std::vector<std::uint8_t> data(static_cast<std::size_t>(fileSize));
        in.read(reinterpret_cast<char *>(data.data()), fileSize);
        if (!in) {
            m_errors.push_back("Failed to read GDS file: " + m_path);
            return Database{};
        }

        Database db;
        db.setGenerator("ROOM GdsImporter");
        db.lib() = Lib(m_options.libName);

        bool sawEndLib = false;
        std::size_t offset = 0;
        Cell *currentCell = nullptr;
        ElementDraft draft;
        std::optional<std::int16_t> pendingPropAttr;
        double dbuPerMicron = m_options.defaultDbuPerMicron;
        bool sawNamedCell = false;
        bool inContextCell = false;
        bool contextHook = false;
        std::string contextTarget;
        std::int16_t contextAttr = 0;
        std::vector<std::string> contextStrings;
        std::map<std::size_t, std::vector<std::string>> contextParts;
        std::unordered_map<std::string, std::vector<std::string>> contextByCell;

        auto finishContextHook = [&]() {
            if (!contextHook) {
                return;
            }
            for (auto &part : contextParts) {
                if (part.first >= contextStrings.size()) {
                    continue;
                }
                std::string &joined = contextStrings[part.first];
                joined.clear();
                for (const std::string &piece : part.second) {
                    joined += piece;
                }
            }
            contextByCell[contextTarget] = contextStrings;
            contextHook = false;
            contextTarget.clear();
            contextStrings.clear();
            contextParts.clear();
        };

        auto appendContextString = [&](const std::string &value) {
            if (!contextHook) {
                return;
            }
            if (!value.empty() && value[0] == '#') {
                const std::size_t comma = value.find(',');
                const std::size_t colon = value.find(':');
                if (comma != std::string::npos && colon != std::string::npos && comma < colon) {
                    try {
                        const std::size_t index = static_cast<std::size_t>(std::stoul(value.substr(1, comma - 1)));
                        const std::size_t part = static_cast<std::size_t>(std::stoul(value.substr(comma + 1, colon - comma - 1)));
                        if (contextStrings.size() <= index) {
                            contextStrings.resize(index + 1);
                        }
                        std::vector<std::string> &pieces = contextParts[index];
                        if (pieces.size() <= part) {
                            pieces.resize(part + 1);
                        }
                        pieces[part] = value.substr(colon + 1);
                        return;
                    } catch (...) {
                    }
                }
            }
            const std::size_t index = contextAttr < 0 ? 0 : static_cast<std::size_t>(contextAttr);
            if (contextStrings.size() <= index) {
                contextStrings.resize(index + 1);
            }
            contextStrings[index] = value;
        };

        auto propertyTarget = [&]() -> std::vector<Property> * {
            if (draft.type != ElementDraft::Type::None) {
                return &draft.properties;
            }
            if (currentCell != nullptr) {
                return &currentCell->properties();
            }
            return nullptr;
        };

        auto appendPropValue = [&](std::uint16_t recType, const std::uint8_t *payload, int payloadLen) {
            if (!pendingPropAttr) {
                m_warnings.push_back("PROPVALUE without preceding PROPATTR");
                return;
            }
            std::vector<Property> *target = propertyTarget();
            if (!target) {
                m_warnings.push_back("PROPVALUE outside cell or element");
                pendingPropAttr.reset();
                return;
            }
            const std::string encoded = encodePropValue(recType, payload, payloadLen);
            if (encoded.empty()) {
                m_warnings.push_back("Unsupported or malformed PROPVALUE record");
            } else {
                target->push_back(gds_prop::make(*pendingPropAttr, encoded));
            }
            pendingPropAttr.reset();
        };

        auto ensureViewLayer = [&](CellContent &content,
                                   std::uint16_t layer,
                                   std::uint16_t dataType,
                                   LayerPurpose purpose) -> std::uint32_t {
            LayerKey key{layer, dataType};
            auto it = m_layerMap.find(key);
            if (it == m_layerMap.end()) {
                LayerSpec spec;
                spec.layerNum = layer;
                spec.dataType = dataType;
                std::ostringstream oss;
                oss << "L" << layer << "/D" << dataType;
                spec.name = oss.str();
                spec.purpose = purpose;
                const std::uint32_t libId = static_cast<std::uint32_t>(m_globalLayers.size());
                m_globalLayers.push_back(spec);
                m_layerMap[key] = libId;
            } else {
                mergeLayerPurpose(m_globalLayers[it->second], purpose);
            }

            LayerSpec viewSpec = m_globalLayers[m_layerMap[key]];
            viewSpec.purpose = purpose;
            return findOrAddViewLayer(content, viewSpec, m_globalLayers);
        };

        auto flushDraft = [&]() {
            if (!currentCell || draft.type == ElementDraft::Type::None) {
                draft = ElementDraft{};
                return;
            }
            CellContent &content = currentCell->getOrCreateContent(ViewType::Layout, dbuPerMicron);
            Block &block = content.block();

            switch (draft.type) {
            case ElementDraft::Type::Boundary:
            case ElementDraft::Type::Box: {
                if (draft.points.size() >= 3) {
                    const std::uint32_t layerId =
                        ensureViewLayer(content, draft.layer, draft.dataType, LayerPurpose::Boundary);
                    Box rectBox;
                    if (asAxisAlignedRect(draft.points, rectBox)) {
                        Shape::RectData rect;
                        rect.layerId = layerId;
                        rect.box = rectBox;
                        Shape shape(rect);
                        applyProperties(shape.properties(), draft.properties);
                        block.shapes().push_back(std::move(shape));
                    } else {
                        Shape::PolygonData poly;
                        poly.layerId = layerId;
                        poly.points = draft.points;
                        if (!poly.points.empty() && poly.points.front().x == poly.points.back().x &&
                            poly.points.front().y == poly.points.back().y) {
                            poly.points.pop_back();
                        }
                        Shape shape(poly);
                        applyProperties(shape.properties(), draft.properties);
                        block.shapes().push_back(std::move(shape));
                    }
                }
                break;
            }
            case ElementDraft::Type::Path: {
                if (!draft.points.empty()) {
                    Shape::PathData path;
                    path.layerId = ensureViewLayer(content, draft.layer, draft.dataType, LayerPurpose::Wire);
                    path.points = draft.points;
                    path.width = draft.width;
                    std::uint16_t type = draft.pathType;
                    if (type != 0 && type != 1 && type != 2 && type != 4) {
                        type = 0;
                    }
                    path.bgnExt = draft.hasBgnExt ? draft.bgnExt
                                                  : ((type == 1 || type == 2) ? draft.signedWidth / 2 : 0);
                    path.endExt = draft.hasEndExt ? draft.endExt
                                                  : ((type == 1 || type == 2) ? draft.signedWidth / 2 : 0);
                    path.round = type == 1;
                    Shape shape(path);
                    applyProperties(shape.properties(), draft.properties);
                    block.shapes().push_back(std::move(shape));
                }
                break;
            }
            case ElementDraft::Type::Text: {
                Shape::TextData text;
                text.layerId = ensureViewLayer(content, draft.layer, draft.dataType, LayerPurpose::Label);
                text.text = draft.text;
                applyGdsTextSize(text, draft.width, draft.hasWidth, draft.mag, draft.hasMag, dbuPerMicron);
                if (!draft.points.empty()) {
                    text.position = draft.points.front();
                }
                text.orient = orientFromStransAndAngle(draft.strans, draft.angle);
                if (draft.hasPresentation) {
                    applyGdsTextPresentation(text, draft.presentation);
                }
                Shape shape(text);
                applyProperties(shape.properties(), draft.properties);
                block.shapes().push_back(std::move(shape));
                break;
            }
            case ElementDraft::Type::Sref:
            case ElementDraft::Type::Aref: {
                draft.transform.orient = orientFromStransAndAngle(draft.strans, draft.angle);
                draft.transform.mag = draft.mag;
                Instance inst(draft.sname, draft.transform);
                if (draft.type == ElementDraft::Type::Aref) {
                    const std::uint32_t columns = draft.columns == 0 ? 1 : draft.columns;
                    const std::uint32_t rows = draft.rows == 0 ? 1 : draft.rows;
                    const std::int64_t originX = draft.points.empty() ? 0 : draft.points.front().x;
                    const std::int64_t originY = draft.points.empty() ? 0 : draft.points.front().y;
                    const std::int64_t colDx = (draft.points.size() >= 2 && columns > 0)
                                                  ? (draft.points[1].x - originX) / static_cast<std::int64_t>(columns)
                                                  : 0;
                    const std::int64_t colDy = (draft.points.size() >= 2 && columns > 0)
                                                  ? (draft.points[1].y - originY) / static_cast<std::int64_t>(columns)
                                                  : 0;
                    const std::int64_t rowDx = (draft.points.size() >= 3 && rows > 0)
                                                  ? (draft.points[2].x - originX) / static_cast<std::int64_t>(rows)
                                                  : 0;
                    const std::int64_t rowDy = (draft.points.size() >= 3 && rows > 0)
                                                  ? (draft.points[2].y - originY) / static_cast<std::int64_t>(rows)
                                                  : 0;
                    if (columns > 1 || rows > 1) {
                        inst.setArray(columns, rows, colDx, rowDy, colDy, rowDx);
                    }
                }
                applyProperties(inst.properties(), draft.properties);
                block.instances().push_back(std::move(inst));
                break;
            }
            default:
                break;
            }
            draft = ElementDraft{};
            pendingPropAttr.reset();
        };

        while (offset + 4 <= data.size()) {
            const std::uint16_t recLen = be16(data.data() + offset);
            const std::uint16_t recType = be16(data.data() + offset + 2);
            if (recLen < 4 || offset + recLen > data.size()) {
                if (sawEndLib) {
                    break;
                }
                m_errors.push_back("Malformed GDS record at offset " + std::to_string(offset));
                break;
            }
            const std::uint8_t *payload = data.data() + offset + 4;
            const int payloadLen = static_cast<int>(recLen) - 4;

            switch (recType) {
            case GDS_UNITS:
                if (payloadLen >= 16) {
                    // GDSII UNITS: [0] size of one dbu in user units, [1] size of one dbu in meters.
                    const double metersPerDbu = readGdsReal(payload + 8);
                    if (metersPerDbu > 0.0) {
                        dbuPerMicron = 1e-6 / metersPerDbu;
                    }
                }
                break;
            case GDS_STRNAME: {
                flushDraft();
                const std::string name = decodeGdsString(payload, payloadLen);
                // KLayout writes library/PCell metadata as the first cell. Keep the strings,
                // but do not turn that dummy cell into layout.
                if (!sawNamedCell && name == gds_prop::kKLayoutContextCell) {
                    inContextCell = true;
                    currentCell = nullptr;
                } else {
                    inContextCell = false;
                    Cell &cell = db.lib().getOrCreateCell(name);
                    currentCell = &cell;
                }
                sawNamedCell = true;
                break;
            }
            case GDS_ENDSTR:
                flushDraft();
                finishContextHook();
                inContextCell = false;
                currentCell = nullptr;
                break;
            case GDS_BOUNDARY:
                flushDraft();
                if (inContextCell) {
                    finishContextHook();
                    contextHook = true;
                    contextTarget.clear();
                    break;
                }
                draft.type = ElementDraft::Type::Boundary;
                break;
            case GDS_PATH:
                flushDraft();
                draft.type = ElementDraft::Type::Path;
                break;
            case GDS_TEXT:
                flushDraft();
                draft.type = ElementDraft::Type::Text;
                break;
            case GDS_BOX:
                flushDraft();
                draft.type = ElementDraft::Type::Box;
                break;
            case GDS_SREF:
                flushDraft();
                if (inContextCell) {
                    finishContextHook();
                    contextHook = true;
                    contextTarget.clear();
                    break;
                }
                draft.type = ElementDraft::Type::Sref;
                break;
            case GDS_AREF:
                flushDraft();
                draft.type = ElementDraft::Type::Aref;
                break;
            case GDS_LAYER:
                if (payloadLen >= 2) {
                    draft.layer = be16(payload);
                }
                break;
            case GDS_DATATYPE:
            case GDS_TEXTTYPE:
            case GDS_BOXTYPE:
                if (payloadLen >= 2) {
                    draft.dataType = be16(payload);
                }
                break;
            case GDS_PRESENTATION:
                if (payloadLen >= 2) {
                    draft.presentation = be16(payload);
                    draft.hasPresentation = true;
                }
                break;
            case GDS_WIDTH:
                if (payloadLen >= 4) {
                    draft.signedWidth = be32(payload);
                    draft.width = static_cast<std::uint32_t>(draft.signedWidth);
                    draft.hasWidth = true;
                } else if (payloadLen >= 2) {
                    draft.signedWidth = static_cast<std::int32_t>(be16(payload));
                    draft.width = static_cast<std::uint32_t>(draft.signedWidth);
                    draft.hasWidth = true;
                }
                break;
            case GDS_PATHTYPE:
                if (payloadLen >= 2) {
                    draft.pathType = be16(payload);
                }
                break;
            case GDS_BGNEXTN:
                if (payloadLen >= 4) {
                    draft.bgnExt = be32(payload);
                    draft.hasBgnExt = true;
                }
                break;
            case GDS_ENDEXTN:
                if (payloadLen >= 4) {
                    draft.endExt = be32(payload);
                    draft.hasEndExt = true;
                }
                break;
            case GDS_SNAME:
                if (inContextCell) {
                    contextTarget = decodeGdsString(payload, payloadLen);
                    break;
                }
                draft.sname = decodeGdsString(payload, payloadLen);
                break;
            case GDS_COLROW:
                if (payloadLen >= 4) {
                    draft.columns = be16(payload);
                    draft.rows = be16(payload + 2);
                }
                break;
            case GDS_STRING:
                draft.text = decodeGdsString(payload, payloadLen);
                break;
            case GDS_STRANS:
                if (payloadLen >= 2) {
                    draft.strans = be16(payload);
                }
                break;
            case GDS_MAG:
                if (payloadLen >= 8) {
                    draft.mag = readGdsReal(payload);
                    draft.hasMag = true;
                }
                break;
            case GDS_ANGLE:
                if (payloadLen >= 8) {
                    draft.angle = readGdsReal(payload);
                }
                break;
            case GDS_PROPATTR:
                if (payloadLen >= 2) {
                    if (inContextCell) {
                        contextAttr = be16s(payload);
                    } else {
                        pendingPropAttr = be16s(payload);
                    }
                }
                break;
            case GDS_PROPVALUE_I2:
            case GDS_PROPVALUE_I4:
            case GDS_PROPVALUE_REAL:
            case GDS_PROPVALUE_STRING:
                if (inContextCell) {
                    if (recType == GDS_PROPVALUE_STRING) {
                        appendContextString(decodeGdsString(payload, payloadLen));
                    }
                    break;
                }
                appendPropValue(recType, payload, payloadLen);
                break;
            case GDS_XY:
                draft.points.clear();
                for (int i = 0; i + 8 <= payloadLen; i += 8) {
                    draft.points.push_back({be32(payload + i), be32(payload + i + 4)});
                }
                if ((draft.type == ElementDraft::Type::Sref || draft.type == ElementDraft::Type::Aref) &&
                    !draft.points.empty()) {
                    draft.transform.x = draft.points.front().x;
                    draft.transform.y = draft.points.front().y;
                }
                break;
            case GDS_ENDEL:
                if (inContextCell) {
                    finishContextHook();
                    break;
                }
                flushDraft();
                break;
            case GDS_ENDLIB:
                sawEndLib = true;
                break;
            default:
                break;
            }

            offset += recLen;
        }

        if (!sawEndLib) {
            m_warnings.push_back("ENDLIB not found; file may be truncated");
        }
        for (auto &cell : db.lib().cells()) {
            if (CellContent *content = cell.findContent(ViewType::Layout)) {
                content->setDbuPerMicron(dbuPerMicron);
                content->block().recomputeBBox();
            }
        }

        db.lib().layers() = m_globalLayers;

        auto attachContext = [](std::vector<Property> &props, const std::vector<std::string> &strings) {
            for (const std::string &value : strings) {
                if (!value.empty()) {
                    props.push_back(Property{gds_prop::kKLayoutContextProp, value});
                }
            }
        };
        for (const auto &entry : contextByCell) {
            if (entry.first.empty()) {
                attachContext(db.lib().properties(), entry.second);
                continue;
            }
            if (Cell *cell = db.lib().findCell(entry.first)) {
                attachContext(cell->properties(), entry.second);
            }
        }

        return db;
    }

private:
    std::string m_path;
    GdsImporter::Options m_options;
    std::vector<std::string> &m_warnings;
    std::vector<std::string> &m_errors;
    std::vector<LayerSpec> m_globalLayers;
    std::unordered_map<LayerKey, std::uint32_t, LayerKeyHash> m_layerMap;
};

} // namespace

/*!****************************************************************************************
 * \brief Constructs a GdsImporter with default options.
 *****************************************************************************************/
GdsImporter::GdsImporter() : m_options{} {}

/*!****************************************************************************************
 * \brief Constructs a GdsImporter with custom import options.
 * \param options    Library name and default DBU per micron.
 *****************************************************************************************/
GdsImporter::GdsImporter(const Options &options) : m_options(options) {}

/*!****************************************************************************************
 * \brief Imports a GDSII file into a new Database.
 * \param gdsPath    Path to the input .gds file.
 * \return           Populated database, or partial result if errors() is non-empty.
 *****************************************************************************************/
Database GdsImporter::importFile(const std::string &gdsPath) const
{
    m_warnings.clear();
    m_errors.clear();
    GdsParser parser(gdsPath, m_options, m_warnings, m_errors);
    Database db = parser.parse();
    if (!m_errors.empty()) {
        return Database{};
    }
    db.lib().recomputeAllBBoxes();
    return db;
}

bool GdsImporter::hasAnnotatedTexts(const std::string &gdsPath)
{
    std::ifstream in(gdsPath, std::ios::binary);
    if (!in) {
        return false;
    }
    bool inText = false;
    bool annotated = false;
    while (in) {
        std::uint8_t hdr[4];
        in.read(reinterpret_cast<char *>(hdr), 4);
        if (in.gcount() != 4) {
            break;
        }
        const std::uint16_t recLen = static_cast<std::uint16_t>((hdr[0] << 8) | hdr[1]);
        const std::uint16_t recType = static_cast<std::uint16_t>((hdr[2] << 8) | hdr[3]);
        if (recLen < 4) {
            break;
        }
        const int payloadLen = static_cast<int>(recLen) - 4;
        if (payloadLen > 0) {
            in.seekg(payloadLen, std::ios::cur);
            if (!in) {
                break;
            }
        }
        if (recType == 0x0C00) { // TEXT
            inText = true;
            annotated = false;
        } else if (inText && (recType == 0x1701 || recType == 0x0F03 || recType == 0x1A01
                              || recType == 0x1B05 || recType == 0x1C05)) {
            annotated = true;
        } else if (recType == 0x1100) { // ENDEL
            if (inText && annotated) {
                return true;
            }
            inText = false;
            annotated = false;
        }
    }
    return false;
}

} // namespace room
