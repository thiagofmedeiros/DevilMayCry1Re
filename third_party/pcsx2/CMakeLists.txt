# The graphics engine (GS) of PCSX2, built as a static library and linked into the game's executable.
# See ORIGIN.txt for the version; licensed GPL-3.0+ (COPYING.GPLv3). Only the Direct3D 11 renderer and the
# software reference are included; host/ replaces the parts of the PCSX2 application the GS talks to.
cmake_minimum_required(VERSION 3.21)
project(pcsx2_gs CXX C)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT TARGET cpuinfo)
    set(CPUINFO_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
    set(CPUINFO_BUILD_UNIT_TESTS OFF CACHE BOOL "" FORCE)
    set(CPUINFO_BUILD_MOCK_TESTS OFF CACHE BOOL "" FORCE)
    set(CPUINFO_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
    add_subdirectory(3rdparty/cpuinfo EXCLUDE_FROM_ALL)
endif()

file(GLOB_RECURSE PCSX2_GS_SRC CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/common/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/pcsx2/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/host/*.cpp)

# The shaders go into the executable: nothing has to be shipped next to it.
file(GLOB PCSX2_SHADERS RELATIVE ${CMAKE_CURRENT_SOURCE_DIR}/bin/resources CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/bin/resources/shaders/*/*)
set(PCSX2_BAKED "")
set(PCSX2_BAKED_MAP "static const std::map<std::string, const unsigned char*> s_baked_shaders = {\n")
foreach(shader ${PCSX2_SHADERS})
    string(MAKE_C_IDENTIFIER "${shader}" id)
    file(READ bin/resources/${shader} hex HEX)
    string(REGEX REPLACE "(..)" "0x\\1," hex "${hex}")
    string(APPEND PCSX2_BAKED "static const unsigned char ${id}[] = {${hex}0};\n")
    string(APPEND PCSX2_BAKED_MAP "{\"${shader}\", ${id}},\n")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS bin/resources/${shader})
endforeach()
file(CONFIGURE OUTPUT baked/baked_shaders.inc CONTENT "${PCSX2_BAKED}${PCSX2_BAKED_MAP}};\n" @ONLY)

add_library(pcsx2_gs STATIC ${PCSX2_GS_SRC} 3rdparty/fmt/src/format.cc 3rdparty/fmt/src/os.cc)
target_include_directories(pcsx2_gs PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR} pcsx2 pcsx2/GS 3rdparty/fmt/include 3rdparty/xbyak 3rdparty/fast_float/include
    host/sdk 3rdparty/simpleini/include 3rdparty/winwil/include 3rdparty/include 3rdparty/imgui/include 3rdparty/rapidjson/include)
target_include_directories(pcsx2_gs PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/baked)
target_include_directories(pcsx2_gs PUBLIC host/include)
target_compile_definitions(pcsx2_gs PRIVATE
    _M_X86=1 __SSE4_1__=1 _UNICODE UNICODE NOMINMAX _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS
    _SCL_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN PCSX2_GS_LIBRARY=1 BAKE_SHADERS_IN_CPP=1)
target_compile_options(pcsx2_gs PRIVATE /W2 /wd4250 /Zc:externConstexpr /Zc:__cplusplus /permissive- /Zc:preprocessor
    /utf-8 /bigobj /MP /arch:AVX2)
target_link_libraries(pcsx2_gs PRIVATE cpuinfo d3d11 dxgi d3dcompiler dxguid winmm pathcch mincore gdiplus)
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/host/gs_subtitles.cpp ${CMAKE_CURRENT_SOURCE_DIR}/host/gs_upscaler.cpp ${CMAKE_CURRENT_SOURCE_DIR}/host/gs_texture_store.cpp ${CMAKE_CURRENT_SOURCE_DIR}/host/gs_shader_warm.cpp ${CMAKE_CURRENT_SOURCE_DIR}/host/gs_movie.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
target_precompile_headers(pcsx2_gs PRIVATE $<$<COMPILE_LANGUAGE:CXX>:${CMAKE_CURRENT_SOURCE_DIR}/pcsx2/PrecompiledHeader.h>)
