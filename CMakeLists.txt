cmake_minimum_required(VERSION 3.20)
project(SwitchOSEmu C CXX)

# Arm astc-encoder 5.2.0, decoder-only sources.
file(GLOB ASTC_SOURCES CONFIGURE_DEPENDS third_party/astcenc/*.cpp)
add_library(astc_decoder STATIC src/hw/astc_block.cpp ${ASTC_SOURCES})
target_compile_features(astc_decoder PRIVATE cxx_std_14)
target_compile_definitions(astc_decoder PRIVATE ASTCENC_DECOMPRESS_ONLY)
target_include_directories(astc_decoder PRIVATE include third_party/astcenc)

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
    src/boot/setup_timezone.c
    src/boot/romfs_reader.c
    src/boot/setup_state.c
    src/boot/setup_eula.c
    src/boot/setup_applets.c
    src/boot/setup_profile.c
    src/boot/loader_probe.c
)

set(profile_icon_header "")
foreach(icon star heart sun)
    set(icon_file "${CMAKE_CURRENT_SOURCE_DIR}/src/hw/setup_icons/${icon}.jpg")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${icon_file}")
    file(READ "${icon_file}" icon_bytes HEX)
    string(REGEX REPLACE "(..)" "0x\\1," icon_bytes "${icon_bytes}")
    string(APPEND profile_icon_header "static const u8 setup_${icon}[] = {${icon_bytes}};\n")
endforeach()
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/setup_profile_icons.h" "${profile_icon_header}")
target_include_directories(switchos_emu PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")

if(APPLE)
    enable_language(OBJC)
    target_sources(switchos_emu PRIVATE src/hw/setup_profile_mac.m src/hw/setup_eula_mac.m src/hw/metal_gpu.m)
    set_source_files_properties(src/hw/setup_profile_mac.m src/hw/setup_eula_mac.m src/hw/metal_gpu.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(switchos_emu PRIVATE "-framework AppKit" "-framework Metal" "-framework Foundation")
else()
    target_sources(switchos_emu PRIVATE src/hw/setup_profile_sdl.c src/hw/metal_gpu_stub.c)
endif()

target_include_directories(switchos_emu PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${SDL2_INCLUDE_DIRS}
    ${LZ4_INCLUDE_DIR}
)

target_link_libraries(switchos_emu PRIVATE astc_decoder ${SDL2_LIBRARIES} ${LZ4_LIBRARY} Threads::Threads m)

target_compile_options(switchos_emu PRIVATE -Wall -Wextra -Wpedantic)

include(CTest)
if(BUILD_TESTING)
    add_executable(setup_profile_test tests/setup_profile.c src/boot/setup_profile.c)
    target_include_directories(setup_profile_test PRIVATE include "${CMAKE_CURRENT_BINARY_DIR}")
    add_test(NAME setup_profile COMMAND setup_profile_test)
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
    add_executable(setup_state_test tests/setup_state.c src/boot/setup_state.c)
    target_include_directories(setup_state_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
    add_test(NAME setup_state COMMAND setup_state_test)
    add_executable(setup_timezone_test tests/setup_timezone.c src/boot/setup_timezone.c src/boot/romfs_reader.c)
    target_include_directories(setup_timezone_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
    add_test(NAME setup_timezone COMMAND setup_timezone_test)
    add_executable(shared_font_test tests/shared_font.c src/boot/shared_font.c)
    target_include_directories(shared_font_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
    add_test(NAME shared_font COMMAND shared_font_test)
    add_executable(maxwell_test tests/maxwell.c src/hw/maxwell.c src/hw/maxwell_draw.c src/hw/surface.c)
    target_link_libraries(maxwell_test PRIVATE astc_decoder m)
    if(APPLE)
        target_sources(maxwell_test PRIVATE src/hw/metal_gpu.m)
        set_source_files_properties(src/hw/metal_gpu.m PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        target_link_libraries(maxwell_test PRIVATE "-framework Metal" "-framework Foundation")
    else()
        target_sources(maxwell_test PRIVATE src/hw/metal_gpu_stub.c)
    endif()
    target_include_directories(maxwell_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
    add_test(NAME maxwell COMMAND maxwell_test)
    add_executable(surface_test tests/surface.c src/hw/surface.c)
    target_include_directories(surface_test PRIVATE ${CMAKE_SOURCE_DIR}/include)
    add_test(NAME surface COMMAND surface_test)
endif()
