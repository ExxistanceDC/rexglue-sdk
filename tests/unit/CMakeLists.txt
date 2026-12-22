# Unit Tests for ReXGlue core components

add_executable(unit_tests
    test_memory.cpp
    memory/heap_allocation_test.cpp
    memory/fault_watch_test.cpp
    kernel/object_table_test.cpp
    kernel/xekeys_test.cpp
    kernel/xnet_random_test.cpp
    core/cvar_test.cpp
    core/fiber_test.cpp
    core/filesystem_test.cpp
    core/vfs_overwrite_test.cpp
    core/vfs_delete_on_close_test.cpp
    core/vfs_attribute_cache_test.cpp
    core/vfs_unlocked_open_test.cpp
    core/hash_test.cpp
    core/stream_test.cpp
    core/chrono_test.cpp
    core/clock_test.cpp
    core/wake_counter_test.cpp
    core/test_switches_test.cpp
    ui/vulkan_present_mode_test.cpp
    ui/sdl_quit_watch_test.cpp
    ui/window_close_after_quit_test.cpp
    ppc/import_function_test.cpp
    ppc/stack_test.cpp
    ppc/vector_tables_test.cpp
    system/guest_path_test.cpp
    system/achievement_manager_test.cpp
    system/function_dispatcher_test.cpp
    system/concurrent_function_map_test.cpp
    input/input_assignment_test.cpp
    input/dualsense_test.cpp
    input/wheel_layout_test.cpp
    audio/sdl_audio_driver_test.cpp
    audio/endpoint_watch_test.cpp
    audio/xma_loop_test.cpp
    audio/thread_priority_test.cpp
    codegen/codegen_writer_test.cpp
    codegen/output_partition_test.cpp
    codegen/output_stamp_test.cpp
)

target_sources(unit_tests PRIVATE
    ${PROJECT_SOURCE_DIR}/src/rexglue/ui/ui.cpp
    ${PROJECT_SOURCE_DIR}/src/rexglue/ui/progress.cpp
)

target_include_directories(unit_tests PRIVATE
    ${PROJECT_SOURCE_DIR}/include
    ${PROJECT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${PROJECT_SOURCE_DIR}/thirdparty/renderdoc  # ui/vulkan_present_mode_test.cpp: rex/ui/vulkan headers
)

target_link_libraries(unit_tests PRIVATE
    rexcodegen
    rexruntime
    Catch2::Catch2WithMain
    xxHash::xxhash  # core/hash_test.cpp includes rex/hash.h, which includes <xxhash.h>
)

# ReXApp is shipped as source for recomp projects, rather than compiled into
# rexui. Keep its SDK-consumer compilation path covered by the test build.
add_library(rexapp_compile_test OBJECT
    ${PROJECT_SOURCE_DIR}/src/ui/rex_app.cpp
)
target_link_libraries(rexapp_compile_test PRIVATE
    rexruntime
    rexui
    rexinput
    rexaudio
)
add_dependencies(unit_tests rexapp_compile_test)

# Strip Tracy/profiling instrumentation from test targets
target_compile_options(unit_tests PRIVATE
    -UTRACY_ENABLE -UREXGLUE_ENABLE_PROFILING
    -UREXGLUE_ENABLE_PERF_COUNTERS -UREXGLUE_PROFILE_GUEST_FUNCTIONS
)

set_target_properties(unit_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:rexruntime>
)
if(UNIX AND NOT APPLE)
    set_target_properties(unit_tests PROPERTIES
        INSTALL_RPATH "$ORIGIN"
        BUILD_WITH_INSTALL_RPATH ON
    )
endif()

# Discover tests
include(Catch)
catch_discover_tests(unit_tests
    TEST_PREFIX "unit."
    PROPERTIES
        LABELS "unit"
        TIMEOUT 60
)

# Kernel exports on a runtime set up in tool mode. A separate executable: a Runtime owns a guest
# Memory, and a process holds one at a time (unit_tests shares its own, test_memory.cpp).
add_executable(kernel_io_tests
    kernel/io_exports_test.cpp
)
target_include_directories(kernel_io_tests PRIVATE
    ${PROJECT_SOURCE_DIR}/include
    ${PROJECT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(kernel_io_tests PRIVATE
    rexruntime
    Catch2::Catch2WithMain
)
target_compile_options(kernel_io_tests PRIVATE
    -UTRACY_ENABLE -UREXGLUE_ENABLE_PROFILING
    -UREXGLUE_ENABLE_PERF_COUNTERS -UREXGLUE_PROFILE_GUEST_FUNCTIONS
)
set_target_properties(kernel_io_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:rexruntime>
)
if(UNIX AND NOT APPLE)
    set_target_properties(kernel_io_tests PROPERTIES
        INSTALL_RPATH "$ORIGIN"
        BUILD_WITH_INSTALL_RPATH ON
    )
endif()
catch_discover_tests(kernel_io_tests
    TEST_PREFIX "unit."
    PROPERTIES
        LABELS "unit"
        TIMEOUT 60
)

# The synchronisation exports under contention, on their own runtime in tool mode (as above).
add_executable(kernel_sync_tests
    kernel/sync_exports_test.cpp
    kernel/critical_section_test.cpp
)
target_include_directories(kernel_sync_tests PRIVATE
    ${PROJECT_SOURCE_DIR}/include
    ${PROJECT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(kernel_sync_tests PRIVATE
    rexruntime
    Catch2::Catch2WithMain
)
target_compile_options(kernel_sync_tests PRIVATE
    -UTRACY_ENABLE -UREXGLUE_ENABLE_PROFILING
    -UREXGLUE_ENABLE_PERF_COUNTERS -UREXGLUE_PROFILE_GUEST_FUNCTIONS
)
set_target_properties(kernel_sync_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:rexruntime>
)
if(UNIX AND NOT APPLE)
    set_target_properties(kernel_sync_tests PROPERTIES
        INSTALL_RPATH "$ORIGIN"
        BUILD_WITH_INSTALL_RPATH ON
    )
endif()
catch_discover_tests(kernel_sync_tests
    TEST_PREFIX "unit."
    PROPERTIES
        LABELS "unit"
        TIMEOUT 120
)
