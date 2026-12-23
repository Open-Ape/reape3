cmake_minimum_required(VERSION 3.21)

project(ps2xTest LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(CTest)
if(BUILD_TESTING)
    add_subdirectory(gs_cache)
    if(WIN32)
        add_executable(card_image_tests src/card_image_tests.cpp)
        target_include_directories(card_image_tests PRIVATE ${CMAKE_SOURCE_DIR}/ps2xRuntime/src/lib)
        target_link_libraries(card_image_tests PRIVATE ps2_runtime)
        add_test(NAME card_image_tests COMMAND card_image_tests)
        if(NOT REAPE3_DEV_LEGACY_MC)
            add_executable(card_guest_tests src/card_guest_tests.cpp)
            target_include_directories(card_guest_tests PRIVATE ${CMAKE_SOURCE_DIR}/ps2xRuntime/src/lib)
            target_link_libraries(card_guest_tests PRIVATE ps2_runtime)
            add_test(NAME card_guest_tests COMMAND card_guest_tests)
            set_tests_properties(card_guest_tests PROPERTIES SKIP_RETURN_CODE 77)
        endif()
        set(card_tools "${CMAKE_SOURCE_DIR}/ps2xRuntime/tools/card")
        add_executable(card_maintenance_tests src/card_maintenance_tests.cpp
            "${card_tools}/legacy_snapshot.cpp")
        target_include_directories(card_maintenance_tests PRIVATE
            ${CMAKE_SOURCE_DIR}/ps2xRuntime/src/lib "${card_tools}")
        target_link_libraries(card_maintenance_tests PRIVATE ps2_runtime)
        add_test(NAME card_maintenance_tests COMMAND card_maintenance_tests)
    endif()
endif()

# Static library with test logic (no main), used by ps2xStudio
add_library(ps2_test_function_table OBJECT
    src/test_function_table.cpp
)

target_include_directories(ps2_test_function_table PRIVATE
    ${CMAKE_SOURCE_DIR}/ps2xRuntime/include
    ${CMAKE_SOURCE_DIR}/ps2xIOP/include
)

add_library(ps2_test_lib STATIC
    src/code_generator_tests.cpp
    src/r5900_decoder_tests.cpp
    src/elf_analyzer_tests.cpp
    src/pad_input_tests.cpp
    src/ps2_runtime_io_tests.cpp
    src/ps2_runtime_kernel_tests.cpp
    src/ps2_runtime_interrupt_tests.cpp
    src/ps2_memory_tests.cpp
    src/ps2_vu1_tests.cpp
    src/ps2_vu_tests.cpp
    src/ps2_gs_tests.cpp
    src/ps2_iop_tests.cpp
    src/ps2_iop_spu2_tests.cpp
    src/ps2_iop_rpc_loopstack_tests.cpp
    src/ps2_iop_alloc_sif_tests.cpp
    src/ps2_sif_rpc_tests.cpp
    src/ps2_sif_dma_tests.cpp
    src/ps2_recompiler_tests.cpp
    src/ps2_runtime_expansion_tests.cpp
    src/ps2_float_semantics_tests.cpp
)

target_include_directories(ps2_test_lib PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/ps2xRecomp/include
    ${CMAKE_SOURCE_DIR}/ps2xAnalyzer/include
    ${CMAKE_SOURCE_DIR}/ps2xRuntime/include
    ${CMAKE_SOURCE_DIR}/ps2xRuntime/src/lib
)

target_link_libraries(ps2_test_lib PRIVATE
    ps2_recomp_lib
    ps2_analyzer_lib
    ps2_runtime
    ps2_iop
)

if(UNIX AND NOT APPLE)
    target_link_libraries(ps2_test_lib PRIVATE ${CMAKE_DL_LIBS})
endif()

add_executable(ps2x_tests
    src/main.cpp
    $<TARGET_OBJECTS:ps2_test_function_table>
)

# These fixtures provide their own inputs and need no generated game code.
add_executable(ps2x_stack_regression src/async_stack_regression.cpp
    $<TARGET_OBJECTS:ps2_test_function_table>)
add_executable(ps2x_vif1_owner_regression src/vif1_owner_regression.cpp
    $<TARGET_OBJECTS:ps2_test_function_table>)
target_link_libraries(ps2x_vif1_owner_regression PRIVATE ps2_runtime)
if(COMMAND ps2x_stage_ffmpeg_runtime_dlls)
    ps2x_stage_ffmpeg_runtime_dlls(ps2x_vif1_owner_regression)
endif()
if(BUILD_TESTING)
    foreach(threaded IN ITEMS 0 1)
        add_test(NAME vif1_owner_${threaded} COMMAND ps2x_vif1_owner_regression)
        set_tests_properties(vif1_owner_${threaded} PROPERTIES
            ENVIRONMENT "PS2X_VIF1_DEFER=1;PS2X_VIF1_THREAD=${threaded}")
    endforeach()
endif()
add_executable(ps2x_vif1_stall_regression src/vif1_stall_regression.cpp
    $<TARGET_OBJECTS:ps2_test_function_table>)
if(BUILD_TESTING)
    foreach(threaded IN ITEMS 0 1)
        add_test(NAME vif1_stall_deferred_${threaded} COMMAND ps2x_vif1_stall_regression)
        set_tests_properties(vif1_stall_deferred_${threaded} PROPERTIES
            ENVIRONMENT "PS2X_VIF1_DEFER=1;PS2X_VIF1_THREAD=${threaded}")
    endforeach()
endif()
add_executable(ps2x_dispatch_yield_regression src/ps2x_dispatch_yield_regression.cpp
    $<TARGET_OBJECTS:ps2_test_function_table>)
add_executable(ae3_missing_irq_regression src/ae3_missing_irq_regression.cpp
    $<TARGET_OBJECTS:ps2_test_function_table>)
if(REAPE3_DEV_LEGACY_MC)
    add_executable(ae3_host_memory_card_regression src/ae3_host_memory_card_regression.cpp
        $<TARGET_OBJECTS:ps2_test_function_table>)
    set(legacy_card_test ae3_host_memory_card_regression)
endif()
add_executable(ae3_prot3w_regression src/ae3_prot3w_regression.cpp)
foreach(regression IN ITEMS ps2x_stack_regression ps2x_dispatch_yield_regression ps2x_vif1_stall_regression
        ae3_missing_irq_regression ${legacy_card_test} ae3_prot3w_regression)
    target_link_libraries(${regression} PRIVATE ps2_runtime)
    if(BUILD_TESTING)
        add_test(NAME ${regression} COMMAND ${regression})
    endif()
    if(COMMAND ps2x_stage_ffmpeg_runtime_dlls)
        ps2x_stage_ffmpeg_runtime_dlls(${regression})
    endif()
endforeach()
if(MSVC)
    target_link_options(ps2x_stack_regression PRIVATE /STACK:8388608)
    target_link_options(ae3_prot3w_regression PRIVATE /STACK:8388608)
endif()

# Private generated-kernel coverage needs a matching local VU1 image and entry PC.
add_executable(ps2x_vu1_assignment_regression EXCLUDE_FROM_ALL src/vu1_assignment_regression.cpp
    $<TARGET_OBJECTS:ps2_test_function_table>)
target_link_libraries(ps2x_vu1_assignment_regression PRIVATE ps2_runtime)
if(COMMAND ps2x_stage_ffmpeg_runtime_dlls)
    ps2x_stage_ffmpeg_runtime_dlls(ps2x_vu1_assignment_regression)
endif()

# The offline comparison script supplies synthetic MPEG and reference frames.
set(PS2X_IPU_DIR ${CMAKE_SOURCE_DIR}/ps2xRuntime/src/lib/ipu)
add_library(ps2_ipu_chip STATIC EXCLUDE_FROM_ALL ${PS2X_IPU_DIR}/codes.cpp ${PS2X_IPU_DIR}/ipu.cpp ${PS2X_IPU_DIR}/picture.cpp)
target_include_directories(ps2_ipu_chip PUBLIC ${PS2X_IPU_DIR} ${CMAKE_SOURCE_DIR}/ps2xRuntime/src/lib)
target_compile_features(ps2_ipu_chip PUBLIC cxx_std_20)
add_executable(ps2_ipu_reference_test EXCLUDE_FROM_ALL src/ps2_ipu_reference_test.cpp)
target_link_libraries(ps2_ipu_reference_test PRIVATE ps2_ipu_chip)
# The chip's own tests need no reference and no data: they encode their streams themselves.
add_executable(ps2_ipu_chip_test src/ipu/chip.cpp)
target_link_libraries(ps2_ipu_chip_test PRIVATE ps2_ipu_chip)
if(BUILD_TESTING)
    add_test(NAME ps2_ipu_chip_test COMMAND ps2_ipu_chip_test)
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/ae3_regressions.local.cmake" OPTIONAL)
add_subdirectory(${CMAKE_SOURCE_DIR}/compat/ae3_iop_responder
    ${CMAKE_CURRENT_BINARY_DIR}/ae3_legacy_iop)

option(PRINT_GENERATED_CODE "Print generated code in tests" OFF)
add_executable(ps2_pad_backend_tests src/ps2_pad_backend_tests.cpp
    ${CMAKE_SOURCE_DIR}/ps2xRuntime/src/lib/ps2_pad.cpp)
target_include_directories(ps2_pad_backend_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/ps2xRuntime/include
    $<TARGET_PROPERTY:raylib,INTERFACE_INCLUDE_DIRECTORIES>)
target_compile_features(ps2_pad_backend_tests PRIVATE cxx_std_20)
if(BUILD_TESTING)
    add_test(NAME ps2_pad_backend_tests COMMAND ps2_pad_backend_tests)
    add_test(NAME minitest_unknown_suite COMMAND ps2x_tests)
    set_tests_properties(minitest_unknown_suite PROPERTIES
        ENVIRONMENT "PS2X_TEST_SUITE=__no_such_suite__" WILL_FAIL TRUE)
endif()
if(PRINT_GENERATED_CODE)

    target_compile_definitions(ps2x_tests PRIVATE PRINT_GENERATED_CODE)
    target_compile_definitions(ps2_test_lib PRIVATE PRINT_GENERATED_CODE)
endif()

target_include_directories(ps2x_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/ps2xRecomp/include
    ${CMAKE_SOURCE_DIR}/ps2xAnalyzer/include
    ${CMAKE_SOURCE_DIR}/ps2xRuntime/include
)

target_link_libraries(ps2x_tests PRIVATE
    ps2_test_lib
    ps2_recomp_lib
    ps2_analyzer_lib
    ps2_runtime
)

# VU/GS tests intentionally instantiate large interpreter state.
# Windows executables default to a much smaller stack than Linux, and
# sanitizer/debug instrumentation can push these test frames over 1 MiB.
if(MSVC)
    target_link_options(ps2x_tests PRIVATE "/STACK:8388608")
elseif(MINGW)
    target_link_options(ps2x_tests PRIVATE "--stack,8388608")
endif()

if(COMMAND ps2x_stage_ffmpeg_runtime_dlls)
    ps2x_stage_ffmpeg_runtime_dlls(ps2x_tests)
endif()

include("${CMAKE_SOURCE_DIR}/ps2xRuntime/cmake/ReleaseMode.cmake")

if(CMAKE_BUILD_TYPE STREQUAL "Release" OR CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo")
    EnableFastReleaseMode(ps2_test_lib)
    EnableFastReleaseMode(ps2x_tests)
    # The runtime is then a library for link time optimization. With clang on Linux a program that uses it has to be linked the
    # same way.
    if(IPO_SUPPORTED)
        foreach(program IN ITEMS ps2x_stack_regression ps2x_vif1_owner_regression ps2x_vif1_stall_regression
                ps2x_dispatch_yield_regression ps2x_vu1_assignment_regression ae3_missing_irq_regression ${legacy_card_test}
                ae3_prot3w_regression)
            set_property(TARGET ${program} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
        endforeach()
    endif()
endif()
