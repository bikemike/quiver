cmake_minimum_required(VERSION 3.10)

find_package(Catch2 3 REQUIRED)
include(Catch)

set(UNIT_TEST_SOURCES
    test_main.cpp
    unit/test_md5.cpp
    unit/test_strnatcmp.cpp
    unit/test_timer.cpp
unit/test_image_cache.cpp
    unit/test_image_loader.cpp
    unit/test_thumb_loader_order.cpp
    unit/test_browser_history.cpp
    unit/test_recent_items.cpp
    unit/test_file_conflict_check.cpp
    unit/test_file_ops.cpp
    unit/test_gps.cpp
    unit/test_summary_layout.cpp
    unit/test_preferences.cpp
    unit/test_bookmarks.cpp
    unit/test_external_tools.cpp
    unit/test_external_tool_task.cpp
    unit/test_image_list_filter.cpp
    unit/test_image_filter_state.cpp
    unit/test_gps_index.cpp
    unit/test_map_view.cpp
    unit/test_image_list_async.cpp
    unit/test_image_list_remove.cpp
    unit/test_image_list_filter_delete.cpp
    unit/test_undo_delete.cpp
    unit/test_quiver_file.cpp
    unit/test_pixbuf_utils.cpp
    unit/test_quiver_utils.cpp
    unit/test_task_manager.cpp
    unit/test_icon_view.cpp
    unit/test_library_exiv2.cpp
    unit/test_library_libjpeg.cpp
    unit/test_library_ffmpeg.cpp
    unit/test_library_gstreamer.cpp
    unit/test_library_glib_gio.cpp
    unit/test_image_decoder.cpp
    unit/test_rename_task.cpp
    unit/test_organize_task.cpp
    unit/test_adjust_date_task.cpp
    unit/test_video_controls.cpp
    unit/test_browser_panes.cpp
    unit/test_folder_tree.cpp
    unit/test_headerbar_toolbar.cpp
    unit/test_shortcut_manager.cpp
    unit/test_dialog_singleton.cpp
    unit/test_viewer_gestures_and_overlay.cpp
    unit/test_rename_organize_features.cpp
    unit/test_optimization_benchmarks.cpp
    unit/test_metadata_copy_paste.cpp
    unit/test_rename_batch_optimization.cpp
)

add_executable(quiver_unit_tests ${UNIT_TEST_SOURCES})

target_compile_definitions(quiver_unit_tests PRIVATE
    QUIVER_TEST_IMAGES_DIR_DEF="${CMAKE_CURRENT_SOURCE_DIR}/images"
    QUIVER_DATA_DIR_DEF="${CMAKE_SOURCE_DIR}/data"
)

target_include_directories(quiver_unit_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/libquiver
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_BINARY_DIR}
)

target_link_libraries(quiver_unit_tests PRIVATE
    quiver_core
    Catch2::Catch2
)

# Register with CTest.  Catch2 discovery creates one process per test case,
# and every process pays the GTK/GStreamer/FFmpeg startup cost again; that
# dominates the runtime for the short tests.  Shards keep the same suite in a
# few long-lived processes while still letting CTest run them in parallel.
# Set this to 0 to get one CTest entry per Catch2 case back.
set(QUIVER_CTEST_SHARD_COUNT "8" CACHE STRING
    "Number of quiver_unit_tests processes used by CTest (0 disables sharding)")
if(NOT QUIVER_CTEST_SHARD_COUNT MATCHES "^[0-9]+$")
    message(FATAL_ERROR "QUIVER_CTEST_SHARD_COUNT must be a non-negative integer")
endif()

# SKIP_RETURN_CODE 4 is what Catch2 returns when every matched test was
# skipped (eg the display gives an image view no allocation, so a pointer
# cannot be placed over it). Catch2 only sets this itself from 3.5.0, and a
# test that skips has to stay out of the failed list on the older releases
# the Debian/Ubuntu packages ship.
if(QUIVER_CTEST_SHARD_COUNT GREATER 0)
    # GUI cases present real windows and share one X/DBus session, so they run
    # together in one serial process instead of racing each other for focus.
    add_test(
        NAME quiver_unit_tests_gui
        COMMAND quiver_unit_tests "[gui]" --reporter compact
    )
    set_tests_properties(quiver_unit_tests_gui
        PROPERTIES LABELS "unit;gui" SKIP_RETURN_CODE 4 RUN_SERIAL TRUE)

    math(EXPR QUIVER_CTEST_LAST_SHARD "${QUIVER_CTEST_SHARD_COUNT} - 1")
    foreach(shard RANGE 0 ${QUIVER_CTEST_LAST_SHARD})
        add_test(
            NAME quiver_unit_tests_shard_${shard}_of_${QUIVER_CTEST_SHARD_COUNT}
            COMMAND quiver_unit_tests
                "~[gui]"
                --shard-count ${QUIVER_CTEST_SHARD_COUNT}
                --shard-index ${shard}
                --reporter compact
        )
        set_tests_properties(quiver_unit_tests_shard_${shard}_of_${QUIVER_CTEST_SHARD_COUNT}
            PROPERTIES LABELS "unit" SKIP_RETURN_CODE 4)
    endforeach()
else()
    catch_discover_tests(quiver_unit_tests
        PROPERTIES LABELS "unit" SKIP_RETURN_CODE 4
    )
endif()

# Custom test runners & display targets
add_custom_target(check
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_tests.sh
    DEPENDS quiver_unit_tests
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    COMMENT "Running Catch2 unit test suite via run_tests.sh"
)

add_custom_target(check-wayland
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_tests.sh --wayland
    DEPENDS quiver_unit_tests
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    COMMENT "Running Catch2 unit tests under Wayland (wlheadless-run + weston)"
)

add_custom_target(check-x11
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_tests.sh --x11
    DEPENDS quiver_unit_tests
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    COMMENT "Running Catch2 unit tests under X11 (xvfb-run)"
)

add_custom_target(check-both
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_tests.sh --both
    DEPENDS quiver_unit_tests
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    COMMENT "Running Catch2 unit tests under both Wayland and X11"
)

add_custom_target(check-valgrind
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_tests.sh --valgrind
    DEPENDS quiver_unit_tests
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    COMMENT "Running Catch2 unit tests under Valgrind Memcheck"
)

# Clang-Tidy target for static analysis
find_program(CLANG_TIDY clang-tidy)
if (CLANG_TIDY)
    add_custom_target(tidy
        COMMAND ${CLANG_TIDY}
            -p ${CMAKE_BINARY_DIR}
            ${CMAKE_SOURCE_DIR}/src/MD5.cpp
            ${CMAKE_SOURCE_DIR}/src/ImageCache.cpp
            ${CMAKE_SOURCE_DIR}/src/Preferences.cpp
            ${CMAKE_SOURCE_DIR}/src/BrowserHistory.cpp
            ${CMAKE_CURRENT_SOURCE_DIR}/test_main.cpp
            ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_md5.cpp
            ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_strnatcmp.cpp
            ${CMAKE_CURRENT_SOURCE_DIR}/unit/test_image_cache.cpp
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "Running clang-tidy static analysis"
    )
endif()

# Standalone performance and legacy test binaries (now linking quiver_core)
add_executable(test_image_decoder test_image_decoder.cpp)
target_include_directories(test_image_decoder PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_BINARY_DIR}
)
target_link_libraries(test_image_decoder PRIVATE quiver_core)

add_executable(test_video_loader test_video_loader.cpp)
target_include_directories(test_video_loader PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_BINARY_DIR}
)
target_link_libraries(test_video_loader PRIVATE quiver_core)

add_executable(test_icon_view test_icon_view.cpp)
target_include_directories(test_icon_view PRIVATE
    ${CMAKE_SOURCE_DIR}/libquiver
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_BINARY_DIR}
)
target_link_libraries(test_icon_view PRIVATE quiver_core)
