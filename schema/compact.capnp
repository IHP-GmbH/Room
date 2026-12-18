@0xb3c4d5e6f708192a;

using Cxx = import "/capnp/c++.capnp";
$Cxx.namespace("room::schema");

using Point     = import "common.capnp".Point;
using Box       = import "common.capnp".Box;
using Transform = import "common.capnp".Transform;
using Property  = import "common.capnp".Property;
using Instance  = import "design.capnp".Instance;
using Net       = import "design.capnp".Net;

# GDS AREF-like grid of identical rectangles.
struct CompactRectArray {
  originLlx @0 :Int64;
  originLly @1 :Int64;
  width     @2 :Int64;
  height    @3 :Int64;
  columns   @4 :UInt32;
  rows      @5 :UInt32;
  stepX     @6 :Int64;
  stepY     @7 :Int64;
  # Column vector is (stepX, colY). Row vector is (rowX, stepY).
  colY      @8 :Int64 = 0;
  rowX      @9 :Int64 = 0;
  # False: this array has no per-member entries in the layer property stream.
  memberProperties @10 :Bool = true;
}

# GDS SREF-like placements of identical rectangles (same width/height).
struct CompactRectGroup {
  width @0 :Int64;
  height @1 :Int64;
  llx   @2 :List(Int64);
  lly   @3 :List(Int64);
  memberProperties @4 :Bool = true;
  # Delta + zigzag/varint. Non-empty preferred over llx/lly.
  llxPacked @5 :Data;
  llyPacked @6 :Data;
}

# Identical polygon geometry placed at different origins (first vertex).
struct CompactPolygonRepeat {
  vertexCount @0 :UInt32;
  deltas      @1 :List(Int64);
  originX     @2 :List(Int64);
  originY     @3 :List(Int64);
  # When columns or rows is greater than 1, originX/originY hold the first placement
  # and the rest are column vector (stepX, colY) by row vector (rowX, stepY).
  columns     @4 :UInt32 = 0;
  rows        @5 :UInt32 = 0;
  stepX       @6 :Int64 = 0;
  stepY       @7 :Int64 = 0;
  colY        @8 :Int64 = 0;
  rowX        @9 :Int64 = 0;
  memberProperties @10 :Bool = true;
}

# Identical path geometry (width, ends, centerline) at different origins.
struct CompactPathRepeat {
  width       @0 :UInt32;
  vertexCount @1 :UInt32;
  deltas      @2 :List(Int64);
  originX     @3 :List(Int64);
  originY     @4 :List(Int64);
  bgnExt      @5 :Int32 = 0;
  endExt      @6 :Int32 = 0;
  round       @7 :Bool = false;
  columns     @8 :UInt32 = 0;
  rows        @9 :UInt32 = 0;
  stepX       @10 :Int64 = 0;
  stepY       @11 :Int64 = 0;
  colY        @12 :Int64 = 0;
  rowX        @13 :Int64 = 0;
  memberProperties @14 :Bool = true;
}

struct CompactLayerShapes {
  layerId @0 :UInt32;

  rectCoords @1 :List(Int64);

  polygonVertexCounts @2 :List(UInt32);
  polygonDeltas @3 :List(Int64);

  pathWidths @4 :List(UInt32);
  pathVertexCounts @5 :List(UInt32);
  pathDeltas @6 :List(Int64);

  textX @7 :List(Int64);
  textY @8 :List(Int64);
  textHeights @9 :List(UInt32);
  texts @10 :List(Text);

  shapePropertyCounts @11 :List(UInt32);
  shapeProperties @12 :List(Property);

  rectArrays @13 :List(CompactRectArray);
  rectGroups @14 :List(CompactRectGroup);
  polygonRepeats @15 :List(CompactPolygonRepeat);
  pathRepeats @16 :List(CompactPathRepeat);

  # Zigzag-varint packed Int64 streams (polygon/path). When non-empty, preferred over list @3/@6.
  polygonDeltasPacked @17 :Data;
  pathDeltasPacked @18 :Data;

  # Parallel to pathWidths. Empty means every path is flush (zero extension, square ends).
  pathBgnExt @19 :List(Int32);
  pathEndExt @20 :List(Int32);
  pathRound @21 :List(Bool);

  # Zigzag-varint packed rectCoords (llx,lly,urx,ury…). When non-empty, preferred over list @1.
  rectCoordsPacked @22 :Data;

  # Object ids (Block.Shape.id), one per shape in decode order, delta + zigzag/varint packed
  # like llxPacked (UInt64 ids taken as Int64 bits). Empty means every id is 0.
  # Decode order is part of the format: loose rects, rect arrays (each row by row, columns
  # within a row), rect groups, loose polygons, polygon repeats, loose paths (arcs included),
  # path repeats, texts; each kind in list order. Readers and writers must keep it.
  shapeIdsPacked @23 :Data;

  # Parallel to texts. Empty means every text is R0, mag 1, alignment/font unset.
  textOrients @24 :List(UInt8);
  textMags @25 :List(Float64);
  textHAlign @26 :List(Int8);
  textVAlign @27 :List(Int8);
  textFonts @28 :List(Int8);
}

struct CompactBlock {
  layerShapes @0 :List(CompactLayerShapes);
  instances @1 :List(Instance);
  nets @2 :List(Net);
  bbox @3 :Box;
}
