find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
set(card_devices ../ps2xIOP/src/emulator/devices)
add_library(ps2_iop_hw STATIC machine.cpp mapping.cpp bus.cpp memory.cpp
    ${card_devices}/ps2_card.cpp ${card_devices}/magic_gate.cpp)
target_include_directories(ps2_iop_hw PUBLIC ../ps2xIOP/include)
if(WIN32)
    target_link_libraries(ps2_iop_hw PRIVATE bcrypt)
endif()
target_compile_features(ps2_iop_hw PUBLIC cxx_std_20)
target_include_directories(ps2_iop_hw PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
if(MSVC)
    target_compile_options(ps2_iop_hw PUBLIC /W4 /WX)
else()
    target_compile_options(ps2_iop_hw PUBLIC -Wall -Wextra -Wpedantic -Werror)
endif()

add_custom_command(OUTPUT guest.cpp
    COMMAND Python3::Interpreter -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/guest.py"
            "${CMAKE_CURRENT_BINARY_DIR}/guest.cpp"
    DEPENDS tests/guest.py emit.py ee.py irx.py media.py VERBATIM)
add_executable(strict_native tests/native.cpp guest.cpp)
target_link_libraries(strict_native PRIVATE ps2_iop_hw)
add_test(NAME strict_native COMMAND strict_native)

add_custom_target(ps2xIopRecomp
    COMMAND Python3::Interpreter -B "${CMAKE_CURRENT_SOURCE_DIR}/offline.py" --help
    VERBATIM)
add_test(NAME strict_setup COMMAND Python3::Interpreter -B -m unittest discover
    "${CMAKE_CURRENT_SOURCE_DIR}/tests")
