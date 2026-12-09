cmake_minimum_required(VERSION 3.18)
project(pocketkiln_core CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Zydis (MIT) - x86 decoder
set(ZYDIS_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_DOXYGEN OFF CACHE BOOL "" FORCE)
set(ZYDIS_FEATURE_ENCODER OFF CACHE BOOL "" FORCE)
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../third_party/zydis ${CMAKE_BINARY_DIR}/zydis EXCLUDE_FROM_ALL)

add_library(kiln_core STATIC
    src/pe.cpp
    src/analyse.cpp
    src/recomp.cpp
    src/config.cpp
    src/ios_recomp.cpp
    src/pe64.cpp
    src/gm.cpp
    src/recomp64.cpp
)
# Testing switches (KILN_* environment variables, see include/kiln/debug_switches.h): desktop builds only.
if(NOT ANDROID)
    add_compile_definitions(KILN_DEBUG_SWITCHES)
endif()
target_include_directories(kiln_core PUBLIC include)
target_link_libraries(kiln_core PUBLIC Zydis)

option(KILN_BUILD_TOOLS "Build host command-line tools" ON)
if(KILN_BUILD_TOOLS AND NOT ANDROID)
    add_executable(kiln-analyse tools/kiln_analyse.cpp)
    target_link_libraries(kiln-analyse PRIVATE kiln_core)
    add_executable(kiln-recomp tools/kiln_recomp.cpp)
    target_link_libraries(kiln-recomp PRIVATE kiln_core)
    add_executable(kiln-ios-recomp tools/kiln_ios_recomp.cpp)
    target_link_libraries(kiln-ios-recomp PRIVATE kiln_core)
    add_executable(kiln-survey64 tools/kiln_survey64.cpp)
    target_link_libraries(kiln-survey64 PRIVATE kiln_core)
    add_executable(kiln-gm-dis tools/kiln_gm_dis.cpp)
    add_executable(kiln-recomp64 tools/kiln_recomp64.cpp)
    target_link_libraries(kiln-recomp64 PRIVATE kiln_core)
    # differential tester: runs instructions on the real CPU, so x86-64 hosts only
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
        enable_language(ASM)
        add_executable(kiln-fuzz64 tools/kiln_fuzz64.cpp tools/fuzz64_native.S runtime64/k64_cpu.cpp)
        target_include_directories(kiln-fuzz64 PRIVATE runtime64)
        target_link_libraries(kiln-fuzz64 PRIVATE kiln_core dl)
        set_target_properties(kiln-fuzz64 PROPERTIES ENABLE_EXPORTS ON)
    endif()
    target_link_libraries(kiln-gm-dis PRIVATE kiln_core)
endif()

# ---------------------------------------------------------------- runtime (Win32 / D3D9 replacement)
option(KILN_BUILD_RUNTIME "Build the game runtime" ON)
set(KILN_GL_INCLUDE "" CACHE PATH "Extra include dir with EGL/GLES3 headers (desktop builds)")
if(KILN_BUILD_RUNTIME)
    add_library(kiln_runtime STATIC
        runtime/rt_core.cpp
        runtime/rt_cpu.cpp
        runtime/rt_fiber.cpp
        runtime/rt_vec.cpp
        runtime/rt_kernel32.cpp
        runtime/rt_user32.cpp
        runtime/rt_misc.cpp
        runtime/rt_menutouch.cpp
        runtime/rt_achieve.cpp
        runtime/rt_dsound.cpp
        runtime/rt_d3d9.cpp
        runtime/rt_d3d9_shader.cpp
        runtime/rt_d3dx9.cpp
        runtime/rt_start.cpp
    )
    target_include_directories(kiln_runtime PUBLIC runtime include)
    if(KILN_GL_INCLUDE)
        target_include_directories(kiln_runtime PUBLIC ${KILN_GL_INCLUDE})
    endif()
    target_link_libraries(kiln_runtime PUBLIC kiln_core Zydis)

    # Desktop test runner: links a game library produced by kiln-recomp + clang
    set(KILN_GAME_LIB "" CACHE FILEPATH "Static library with the recompiled game (k_*.o)")
    if(KILN_GAME_LIB AND NOT ANDROID)
        find_library(EGL_LIB NAMES EGL libEGL.so.1 PATHS /usr/lib/x86_64-linux-gnu)
        find_library(GLES_LIB NAMES GLESv2 libGLESv2.so.2 PATHS /usr/lib/x86_64-linux-gnu)
        add_executable(kiln-run host/kiln_run.cpp host/platform_host.cpp)
        target_link_libraries(kiln-run PRIVATE -Wl,--start-group kiln_runtime kiln_core Zydis Zycore ${KILN_GAME_LIB} -Wl,--end-group ${EGL_LIB} ${GLES_LIB} pthread m)
    endif()
endif()
