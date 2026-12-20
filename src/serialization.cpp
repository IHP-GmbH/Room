/*!****************************************************************************************
 * \file serialization.cpp
 * \brief Cap'n Proto serialization between Database and schema::Database messages.
 *
 * Writes and reads cells, view payloads (compact or verbose), layers, properties, and
 * LibIndex. View topology decoding auto-selects compact vs block encoding on load.
 *****************************************************************************************/

#include "serialization.h"

#include "source_info.h"
#include "file_summary.h"

#include "compact_codec.h"
#include "object_ids.h"
#include "varint_codec.h"
#include "layer_utils.h"
#include "lib_index.h"
#include "mapped_file.h"
#include "room_file_io.h"

#include <capnp/message.h>
#include <capnp/serialize.h>
#include <kj/io.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <memory>
#include <queue>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <database.capnp.h>
#include <design.capnp.h>
#include <dm.capnp.h>
#include <common.capnp.h>
#include <views.capnp.h>
#include <index.capnp.h>

namespace room {
namespace {

schema::Orient toSchemaOrient(Orient o)
{
    switch (o) {
    case Orient::R0: return schema::Orient::R0;
    case Orient::R90: return schema::Orient::R90;
    case Orient::R180: return schema::Orient::R180;
    case Orient::R270: return schema::Orient::R270;
    case Orient::MY: return schema::Orient::MY;
    case Orient::MX: return schema::Orient::MX;
    case Orient::MX90: return schema::Orient::MX90;
    case Orient::MY90: return schema::Orient::MY90;
    }
    return schema::Orient::R0;
}

Orient fromSchemaOrient(schema::Orient o)
{
    switch (o) {
    case schema::Orient::R0: return Orient::R0;
    case schema::Orient::R90: return Orient::R90;
    case schema::Orient::R180: return Orient::R180;
    case schema::Orient::R270: return Orient::R270;
    case schema::Orient::MY: return Orient::MY;
    case schema::Orient::MX: return Orient::MX;
    case schema::Orient::MX90: return Orient::MX90;
    case schema::Orient::MY90: return Orient::MY90;
    }
    return Orient::R0;
}

schema::ViewType toSchemaViewType(ViewType v)
{
    switch (v) {
    case ViewType::Layout: return schema::ViewType::LAYOUT;
    case ViewType::Schematic: return schema::ViewType::SCHEMATIC;
    case ViewType::Symbol: return schema::ViewType::SYMBOL;
    case ViewType::Abstract: return schema::ViewType::ABSTRACT;
    case ViewType::EmModel: return schema::ViewType::EM_MODEL;
    }
    return schema::ViewType::LAYOUT;
}

ViewType fromSchemaViewType(schema::ViewType v)
{
    switch (v) {
    case schema::ViewType::LAYOUT: return ViewType::Layout;
    case schema::ViewType::SCHEMATIC: return ViewType::Schematic;
    case schema::ViewType::SYMBOL: return ViewType::Symbol;
    case schema::ViewType::ABSTRACT: return ViewType::Abstract;
    case schema::ViewType::EM_MODEL: return ViewType::EmModel;
    }
    return ViewType::Layout;
}

schema::LayerPurpose toSchemaPurpose(LayerPurpose p)
{
    switch (p) {
    case LayerPurpose::Drawing: return schema::LayerPurpose::DRAWING;
    case LayerPurpose::Pin: return schema::LayerPurpose::PIN;
    case LayerPurpose::Label: return schema::LayerPurpose::LABEL;
    case LayerPurpose::Boundary: return schema::LayerPurpose::BOUNDARY;
    case LayerPurpose::Blockage: return schema::LayerPurpose::BLOCKAGE;
    case LayerPurpose::Wire: return schema::LayerPurpose::WIRE;
    case LayerPurpose::Fill: return schema::LayerPurpose::FILL;
    case LayerPurpose::Other: return schema::LayerPurpose::OTHER;
    }
    return schema::LayerPurpose::DRAWING;
}

LayerPurpose fromSchemaPurpose(schema::LayerPurpose p)
{
    switch (p) {
    case schema::LayerPurpose::DRAWING: return LayerPurpose::Drawing;
    case schema::LayerPurpose::PIN: return LayerPurpose::Pin;
    case schema::LayerPurpose::LABEL: return LayerPurpose::Label;
    case schema::LayerPurpose::BOUNDARY: return LayerPurpose::Boundary;
    case schema::LayerPurpose::BLOCKAGE: return LayerPurpose::Blockage;
    case schema::LayerPurpose::WIRE: return LayerPurpose::Wire;
    case schema::LayerPurpose::FILL: return LayerPurpose::Fill;
    case schema::LayerPurpose::OTHER: return LayerPurpose::Other;
    }
    return LayerPurpose::Drawing;
}

schema::Net::SigType toSchemaSigType(SigType s)
{
    switch (s) {
    case SigType::Signal: return schema::Net::SigType::SIGNAL;
    case SigType::Power: return schema::Net::SigType::POWER;
    case SigType::Ground: return schema::Net::SigType::GROUND;
    case SigType::Clock: return schema::Net::SigType::CLOCK;
    }
    return schema::Net::SigType::SIGNAL;
}

SigType fromSchemaSigType(schema::Net::SigType s)
{
    switch (s) {
    case schema::Net::SigType::SIGNAL: return SigType::Signal;
    case schema::Net::SigType::POWER: return SigType::Power;
    case schema::Net::SigType::GROUND: return SigType::Ground;
    case schema::Net::SigType::CLOCK: return SigType::Clock;
    }
    return SigType::Signal;
}

void writePoint(schema::Point::Builder b, const Point &p)
{
    b.setX(p.x);
    b.setY(p.y);
}

Point readPoint(schema::Point::Reader r)
{
    return Point{r.getX(), r.getY()};
}

void writeBox(schema::Box::Builder b, const Box &box)
{
    if (box.empty()) {
        b.setLlx(1);
        b.setLly(1);
        b.setUrx(0);
        b.setUry(0);
        return;
    }
    b.setLlx(box.llx);
    b.setLly(box.lly);
    b.setUrx(box.urx);
    b.setUry(box.ury);
}

Box readBox(schema::Box::Reader r)
{
    const std::int64_t llx = r.getLlx();
    const std::int64_t lly = r.getLly();
    const std::int64_t urx = r.getUrx();
    const std::int64_t ury = r.getUry();
    if (llx > urx || lly > ury) {
        return Box{};
    }
    return Box{llx, lly, urx, ury};
}

void writeTransform(schema::Transform::Builder b, const Transform &t)
{
    b.setX(t.x);
    b.setY(t.y);
    b.setOrient(toSchemaOrient(t.orient));
    b.setMag(t.mag);
}

Transform readTransform(schema::Transform::Reader r)
{
    Transform t;
    t.x = r.getX();
    t.y = r.getY();
    t.orient = fromSchemaOrient(r.getOrient());
    t.mag = r.getMag();
    return t;
}

void writeProperties(capnp::List<schema::Property>::Builder listBuilder,
                     const std::vector<Property> &props)
{
    for (std::size_t i = 0; i < props.size(); ++i) {
        listBuilder[i].setName(props[i].name);
        listBuilder[i].setValue(props[i].value);
    }
}

std::vector<Property> readProperties(capnp::List<schema::Property>::Reader listReader)
{
    std::vector<Property> out;
    out.reserve(listReader.size());
    for (const auto item : listReader) {
        out.push_back({item.getName().cStr(), item.getValue().cStr()});
    }
    return out;
}

} // namespace

void writeLayerSpec(schema::LayerSpec::Builder b, const LayerSpec &layer)
{
    b.setLayerNum(layer.layerNum);
    b.setDataType(layer.dataType);
    b.setName(layer.name);
    b.setPurpose(toSchemaPurpose(layer.purpose));
}

namespace {

LayerSpec readLayerSpec(schema::LayerSpec::Reader r)
{
    LayerSpec layer;
    layer.layerNum = r.getLayerNum();
    layer.dataType = r.getDataType();
    layer.name = r.getName().cStr();
    layer.purpose = fromSchemaPurpose(r.getPurpose());
    return layer;
}

} // namespace

void writeShape(schema::Shape::Builder b, const Shape &shape)
{
    b.setId(shape.id());
    switch (shape.type()) {
    case Shape::Type::Rect: {
        const auto &r = *shape.rect();
        auto rb = b.initRect();
        writeBox(rb.initBox(), r.box);
        rb.setLayerId(r.layerId);
        break;
    }
    case Shape::Type::Polygon: {
        const auto &p = *shape.polygon();
        auto pb = b.initPolygon();
        auto pts = pb.initPoints(p.points.size());
        for (std::size_t i = 0; i < p.points.size(); ++i) {
            writePoint(pts[i], p.points[i]);
        }
        pb.setLayerId(p.layerId);
        break;
    }
    case Shape::Type::Path: {
        const auto &p = *shape.path();
        auto pb = b.initPath();
        auto pts = pb.initPoints(p.points.size());
        for (std::size_t i = 0; i < p.points.size(); ++i) {
            writePoint(pts[i], p.points[i]);
        }
        pb.setWidth(p.width);
        pb.setLayerId(p.layerId);
        pb.setBgnExt(p.bgnExt);
        pb.setEndExt(p.endExt);
        pb.setRound(p.round);
        if (p.round) {
            pb.setCap(schema::PathGeom::PathCap::ROUND);
        } else if (p.bgnExt != 0 || p.endExt != 0) {
            pb.setCap(schema::PathGeom::PathCap::SQUARE);
        } else {
            pb.setCap(schema::PathGeom::PathCap::FLUSH);
        }
        break;
    }
    case Shape::Type::Text: {
        const auto &t = *shape.text();
        auto tb = b.initText();
        writePoint(tb.initPosition(), t.position);
        tb.setText(t.text);
        tb.setLayerId(t.layerId);
        tb.setHeight(t.height);
        tb.setOrient(toSchemaOrient(t.orient));
        tb.setMag(t.mag);
        tb.setHalign(t.halign);
        tb.setValign(t.valign);
        tb.setFont(t.font);
        break;
    }
    case Shape::Type::Arc: {
        const auto &a = *shape.arc();
        auto ab = b.initArc();
        ab.setCenterX(static_cast<double>(a.center.x) / 1000.0);
        ab.setCenterY(static_cast<double>(a.center.y) / 1000.0);
        ab.setRadius(a.radius);
        ab.setStartAngle(a.startAngle);
        ab.setEndAngle(a.endAngle);
        ab.setWidth(a.width);
        ab.setLayerId(a.layerId);
        break;
    }
    }
    writeProperties(b.initProperties(shape.properties().size()), shape.properties());
}

void writeInstance(schema::Instance::Builder ib, const Instance &inst)
{
    ib.setCellName(inst.cellName());
    writeTransform(ib.initTransform(), inst.transform());
    if (inst.columns() > 1 || inst.rows() > 1) {
        ib.setColumns(inst.columns());
        ib.setRows(inst.rows());
        ib.setStepX(inst.stepX());
        ib.setStepY(inst.stepY());
    }
    writeProperties(ib.initProperties(inst.properties().size()), inst.properties());
    ib.setId(inst.id());
}

void writeNet(schema::Net::Builder nb, const Net &net)
{
    nb.setId(net.id());
    nb.setName(net.name());
    nb.setSigType(toSchemaSigType(net.sigType()));
    auto terms = nb.initTerms(net.terms().size());
    for (std::size_t j = 0; j < net.terms().size(); ++j) {
        terms[j].setName(net.terms()[j].name());
        terms[j].setLayerId(net.terms()[j].layerId());
        writePoint(terms[j].initPosition(), net.terms()[j].position());
    }
}

namespace {

Shape readShape(schema::Shape::Reader r)
{
    Shape shape(Shape::RectData{});
    switch (r.which()) {
    case schema::Shape::RECT: {
        const auto rr = r.getRect();
        Shape::RectData data;
        data.box = readBox(rr.getBox());
        data.layerId = rr.getLayerId();
        shape = Shape(data);
        break;
    }
    case schema::Shape::POLYGON: {
        const auto pr = r.getPolygon();
        Shape::PolygonData data;
        const auto points = pr.getPoints();
        data.points.reserve(points.size());
        for (const auto pt : points) {
            data.points.push_back(readPoint(pt));
        }
        data.layerId = pr.getLayerId();
        shape = Shape(data);
        break;
    }
    case schema::Shape::PATH: {
        const auto pr = r.getPath();
        Shape::PathData data;
        const auto points = pr.getPoints();
        data.points.reserve(points.size());
        for (const auto pt : points) {
            data.points.push_back(readPoint(pt));
        }
        data.width = pr.getWidth();
        data.layerId = pr.getLayerId();
        data.bgnExt = pr.getBgnExt();
        data.endExt = pr.getEndExt();
        data.round = pr.getRound();
        shape = Shape(data);
        break;
    }
    case schema::Shape::TEXT: {
        const auto tr = r.getText();
        Shape::TextData data;
        data.position = readPoint(tr.getPosition());
        data.text = tr.getText().cStr();
        data.layerId = tr.getLayerId();
        data.height = tr.getHeight();
        data.orient = fromSchemaOrient(tr.getOrient());
        data.mag = tr.getMag();
        data.halign = tr.getHalign();
        data.valign = tr.getValign();
        data.font = tr.getFont();
        shape = Shape(data);
        break;
    }
    case schema::Shape::ARC: {
        const auto ar = r.getArc();
        Shape::ArcData data;
        data.center = Point{static_cast<std::int64_t>(std::llround(ar.getCenterX() * 1000.0)),
                            static_cast<std::int64_t>(std::llround(ar.getCenterY() * 1000.0))};
        data.radius = ar.getRadius();
        data.startAngle = ar.getStartAngle();
        data.endAngle = ar.getEndAngle();
        data.width = ar.getWidth();
        data.layerId = ar.getLayerId();
        shape = Shape(data);
        break;
    }
    default:
        break;
    }
    shape.properties() = readProperties(r.getProperties());
    return shape;
}

void writeBlock(schema::Block::Builder b, const Block &block)
{
    validateObjectIds(block);
    auto shapes = b.initShapes(block.shapes().size());
    for (std::size_t i = 0; i < block.shapes().size(); ++i) {
        writeShape(shapes[i], block.shapes()[i]);
    }
    auto insts = b.initInstances(block.instances().size());
    for (std::size_t i = 0; i < block.instances().size(); ++i) {
        writeInstance(insts[i], block.instances()[i]);
    }
    auto nets = b.initNets(block.nets().size());
    for (std::size_t i = 0; i < block.nets().size(); ++i) {
        writeNet(nets[i], block.nets()[i]);
    }
    writeBox(b.initBbox(), block.bbox());
    b.setHighestId(block.highestId());
}

Block readBlock(schema::Block::Reader r)
{
    Block block;
    const auto shapes = r.getShapes();
    const auto instances = r.getInstances();
    const auto nets = r.getNets();
    block.shapes().reserve(shapes.size());
    block.instances().reserve(instances.size());
    block.nets().reserve(nets.size());

    for (const auto shape : shapes) {
        block.shapes().push_back(readShape(shape));
        block.shapes().back().setId(shape.getId());
    }
    for (const auto inst : instances) {
        Instance instance(inst.getCellName().cStr(), readTransform(inst.getTransform()));
        if (inst.getColumns() > 1 || inst.getRows() > 1) {
            instance.setArray(inst.getColumns(), inst.getRows(), inst.getStepX(), inst.getStepY());
        }
        instance.properties() = readProperties(inst.getProperties());
        instance.setId(inst.getId());
        block.instances().push_back(std::move(instance));
    }
    for (const auto net : nets) {
        Net n(net.getName().cStr(), fromSchemaSigType(net.getSigType()));
        n.setId(net.getId());
        const auto terms = net.getTerms();
        n.terms().reserve(terms.size());
        for (const auto term : terms) {
            n.terms().emplace_back(term.getName().cStr(), term.getLayerId(), readPoint(term.getPosition()));
        }
        block.nets().push_back(std::move(n));
    }
    block.setHighestId(r.getHighestId());
    validateObjectIds(block);
    return block;
}

template <typename ViewBuilder>
void writeViewLayers(ViewBuilder viewBuilder, const std::vector<LayerSpec> &layers)
{
    auto layerList = viewBuilder.initLayers(layers.size());
    for (std::size_t i = 0; i < layers.size(); ++i) {
        writeLayerSpec(layerList[i], layers[i]);
    }
}

template <typename ViewReader>
std::vector<LayerSpec> readViewLayers(ViewReader viewReader)
{
    const auto layerReader = viewReader.getLayers();
    std::vector<LayerSpec> layers;
    layers.reserve(layerReader.size());
    for (const auto layer : layerReader) {
        layers.push_back(readLayerSpec(layer));
    }
    return layers;
}

void writePCellInfo(schema::PCellInfo::Builder builder, const PCellInfo &pCell)
{
    builder.setMasterName(pCell.masterName());
    writeProperties(builder.initParameters(pCell.parameters().size()), pCell.parameters());
}

PCellInfo readPCellInfo(schema::PCellInfo::Reader reader)
{
    PCellInfo pCell;
    pCell.setMasterName(reader.getMasterName().cStr());
    pCell.parameters() = readProperties(reader.getParameters());
    return pCell;
}

void writeBlockShell(schema::Block::Builder b, const Block &block)
{
    b.initShapes(0);
    b.initInstances(0);
    b.initNets(0);
    writeBox(b.initBbox(), block.bbox());
    b.setHighestId(block.highestId());
}

template <typename ViewBuilder>
void writeViewTopology(ViewBuilder viewBuilder,
                       const std::vector<LayerSpec> &layers,
                       const Block &block,
                       bool compactGeometry,
                       bool detectRepetition)
{
    writeViewLayers(viewBuilder, layers);
    if (compactGeometry) {
        writeBlockShell(viewBuilder.initBlock(), block);
        writeCompactBlock(viewBuilder.initCompact(), block, detectRepetition);
    } else {
        writeBlock(viewBuilder.initBlock(), block);
    }
}

bool blockHasTopology(schema::Block::Reader block)
{
    return block.getShapes().size() > 0 || block.getInstances().size() > 0 || block.getNets().size() > 0;
}

template <typename ViewReader>
Block readViewTopology(ViewReader viewReader)
{
    const auto blockReader = viewReader.getBlock();
    const auto compactReader = viewReader.getCompact();
    if (blockHasTopology(blockReader)) {
        return readBlock(blockReader);
    }
    if (compactBlockHasGeometry(compactReader)) {
        return readCompactBlock(compactReader, blockReader.getHighestId());
    }
    return readBlock(blockReader);
}

void writeEmModelPayload(schema::EmModelViewData::Builder b, const EmModelViewData &data)
{
    b.setDefaultVariant(data.defaultVariant);
    b.setSnpPath(data.snpPath);
    auto ports = b.initPorts(data.ports.size());
    for (std::size_t i = 0; i < data.ports.size(); ++i) {
        ports[i].setName(data.ports[i].name);
        ports[i].setIndex(data.ports[i].index);
    }
    b.setTool(data.tool);
    b.setEmstudioPath(data.emstudioPath);
    b.setZ0(data.z0);
    {
        auto topology = b.initTopology();
        topology.setLayoutPath(data.topology.layoutPath);
        topology.setLayoutHash(data.topology.layoutHash);
        topology.setTopCell(data.topology.topCell);
    }
    {
        auto setup = b.initSetup();
        setup.setVariant(data.setup.variant);
        setup.setModelPath(data.setup.modelPath);
        setup.setModelHash(data.setup.modelHash);
        setup.setSubstratePath(data.setup.substratePath);
        setup.setSubstrateHash(data.setup.substrateHash);
        setup.setTool(data.setup.tool);
    }
    b.setSnpHash(data.snpHash);
    b.setPublishedAt(data.publishedAt);
}

EmModelViewData readEmModelPayload(schema::EmModelViewData::Reader r)
{
    EmModelViewData data;
    data.defaultVariant = r.getDefaultVariant().cStr();
    data.snpPath = r.getSnpPath().cStr();
    const auto ports = r.getPorts();
    data.ports.reserve(ports.size());
    for (const auto port : ports) {
        EmPort entry;
        entry.name = port.getName().cStr();
        entry.index = port.getIndex();
        data.ports.push_back(std::move(entry));
    }
    data.tool = r.getTool().cStr();
    data.emstudioPath = r.getEmstudioPath().cStr();
    data.z0 = r.getZ0();
    {
        const auto topology = r.getTopology();
        data.topology.layoutPath = topology.getLayoutPath().cStr();
        data.topology.layoutHash = topology.getLayoutHash().cStr();
        data.topology.topCell = topology.getTopCell().cStr();
    }
    {
        const auto setup = r.getSetup();
        data.setup.variant = setup.getVariant().cStr();
        data.setup.modelPath = setup.getModelPath().cStr();
        data.setup.modelHash = setup.getModelHash().cStr();
        data.setup.substratePath = setup.getSubstratePath().cStr();
        data.setup.substrateHash = setup.getSubstrateHash().cStr();
        data.setup.tool = setup.getTool().cStr();
    }
    data.snpHash = r.getSnpHash().cStr();
    data.publishedAt = r.getPublishedAt().cStr();
    return data;
}

void writeViewPayload(schema::ViewPayload::Builder payload,
                      ViewType viewType,
                      const std::vector<LayerSpec> &layers,
                      const Block &block,
                      bool compactGeometry,
                      bool detectRepetition)
{
    switch (viewType) {
    case ViewType::Layout: {
        auto layout = payload.initLayout();
        writeViewTopology(layout, layers, block, compactGeometry, detectRepetition);
        break;
    }
    case ViewType::Schematic: {
        auto schematic = payload.initSchematic();
        writeViewTopology(schematic, layers, block, compactGeometry, detectRepetition);
        break;
    }
    case ViewType::Symbol: {
        auto symbol = payload.initSymbol();
        writeViewTopology(symbol, layers, block, compactGeometry, detectRepetition);
        break;
    }
    case ViewType::Abstract: {
        auto abstract = payload.initAbstract();
        writeViewTopology(abstract, layers, block, compactGeometry, detectRepetition);
        break;
    }
    case ViewType::EmModel:
        // EmModel uses writeEmModelPayload via writeCellContent.
        break;
    }
}

Block readBlockFromPayload(schema::ViewPayload::Reader payload)
{
    switch (payload.which()) {
    case schema::ViewPayload::LAYOUT:
        return readViewTopology(payload.getLayout());
    case schema::ViewPayload::SCHEMATIC:
        return readViewTopology(payload.getSchematic());
    case schema::ViewPayload::SYMBOL:
        return readViewTopology(payload.getSymbol());
    case schema::ViewPayload::ABSTRACT:
        return readViewTopology(payload.getAbstract());
    case schema::ViewPayload::OPAQUE:
    case schema::ViewPayload::EM_MODEL:
    default:
        return Block{};
    }
}

void writeCellContent(schema::CellContent::Builder b,
                      const CellContent &content,
                      const std::vector<LayerSpec> &libLayers,
                      const SaveOptions &options)
{
    b.setViewType(toSchemaViewType(content.viewType()));
    b.setDbuPerMicron(content.dbuPerMicron());
    b.setDbuPerEditorUnit(content.dbuPerEditorUnit());
    std::vector<Property> properties = content.properties();
    appendSourceInfoProperties(content.sourceInfo(), properties);
    writeProperties(b.initProperties(properties.size()), properties);
    if (content.hasOpaquePayload()) {
        auto opaque = b.initPayload().initOpaque();
        opaque.setMimeType(content.opaqueMimeType());
        opaque.setData(kj::arrayPtr(content.opaqueData().data(), content.opaqueData().size()));
        return;
    }
    if (content.hasEmModelPayload() || content.viewType() == ViewType::EmModel) {
        writeEmModelPayload(b.initPayload().initEmModel(), content.emModel());
        return;
    }
    const std::vector<LayerSpec> viewLayers = layersForSerialization(content, libLayers);
    writeViewPayload(b.initPayload(), content.viewType(), viewLayers, content.block(),
                     options.compactGeometry, options.detectRepetition);
}

CellContent readCellContent(schema::CellContent::Reader r)
{
    CellContent content(fromSchemaViewType(r.getViewType()), r.getDbuPerMicron());
    content.setDbuPerEditorUnit(r.getDbuPerEditorUnit());
    content.properties() = readProperties(r.getProperties());
    content.sourceInfo() = extractSourceInfo(content.properties());

    const auto payload = r.getPayload();
    switch (payload.which()) {
    case schema::ViewPayload::LAYOUT: {
        const auto layout = payload.getLayout();
        content.layers() = readViewLayers(layout);
        content.block() = readViewTopology(layout);
        break;
    }
    case schema::ViewPayload::SCHEMATIC: {
        const auto schematic = payload.getSchematic();
        content.layers() = readViewLayers(schematic);
        content.block() = readViewTopology(schematic);
        break;
    }
    case schema::ViewPayload::SYMBOL: {
        const auto symbol = payload.getSymbol();
        content.layers() = readViewLayers(symbol);
        content.block() = readViewTopology(symbol);
        break;
    }
    case schema::ViewPayload::ABSTRACT: {
        const auto abstract = payload.getAbstract();
        content.layers() = readViewLayers(abstract);
        content.block() = readViewTopology(abstract);
        break;
    }
    case schema::ViewPayload::OPAQUE: {
        const auto opaque = payload.getOpaque();
        const auto data = opaque.getData();
        content.setOpaquePayload(opaque.getMimeType().cStr(),
                                 std::vector<std::uint8_t>(data.begin(), data.end()));
        break;
    }
    case schema::ViewPayload::EM_MODEL: {
        content.setEmModel(readEmModelPayload(payload.getEmModel()));
        break;
    }
    default:
        content.block() = readBlockFromPayload(payload);
        break;
    }

    return content;
}

void readLibLayers(Lib &lib, schema::Lib::Reader libReader)
{
    const auto libLayers = libReader.getLayers();
    lib.layers().reserve(libLayers.size());
    for (const auto layer : libLayers) {
        lib.layers().push_back(readLayerSpec(layer));
    }
}

void writeLibIndex(schema::LibIndex::Builder builder, const Lib &lib, const LibIndex &index)
{
    builder.setPlacementCount(index.placementCount);

    auto topCells = builder.initTopCells(index.topCells.size());
    for (std::size_t i = 0; i < index.topCells.size(); ++i) {
        topCells.set(i, index.topCells[i]);
    }

    auto entries = builder.initEntries(lib.cells().size());
    for (std::size_t ci = 0; ci < lib.cells().size(); ++ci) {
        const std::string &name = lib.cells()[ci].name();
        auto entry = entries[ci];
        entry.setName(name);

        const auto bboxIt = index.cellBboxes.find(name);
        writeBox(entry.initBbox(), bboxIt != index.cellBboxes.end() ? bboxIt->second : Box{});

        const auto refsIt = index.childRefs.find(name);
        static const std::vector<std::string> kEmptyChildRefs;
        const std::vector<std::string> &refs =
            refsIt != index.childRefs.end() ? refsIt->second : kEmptyChildRefs;
        auto childRefs = entry.initChildRefs(refs.size());
        for (std::size_t i = 0; i < refs.size(); ++i) {
            childRefs.set(i, refs[i]);
        }

        const auto refCountIt = index.referenceCount.find(name);
        entry.setRefCount(static_cast<std::uint32_t>(
            refCountIt != index.referenceCount.end() ? refCountIt->second : 0));
    }
}

LibIndex readLibIndex(schema::LibIndex::Reader reader)
{
    LibIndex index;
    index.placementCount = static_cast<std::size_t>(reader.getPlacementCount());

    const auto topCells = reader.getTopCells();
    index.topCells.reserve(topCells.size());
    for (const auto name : topCells) {
        index.topCells.emplace_back(name.cStr());
    }

    const auto entries = reader.getEntries();
    for (const auto entry : entries) {
        const std::string name = entry.getName().cStr();
        index.cellBboxes.emplace(name, readBox(entry.getBbox()));
        index.referenceCount.emplace(name, entry.getRefCount());

        std::vector<std::string> refs;
        const auto childRefs = entry.getChildRefs();
        refs.reserve(childRefs.size());
        for (const auto ref : childRefs) {
            refs.emplace_back(ref.cStr());
        }
        index.childRefs.emplace(name, std::move(refs));
    }

    return index;
}

} // namespace

/*!****************************************************************************************
 * \brief Serializes a Database to the Cap'n Proto root message.
 * \param root     Database builder to populate.
 * \param db       Source in-memory database.
 * \param options  Compact vs verbose geometry per view.
 *****************************************************************************************/
void writeDatabase(schema::Database::Builder root, const Database &db, SaveOptions options)
{
    root.setVersion(db.version());
    root.setGenerator(db.generator());
    root.setTechnology(db.technology());
    writeFileSummary(root.initSummary(), db.fileSummary());

    auto libBuilder = root.initLib();
    libBuilder.setName(db.lib().name());
    writeProperties(libBuilder.initProperties(db.lib().properties().size()), db.lib().properties());

    auto layers = libBuilder.initLayers(db.lib().layers().size());
    for (std::size_t i = 0; i < db.lib().layers().size(); ++i) {
        writeLayerSpec(layers[i], db.lib().layers()[i]);
    }

    auto cells = libBuilder.initCells(db.lib().cells().size());
    for (std::size_t ci = 0; ci < db.lib().cells().size(); ++ci) {
        const auto &cell = db.lib().cells()[ci];
        auto cellBuilder = cells[ci];
        cellBuilder.setName(cell.name());
        writeProperties(cellBuilder.initProperties(cell.properties().size()), cell.properties());

        auto aliases = cellBuilder.initAliases(cell.aliases().size());
        for (std::size_t ai = 0; ai < cell.aliases().size(); ++ai) {
            aliases.set(ai, cell.aliases()[ai]);
        }
        writePCellInfo(cellBuilder.initPCell(), cell.pCell());

        auto contents = cellBuilder.initContents(cell.contents().size());
        for (std::size_t i = 0; i < cell.contents().size(); ++i) {
            writeCellContent(contents[i], cell.contents()[i], db.lib().layers(), options);
        }
    }

    if (db.lib().hasIndex()) {
        writeLibIndex(libBuilder.initIndex(), db.lib(), db.lib().index());
    } else {
        writeLibIndex(libBuilder.initIndex(), db.lib(), LibIndex::build(db.lib()));
    }
}

/*!****************************************************************************************
 * \brief Deserializes a Database from the Cap'n Proto root message.
 * \param root     Database reader from a loaded .room file.
 * \return         Reconstructed in-memory database with index refreshed if absent.
 *****************************************************************************************/
Database readDatabase(schema::Database::Reader root)
{
    Database db;
    db.setVersion(root.getVersion().cStr());
    db.setGenerator(root.getGenerator().cStr());
    db.setTechnology(root.getTechnology().cStr());
    if (root.hasSummary()) {
        db.setFileSummary(readFileSummary(root.getSummary()));
        db.setFileView(db.fileSummary().view);
    }

    const auto libReader = root.getLib();
    db.lib() = Lib(libReader.getName().cStr());
    db.lib().properties() = readProperties(libReader.getProperties());
    readLibLayers(db.lib(), libReader);

    const auto cellsReader = libReader.getCells();
    db.lib().cells().reserve(cellsReader.size());
    for (const auto cellReader : cellsReader) {
        Cell cell(cellReader.getName().cStr());
        cell.properties() = readProperties(cellReader.getProperties());
        const auto aliasesReader = cellReader.getAliases();
        cell.aliases().reserve(aliasesReader.size());
        for (const auto alias : aliasesReader) {
            cell.aliases().emplace_back(alias.cStr());
        }
        cell.pCell() = readPCellInfo(cellReader.getPCell());
        const auto contentsReader = cellReader.getContents();
        cell.contents().reserve(contentsReader.size());
        for (const auto contentReader : contentsReader) {
            cell.contents().push_back(readCellContent(contentReader));
        }
        db.lib().cells().push_back(std::move(cell));
    }

    db.lib().recomputeAllBBoxes();
    const auto indexReader = libReader.getIndex();
    if (indexReader.getEntries().size() > 0) {
        db.lib().setIndex(readLibIndex(indexReader));
    }

    const ViewType indexView = db.fileView();
    db.lib().refreshIndex(indexView);

    if (!root.hasSummary()) {
        ViewType detected = ViewType::Layout;
        for (const Cell &cell : db.lib().cells()) {
            for (const CellContent &content : cell.contents()) {
                detected = content.viewType();
            }
        }
        db.setFileSummary(FileSummary::fromLib(db.lib(), detected));
    }

    return db;
}

VisitedInstance readVisitedInstance(schema::Instance::Reader inst)
{
    VisitedInstance visited;
    visited.cellName = inst.getCellName().cStr();
    visited.transform = readTransform(inst.getTransform());
    visited.columns = inst.getColumns();
    visited.rows = inst.getRows();
    visited.stepX = inst.getStepX();
    visited.stepY = inst.getStepY();
    visited.colY = inst.getColY();
    visited.rowX = inst.getRowX();
    const auto packedX = inst.getOffsetXPacked();
    const auto packedY = inst.getOffsetYPacked();
    std::vector<std::int64_t> xs;
    std::vector<std::int64_t> ys;
    if (packedX.size() > 0) {
        xs = decodeDeltaPacked(reinterpret_cast<const std::uint8_t *>(packedX.begin()), packedX.size());
    } else {
        const auto list = inst.getOffsetX();
        xs.reserve(list.size());
        for (const auto value : list) {
            xs.push_back(value);
        }
    }
    if (packedY.size() > 0) {
        ys = decodeDeltaPacked(reinterpret_cast<const std::uint8_t *>(packedY.begin()), packedY.size());
    } else {
        const auto list = inst.getOffsetY();
        ys.reserve(list.size());
        for (const auto value : list) {
            ys.push_back(value);
        }
    }
    if (xs.size() > 1 && xs.size() == ys.size()) {
        visited.offsets.reserve(xs.size());
        for (std::size_t i = 0; i < xs.size(); ++i) {
            visited.offsets.push_back(Point{xs[i], ys[i]});
        }
    }
    visited.properties = readProperties(inst.getProperties());
    return visited;
}

namespace {

double handlerSeconds = 0;

template <typename Fn>
void timeHandler(Fn &&fn)
{
    const auto started = std::chrono::steady_clock::now();
    fn();
    handlerSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
}

void reportReadTiming(double disk_s, double inflate_s, double walk_s)
{
    // Opt-in only — avoid spamming Door/KLayout logs on every layout open.
    const char *path = std::getenv("ROOM_TIMING_LOG");
    if (path == nullptr || *path == '\0') {
        return;
    }
    const double decode_s = walk_s - handlerSeconds;
    char line[192];
    std::snprintf(line, sizeof(line),
                  "ROOM_READ_TIMING disk_s %.3f inflate_s %.3f decode_s %.3f insert_s %.3f\n",
                  disk_s, inflate_s, decode_s, handlerSeconds);
    std::FILE *out = std::fopen(path, "a");
    if (out == nullptr) {
        return;
    }
    std::fputs(line, out);
    std::fclose(out);
}

} // namespace

template <typename ViewReader>
void emitViewTopology(const std::string &cellName, ViewReader view, const LayoutVisitHandlers &handlers)
{
    const auto block = view.getBlock();
    if (blockHasTopology(block)) {
        for (const auto shape : block.getShapes()) {
            Shape decoded = readShape(shape);
            if (handlers.onShape) {
                timeHandler([&] { handlers.onShape(cellName, std::move(decoded)); });
            }
        }
        if (handlers.onInstance) {
            for (const auto inst : block.getInstances()) {
                VisitedInstance decoded = readVisitedInstance(inst);
                timeHandler([&] { handlers.onInstance(cellName, std::move(decoded)); });
            }
        }
        return;
    }

    const auto compact = view.getCompact();
    if (!compactBlockHasGeometry(compact)) {
        return;
    }
    CompactRepeatHooks hooks;
    const bool keepRepeats = static_cast<bool>(handlers.onRectCoords) ||
                             static_cast<bool>(handlers.onRectArray) || static_cast<bool>(handlers.onRectGroup) ||
                             static_cast<bool>(handlers.onPolygonRepeat) || static_cast<bool>(handlers.onPathRepeat);
    if (handlers.onRectCoords) {
        hooks.rectCoords = [&](const CompactRectCoordsRef &coords) {
            timeHandler([&] { handlers.onRectCoords(cellName, coords); });
        };
    }
    if (handlers.onRectArray) {
        hooks.rectArray = [&](const CompactRectArrayRef &array) {
            timeHandler([&] { handlers.onRectArray(cellName, array); });
        };
    }
    if (handlers.onRectGroup) {
        hooks.rectGroup = [&](const CompactRectGroupRef &group) {
            timeHandler([&] { handlers.onRectGroup(cellName, group); });
        };
    }
    if (handlers.onPolygonRepeat) {
        hooks.polygonRepeat = [&](const CompactPolygonRepeatRef &repeat) {
            timeHandler([&] { handlers.onPolygonRepeat(cellName, repeat); });
        };
    }
    if (handlers.onPathRepeat) {
        hooks.pathRepeat = [&](const CompactPathRepeatRef &repeat) {
            timeHandler([&] { handlers.onPathRepeat(cellName, repeat); });
        };
    }
    if (handlers.onShape || keepRepeats) {
        visitCompactShapes(compact, [&](Shape shape) {
            if (handlers.onShape) {
                timeHandler([&] { handlers.onShape(cellName, std::move(shape)); });
            }
        }, keepRepeats ? &hooks : nullptr);
    }
    if (handlers.onInstance) {
        for (const auto inst : compact.getInstances()) {
            VisitedInstance decoded = readVisitedInstance(inst);
            timeHandler([&] { handlers.onInstance(cellName, std::move(decoded)); });
        }
    }
}

void visitOneCell(schema::Cell::Reader cell, const LayoutVisitHandlers &handlers, bool headersOnly)
{
    const std::string name = cell.getName().cStr();
    for (const auto content : cell.getContents()) {
        if (content.getPayload().which() != schema::ViewPayload::LAYOUT &&
            content.getViewType() != schema::ViewType::LAYOUT) {
            continue;
        }
        if (content.getPayload().which() != schema::ViewPayload::LAYOUT) {
            continue;
        }
        const auto layout = content.getPayload().getLayout();
        if (headersOnly) {
            if (!handlers.onCell) {
                return;
            }
            VisitedCell visited;
            visited.name = name;
            visited.dbuPerMicron = content.getDbuPerMicron();
            visited.layers = readViewLayers(layout);
            visited.cellProperties = readProperties(cell.getProperties());
            visited.contentProperties = readProperties(content.getProperties());
            timeHandler([&] { handlers.onCell(visited); });
            return;
        }
        emitViewTopology(name, layout, handlers);
        return;
    }
}

void visitLayoutFile(const std::string &path, const LayoutVisitHandlers &handlers)
{
    handlerSeconds = 0;
    const std::vector<std::uint8_t> buffer = readRoomFileBytes(path);
    const RoomFileReadTiming fileTiming = lastRoomFileReadTiming();
    const auto walkStarted = std::chrono::steady_clock::now();
    if (buffer.size() < sizeof(capnp::word) || buffer.size() % sizeof(capnp::word) != 0) {
        throw std::runtime_error("Not a ROOM file (bad size): " + path);
    }

    // FlatArray avoids an extra Cap'n Proto segment copy after ROOMZ inflate / raw read.
    capnp::ReaderOptions readerOptions;
    readerOptions.traversalLimitInWords =
        (buffer.size() / sizeof(capnp::word)) * 2 + (1024 * 1024);
    capnp::FlatArrayMessageReader reader(
        kj::arrayPtr(reinterpret_cast<const capnp::word *>(buffer.data()),
                     buffer.size() / sizeof(capnp::word)),
        readerOptions);
    const auto root = reader.getRoot<schema::Database>();
    const auto lib = root.getLib();
    if (handlers.onFile) {
        const std::string libName = lib.getName().cStr();
        const std::vector<Property> props = readProperties(lib.getProperties());
        timeHandler([&] { handlers.onFile(libName, props); });
    }

    const auto cells = lib.getCells();
    for (const auto cell : cells) {
        visitOneCell(cell, handlers, true);
    }
    for (const auto cell : cells) {
        visitOneCell(cell, handlers, false);
    }
    reportReadTiming(fileTiming.disk_s, fileTiming.inflate_s,
                     std::chrono::duration<double>(std::chrono::steady_clock::now() - walkStarted).count());
}

namespace {

/*! Breadth-first layout load over a memory-mapped .room file (shared by subtree/overview). */
Database loadLayoutBreadthFirst(const std::string &path,
                                const std::string &cellName,
                                int maxDepth,
                                std::size_t shapeBudget,
                                bool withIndex)
{
    // ROOMZ cannot be mapped; inflate once and share the bytes. Uncompressed
    // files are memory-mapped so an overview touches only the pages it reads.
    const RoomMessageSource held = openRoomMessageSource(path);
    if (held.bytes == nullptr || held.size < sizeof(capnp::word) || held.size % sizeof(capnp::word) != 0) {
        throw std::runtime_error("Not a ROOM file (bad size): " + path);
    }
    capnp::ReaderOptions readerOptions;
    readerOptions.traversalLimitInWords =
        (held.size / sizeof(capnp::word)) * 2 + (1024 * 1024);
    capnp::FlatArrayMessageReader reader(
        kj::arrayPtr(reinterpret_cast<const capnp::word *>(held.bytes),
                     held.size / sizeof(capnp::word)),
        readerOptions);
    const auto root = reader.getRoot<schema::Database>();
    const auto libReader = root.getLib();
    const auto cellsReader = libReader.getCells();

    std::unordered_map<std::string, std::uint32_t> nameToIndex;
    nameToIndex.reserve(static_cast<std::size_t>(cellsReader.size()));
    for (unsigned i = 0; i < cellsReader.size(); ++i) {
        nameToIndex.emplace(cellsReader[i].getName().cStr(), i);
    }

    std::string rootName = cellName;
    if (rootName.empty()) {
        if (root.hasSummary()) {
            rootName = root.getSummary().getPrimaryCell().cStr();
        }
        if (rootName.empty() && cellsReader.size() > 0) {
            rootName = cellsReader[0].getName().cStr();
        }
    }
    if (rootName.empty() || nameToIndex.find(rootName) == nameToIndex.end()) {
        throw std::runtime_error("Layout cell not found in ROOM file: " + rootName);
    }

    Database db;
    db.setVersion(root.getVersion().cStr());
    db.setGenerator(root.getGenerator().cStr());
    db.setTechnology(root.getTechnology().cStr());
    db.setFileView(ViewType::Layout);
    db.lib() = Lib(libReader.getName().cStr());
    readLibLayers(db.lib(), libReader);
    if (withIndex && libReader.hasIndex()) {
        db.lib().setIndex(readLibIndex(libReader.getIndex()));
    }

    std::unordered_set<std::string> queued;
    std::queue<std::pair<std::string, int>> pending;
    pending.push({rootName, 0});
    queued.insert(rootName);
    std::size_t decodedShapes = 0;

    while (!pending.empty()) {
        const auto [name, depth] = pending.front();
        pending.pop();
        // Root is always decoded; children only while the shape budget lasts.
        if (depth > 0 && decodedShapes >= shapeBudget) {
            break;
        }
        const auto it = nameToIndex.find(name);
        if (it == nameToIndex.end()) {
            continue;
        }

        const auto cellReader = cellsReader[it->second];
        Cell cell(name);
        cell.properties() = readProperties(cellReader.getProperties());
        for (const auto contentReader : cellReader.getContents()) {
            if (contentReader.getPayload().which() != schema::ViewPayload::LAYOUT) {
                continue;
            }
            CellContent content = readCellContent(contentReader);
            decodedShapes += content.block().shapes().size();
            if (depth < maxDepth) {
                for (const Instance &inst : content.block().instances()) {
                    if (queued.insert(inst.cellName()).second) {
                        pending.push({inst.cellName(), depth + 1});
                    }
                }
            }
            cell.contents().push_back(std::move(content));
            break;
        }
        db.lib().cells().push_back(std::move(cell));
    }

    db.setFileSummary(FileSummary::fromLib(db.lib(), ViewType::Layout));
    return db;
}

} // namespace

Database loadLayoutCellSubtree(const std::string &path,
                               const std::string &cellName,
                               int maxDepth)
{
    return loadLayoutBreadthFirst(path, cellName, maxDepth,
                                  std::numeric_limits<std::size_t>::max(), false);
}

Database loadLayoutOverview(const std::string &path,
                            const std::string &cellName,
                            const LayoutOverviewOptions &options)
{
    return loadLayoutBreadthFirst(path, cellName, options.maxDepth, options.shapeBudget, true);
}

} // namespace room
