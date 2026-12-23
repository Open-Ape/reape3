cmake_minimum_required(VERSION 3.21)

project(ps2xIOP LANGUAGES CXX)

option(PS2X_IOP_BUILD_TESTS "Build ps2xIOP emulator smoke tests" OFF)

add_library(ps2_iop STATIC
    src/card_resident.cpp
    src/ps2_path.cpp
    src/iop_module_manager.cpp
    src/iop_record.cpp
    src/iop_subsystem.cpp
    src/emulator/iop_emulator.cpp
    src/emulator/core/iop_cpu.cpp
    src/emulator/core/iop_kernel.cpp
    src/emulator/core/iop_memory.cpp
    src/emulator/devices/iop_dualshock2.cpp
    src/emulator/devices/iop_sio2.cpp
    src/emulator/devices/mechacon.cpp
    src/emulator/devices/magic_gate.cpp
    src/emulator/devices/ps2_card.cpp
    src/emulator/devices/iop_spu2.cpp
    src/emulator/services/iop_module_loader.cpp
    src/emulator/services/iop_rpc.cpp
    src/emulator/imports/iop_cdvd.cpp
    src/emulator/imports/iop_heaplib.cpp
    src/emulator/imports/iop_imports.cpp
    src/emulator/imports/iop_intrman.cpp
    src/emulator/imports/iop_ioman.cpp
    src/emulator/imports/iop_loadcore.cpp
    src/emulator/imports/iop_stdio.cpp
    src/emulator/imports/iop_sysclib.cpp
    src/emulator/imports/iop_sysmem.cpp
    src/emulator/imports/iop_timrman.cpp
    src/emulator/imports/iop_vblank.cpp
    src/modules/dbcman.cpp
    src/modules/libsd.cpp
)

option(REAPE3_DEV_LEGACY_MC "Build developer-only host card comparison service" OFF)
if(REAPE3_DEV_LEGACY_MC)
    target_sources(ps2_iop PRIVATE src/modules/mcserv.cpp)
    target_compile_definitions(ps2_iop PUBLIC REAPE3_DEV_LEGACY_MC=1)
endif()

target_compile_features(ps2_iop PUBLIC cxx_std_20)
if(WIN32)
    target_link_libraries(ps2_iop PRIVATE bcrypt)
endif()

target_include_directories(ps2_iop
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

add_library(ps2x::iop ALIAS ps2_iop)

if(PS2X_IOP_BUILD_TESTS)
    enable_testing()
    add_executable(ps2_iop_resident_tests tests/iop_resident_tests.cpp)
    target_link_libraries(ps2_iop_resident_tests PRIVATE ps2_iop)
    target_include_directories(ps2_iop_resident_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    add_test(NAME ps2_iop_resident_tests COMMAND ps2_iop_resident_tests)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME ps2_iop_resident_rebuild
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/guest/build.py" --check)
        set_tests_properties(ps2_iop_resident_rebuild PROPERTIES SKIP_RETURN_CODE 77)
    else()
        add_test(NAME ps2_iop_resident_rebuild
            COMMAND "${CMAKE_COMMAND}" -E echo "SKIP: Python interpreter not found")
        set_tests_properties(ps2_iop_resident_rebuild PROPERTIES SKIP_REGULAR_EXPRESSION "SKIP:")
    endif()

    add_executable(ps2_iop_sio2_tests tests/iop_sio2_tests.cpp)
    target_link_libraries(ps2_iop_sio2_tests PRIVATE ps2_iop)
    target_include_directories(ps2_iop_sio2_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    add_test(NAME ps2_iop_sio2_tests COMMAND ps2_iop_sio2_tests)
    add_executable(ps2_iop_emulator_tests tests/iop_emulator_tests.cpp)
    target_link_libraries(ps2_iop_emulator_tests PRIVATE ps2_iop)
    add_test(NAME ps2_iop_emulator_tests COMMAND ps2_iop_emulator_tests)

    add_executable(ps2_iop_import_tests tests/iop_import_tests.cpp)
    target_link_libraries(ps2_iop_import_tests PRIVATE ps2_iop)
    target_include_directories(ps2_iop_import_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    add_test(NAME ps2_iop_import_tests COMMAND ps2_iop_import_tests)

    add_executable(ps2_iop_compatibility_tests tests/iop_compatibility_tests.cpp)
    target_link_libraries(ps2_iop_compatibility_tests PRIVATE ps2_iop)
    add_test(NAME ps2_iop_compatibility_tests COMMAND ps2_iop_compatibility_tests)

    add_executable(ps2_iop_import_version_tests tests/iop_import_version_tests.cpp)
    target_link_libraries(ps2_iop_import_version_tests PRIVATE ps2_iop)
    target_include_directories(ps2_iop_import_version_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    add_test(NAME ps2_iop_import_version_tests COMMAND ps2_iop_import_version_tests)

endif()

install(TARGETS ps2_iop
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION bin
)

install(DIRECTORY include/
    DESTINATION include
)
