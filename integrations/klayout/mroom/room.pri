# CommonDB ROOM sources compiled into the KLayout db plugin (no external libroom).
#
# Requires COMMONDB_ROOT in db_plugin/local.pri (Cap'n Proto from third_party/capnp-install).

isEmpty(COMMONDB_ROOT) {
  error("Set COMMONDB_ROOT in integrations/klayout/mroom/db_plugin/local.pri")
}

CORE_GEN = $$COMMONDB_ROOT/integrations/klayout/generated
CORE_SRC = $$COMMONDB_ROOT/src
CAPNP_ROOT = $$COMMONDB_ROOT/third_party/capnp-install
INCLUDEPATH += \
  $$CORE_SRC \
  $$CORE_GEN \
  $$COMMONDB_ROOT/utils \
  $$CAPNP_ROOT/include

LIBS += -L$$CAPNP_ROOT/lib -lcapnp -lkj -lz

DEFINES += ROOM_KLAYOUT_PLUGIN OAS_TRACE=0

CONFIG += c++17
QMAKE_CXXFLAGS += -std=c++17

SOURCES += \
  $$CORE_SRC/box.cpp \
  $$CORE_SRC/enums.cpp \
  $$CORE_SRC/shape.cpp \
  $$CORE_SRC/instance.cpp \
  $$CORE_SRC/term.cpp \
  $$CORE_SRC/net.cpp \
  $$CORE_SRC/block.cpp \
  $$CORE_SRC/cell_content.cpp \
  $$CORE_SRC/source_info.cpp \
  $$CORE_SRC/cell.cpp \
  $$CORE_SRC/layer_utils.cpp \
  $$CORE_SRC/lib.cpp \
  $$CORE_SRC/lib_index.cpp \
  $$CORE_SRC/database.cpp \
  $$CORE_SRC/safe_save.cpp \
  $$CORE_SRC/file_summary.cpp \
  $$CORE_SRC/serialization.cpp \
  $$CORE_SRC/mapped_file.cpp \
  $$CORE_SRC/room_file_io.cpp \
  $$CORE_SRC/compact_codec.cpp \
  $$CORE_SRC/object_ids.cpp \
  $$CORE_SRC/varint_codec.cpp \
  $$COMMONDB_ROOT/utils/oas_geometry.cpp \
  $$COMMONDB_ROOT/utils/oas_reader.cpp \
  $$CORE_GEN/common.capnp.c++ \
  $$CORE_GEN/dm.capnp.c++ \
  $$CORE_GEN/design.capnp.c++ \
  $$CORE_GEN/database.capnp.c++ \
  $$CORE_GEN/views.capnp.c++ \
  $$CORE_GEN/index.capnp.c++ \
  $$CORE_GEN/compact.capnp.c++