cmake_minimum_required(VERSION 3.20)
project(SwitchOSEmu C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

find_package(SDL2 REQUIRED)
find_package(Threads REQUIRED)
find_path(LZ4_INCLUDE_DIR lz4.h REQUIRED)
find_library(LZ4_LIBRARY NAMES lz4 REQUIRED)

add_executable(switchos_emu
    src/main.c
    src/cpu/arm64.c
    src/hw/memory.c
    src/hw/gpu_mapping.c
    src/hw/maxwell.c
    src/hw/maxwell_draw.c
    src/hw/surface.c
    src/hw/tegra_x1.c
    src/hw/display.c
    src/boot/boot.c
    src/boot/bntx.c
    src/boot/kip.c
    src/boot/kernel.c
    src/boot/content.c
    src/boot/program.c
    src/boot/shared_font.c
    src/boot/loader_probe.c
)

target_include_directories(switchos_emu PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${SDL2_INCLUDE_DIRS}
    ${LZ4_INCLUDE_DIR}
)

target_link_libraries(switchos_emu PRIVATE ${SDL2_LIBRARIES} ${LZ4_LIBRARY} Threads::Threads m)

target_compile_options(switchos_emu PRIVATE -Wall -Wextra -Wpedantic)

include(CTest)
if(BUILD_TESTING)
    add_executable(address_translation_test tests/address_translation.c src/cpu/arm64.c src/hw/memory.c)
    target_include_directories(address_translation_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
    target_link_libraries(address_translation_test PRIVATE m)
    add_test(NAME address_translation COMMAND address_translation_test)
    add_executable(simd_memory_test tests/simd_memory.c src/cpu/arm64.c src/hw/memory.c)
    target_include_directories(simd_memory_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
    target_link_libraries(simd_memory_test PRIVATE m)
    add_test(NAME simd_memory COMMAND simd_memory_test)
    add_executable(gpu_mapping_test tests/gpu_mapping.c src/hw/gpu_mapping.c)
    target_include_directories(gpu_mapping_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
    add_test(NAME gpu_mapping COMMAND gpu_mapping_test)
    add_executable(shared_font_test tests/shared_font.c src/boot/shared_font.c)
    target_include_directories(shared_font_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
    add_test(NAME shared_font COMMAND shared_font_test)
    add_executable(maxwell_test tests/maxwell.c src/hw/maxwell.c src/hw/maxwell_draw.c src/hw/surface.c)
    target_link_libraries(maxwell_test PRIVATE m)
    target_include_directories(maxwell_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
    add_test(NAME maxwell COMMAND maxwell_test)
    add_executable(surface_test tests/surface.c src/hw/surface.c)
    target_include_directories(surface_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
    add_test(NAME surface COMMAND surface_test)
endif()
