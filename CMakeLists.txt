cmake_minimum_required(VERSION 3.21)
project(DevilMayCry1Re CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# PS2Recomp runtime (recompiler/analyzer are built separately; tests/studio not needed)
set(PS2X_BUILD_TEST OFF CACHE BOOL "" FORCE)
set(PS2X_BUILD_STUDIO OFF CACHE BOOL "" FORCE)
set(PS2X_BUILD_RECOMP OFF CACHE BOOL "" FORCE)
set(PS2X_BUILD_ANALYZER OFF CACHE BOOL "" FORCE)
# Call tracing (on by default there) puts a check at the start and end of every recompiled function.
option(DMC1_TRACE_BUILD "Build with PS2Recomp's call tracing" OFF)
set(PS2X_ENABLE_AGRESSIVE_LOGS ${DMC1_TRACE_BUILD} CACHE BOOL "" FORCE)
# PCSX2's graphics engine (static library, part of the program)
if(WIN32)
    add_subdirectory(third_party/pcsx2)
endif()
add_subdirectory(third_party/PS2Recomp)

set(DMC1_GEN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/recomp/gen")
if(NOT EXISTS "${DMC1_GEN_DIR}/register_functions.cpp")
    message(FATAL_ERROR "Generated code missing. Run: tools/build_recomp.ps1 (ps2_recomp recomp/analyzed.toml)")
endif()

file(GLOB DMC1_GEN_SRC CONFIGURE_DEPENDS "${DMC1_GEN_DIR}/*.cpp")
file(GLOB DMC1_GAME_SRC CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/game/*.cpp")
# Ahead-of-time compiled VU1 microcode (tools/gen_vu1_aot.py)
file(GLOB DMC1_VU1_SRC CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/recomp/vu1/*.cpp")

# The recompiled game code is its own static library: editing the launcher, cheats or runtime never
# recompiles it, and it gets its own (lighter) optimisation settings.
add_library(dmc1_gen STATIC ${DMC1_GEN_SRC})
target_include_directories(dmc1_gen PUBLIC "${DMC1_GEN_DIR}")
target_link_libraries(dmc1_gen PUBLIC ps2_runtime)
# Compiled in groups of about 40 files. The group comes from the file's name, not its place in the list, so
# adding or removing a generated file recompiles its own group and not every group after it.
foreach(src ${DMC1_GEN_SRC})
    get_filename_component(name "${src}" NAME)
    string(MD5 hash "${name}")
    string(SUBSTRING "${hash}" 0 2 group) # 00..ff
    list(APPEND DMC1_UNITY_${group} "${src}")
    list(APPEND DMC1_UNITY_IDS ${group})
endforeach()
list(REMOVE_DUPLICATES DMC1_UNITY_IDS)
foreach(group ${DMC1_UNITY_IDS})
    set_source_files_properties(${DMC1_UNITY_${group}} PROPERTIES UNITY_GROUP "g${group}")
endforeach()
set_target_properties(dmc1_gen PROPERTIES
    UNITY_BUILD ON
    UNITY_BUILD_MODE GROUP)
target_precompile_headers(dmc1_gen PRIVATE
    third_party/PS2Recomp/ps2xRuntime/include/ps2_runtime_macros.h
    third_party/PS2Recomp/ps2xRuntime/include/ps2_runtime.h
    "${DMC1_GEN_DIR}/ps2_recompiled_stubs.h"
    third_party/PS2Recomp/ps2xRuntime/include/ps2_syscalls.h
    third_party/PS2Recomp/ps2xRuntime/include/ps2_stubs.h)
if(MSVC)
    # Generated functions are huge and straight-line: full /O2 + aggressive inlining costs far more
    # build time than it returns at runtime. /O1 /Ob1 keeps the code fast (60 fps with headroom).
    # /MP compiles several groups at once (how many: CL_MPCount, see tools/build.sh); one code generation
    # thread each, since the groups already fill the processor. The optimiser's time grows much faster than
    # the size of a function: two of a group's 670 functions took two thirds of its time. The /d2 switch makes
    # it skip its costliest passes for the few huge ones (30 s -> 13 s for such a group, same size of code).
    target_compile_options(dmc1_gen PRIVATE /bigobj /FS /MP /cgthreads1 /d2ReducedOptimizeHugeFunctions
        $<$<CONFIG:Release,RelWithDebInfo>:/O1 /Ob1>)
endif()

add_executable(dmc1_recomp ${DMC1_GAME_SRC} ${DMC1_VU1_SRC})
target_include_directories(dmc1_recomp PRIVATE game)
target_link_libraries(dmc1_recomp PRIVATE dmc1_gen ps2_runtime)
set_target_properties(dmc1_recomp PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/build/$<CONFIG>")
if(MSVC)
    target_compile_options(dmc1_recomp PRIVATE /bigobj /FS)
endif()
ps2x_stage_ffmpeg_runtime_dlls(dmc1_recomp)

# Optional: emit symbols for the VU1 core so native profilers can name hot code.
option(DMC1_PROFILE_SYMBOLS "Generate a PDB for profiling" OFF)
if(MSVC AND DMC1_PROFILE_SYMBOLS)
    set_source_files_properties(
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/PS2Recomp/ps2xRuntime/src/lib/vu/ps2_vu1_core.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/PS2Recomp/ps2xRuntime/src/lib/vu/ps2_vu1_fast.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/PS2Recomp/ps2xRuntime/src/lib/ps2_memory.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/PS2Recomp/ps2xRuntime/src/lib/ps2_vif1_interpreter.cpp"
        DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/third_party/PS2Recomp/ps2xRuntime"
        PROPERTIES COMPILE_OPTIONS "/Zi")
    target_link_options(dmc1_recomp PRIVATE /DEBUG /OPT:REF /OPT:ICF)
    set_source_files_properties(${DMC1_VU1_SRC} PROPERTIES COMPILE_OPTIONS "/Zi")
endif()

# everything the launcher and runtime look for next to the program
add_custom_command(TARGET dmc1_recomp POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/shaders" "$<TARGET_FILE_DIR:dmc1_recomp>/shaders"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/ai" "$<TARGET_FILE_DIR:dmc1_recomp>/ai"
    COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_CURRENT_SOURCE_DIR}/tools/upscale_videos.py" "$<TARGET_FILE_DIR:dmc1_recomp>/tools/upscale_videos.py"
    COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_CURRENT_SOURCE_DIR}/tools/seedvr2_run.py" "${CMAKE_CURRENT_SOURCE_DIR}/tools/memory_guard.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/make_textures.py" "${CMAKE_CURRENT_SOURCE_DIR}/tools/game_textures.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/paintings.py" "${CMAKE_CURRENT_SOURCE_DIR}/tools/digits.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/pcsx2/pcsx2/GS/GSTables.cpp" "$<TARGET_FILE_DIR:dmc1_recomp>/tools"
    VERBATIM)
