/*!****************************************************************************************
 * \file gds_exporter.cpp
 * \brief GDSII writer: exports layout views from a ROOM Database.
 *****************************************************************************************/

#include "gds_exporter.h"

#include "cell.h"
#include "gds_property_codec.h"
#include "layer_utils.h"
#include "text_geom.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <optional>
#include <string>
#include <vector>

namespace room {
namespace {

constexpr std::uint16_t GDS_HEADER   = 0x0002;
constexpr std::uint16_t GDS_BGNLIB   = 0x0102;
constexpr std::uint16_t GDS_LIBNAME  = 0x0206;
constexpr std::uint16_t GDS_UNITS    = 0x0305;
constexpr std::uint16_t GDS_ENDLIB   = 0x0400;
constexpr std::uint16_t GDS_BGNSTR   = 0x0502;
constexpr std::uint16_t GDS_STRNAME  = 0x0606;
constexpr std::uint16_t GDS_ENDSTR   = 0x0700;
constexpr std::uint16_t GDS_BOUNDARY = 0x0800;
constexpr std::uint16_t GDS_PATH     = 0x0900;
constexpr std::uint16_t GDS_SREF     = 0x0A00;
constexpr std::uint16_t GDS_AREF     = 0x0B00;
constexpr std::uint16_t GDS_TEXT     = 0x0C00;
constexpr std::uint16_t GDS_COLROW   = 0x1302;
constexpr std::uint16_t GDS_TEXTTYPE = 0x1602;
constexpr std::uint16_t GDS_PRESENTATION = 0x1701;
constexpr std::uint16_t GDS_LAYER    = 0x0D02;
constexpr std::uint16_t GDS_DATATYPE = 0x0E02;
constexpr std::uint16_t GDS_WIDTH    = 0x0F03;
constexpr std::uint16_t GDS_XY       = 0x1003;
constexpr std::uint16_t GDS_ENDEL    = 0x1100;
constexpr std::uint16_t GDS_SNAME    = 0x1206;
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

void writeRec(FILE *f, std::uint16_t recType, const void *data, int dataLen)
{
    const std::uint16_t len = static_cast<std::uint16_t>(4 + dataLen);
    const std::uint8_t hdr[4] = {
        static_cast<std::uint8_t>(len >> 8),
        static_cast<std::uint8_t>(len & 0xFF),
        static_cast<std::uint8_t>(recType >> 8),
        static_cast<std::uint8_t>(recType & 0xFF),
    };
    std::fwrite(hdr, 1, 4, f);
    if (dataLen > 0) {
        std::fwrite(data, 1, static_cast<std::size_t>(dataLen), f);
    }
}

void writeEmptyRec(FILE *f, std::uint16_t recType)
{
    writeRec(f, recType, nullptr, 0);
}

void writeInt16(FILE *f, std::uint16_t recType, std::int16_t value)
{
    const std::uint8_t data[2] = {
        static_cast<std::uint8_t>((value >> 8) & 0xFF),
        static_cast<std::uint8_t>(value & 0xFF),
    };
    writeRec(f, recType, data, 2);
}

void writeInt32(FILE *f, std::uint16_t recType, std::int32_t value)
{
    const std::uint8_t data[4] = {
        static_cast<std::uint8_t>((value >> 24) & 0xFF),
        static_cast<std::uint8_t>((value >> 16) & 0xFF),
        static_cast<std::uint8_t>((value >> 8) & 0xFF),
        static_cast<std::uint8_t>(value & 0xFF),
    };
    writeRec(f, recType, data, 4);
}

void encodeGdsReal(double value, std::uint8_t out[8])
{
    if (value == 0.0) {
        std::memset(out, 0, 8);
        return;
    }

    const bool negative = value < 0.0;
    double mant = negative ? -value : value;
    int exp = 0;
    while (mant >= 1.0 && exp < 63) {
        mant /= 16.0;
        ++exp;
    }
    while (mant > 0.0 && mant < 0.0625 && exp > -64) {
        mant *= 16.0;
        --exp;
    }

    out[0] = static_cast<std::uint8_t>((negative ? 0x80 : 0x00) | (exp + 64));
    for (int i = 1; i < 8; ++i) {
        mant *= 256.0;
        out[i] = static_cast<std::uint8_t>(mant);
        mant -= out[i];
    }
}

void writeGdsReal(FILE *f, std::uint16_t recType, double value)
{
    std::uint8_t data[8];
    encodeGdsReal(value, data);
    writeRec(f, recType, data, 8);
}

void writeString(FILE *f, std::uint16_t recType, const std::string &s)
{
    std::string padded = s;
    if (padded.size() % 2 == 1) {
        padded.push_back('\0');
    }
    writeRec(f, recType, padded.data(), static_cast<int>(padded.size()));
}

std::vector<std::uint8_t> hexDecode(const std::string &hex)
{
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'A' && c <= 'F') {
            return c - 'A' + 10;
        }
        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }
        return -1;
    };

    if (hex.size() % 2 != 0) {
        return {};
    }
    std::vector<std::uint8_t> out(hex.size() / 2);
    for (std::size_t i = 0; i < out.size(); ++i) {
        const int hi = nibble(hex[i * 2]);
        const int lo = nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return {};
        }
        out[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return out;
}

void writeGdsProperty(FILE *f, const Property &prop)
{
    const std::optional<std::int16_t> attr = gds_prop::attrOf(prop);
    if (!attr) {
        return;
    }

    const std::string &value = prop.value;
    if (value.compare(0, 3, "i2:") == 0) {
        writeInt16(f, GDS_PROPATTR, *attr);
        writeInt16(f, GDS_PROPVALUE_I2, static_cast<std::int16_t>(std::stoi(value.substr(3))));
        return;
    }
    if (value.compare(0, 3, "i4:") == 0) {
        writeInt16(f, GDS_PROPATTR, *attr);
        writeInt32(f, GDS_PROPVALUE_I4, std::stoi(value.substr(3)));
        return;
    }
    if (value.compare(0, 5, "rhex:") == 0) {
        const std::vector<std::uint8_t> bytes = hexDecode(value.substr(5));
        if (bytes.size() != 8) {
            return;
        }
        writeInt16(f, GDS_PROPATTR, *attr);
        writeRec(f, GDS_PROPVALUE_REAL, bytes.data(), 8);
        return;
    }
    if (value.compare(0, 2, "s:") == 0) {
        writeInt16(f, GDS_PROPATTR, *attr);
        writeString(f, GDS_PROPVALUE_STRING, value.substr(2));
    }
}

void writeGdsProperties(FILE *f, const std::vector<Property> &properties)
{
    for (const Property &prop : properties) {
        if (gds_prop::isGdsProperty(prop)) {
            writeGdsProperty(f, prop);
        }
    }
}

void writeTime(FILE *f, std::uint16_t recType)
{
    std::time_t now = std::time(nullptr);
    std::tm *t = std::localtime(&now);
    std::int16_t parts[12] = {
        static_cast<std::int16_t>(t->tm_year + 1900),
        static_cast<std::int16_t>(t->tm_mon + 1),
        static_cast<std::int16_t>(t->tm_mday),
        static_cast<std::int16_t>(t->tm_hour),
        static_cast<std::int16_t>(t->tm_min),
        static_cast<std::int16_t>(t->tm_sec),
        static_cast<std::int16_t>(t->tm_year + 1900),
        static_cast<std::int16_t>(t->tm_mon + 1),
        static_cast<std::int16_t>(t->tm_mday),
        static_cast<std::int16_t>(t->tm_hour),
        static_cast<std::int16_t>(t->tm_min),
        static_cast<std::int16_t>(t->tm_sec),
    };
    std::vector<std::uint8_t> data(24);
    for (int i = 0; i < 12; ++i) {
        data[i * 2] = static_cast<std::uint8_t>((parts[i] >> 8) & 0xFF);
        data[i * 2 + 1] = static_cast<std::uint8_t>(parts[i] & 0xFF);
    }
    writeRec(f, recType, data.data(), 24);
}

void writeXY(FILE *f, const std::vector<Point> &pts)
{
    std::vector<std::uint8_t> data(pts.size() * 8);
    for (std::size_t i = 0; i < pts.size(); ++i) {
        const std::int32_t x = static_cast<std::int32_t>(pts[i].x);
        const std::int32_t y = static_cast<std::int32_t>(pts[i].y);
        data[i * 8 + 0] = static_cast<std::uint8_t>((x >> 24) & 0xFF);
        data[i * 8 + 1] = static_cast<std::uint8_t>((x >> 16) & 0xFF);
        data[i * 8 + 2] = static_cast<std::uint8_t>((x >> 8) & 0xFF);
        data[i * 8 + 3] = static_cast<std::uint8_t>(x & 0xFF);
        data[i * 8 + 4] = static_cast<std::uint8_t>((y >> 24) & 0xFF);
        data[i * 8 + 5] = static_cast<std::uint8_t>((y >> 16) & 0xFF);
        data[i * 8 + 6] = static_cast<std::uint8_t>((y >> 8) & 0xFF);
        data[i * 8 + 7] = static_cast<std::uint8_t>(y & 0xFF);
    }
    writeRec(f, GDS_XY, data.data(), static_cast<int>(data.size()));
}

void writeUnits(FILE *f, double dbuPerMicron)
{
    if (dbuPerMicron <= 0.0) {
        dbuPerMicron = 1000.0;
    }
    const double dbuMeters = 1e-6 / dbuPerMicron;
    // User unit is 1 µm: first real is dbu in user units, second is dbu in meters.
    const double userUnitsPerDbu = 1.0 / dbuPerMicron;
    std::uint8_t data[16];
    encodeGdsReal(userUnitsPerDbu, data);
    encodeGdsReal(dbuMeters, data + 8);
    writeRec(f, GDS_UNITS, data, 16);
}

void orientToGdsStransAngle(Orient o, std::uint16_t &strans, double &angleDegrees)
{
    // GDS: STRANS bit15 = reflect about X; rotation is a separate ANGLE record.
    // ROOM Orient mirrors match KLayout/OASIS (Room #21): MY=m0, MY90=m45, MX=m90, MX90=m135.
    strans = 0;
    angleDegrees = 0.0;
    switch (o) {
    case Orient::R0:
        break;
    case Orient::R90:
        angleDegrees = 90.0;
        break;
    case Orient::R180:
        angleDegrees = 180.0;
        break;
    case Orient::R270:
        angleDegrees = 270.0;
        break;
    case Orient::MY:
        strans = 0x8000;
        break;
    case Orient::MY90:
        strans = 0x8000;
        angleDegrees = 90.0;
        break;
    case Orient::MX:
        strans = 0x8000;
        angleDegrees = 180.0;
        break;
    case Orient::MX90:
        strans = 0x8000;
        angleDegrees = 270.0;
        break;
    }
}

const LayerSpec *layerSpec(const std::vector<LayerSpec> &layers, std::uint32_t layerId)
{
    if (layerId >= layers.size()) {
        return nullptr;
    }
    return &layers[layerId];
}

void writeLayerDatatype(FILE *f, const std::vector<LayerSpec> &layers, std::uint32_t layerId)
{
    const LayerSpec *spec = layerSpec(layers, layerId);
    const std::uint16_t layer = spec ? spec->layerNum : 0;
    const std::uint16_t datatype = spec ? spec->dataType : 0;
    writeInt16(f, GDS_LAYER, static_cast<std::int16_t>(layer));
    writeInt16(f, GDS_DATATYPE, static_cast<std::int16_t>(datatype));
}

std::vector<Point> closedRing(const std::vector<Point> &points)
{
    std::vector<Point> ring = points;
    if (ring.size() >= 3) {
        if (ring.front().x != ring.back().x || ring.front().y != ring.back().y) {
            ring.push_back(ring.front());
        }
    }
    return ring;
}

void writeStransMagAngle(FILE *f, const Transform &t);

void writeShape(FILE *f, const std::vector<LayerSpec> &layers, const Shape &shape, double dbuPerMicron)
{
    switch (shape.type()) {
    case Shape::Type::Rect: {
        if (const Shape::RectData *rect = shape.rect()) {
            writeEmptyRec(f, GDS_BOUNDARY);
            writeLayerDatatype(f, layers, rect->layerId);
            const Box &b = rect->box;
            writeXY(f, {{b.llx, b.lly}, {b.urx, b.lly}, {b.urx, b.ury}, {b.llx, b.ury}, {b.llx, b.lly}});
            writeGdsProperties(f, shape.properties());
            writeEmptyRec(f, GDS_ENDEL);
        }
        break;
    }
    case Shape::Type::Polygon: {
        if (const Shape::PolygonData *poly = shape.polygon()) {
            writeEmptyRec(f, GDS_BOUNDARY);
            writeLayerDatatype(f, layers, poly->layerId);
            writeXY(f, closedRing(poly->points));
            writeGdsProperties(f, shape.properties());
            writeEmptyRec(f, GDS_ENDEL);
        }
        break;
    }
    case Shape::Type::Path: {
        if (const Shape::PathData *path = shape.path()) {
            if (path->points.empty()) {
                break;
            }
            writeEmptyRec(f, GDS_PATH);
            writeLayerDatatype(f, layers, path->layerId);
            const std::int32_t width = static_cast<std::int32_t>(path->width);
            const std::int32_t half = width / 2;
            std::uint16_t pathType = 0;
            bool writeExtensions = false;
            if (path->round) {
                pathType = 1;
                writeExtensions = path->bgnExt != half || path->endExt != half;
            } else if (path->bgnExt == half && path->endExt == half && half != 0) {
                pathType = 2;
            } else if (path->bgnExt != 0 || path->endExt != 0) {
                pathType = 4;
                writeExtensions = true;
            }
            if (pathType != 0) {
                writeInt16(f, GDS_PATHTYPE, static_cast<std::int16_t>(pathType));
            }
            if (path->width > 0) {
                writeInt32(f, GDS_WIDTH, width);
            }
            if (writeExtensions) {
                writeInt32(f, GDS_BGNEXTN, path->bgnExt);
                writeInt32(f, GDS_ENDEXTN, path->endExt);
            }
            writeXY(f, path->points);
            writeGdsProperties(f, shape.properties());
            writeEmptyRec(f, GDS_ENDEL);
        }
        break;
    }
    case Shape::Type::Text: {
        if (const Shape::TextData *text = shape.text()) {
            const LayerSpec *spec = layerSpec(layers, text->layerId);
            const std::uint16_t layer = spec ? spec->layerNum : 0;
            const std::uint16_t textType = spec ? spec->dataType : 0;
            writeEmptyRec(f, GDS_TEXT);
            writeInt16(f, GDS_LAYER, static_cast<std::int16_t>(layer));
            writeInt16(f, GDS_TEXTTYPE, static_cast<std::int16_t>(textType));
            const std::uint16_t presentation = gdsTextPresentation(*text);
            if (text->halign >= 0 || text->valign >= 0 || text->font >= 0) {
                writeInt16(f, GDS_PRESENTATION, static_cast<std::int16_t>(presentation));
            }
            if (text->height > 0) {
                writeInt32(f, GDS_WIDTH, static_cast<std::int32_t>(text->height));
            }
            std::uint16_t strans = 0;
            double angleDegrees = 0.0;
            orientToGdsStransAngle(text->orient, strans, angleDegrees);
            const bool writeMag = text->height > 0 || (text->mag != 0.0 && text->mag != 1.0);
            if (strans != 0 || angleDegrees != 0.0 || writeMag) {
                writeInt16(f, GDS_STRANS, static_cast<std::int16_t>(strans));
            }
            if (writeMag) {
                const double magUser = text->height > 0
                    ? textHeightToKlayoutMag(text->height, text->mag, dbuPerMicron)
                    : text->mag;
                writeGdsReal(f, GDS_MAG, magUser);
            }
            if (angleDegrees != 0.0) {
                writeGdsReal(f, GDS_ANGLE, angleDegrees);
            }
            writeXY(f, {text->position});
            writeString(f, GDS_STRING, text->text);
            writeGdsProperties(f, shape.properties());
            writeEmptyRec(f, GDS_ENDEL);
        }
        break;
    }
    }
}

void writeColRow(FILE *f, std::uint32_t columns, std::uint32_t rows)
{
    auto clamp16 = [](std::uint32_t v) -> std::int16_t {
        if (v > 32767) {
            return 32767;
        }
        return static_cast<std::int16_t>(v);
    };
    const std::int16_t cols = clamp16(columns == 0 ? 1 : columns);
    const std::int16_t rws = clamp16(rows == 0 ? 1 : rows);
    const std::uint8_t data[4] = {
        static_cast<std::uint8_t>((cols >> 8) & 0xFF),
        static_cast<std::uint8_t>(cols & 0xFF),
        static_cast<std::uint8_t>((rws >> 8) & 0xFF),
        static_cast<std::uint8_t>(rws & 0xFF),
    };
    writeRec(f, GDS_COLROW, data, 4);
}

void writeStransMagAngle(FILE *f, const Transform &t)
{
    std::uint16_t strans = 0;
    double angleDegrees = 0.0;
    orientToGdsStransAngle(t.orient, strans, angleDegrees);
    // Record order per GDSII: STRANS, MAG, ANGLE, then XY.
    if (strans != 0 || angleDegrees != 0.0 || t.mag != 1.0) {
        writeInt16(f, GDS_STRANS, static_cast<std::int16_t>(strans));
    }
    if (t.mag != 1.0) {
        writeGdsReal(f, GDS_MAG, t.mag);
    }
    if (angleDegrees != 0.0) {
        writeGdsReal(f, GDS_ANGLE, angleDegrees);
    }
}

void writeSrefAt(FILE *f, const Instance &inst, Point pos)
{
    writeEmptyRec(f, GDS_SREF);
    writeString(f, GDS_SNAME, inst.cellName());
    writeStransMagAngle(f, inst.transform());
    writeXY(f, {pos});
    writeGdsProperties(f, inst.properties());
    writeEmptyRec(f, GDS_ENDEL);
}

void writeInstance(FILE *f, const Instance &inst)
{
    const Transform &t = inst.transform();
    if (inst.columns() > 1 || inst.rows() > 1) {
        const std::uint32_t columns = inst.columns() == 0 ? 1 : inst.columns();
        const std::uint32_t rows = inst.rows() == 0 ? 1 : inst.rows();
        writeEmptyRec(f, GDS_AREF);
        writeString(f, GDS_SNAME, inst.cellName());
        writeStransMagAngle(f, t);
        writeColRow(f, columns, rows);
        // GDSII AREF XY: origin, origin + n*column, origin + m*row (one past last).
        const Point p0{t.x, t.y};
        const Point p1{t.x + static_cast<std::int64_t>(columns) * inst.stepX(),
                       t.y + static_cast<std::int64_t>(columns) * inst.colY()};
        const Point p2{t.x + static_cast<std::int64_t>(rows) * inst.rowX(),
                       t.y + static_cast<std::int64_t>(rows) * inst.stepY()};
        writeXY(f, {p0, p1, p2});
        writeGdsProperties(f, inst.properties());
        writeEmptyRec(f, GDS_ENDEL);
        return;
    }
    if (inst.offsets().size() > 1) {
        for (const Point &off : inst.offsets()) {
            writeSrefAt(f, inst, Point{t.x + off.x, t.y + off.y});
        }
        return;
    }
    writeSrefAt(f, inst, Point{t.x, t.y});
}

std::vector<std::string> contextStringsOf(const std::vector<Property> &props)
{
    std::vector<std::string> out;
    for (const Property &prop : props) {
        if (prop.name == gds_prop::kKLayoutContextProp && !prop.value.empty()) {
            out.push_back(prop.value);
        }
    }
    return out;
}

void writeContextString(FILE *f, std::size_t index, const std::string &value)
{
    constexpr std::size_t chunk = 32000;
    if (index > 32767 || value.size() > chunk) {
        const std::size_t chunks = (value.size() + chunk - 1) / chunk;
        for (std::size_t part = chunks; part > 0; --part) {
            const std::size_t i = part - 1;
            const std::size_t pos = i * chunk;
            std::string piece = "#" + std::to_string(index) + "," + std::to_string(i) + ":" +
                                value.substr(pos, std::min(chunk, value.size() - pos));
            writeInt16(f, GDS_PROPATTR, static_cast<std::int16_t>(index > 32767 ? 32767 : index));
            writeString(f, GDS_PROPVALUE_STRING, piece);
        }
        return;
    }
    writeInt16(f, GDS_PROPATTR, static_cast<std::int16_t>(index));
    writeString(f, GDS_PROPVALUE_STRING, value);
}

void writeContextHook(FILE *f, const std::string &cellName, const std::vector<std::string> &strings)
{
    if (cellName.empty()) {
        writeEmptyRec(f, GDS_BOUNDARY);
        writeInt16(f, GDS_LAYER, 0);
        writeInt16(f, GDS_DATATYPE, 0);
        const std::int32_t xy[10] = {};
        std::uint8_t raw[40];
        for (int i = 0; i < 10; ++i) {
            raw[i * 4 + 0] = static_cast<std::uint8_t>((xy[i] >> 24) & 0xFF);
            raw[i * 4 + 1] = static_cast<std::uint8_t>((xy[i] >> 16) & 0xFF);
            raw[i * 4 + 2] = static_cast<std::uint8_t>((xy[i] >> 8) & 0xFF);
            raw[i * 4 + 3] = static_cast<std::uint8_t>(xy[i] & 0xFF);
        }
        writeRec(f, GDS_XY, raw, 40);
    } else {
        writeEmptyRec(f, GDS_SREF);
        writeString(f, GDS_SNAME, cellName);
        const std::uint8_t xy[8] = {};
        writeRec(f, GDS_XY, xy, 8);
    }
    for (std::size_t i = strings.size(); i > 0; --i) {
        writeContextString(f, i - 1, strings[i - 1]);
    }
    writeEmptyRec(f, GDS_ENDEL);
}

void writeContextCell(FILE *f, const Database &db)
{
    const std::vector<std::string> libContext = contextStringsOf(db.lib().properties());
    bool any = !libContext.empty();
    for (const Cell &cell : db.lib().cells()) {
        if (!contextStringsOf(cell.properties()).empty()) {
            any = true;
            break;
        }
    }
    if (!any) {
        return;
    }

    writeTime(f, GDS_BGNSTR);
    writeString(f, GDS_STRNAME, gds_prop::kKLayoutContextCell);
    if (!libContext.empty()) {
        writeContextHook(f, {}, libContext);
    }
    for (const Cell &cell : db.lib().cells()) {
        if (cell.name() == gds_prop::kKLayoutContextCell) {
            continue;
        }
        const std::vector<std::string> strings = contextStringsOf(cell.properties());
        if (!strings.empty()) {
            writeContextHook(f, cell.name(), strings);
        }
    }
    writeEmptyRec(f, GDS_ENDSTR);
}

void writeCell(FILE *f, const std::vector<LayerSpec> &layers, const Cell &cell, double dbuPerMicron)
{
    const CellContent *content = cell.findContent(ViewType::Layout);
    if (!content) {
        return;
    }

    writeTime(f, GDS_BGNSTR);
    writeString(f, GDS_STRNAME, cell.name());
    writeGdsProperties(f, cell.properties());

    for (const Shape &shape : content->block().shapes()) {
        writeShape(f, layers, shape, dbuPerMicron);
    }
    for (const Instance &inst : content->block().instances()) {
        writeInstance(f, inst);
    }

    writeEmptyRec(f, GDS_ENDSTR);
}

} // namespace

/*!****************************************************************************************
 * \brief Exports all layout cells from a Database to a GDSII file.
 * \param db         Source database.
 * \param gdsPath    Output .gds path.
 *****************************************************************************************/
void GdsExporter::exportFile(const Database &db, const std::string &gdsPath) const
{
    m_warnings.clear();
    m_errors.clear();

    FILE *f = std::fopen(gdsPath.c_str(), "wb");
    if (!f) {
        m_errors.push_back("Cannot open GDS file for writing: " + gdsPath);
        return;
    }

    double dbuPerMicron = 1000.0;
    for (const Cell &cell : db.lib().cells()) {
        if (const CellContent *content = cell.findContent(ViewType::Layout)) {
            if (content->dbuPerMicron() > 0.0) {
                dbuPerMicron = content->dbuPerMicron();
                break;
            }
        }
    }

    writeInt16(f, GDS_HEADER, 600);
    writeTime(f, GDS_BGNLIB);
    writeString(f, GDS_LIBNAME, db.lib().name());
    writeUnits(f, dbuPerMicron);
    writeContextCell(f, db);

    for (const Cell &cell : db.lib().cells()) {
        if (cell.name() == gds_prop::kKLayoutContextCell) {
            continue;
        }
        const CellContent *content = cell.findContent(ViewType::Layout);
        if (!content) {
            continue;
        }
        writeCell(f, resolveViewLayers(*content, db.lib()), cell, dbuPerMicron);
    }

    writeEmptyRec(f, GDS_ENDLIB);
    std::fclose(f);
}

} // namespace room
