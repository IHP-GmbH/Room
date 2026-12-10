add_library(room_xschem SHARED room_xschem.cpp)
target_link_libraries(room_xschem PRIVATE room_utils)
target_include_directories(room_xschem PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# Bump SOVERSION on every change to the C interface (room_xschem.h), so an editor built
# against the old one fails at start-up instead of misreading data.
set_target_properties(room_xschem PROPERTIES VERSION 1.0 SOVERSION 1)
if(_ROOM_TOP_LEVEL)
    install(TARGETS room_xschem LIBRARY DESTINATION lib)
    install(FILES room_xschem.h DESTINATION include)
endif()
if(ROOM_BUILD_TESTS)
    set(ROOM_XSCHEM_ORACLE_INPUTS "" CACHE STRING "Additional public .sch oracle inputs (symbols from XSCHEM_LIBRARY_PATH)")
    add_executable(xschem_native_test tests/native.cpp)
    target_link_libraries(xschem_native_test PRIVATE room_xschem room_utils)
    target_compile_definitions(xschem_native_test PRIVATE
        ROOM_NATIVE_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    add_test(NAME xschem_native COMMAND xschem_native_test
        ${CMAKE_CURRENT_BINARY_DIR}/test-output
        ${ROOM_ROOT}/examples/xschem_to_room/data/test.sch
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/wires_and_labels.sch
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/orientation.sch
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/header_sections.sch
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/text_and_graphics.sch
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/device_attributes.sch
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/graphs_text_vhdl.sch
        ${ROOM_XSCHEM_ORACLE_INPUTS})
    set_tests_properties(xschem_native PROPERTIES LABELS "xschem;native" TIMEOUT 60
        ENVIRONMENT "XSCHEM_LIBRARY_PATH=${ROOM_ROOT}/tests/fixtures/xschem_library/devices:${ROOM_ROOT}/tests/fixtures/xschem_library")
    add_executable(xschem_native_locale tests/locale.cpp)
    target_link_libraries(xschem_native_locale PRIVATE room_xschem room_utils)
    add_test(NAME xschem_native_locale COMMAND xschem_native_locale ${CMAKE_CURRENT_BINARY_DIR}/locale-output)
    set_tests_properties(xschem_native_locale PROPERTIES LABELS "xschem;native" TIMEOUT 30 SKIP_RETURN_CODE 77)
endif()
