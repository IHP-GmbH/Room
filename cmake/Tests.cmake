option(ROOM_BUILD_TESTS "Build ROOM tests" ON)
option(ROOM_BUILD_OAS_TESTS "Build OAS tests (requires zlib; round-trip also needs KLayout)" ON)

if(ROOM_BUILD_TESTS)
    enable_testing()

    set(_sample_gds "${CMAKE_SOURCE_DIR}/testdata/sample.gds")
    set(_sg13g2_gds "${CMAKE_SOURCE_DIR}/examples/gds_to_room/data/sg13g2_stdcell.gds")
    set(_ctest_out "${CMAKE_BINARY_DIR}/tests")

    add_executable(safe_save_test tests/safe_save.cpp)
    target_link_libraries(safe_save_test PRIVATE room_utils)
    add_test(NAME safe_save COMMAND safe_save_test "${_ctest_out}/safe_save" "${_sample_gds}")

    add_executable(object_ids_unit tests/object_ids_unit.cpp)
    target_link_libraries(object_ids_unit PRIVATE room_utils room)
    add_test(NAME object_ids_unit COMMAND object_ids_unit "${_ctest_out}/object_ids")

    add_executable(gds_room_roundtrip tests/gds_room_roundtrip.cpp)
    target_link_libraries(gds_room_roundtrip PRIVATE room_utils)

    add_executable(gds_stream_roundtrip tests/gds_stream_roundtrip.cpp)
    target_link_libraries(gds_stream_roundtrip PRIVATE room_utils)
    add_test(
        NAME gds_stream_roundtrip
        COMMAND gds_stream_roundtrip "${_sample_gds}" "${CMAKE_BINARY_DIR}/gds_stream_roundtrip.room"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(gds_stream_roundtrip PROPERTIES
        LABELS "gds;compact"
        TIMEOUT 60
    )

    add_executable(lib_index tests/lib_index.cpp)
    target_link_libraries(lib_index PRIVATE room_utils)

    add_executable(view_payload_roundtrip tests/view_payload_roundtrip.cpp)
    target_link_libraries(view_payload_roundtrip PRIVATE room_utils)

    add_executable(xschem_api_roundtrip tests/xschem_api_roundtrip.cpp)
    target_link_libraries(xschem_api_roundtrip PRIVATE room_utils)

    add_executable(xschem_roundtrip_cases tests/xschem_roundtrip_cases.cpp)
    target_link_libraries(xschem_roundtrip_cases PRIVATE room_utils)

    add_executable(xschem_pin_center tests/xschem_pin_center.cpp)
    target_link_libraries(xschem_pin_center PRIVATE room_utils)

    add_executable(room_file_sniff tests/room_file_sniff.cpp)
    target_link_libraries(room_file_sniff PRIVATE room_utils)

    add_executable(room_paths_unit tests/room_paths_unit.cpp)
    target_link_libraries(room_paths_unit PRIVATE room)

    add_executable(emmodel_roundtrip tests/emmodel_roundtrip.cpp)
    target_link_libraries(emmodel_roundtrip PRIVATE room)

    add_executable(em_lookalike_symbol_unit tests/em_lookalike_symbol_unit.cpp)
    target_link_libraries(em_lookalike_symbol_unit PRIVATE room_utils)

    add_executable(touchstone_to_spice_unit tests/touchstone_to_spice_unit.cpp)
    target_link_libraries(touchstone_to_spice_unit PRIVATE room_utils)

    add_executable(em_model_relative_snp tests/em_model_relative_snp.cpp)
    target_link_libraries(em_model_relative_snp PRIVATE room_utils)

    add_executable(curved_boundary_unit tests/curved_boundary_unit.cpp)
    target_link_libraries(curved_boundary_unit PRIVATE room_utils)

    add_executable(encapsulation_roundtrip tests/encapsulation_roundtrip.cpp)
    target_link_libraries(encapsulation_roundtrip PRIVATE room_utils)

    add_executable(lib_index_persist tests/lib_index_persist.cpp)
    target_link_libraries(lib_index_persist PRIVATE room_utils)

    add_executable(layout_overview_unit tests/layout_overview_unit.cpp)
    target_link_libraries(layout_overview_unit PRIVATE room)

    add_executable(compact_geometry_size tests/compact_geometry_size.cpp)
    target_link_libraries(compact_geometry_size PRIVATE room_utils)

    add_executable(compact_repetition_unit tests/compact_repetition_unit.cpp)
    target_link_libraries(compact_repetition_unit PRIVATE room)

    add_executable(gds_properties_roundtrip tests/gds_properties_roundtrip.cpp)
    target_link_libraries(gds_properties_roundtrip PRIVATE room_utils)

    add_executable(gds_orient_roundtrip tests/gds_orient_roundtrip.cpp)
    target_link_libraries(gds_orient_roundtrip PRIVATE room_utils)

    add_executable(text_orient_roundtrip tests/text_orient_roundtrip.cpp)
    target_link_libraries(text_orient_roundtrip PRIVATE room_utils)

    add_executable(gds_array_roundtrip tests/gds_array_roundtrip.cpp)
    target_link_libraries(gds_array_roundtrip PRIVATE room_utils)

    add_executable(gds_context_info tests/gds_context_info.cpp)
    target_link_libraries(gds_context_info PRIVATE room_utils)

    add_executable(gds_units_roundtrip tests/gds_units_roundtrip.cpp)
    target_link_libraries(gds_units_roundtrip PRIVATE room_utils)

    add_executable(room_json_roundtrip tests/room_json_roundtrip.cpp)
    target_link_libraries(room_json_roundtrip PRIVATE room_utils)

    add_test(
        NAME room_json_roundtrip
        COMMAND room_json_roundtrip "${_ctest_out}"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(room_json_roundtrip PROPERTIES
        LABELS "room;json"
        TIMEOUT 30
    )

    add_executable(qucs_room_json_roundtrip tests/qucs_room_json_roundtrip.cpp)
    target_link_libraries(qucs_room_json_roundtrip PRIVATE room_utils)

    add_test(
        NAME qucs_room_json_roundtrip
        COMMAND qucs_room_json_roundtrip
                "${CMAKE_SOURCE_DIR}/examples/qucs_to_room/data/rc_lowpass.sch"
                "${_ctest_out}"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(qucs_room_json_roundtrip PROPERTIES
        LABELS "room;json;qucs"
        TIMEOUT 60
    )

    add_executable(qucs_vdc_lib_roundtrip tests/qucs_vdc_lib_roundtrip.cpp)
    target_link_libraries(qucs_vdc_lib_roundtrip PRIVATE room_utils)
    add_test(
        NAME qucs_vdc_lib_roundtrip
        COMMAND qucs_vdc_lib_roundtrip "${_ctest_out}/qucs_issue20"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(qucs_vdc_lib_roundtrip PROPERTIES
        LABELS "room;qucs;issue-20"
        TIMEOUT 60
    )

    add_executable(qucs_pdk_roundtrip tests/qucs_pdk_roundtrip.cpp)
    target_link_libraries(qucs_pdk_roundtrip PRIVATE room_utils)
    add_test(
        NAME qucs_pdk_roundtrip
        COMMAND qucs_pdk_roundtrip "${_ctest_out}/qucs_issue23"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(qucs_pdk_roundtrip PROPERTIES
        LABELS "room;qucs;issue-23"
        TIMEOUT 60
    )

    add_test(
        NAME gds_properties_roundtrip
        COMMAND gds_properties_roundtrip
                "${_ctest_out}/gds_props_fixture.gds"
                "${_ctest_out}/gds_props_roundtrip.gds"
                "${_ctest_out}/gds_props_roundtrip.room"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )

    add_test(
        NAME gds_orient_roundtrip
        COMMAND gds_orient_roundtrip
                "${_ctest_out}/gds_orient_fixture.gds"
                "${_ctest_out}/gds_orient_roundtrip.gds"
                "${_ctest_out}/gds_orient_roundtrip.room"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(gds_orient_roundtrip PROPERTIES
        LABELS "gds;orient"
        TIMEOUT 30
    )

    add_test(
        NAME text_orient_roundtrip
        COMMAND text_orient_roundtrip "${_ctest_out}/text_orient"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(text_orient_roundtrip PROPERTIES
        LABELS "gds;orient;text"
        TIMEOUT 30
    )

    add_test(
        NAME gds_array_roundtrip
        COMMAND gds_array_roundtrip "${_ctest_out}/gds_array_roundtrip.gds"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(gds_array_roundtrip PROPERTIES
        LABELS "gds;array"
        TIMEOUT 30
    )

    add_test(
        NAME gds_context_info
        COMMAND gds_context_info "${_ctest_out}/gds_context_info"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(gds_context_info PROPERTIES
        LABELS "gds;context;issue-25"
        TIMEOUT 30
    )

    add_test(
        NAME gds_units_roundtrip
        COMMAND gds_units_roundtrip "${_ctest_out}"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(gds_units_roundtrip PROPERTIES
        LABELS "gds;units"
        TIMEOUT 30
    )
    set_tests_properties(gds_properties_roundtrip PROPERTIES
        LABELS "gds;properties"
        TIMEOUT 30
    )

    add_test(
        NAME compact_repetition_unit
        COMMAND compact_repetition_unit
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(compact_repetition_unit PROPERTIES
        LABELS "room;compact"
        TIMEOUT 30
    )

    find_program(KLAYOUT_EXECUTABLE
        NAMES klayout klayout.exe klayout_app klayout_app.exe
        HINTS
            "$ENV{LOCALAPPDATA}/KLayout"
            "$ENV{APPDATA}/KLayout"
            "C:/Program Files/KLayout"
            "C:/Program Files (x86)/KLayout"
    )

    add_test(
        NAME lib_index
        COMMAND lib_index "${_sample_gds}"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(lib_index PROPERTIES
        LABELS "gds;index"
        TIMEOUT 60
    )

    add_test(
        NAME view_payload_roundtrip
        COMMAND view_payload_roundtrip "${_sample_gds}" "${_ctest_out}/view_payload_roundtrip.room"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(view_payload_roundtrip PROPERTIES
        LABELS "room;payload"
        TIMEOUT 60
    )

    add_test(
        NAME xschem_api_roundtrip
        COMMAND xschem_api_roundtrip
                "${CMAKE_SOURCE_DIR}/examples/xschem_to_room/data/test.sch"
                "${_ctest_out}/xschem_api_roundtrip.schematic.room"
                "${_ctest_out}/xschem_api_roundtrip.out.sch"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(xschem_api_roundtrip PROPERTIES
        LABELS "room;xschem;api"
        TIMEOUT 60
    )

    add_test(
        NAME xschem_roundtrip_cases
        COMMAND xschem_roundtrip_cases "${CMAKE_SOURCE_DIR}/testdata/xschem_cases" "${_ctest_out}"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(xschem_roundtrip_cases PROPERTIES
        LABELS "room;xschem"
        TIMEOUT 60
    )

    add_test(
        NAME xschem_pin_center
        COMMAND xschem_pin_center
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(xschem_pin_center PROPERTIES
        LABELS "room;xschem"
        TIMEOUT 30
    )

    set(_xschem_library "${CMAKE_SOURCE_DIR}/tests/fixtures/xschem_library")
    add_executable(xschem_symbol_pins tests/xschem_symbol_pins.cpp)
    target_link_libraries(xschem_symbol_pins PRIVATE room_utils)
    add_test(
        NAME xschem_symbol_pins
        COMMAND xschem_symbol_pins "${_xschem_library}" "${_ctest_out}/xschem_symbol_pins"
    )
    set_tests_properties(xschem_symbol_pins PROPERTIES LABELS "room;xschem" TIMEOUT 30)

    add_executable(xschem_graph_qucs tests/xschem_graph_qucs.cpp)
    target_link_libraries(xschem_graph_qucs PRIVATE room_utils)
    add_test(NAME xschem_graph_qucs COMMAND xschem_graph_qucs "${_ctest_out}/xschem_graph_qucs")
    set_tests_properties(xschem_graph_qucs PROPERTIES LABELS "room;xschem;qucs" TIMEOUT 30)

    add_executable(xschem_qucs_placement tests/xschem_qucs_placement.cpp)
    target_link_libraries(xschem_qucs_placement PRIVATE room_utils)
    add_test(NAME xschem_qucs_placement COMMAND xschem_qucs_placement)
    set_tests_properties(xschem_qucs_placement PROPERTIES LABELS "room;xschem;qucs" TIMEOUT 30)

    add_executable(xschem_locale tests/xschem_locale.cpp)
    target_link_libraries(xschem_locale PRIVATE room_utils)
    add_test(NAME xschem_locale COMMAND xschem_locale "${_xschem_library}")
    set_tests_properties(xschem_locale PROPERTIES LABELS "room;xschem" TIMEOUT 30 SKIP_RETURN_CODE 77)

    add_executable(xschem_wire_junctions tests/xschem_wire_junctions.cpp)
    target_link_libraries(xschem_wire_junctions PRIVATE room_utils)
    add_test(NAME xschem_wire_junctions
             COMMAND xschem_wire_junctions "${_xschem_library}" "${_ctest_out}/xschem_wire_junctions")
    set_tests_properties(xschem_wire_junctions PROPERTIES LABELS "room;xschem" TIMEOUT 30)

    add_executable(xschem_roundtripped_sheet tests/xschem_roundtripped_sheet.cpp)
    target_link_libraries(xschem_roundtripped_sheet PRIVATE room_utils)
    add_test(NAME xschem_roundtripped_sheet COMMAND xschem_roundtripped_sheet "${_xschem_library}" "${_ctest_out}/xschem_roundtripped_sheet")
    set_tests_properties(xschem_roundtripped_sheet PROPERTIES LABELS "room;xschem" TIMEOUT 30)

    if(ROOM_BUILD_EXAMPLES)
        if(WIN32)
            set(_xschem_library_path "${_xschem_library}/devices\\;${_xschem_library}")
        else()
            set(_xschem_library_path "${_xschem_library}/devices:${_xschem_library}")
        endif()
        add_test(
            NAME xschem_to_room_library_path
            COMMAND xschem_to_room --library-path "${_xschem_library_path}"
                    "${CMAKE_SOURCE_DIR}/examples/xschem_to_room/data/test.sch"
                    "${_ctest_out}/xschem_to_room_library_path.schematic.room"
        )
        set_tests_properties(xschem_to_room_library_path PROPERTIES LABELS "room;xschem" TIMEOUT 30)
        # An option after the files is refused, not taken as an output path.
        add_test(
            NAME xschem_to_room_library_path_after_input
            COMMAND xschem_to_room "${CMAKE_SOURCE_DIR}/examples/xschem_to_room/data/test.sch"
                    "${_ctest_out}/xschem_to_room_library_path_after_input.schematic.room"
                    --library-path "${_xschem_library_path}"
        )
        set_tests_properties(xschem_to_room_library_path_after_input PROPERTIES
            LABELS "room;xschem" TIMEOUT 30 WILL_FAIL TRUE)
        # An empty XSCHEM_LIBRARY_PATH counts as not set: symbols are not read.
        add_test(
            NAME xschem_to_room_empty_library_path
            COMMAND xschem_to_room
                    "${CMAKE_SOURCE_DIR}/examples/xschem_to_room/data/test.sch"
                    "${_ctest_out}/xschem_to_room_empty_library_path.schematic.room"
        )
        set_tests_properties(xschem_to_room_empty_library_path PROPERTIES
            LABELS "room;xschem" TIMEOUT 30 ENVIRONMENT "XSCHEM_LIBRARY_PATH=")
    endif()

    add_test(
        NAME room_file_sniff
        COMMAND room_file_sniff
                "${CMAKE_SOURCE_DIR}/examples/xschem_to_room/data/test.sch"
                "${_ctest_out}/room_file_sniff.schematic.room"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(room_file_sniff PROPERTIES
        LABELS "room;sniff"
        TIMEOUT 30
    )

    add_test(
        NAME room_paths_unit
        COMMAND room_paths_unit
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(room_paths_unit PROPERTIES
        LABELS "room;paths"
        TIMEOUT 10
    )

    add_test(
        NAME emmodel_roundtrip
        COMMAND emmodel_roundtrip "${_ctest_out}"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(emmodel_roundtrip PROPERTIES
        LABELS "room;emmodel"
        TIMEOUT 30
    )

    add_test(
        NAME em_lookalike_symbol_unit
        COMMAND em_lookalike_symbol_unit "${_ctest_out}"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(em_lookalike_symbol_unit PROPERTIES
        LABELS "room;emmodel;symbol"
        TIMEOUT 30
    )

    add_test(
        NAME touchstone_to_spice_unit
        COMMAND touchstone_to_spice_unit
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(touchstone_to_spice_unit PROPERTIES
        LABELS "room;emmodel;spice"
        TIMEOUT 30
    )

    add_test(
        NAME em_model_relative_snp
        COMMAND em_model_relative_snp
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(em_model_relative_snp PROPERTIES
        LABELS "room;emmodel;snp"
        TIMEOUT 30
    )

    add_test(
        NAME curved_boundary_unit
        COMMAND curved_boundary_unit "${_ctest_out}"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(curved_boundary_unit PROPERTIES
        LABELS "room;geometry;curve"
        TIMEOUT 30
    )

    add_test(
        NAME encapsulation_roundtrip
        COMMAND encapsulation_roundtrip "${_sample_gds}" "${_ctest_out}/encapsulation_roundtrip.room"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(encapsulation_roundtrip PROPERTIES
        LABELS "room;encapsulation"
        TIMEOUT 60
    )

    add_test(
        NAME lib_index_persist
        COMMAND lib_index_persist "${_sample_gds}" "${_ctest_out}/lib_index_persist.room"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(lib_index_persist PROPERTIES
        LABELS "room;index"
        TIMEOUT 60
    )

    add_test(
        NAME layout_overview_unit
        COMMAND layout_overview_unit "${_ctest_out}/layout_overview.layout.room"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(layout_overview_unit PROPERTIES
        LABELS "room;index;snapshot"
        TIMEOUT 60
    )

    add_test(
        NAME compact_geometry_size
        COMMAND compact_geometry_size "${_sg13g2_gds}"
                "${_ctest_out}/compact_compare_verbose.room"
                "${_ctest_out}/compact_compare_compact.room"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set_tests_properties(compact_geometry_size PROPERTIES
        LABELS "room;compact"
        TIMEOUT 120
    )

    if(WIN32)
        add_test(
            NAME sample_gds_roundtrip
            COMMAND "${CMAKE_SOURCE_DIR}/scripts/run_sample_gds_roundtrip_test.cmd"
                    "${CMAKE_BINARY_DIR}"
                    "${_sample_gds}"
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        )
    else()
        add_test(
            NAME sample_gds_roundtrip
            COMMAND "${CMAKE_SOURCE_DIR}/scripts/run_sample_gds_roundtrip_test.sh"
                    "${CMAKE_BINARY_DIR}"
                    "${_sample_gds}"
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        )
    endif()
    set_tests_properties(sample_gds_roundtrip PROPERTIES
        LABELS "gds;sample;roundtrip"
        TIMEOUT 60
    )

    if(KLAYOUT_EXECUTABLE)
        if(WIN32)
            add_test(
                NAME sg13g2_stdcell_gds_roundtrip
                COMMAND "${CMAKE_SOURCE_DIR}/scripts/run_sg13g2_stdcell_gds_roundtrip_test.cmd"
                        "${CMAKE_BINARY_DIR}"
                        "${_sg13g2_gds}"
                WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            )
        else()
            add_test(
                NAME sg13g2_stdcell_gds_roundtrip
                COMMAND "${CMAKE_SOURCE_DIR}/scripts/run_sg13g2_stdcell_gds_roundtrip_test.sh"
                        "${CMAKE_BINARY_DIR}"
                        "${_sg13g2_gds}"
                WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            )
        endif()
        set_tests_properties(sg13g2_stdcell_gds_roundtrip PROPERTIES
            LABELS "gds;sg13g2;roundtrip"
            TIMEOUT 180
        )
    else()
        message(STATUS "KLayout not found; sg13g2_stdcell_gds_roundtrip test not registered")
    endif()

    if(ROOM_BUILD_OAS_TESTS)
        find_package(ZLIB QUIET)
        if(ZLIB_FOUND)
            set(_zlib_bin_dir "")
            if(WIN32)
                get_filename_component(_zlib_lib_dir "${ZLIB_LIBRARY_RELEASE}" DIRECTORY)
                get_filename_component(_zlib_bin_candidate "${_zlib_lib_dir}/../bin" ABSOLUTE)
                if(EXISTS "${_zlib_bin_candidate}/zlib1.dll")
                    set(_zlib_bin_dir "${_zlib_bin_candidate}")
                endif()
            endif()

            # room_oas is defined in CMakeLists.txt when ROOM_BUILD_EXAMPLES is on.
            if(NOT TARGET room_oas)
                add_library(room_oas STATIC
                    utils/oas_reader.cpp
                    utils/oas_writer.cpp
                    utils/oas_geometry.cpp
                    utils/oas_strict.cpp
                    utils/klayout_util.cpp
                    utils/oas_importer.cpp
                    utils/oas_exporter.cpp
                )
                target_include_directories(room_oas PUBLIC
                    "$<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/utils>"
                )
                target_link_libraries(room_oas PUBLIC room_utils ZLIB::ZLIB)
                target_compile_definitions(room_oas PRIVATE OAS_TRACE=0)
            endif()

            add_executable(oas_hierarchy tests/oas_hierarchy.cpp)
            target_link_libraries(oas_hierarchy PRIVATE room_oas)

            add_executable(oas_progress_callbacks tests/oas_progress_callbacks.cpp)
            target_link_libraries(oas_progress_callbacks PRIVATE room_oas)

            add_executable(oas_propstring_not_cellname tests/oas_propstring_not_cellname.cpp)
            target_link_libraries(oas_propstring_not_cellname PRIVATE room_oas)
            add_test(
                NAME oas_propstring_not_cellname
                COMMAND oas_propstring_not_cellname "${_ctest_out}/oas_propstring.oas"
                WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            )
            set_tests_properties(oas_propstring_not_cellname PROPERTIES
                LABELS "oas;hierarchy"
                TIMEOUT 30
            )

            add_executable(oas_repeated_text tests/oas_repeated_text.cpp)
            target_link_libraries(oas_repeated_text PRIVATE room_oas)
            add_test(
                NAME oas_repeated_text
                COMMAND oas_repeated_text "${_ctest_out}/oas_repeated_text.oas"
                WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            )
            set_tests_properties(oas_repeated_text PROPERTIES
                LABELS "oas;text;issue-25"
                TIMEOUT 30
            )

            add_executable(oas_shape_properties tests/oas_shape_properties.cpp)
            target_link_libraries(oas_shape_properties PRIVATE room_oas)
            add_test(
                NAME oas_shape_properties
                COMMAND oas_shape_properties "${_ctest_out}/oas_shape_properties.oas"
                WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            )
            set_tests_properties(oas_shape_properties PROPERTIES
                LABELS "oas;properties;issue-19"
                TIMEOUT 30
            )

            add_executable(oas_zero_size_rectangles tests/oas_zero_size_rectangles.cpp)
            target_link_libraries(oas_zero_size_rectangles PRIVATE room_oas)
            add_test(
                NAME oas_zero_size_rectangles
                COMMAND oas_zero_size_rectangles "${_ctest_out}"
                WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            )
            set_tests_properties(oas_zero_size_rectangles PROPERTIES
                LABELS "oas;hierarchy;issue-17"
                TIMEOUT 30
            )
            add_test(
                NAME oas_progress_callbacks
                COMMAND oas_progress_callbacks "${_ctest_out}"
                WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            )
            set_tests_properties(oas_progress_callbacks PROPERTIES
                LABELS "oas;hierarchy;progress"
                TIMEOUT 30
            )

            add_executable(oas_room_roundtrip tests/oas_room_roundtrip.cpp)
            target_link_libraries(oas_room_roundtrip PRIVATE room_oas)

            add_executable(layout_exchange_bench tests/layout_exchange_bench.cpp)
            target_link_libraries(layout_exchange_bench PRIVATE room_oas)
            if(WIN32)
                target_link_libraries(layout_exchange_bench PRIVATE psapi)
            endif()

            if(WIN32 AND EXISTS "${_zlib_bin_dir}/zlib1.dll")
                foreach(_oas_tool oas_hierarchy oas_progress_callbacks oas_propstring_not_cellname oas_shape_properties oas_repeated_text oas_zero_size_rectangles oas_room_roundtrip layout_exchange_bench)
                    add_custom_command(TARGET ${_oas_tool} POST_BUILD
                        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                                "${_zlib_bin_dir}/zlib1.dll"
                                "$<TARGET_FILE_DIR:${_oas_tool}>"
                        COMMENT "Copy zlib1.dll for ${_oas_tool}"
                    )
                endforeach()
            endif()

            if(WIN32)
                add_test(
                    NAME oas_hierarchy
                    COMMAND "${CMAKE_SOURCE_DIR}/scripts/run_oas_hierarchy_test.cmd"
                            "${CMAKE_BINARY_DIR}"
                            "${_sg13g2_gds}"
                            "${_zlib_bin_dir}"
                    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
                )
            else()
                add_test(
                    NAME oas_hierarchy
                    COMMAND "${CMAKE_SOURCE_DIR}/scripts/run_oas_hierarchy_test.sh"
                            "${CMAKE_BINARY_DIR}"
                            "${_sg13g2_gds}"
                    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
                )
            endif()
            set_tests_properties(oas_hierarchy PROPERTIES
                LABELS "oas;hierarchy"
                TIMEOUT 120
            )
            if(KLAYOUT_EXECUTABLE)
                if(WIN32)
                    add_test(
                        NAME oas_room_roundtrip
                        COMMAND "${CMAKE_SOURCE_DIR}/scripts/run_oas_room_roundtrip_test.cmd"
                                "${CMAKE_BINARY_DIR}"
                                "${_sg13g2_gds}"
                        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
                    )
                else()
                    add_test(
                        NAME oas_room_roundtrip
                        COMMAND "${CMAKE_SOURCE_DIR}/scripts/run_oas_room_roundtrip_test.sh"
                                "${CMAKE_BINARY_DIR}"
                                ""
                                "${_sg13g2_gds}"
                        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
                    )
                endif()
                set_tests_properties(oas_room_roundtrip PROPERTIES
                    LABELS "oas;roundtrip"
                    TIMEOUT 300
                )
            else()
                message(STATUS "KLayout not found; oas_room_roundtrip test not registered")
            endif()
        else()
            message(STATUS "zlib not found; OAS tests not registered")
        endif()
    endif()

    add_custom_target(check-gds
        COMMAND ${CMAKE_CTEST_COMMAND} --test-dir "${CMAKE_BINARY_DIR}" -V -R "roundtrip|oas_"
        COMMENT "Run GDS/OAS tests with timing output"
        USES_TERMINAL
    )

    room_add_coverage_report()
endif()
