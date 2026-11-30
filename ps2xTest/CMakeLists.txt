cmake_minimum_required(VERSION 3.21)

project(ps2xTest LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(CTest)
if(BUILD_TESTING)
    add_subdirectory(gs_cache)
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

# Regression tests that build without any game code. The project also has about fifty regression
# targets that link recompiled Ape Escape 3 functions; those sources are derived from the game and are
# not part of this repository.
add_executable(ps2x_stack_regression
    src/async_stack_regression.cpp
    $<TARGET_OBJECTS:ps2_test_function_table>)
target_link_libraries(ps2x_stack_regression PRIVATE ps2_runtime)

# Offline check of the IPU model against FFmpeg; driven by reference/ipu_reference.py. Header-only: links nothing.
add_executable(ps2_ipu_reference_test src/ps2_ipu_reference_test.cpp)
target_include_directories(ps2_ipu_reference_test PRIVATE ${CMAKE_SOURCE_DIR}/ps2xRuntime/include)
target_compile_features(ps2_ipu_reference_test PRIVATE cxx_std_20)

add_executable(ae3_prot3w_regression src/ae3_prot3w_regression.cpp)
target_link_libraries(ae3_prot3w_regression PRIVATE ps2_runtime)

add_executable(ae3_missing_irq_regression src/ae3_missing_irq_regression.cpp
    $<TARGET_OBJECTS:ps2_test_function_table>)
target_link_libraries(ae3_missing_irq_regression PRIVATE ps2_runtime)
target_compile_features(ae3_missing_irq_regression PRIVATE cxx_std_20)

add_executable(ps2x_dispatch_yield_regression src/ps2x_dispatch_yield_regression.cpp
    $<TARGET_OBJECTS:ps2_test_function_table>)
target_link_libraries(ps2x_dispatch_yield_regression PRIVATE ps2_runtime)
target_compile_features(ps2x_dispatch_yield_regression PRIVATE cxx_std_20)

add_executable(ae3_host_memory_card_regression src/ae3_host_memory_card_regression.cpp
    $<TARGET_OBJECTS:ps2_test_function_table>)
target_link_libraries(ae3_host_memory_card_regression PRIVATE ps2_runtime)
target_compile_features(ae3_host_memory_card_regression PRIVATE cxx_std_20)

foreach(ae3_test IN ITEMS ps2x_stack_regression ae3_prot3w_regression)
    if(MSVC)
        target_link_options(${ae3_test} PRIVATE /STACK:8388608)
    endif()
    if(COMMAND ps2x_stage_ffmpeg_runtime_dlls)
        ps2x_stage_ffmpeg_runtime_dlls(${ae3_test})
    endif()
endforeach()
foreach(ae3_test IN ITEMS ae3_missing_irq_regression ps2x_dispatch_yield_regression
        ae3_host_memory_card_regression)
    if(COMMAND ps2x_stage_ffmpeg_runtime_dlls)
        ps2x_stage_ffmpeg_runtime_dlls(${ae3_test})
    endif()
endforeach()
add_subdirectory(${CMAKE_SOURCE_DIR}/compat/ae3_iop_responder
    ${CMAKE_CURRENT_BINARY_DIR}/ae3_legacy_iop)

option(PRINT_GENERATED_CODE "Print generated code in tests" OFF)
add_executable(ps2_pad_backend_tests src/ps2_pad_backend_tests.cpp
    ${CMAKE_SOURCE_DIR}/ps2xRuntime/src/lib/ps2_pad.cpp)
target_include_directories(ps2_pad_backend_tests PRIVATE
    ${CMAKE_SOURCE_DIR}/ps2xRuntime/include
    $<TARGET_PROPERTY:raylib,INTERFACE_INCLUDE_DIRECTORIES>)
target_compile_features(ps2_pad_backend_tests PRIVATE cxx_std_20)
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
endif()
