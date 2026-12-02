#ifndef ROOM_XSCHEM_H
#define ROOM_XSCHEM_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct rx_document rx_document;
typedef struct rx_error rx_error;
typedef struct { const char *data; size_t size; } rx_string;
/* Borrowed values: coordinates in Xschem units; polygon values are interleaved x/y.
 * C: x,y; T: x,y,sizeX,sizeY; A: x,y,radius,start,span; N/L/B: x1,y1,x2,y2.
 * Strings are Xschem string contents (escaped, no enclosing braces).
 * id: ROOM object id. rx_read gives every C, N, L, B, P, A and T record a unique nonzero id
 * (other kinds get 0). In rx_append: a read id updates that object (or brings back an object
 * deleted earlier in this session, e.g. by undo); 0 inserts a new object; an editor-local id
 * (RX_LOCAL_ID bit set, unique per new object) inserts it on its first commit and maps to the
 * same ROOM id on later commits of this document. Ids must be unique in one snapshot. */
#define RX_LOCAL_ID ((uint64_t)1 << 63)
typedef struct {
    char kind;
    int layer, rotation, flip;
    const double *values;
    size_t value_count;
    rx_string text, attributes;
    uint64_t id;
} rx_record;
/* Explicit ROOM net of the read cell; ids share one space with the record ids. */
typedef struct { rx_string name; uint64_t id; } rx_net;
typedef int (*rx_record_callback)(void *, const rx_record *);
typedef int (*rx_net_callback)(void *, const rx_net *);
typedef int (*rx_cell_callback)(void *, rx_string);

/* Every fallible call returns 1/0. Error ownership passes to the caller, even on open failure. */
int rx_open(rx_string path, rx_document **out, rx_error **error);
int rx_list_cells(rx_document *, rx_cell_callback, void *, rx_error **);
/* Empty cell selects the sole schematic, or the cell matching <cell>.schematic.room.
 * Objects without an id get one in memory (largest id + 1); the file is untouched until
 * rx_commit, which also stores those ids. */
int rx_read(rx_document *, rx_string cell, rx_record_callback, void *, rx_error **);
/* Nets of the cell selected by the last rx_read. */
int rx_read_nets(rx_document *, rx_net_callback, void *, rx_error **);
/* Stage the whole editor snapshot of the read cell. Commit diffs it by id against the read
 * view: same id = update in place, new = insert, missing = delete; nets are rebuilt when
 * wires changed. Header sections cannot change. Commit keeps staging and the original
 * file on failure. */
int rx_begin(rx_document *, rx_error **);
int rx_append(rx_document *, const rx_record *, rx_error **);
/* An instance pin: its connection point (Xschem units), the instance it belongs to (pins of one
 * instance share the number) and the net Xschem's netlister gave it (empty when the netlister
 * skips the instance). */
typedef struct { double x, y; size_t instance; rx_string net; } rx_pin;
/* Stage the snapshot's instance pins. Named pins of two or more instances on one point and no wire
 * are one ROOM net with a term there (Xschem connects them; a label there names them); two names on
 * such a point are a short and refuse. When wires or pins changed, a net keeps its id and signal
 * type through the pins it shares with the earlier net (or through its wires); points where only
 * wires ended never carry them. */
int rx_append_pins(rx_document *, const rx_pin *pins, size_t count, rx_error **);
/* Xschem's instance pins of the read cell as loaded, with their nets, sent once symbols are linked;
 * a commit replaces them with its staged pins. Commit requires them:
 * nets are rebuilt only where wires, the pins lying on them, or the label names of pins touching
 * without a wire differ from these, so a connection or name another tool gave survives saves that
 * do not touch its net. Pins touching without a wire count as loaded only where the file stores a
 * net there, so a file that lacks them (made by a converter that did not read symbols) gets them
 * on its next save. */
int rx_set_loaded_pins(rx_document *, const rx_pin *pins, size_t count, rx_error **);
int rx_commit(rx_document *, rx_error **);
/* Attributes of the object with this read or editor-local id as last saved (or read). Returns 0
 * when the document has no such object. Valid until the next commit or close. */
int rx_saved_attributes(const rx_document *, uint64_t id, rx_string *attributes);
void rx_close(rx_document *);
rx_string rx_error_message(const rx_error *);
void rx_error_free(rx_error *);
#ifdef __cplusplus
}
#endif
#endif
