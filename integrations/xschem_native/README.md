# Native Xschem adapter

Xschem opens one flat schematic cell of a `.room` file, edits it freely and saves it back.
Other views, other cells and every field Xschem does not know stay as they were. Linux only
for now.

Enable `ROOM_BUILD_XSCHEM_NATIVE=ON` to build `libroom_xschem.so` and install
`room_xschem.h`. The C header needs no C++ types.

## Open

`rx_open` keeps the original bytes and the file's revision. `rx_read` selects a schematic, checks
that Xschem can represent it, gives every object without an id one in memory, and delivers
callback-scoped records (`xschem::collectRecords`: the exporter's records, except that a view
from Xschem skips the Qucs conversions and instances keep their stored attributes). Every C,
N, L, B, P, A and T record carries a unique object id; the export must deliver exactly the
view's shapes and instances (nothing omitted or synthesized). Ids with the top bit set are
reserved and refuse open.

Unsupported at open: hierarchy, ROOM-local/embedded/generated symbols, instance arrays,
magnification, non-pin ROOM rectangles, multi-point paths, path caps, repeated shapes,
launchers synthesized from cell properties, and graph boxes stored only as `section.graph`
(files converted before graph boxes were objects; convert the `.sch` again). Graph boxes
converted as objects open, edit and save like other boxes, in their source order
(`editor.xschem.boxIndex`). Each save gives added and pasted layer 2 boxes the next position, so
a later compact save by another ROOM tool keeps Xschem's order.

## Save

`rx_begin` / `rx_append` stage the whole editor snapshot; `rx_commit` diffs it by id
against the opened view:

- same id: kept when the record is unchanged, otherwise updated in place;
- id 0: inserted with a new id;
- editor-local id (`RX_LOCAL_ID` bit set): inserted on its first commit and mapped to the
  same ROOM id on later commits of the document;
- an id seen earlier in the session but no longer in the view (deleted, then restored by
  undo or cut and paste): rebuilt as an update of the object as last saved, so properties
  Xschem never showed and fields of newer schemas come back with the id;
- missing: deleted.

New ids continue after the largest id seen in the session. Unknown ids, duplicate ids
(e.g. a copy that kept its original's id) and ids that change object kind refuse save.

An inserted or updated object is converted the way `xschem_to_room` converts it, with
exact attribute values, plus `xschem.native.*` metadata holding the exact Xschem fields,
so it reopens as staged. Updates patch properties: keys Xschem derives take new values in
place or disappear, every other property stays where it was. An unchanged object whose
export depends on its neighbours (converter label propagation) also gets exact metadata.

These fields (`xschem.native.*`, `editor.xschem.symbol`, and the view's `editor.xschem.symbols`)
are plain properties. Files saved by the Xschem editor need a ROOM build that includes this
change: older builds export these fields as Xschem attributes and apply the Qucs conversions to
such views.

Order: Xschem keeps one array per kind (and per layer for L, B, A, P). Each such group
reads back in staged order. Survivors of a group that only appends keep their positions;
otherwise the whole group moves to the end in staged order.

Nets: when Xschem's wires or the instance pins lying on them changed, nets are rebuilt with the
`xschem_to_room` rule: wires sharing an endpoint, or ending on another wire (T junction), form a
group, named by a wire `lab`, else a made-up `#netK`; terms are the distinct wire endpoints. All
groups of one label name are one net, as in Xschem (every `gnd.sym` of a sheet is one net `0`);
groups with a made-up name stay apart. A made-up name starts with `#`, as Xschem's netlister makes
them; any other name (also `N$1` or `net3`) is a label, as in Xschem. Converter and editor share
this rule (`netsByName`, `generatedNetName`). Groups whose pins Xschem's netlister names alike are
one net: Xschem joins wires through an instance with two pins of one name (e.g. `doublepin.sym`,
two `GND` pins), but not pins that only touch them; two label names joined this way are a short and
refused. Xschem also stages
its instance pin points (`rx_append_pins`): a pin on a wire (also on its middle) is a term of that
wire's net. A pin never joins wires: where wires cross, it goes to the net Xschem's netlister names
first (a net with a label, else the one with the first wire) and the other wire stays apart, as in
Xschem. A pin where wires of two different label names cross (not made-up `#` names) is a
short between named nets: the save is refused, naming both nets and the point, file and edits kept.
Which name Xschem gives the pin depends on label instance order, so ROOM does not guess. The
`xschem_to_room` converter reads the symbols too and refuses such a file the same way.

Pins on no wire: Xschem connects pins of different instances on the same point (a `gnd.sym` or
label on a device pin, two device pins touching). Each staged pin carries its instance and the net
Xschem's netlister gave it; named pins of two or more instances on one point become a ROOM term
there, named like Xschem names it: on the net of that label name, else a net of its own with its
made-up `#netN` (a made-up name another saved net already has becomes a free `#netK`). A lone pin,
pins of one instance, or pins the netlister skipped make no net. A label
on a pin that also has wires adds nothing: the wire net already has that point. Two names on such a
point (e.g. `gnd.sym` and `vdd.sym` on one pin) are a short Xschem also reports: refused with both
names and the point. The converter stores these nets too (see Converter below), so a plain save
of a converted document changes no net. Pins as loaded count only where the file stores a net, so
the first save of a file without them (converted before the converter read symbols) adds them,
without changing other nets. Later saves follow Xschem: such a net is rebuilt when its point or its label name
changes (a label added, renamed, swapped or deleted there, also with no wire edit) and removed with
the pins; a new made-up `#netN` alone changes nothing (made-up names stay as saved). Its id stays.
A name another tool gave a pin-only net stays until a local Xschem label is added, renamed or
removed there. A plain save compares Xschem's loaded and current names and keeps the stored net.
A pin exactly on a wire crossing (a short Xschem itself reports) round-trips .sch -> ROOM -> .sch:
Xschem picks the first wire group by index, so the converter keeps each wire's source position in
`editor.xschem.wireIndex` and the export restores that order. Xschem reports its pins once after loading (`rx_set_loaded_pins`); nets are compared
between those and the staged pins, so a saved term that is neither a wire end nor an Xschem pin
(another tool's connection, also on a wire's middle) never causes a rebuild. A rebuilt net
continues an earlier net and keeps its id, signal type and fields from newer schemas:

Converter: `xschem_to_room` stores the same nets as the save. It reads each instance's symbol as
Xschem finds it (`abs_sym_path`): an absolute reference as it is, `./` and `../` against the
schematic's folder, any other in each `XSCHEM_LIBRARY_PATH` folder in order, then the schematic's folder;
a symbol embedded in the file (`[...]`) first. Pass `--library-path folders` to the CLI or set
its `XSCHEM_LIBRARY_PATH` environment variable (`:` separated on Unix, `;` on Windows).
Xschem itself keeps this path in Tcl; Save as ROOM uses Xschem's resolved Tcl `pathlist`.
For example, from the Room repository: `xschem_to_room --library-path tests/fixtures/xschem_library:tests/fixtures/xschem_library/devices examples/xschem_to_room/data/test.sch`. Pins are the symbol's layer 5 boxes (or, for a schematic used as symbol, its
ipin/opin/iopin instances), placed with the instance's rotation and flip. Nets are named as
Xschem's netlister names them (labels and pins, then `#netN`, through pass-through and
`spice_ignore=short` instances); wires get the `lab` a save writes (the netlister's name, their own
where both are made up or the wire is skipped), and the shared rule above makes the nets. Refused, with instance
and symbol: a symbol not found, a reference Xschem evaluates in Tcl (`tcleval(...)`) or runs as a
generator, a label naming its net with `expr(...)`, a bus tap. Assumptions: SPICE netlist mode,
`lvs_ignore` off. Sheets exported from Qucs (instances with `qucs.type`) keep nets from wires only.

- A net no changed wire group touches stays byte-identical, and so does a net whose terms all
  sit on other nets' wires (a net another tool laid over Xschem's).
- Ownership follows terminals: instance pins and connections other tools made (terms that are
  neither a wire end nor an Xschem pin). Each earlier net goes to the rebuilt net sharing the most terminals, then wires,
  then other points, then the same name. Points where only an old wire ended or a pin left never carry an id
  or a type: a pin moved to another net, a stub left on a pin, or a pin of a deleted net reused
  elsewhere takes nothing from the old net.
- A rebuilt net continues the earlier nets it got that share wires with it or have no wires;
  otherwise the best one (a net redrawn over the same terminals). More than one is a join: the
  typed net wins; two different types refuse, naming both nets (Xschem cannot change signal
  types). Each part of a split keeps the type of the net whose wires it holds in place (still
  ending on that net's old points); a wire moved or cut and pasted onto another net carries no
  type there.
- A net deleted earlier in the session comes back only with its wires (undo).
- Other tools' connections move with their net, on a wire or not; an earlier net nobody
  continues keeps only those. A file without terms for pins on a wire's middle (converted
  before the converter read symbols) gets them on a save that touches that net; other saves leave
  the net as it is.
  An unlabelled rebuilt net keeps the name of the net it continues unless a wire carried that
  name. A made-up name new to its net that another saved net has becomes a free `#netK`. A point
  that would end up in two nets refuses.

Unchanged wires and pins on wires leave nets untouched.

Storage: the raw message is copied and only the selected view's layers (append only),
shapes, instances, nets and bbox are written. When the file-wide library index describes
schematic views, `LibIndex::build` runs before and after the edit and every index field that
changes (outline, used symbols, reference counts, top cells, placement count) is written in
place; other stored values stay as they are. Surviving objects keep their raw structs,
including fields from newer schemas; an edit that would replace a sub-struct holding such
fields refuses. A compact view whose shapes change is written in block form, because the
compact encoding regroups shapes and would lose Xschem's object order.

Refused: changes to the version header and G/K/V/S/E/F sections, carriage returns, ROOM JSON
files (on open), Save As and new documents, and any object that would not reopen exactly.

## Validation and publication

Publication goes through `room::safeSave` (writer lock, revision check, temporary file,
fsync, rename). A compressed (ROOMZ zlib or zstd) file is saved in the same frame, a plain one plain; the revision
is `room::FileRevision` of the file as opened. Damaged ROOMZ data fails at open. Size and decode bounds
for hostile files are not part of this adapter yet. It refuses read-only and hard-linked targets, gives up with an error after
waiting 10 s for a lock another process holds, and removes temporaries of crashed writers. Before publishing, the exact bytes to be written must

- decode, pass the open checks, and equal the planned objects, layers and nets;
- reopen in Xschem's terms exactly as staged: same records, ids and per-group order;
- be canonically identical to the original outside the view's layers/block/compact and the
  planned library index fields;
- keep fields unknown to this schema on the view's containers and on every surviving
  shape, instance and net, and keep existing layers byte-identical.

Any failure keeps the original file and the staged snapshot. The document's next state is
computed inside the lock too, so a published save never reports failure. Every fallible C call returns
1/0 and an owned contextual error; free errors with `rx_error_free`, documents with
`rx_close`. Strings are counted Xschem contents with their normal escaping. The lock is
advisory. Converter scale is process-global; serialize adapter calls.

## Object ids

`Shape.id`, `Instance.id` and `Net.id` are UInt64; 0 means unassigned. Ids are unique per
view block across shapes, instances and nets; a duplicate fails load. Core API
(`src/object_ids.h`): `assignMissingObjectIds`, `findObjectById`, `validateObjectIds`.
Compact storage keeps one `shapeIds` entry per shape in read order. `rx_read_nets` delivers
nets with ids. The first save stores the ids given at open. `Block.highestId` keeps the largest
id ever given (compact views: in the block shell); every save writes it, so ids of deleted
objects are never given out again after reopen.

## Tests

`xschem_native` covers the exporter oracle for the bundled fixtures, id persistence, both
storage forms, untouched layout/other cells, unknown root, payload, instance and shape
fields, explicit nets, refusals (header, copied id, unknown id, kind change, newer-schema
sub-structs), stale revisions, a locked concurrent writer and an injected write failure,
plus free edits: insert, delete, move, rotate/flip, rename, symbol change, wire and text
edits, added line, paste, reorder, net rebuild, local ids and undo after save; every
instance attribute of each fixture reaching Xschem unchanged; net ids and signal types
following terms and wires (renumbering, rename, split, redraw, typed joins, refused join of two
types, nets of other tools without wires); net ownership by pins (a pin moved between typed nets,
a deleted net's pin reused, a stub on a pin, a revived pin, another tool's net on a junction, a
wire moved or cut and pasted onto another net, a net moved as a whole, unique made-up names); large views (1000 and 5000 resistors, both forms,
two saves); pins on a wire's middle (added, dropped, another tool's term kept, a converted
file's pin waiting for a save that touches its net, refusal without pins as loaded); graph
boxes refused by name; restored objects and nets keeping
hidden properties and newer-schema fields; the refreshed library index entry; one net per label
name over saves (`fixtures/shared_names.sch`); and, for every fixture converted with symbols and
saved unchanged or without each instance or wire, the saved nets equal the converter's nets of the
saved schematic (label names and points; made-up names aside). `xschem_native_locale` reads and saves
stored decimals in a locale with a decimal comma (skipped when none is installed).
