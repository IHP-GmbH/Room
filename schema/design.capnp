@0xc3d4e5f60718293a;

using Cxx = import "/capnp/c++.capnp";
$Cxx.namespace("room::schema");

using Point     = import "common.capnp".Point;
using Box       = import "common.capnp".Box;
using Transform = import "common.capnp".Transform;
using Orient    = import "common.capnp".Orient;
using Property  = import "common.capnp".Property;

struct RectGeom {
  box     @0 :Box;
  layerId @1 :UInt32;
}

struct PolygonGeom {
  points  @0 :List(Point);
  layerId @1 :UInt32;
}

struct PathGeom {
  points  @0 :List(Point);
  width   @1 :UInt32;
  layerId @2 :UInt32;
  cap     @3 :PathCap = round;
  enum PathCap { flush @0; round @1; square @2; }
  # Resolved GDS end style. These fields are the geometry; cap is kept for older readers.
  bgnExt  @4 :Int32 = 0;
  endExt  @5 :Int32 = 0;
  round   @6 :Bool = false;
}

struct TextGeom {
  position @0 :Point;
  text     @1 :Text;
  layerId  @2 :UInt32;
  height   @3 :UInt32;
  orient   @4 :Orient = r0;
  mag      @5 :Float64 = 1.0;
  # KLayout HAlign/VAlign/Font. -1 means unset (NoHAlign / NoVAlign / NoFont).
  halign   @6 :Int8 = -1;
  valign   @7 :Int8 = -1;
  font     @8 :Int8 = -1;
}

struct ArcGeom {
  centerX    @0 :Float64;
  centerY    @1 :Float64;
  radius     @2 :Float64;
  startAngle @3 :Float64;
  endAngle   @4 :Float64;
  width      @5 :UInt32;
  layerId    @6 :UInt32;
}

struct Shape {
  union {
    rect    @0 :RectGeom;
    polygon @1 :PolygonGeom;
    path    @2 :PathGeom;
    text    @3 :TextGeom;
    arc     @4 :ArcGeom;
  }
  properties @5 :List(Property);
  # Object id, unique per block across shapes, instances and nets. 0 = unassigned.
  id @6 :UInt64;
}

struct Instance {
  cellName   @0 :Text;
  transform  @1 :Transform;
  properties @2 :List(Property);
  # GDS AREF. 0 means a single placement (SREF).
  columns    @3 :UInt32 = 0;
  rows       @4 :UInt32 = 0;
  stepX      @5 :Int64 = 0;
  stepY      @6 :Int64 = 0;
  # Column vector is (stepX, colY). Row vector is (rowX, stepY).
  colY       @7 :Int64 = 0;
  rowX       @8 :Int64 = 0;
  # Irregular placement offsets, including (0, 0). Empty means a single or a regular array.
  offsetX    @9 :List(Int64);
  offsetY    @10 :List(Int64);
  # Delta + zigzag/varint. Non-empty preferred over offsetX/offsetY.
  offsetXPacked @11 :Data;
  offsetYPacked @12 :Data;
  # Object id, unique per block across shapes, instances and nets. 0 = unassigned.
  id @13 :UInt64;
}

struct Term {
  name     @0 :Text;
  layerId  @1 :UInt32;
  position @2 :Point;
}

struct Net {
  name    @0 :Text;
  terms   @1 :List(Term);
  sigType @2 :SigType = signal;
  enum SigType { signal @0; power @1; ground @2; clock @3; }
  # Object id, unique per block across shapes, instances and nets. 0 = unassigned.
  id      @3 :UInt64;
}

struct Block {
  shapes    @0 :List(Shape);
  instances @1 :List(Instance);
  nets      @2 :List(Net);
  bbox      @3 :Box;
  # Largest object id ever given in this block, deleted objects included; new ids go above it.
  # Compact views keep it in their block shell. 0 = only the ids present count.
  highestId @4 :UInt64;
}
