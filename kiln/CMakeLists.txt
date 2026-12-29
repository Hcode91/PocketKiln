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
    src/cheattable.cpp
    src/modules.cpp
    src/analyse.cpp
    src/recomp.cpp
    src/config.cpp
    src/ios_recomp.cpp
    src/pe64.cpp
    src/ps5elf.cpp
    src/disc.cpp
    src/gm.cpp
    src/gm_native.cpp
    src/recomp64.cpp
    src/recomp16.cpp
    src/ps3elf.cpp
    src/recomp_ppu.cpp
    src/rpl.cpp
    src/recomp_espresso.cpp
    src/latte.cpp
    src/recomp_spu.cpp
    src/recomp_ee.cpp
    src/ps2iso.cpp
    src/modules64.cpp
    src/inno.cpp
    src/gog_rar.cpp
    src/redist.cpp
    src/is3.cpp
    src/is5.cpp
    src/upx.cpp
    src/lzh.cpp
    src/pc98disk.cpp
    src/exepack.cpp
)
# LZMA SDK decoder (public domain), for unpacking Inno Setup (GOG) installers
add_library(kiln_lzma STATIC ../third_party/lzma/LzmaDec.c ../third_party/lzma/Lzma2Dec.c)
target_include_directories(kiln_lzma PUBLIC ../third_party/lzma)
target_compile_definitions(kiln_lzma PRIVATE Z7_ST)
# Testing switches (KILN_* environment variables, see include/kiln/debug_switches.h): desktop builds only.
if(NOT ANDROID)
    add_compile_definitions(KILN_DEBUG_SWITCHES)
endif()
target_include_directories(kiln_core PUBLIC include)
# libmspack's cabinet reader (LGPL-2.1), for taking the DLLs a game needs out of its redistributable installer
add_library(kiln_mspack STATIC ../third_party/libmspack/cabd.c ../third_party/libmspack/lzxd.c ../third_party/libmspack/mszipd.c
    ../third_party/libmspack/qtmd.c ../third_party/libmspack/system.c)
target_include_directories(kiln_mspack PUBLIC ../third_party/libmspack)
target_compile_options(kiln_mspack PRIVATE -w)
# libarchive's RAR reader only (BSD licence), for older GOG installers (src/gog_rar.cpp)
set(KILN_LA ../third_party/libarchive/libarchive)
add_library(kiln_archive STATIC
    ${KILN_LA}/archive_read.c ${KILN_LA}/archive_read_support_format_rar.c ${KILN_LA}/archive_ppmd7.c
    ${KILN_LA}/archive_entry.c ${KILN_LA}/archive_string.c ${KILN_LA}/archive_util.c ${KILN_LA}/archive_check_magic.c
    ${KILN_LA}/archive_read_open_filename.c ${KILN_LA}/archive_virtual.c ${KILN_LA}/archive_string_sprintf.c
    ${KILN_LA}/archive_read_set_options.c ${KILN_LA}/archive_options.c ${KILN_LA}/archive_entry_sparse.c
    ${KILN_LA}/archive_entry_stat.c ${KILN_LA}/archive_entry_copy_stat.c ${KILN_LA}/archive_entry_xattr.c
    ${KILN_LA}/archive_acl.c ${KILN_LA}/archive_rb.c ${KILN_LA}/archive_random.c ${KILN_LA}/archive_cryptor.c
    ${KILN_LA}/archive_hmac.c ${KILN_LA}/archive_digest.c ${KILN_LA}/archive_read_support_filter_none.c
    ${KILN_LA}/archive_entry_strmode.c ${KILN_LA}/archive_crc32.c)
target_include_directories(kiln_archive PUBLIC ${KILN_LA})
target_compile_definitions(kiln_archive PRIVATE HAVE_CONFIG_H)
target_compile_options(kiln_archive PRIVATE -w)
# blast (zlib licence, Mark Adler): PKWARE DCL "implode" data, for InstallShield 3 installers (src/is3.cpp)
add_library(kiln_blast STATIC ../third_party/blast/blast.c)
target_include_directories(kiln_blast PUBLIC ../third_party/blast)
target_link_libraries(kiln_core PUBLIC Zydis kiln_lzma kiln_mspack kiln_archive kiln_blast z)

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
    add_executable(kiln-recomp16 tools/kiln_recomp16.cpp)
    add_executable(kiln-recomp-espresso tools/kiln_recomp_espresso.cpp)
    target_link_libraries(kiln-recomp-espresso PRIVATE kiln_core)
    add_executable(kiln-recomp-ppu tools/kiln_recomp_ppu.cpp)
    target_link_libraries(kiln-recomp-ppu PRIVATE kiln_core)
    add_executable(kiln-recomp-ee tools/kiln_recomp_ee.cpp)
    target_link_libraries(kiln-recomp-ee PRIVATE kiln_core)
    target_link_libraries(kiln-recomp16 PRIVATE kiln_core)
    # differential tester: runs instructions on the real CPU, so x86-64 hosts only
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
        enable_language(ASM)
        add_executable(kiln-fuzz64 tools/kiln_fuzz64.cpp tools/fuzz64_native.S runtime64/k64_cpu.cpp runtime64/k64_avx.cpp)
        target_include_directories(kiln-fuzz64 PRIVATE runtime64)
        target_link_libraries(kiln-fuzz64 PRIVATE kiln_core dl)
        set_target_properties(kiln-fuzz64 PROPERTIES ENABLE_EXPORTS ON)
    endif()
    target_link_libraries(kiln-gm-dis PRIVATE kiln_core)
    add_executable(kiln-inno tools/kiln_inno.cpp)
    target_link_libraries(kiln-inno PRIVATE kiln_core)
    add_executable(kiln-redist tools/kiln_redist.cpp)
    target_link_libraries(kiln-redist PRIVATE kiln_core)
endif()

# ---------------------------------------------------------------- runtime (Win32 / D3D9 replacement)
option(KILN_BUILD_RUNTIME "Build the game runtime" ON)
set(KILN_GL_INCLUDE "" CACHE PATH "Extra include dir with EGL/GLES3 headers (desktop builds)")
if(KILN_BUILD_RUNTIME)
    add_library(kiln_runtime STATIC
        runtime/rt_core.cpp
        runtime/rt_x86interp.cpp
        runtime/rt_unity.cpp
        runtime/rt_cheats.cpp
        runtime/rt_cpu.cpp
        runtime/rt_fiber.cpp
        runtime/rt_vec.cpp
        runtime/rt_kernel32.cpp
        runtime/rt_user32.cpp
        runtime/rt_misc.cpp
        runtime/rt_menutouch.cpp
        runtime/rt_achieve.cpp
        runtime/rt_dsound.cpp runtime/rt_ddraw.cpp runtime/rt_amstream.cpp runtime/rt_tapmenu.cpp runtime/rt_cdaudio.cpp runtime/rt_fmod3.cpp runtime/rt_xaudio2.cpp runtime/rt_glu.cpp
        runtime/rt_winsock.cpp runtime/rt_netstub.cpp
        runtime/rt_d3d9.cpp
        runtime/gl_thread.cpp
        runtime/rt_dxvk9.cpp
        runtime/rt_d3d10.cpp
        runtime/rt_steam.cpp
        runtime/rt_d3d9_shader.cpp
        runtime/rt_d3dx9.cpp
        runtime/rt_d3dx9_shader.cpp
        runtime/rt_d3dx9_effect.cpp
        runtime/rt_more.cpp
        runtime/rt_vcl.cpp
        runtime/rt_gui.cpp runtime/rt_plmpeg.c
        runtime/rt_start.cpp
    )
    target_include_directories(kiln_runtime PUBLIC runtime include)
    # GLU's tessellator (rt_glu.cpp): SGI's, as libtess2
    set(KILN_TESS ${CMAKE_CURRENT_LIST_DIR}/../third_party/libtess2)
    target_sources(kiln_runtime PRIVATE ${KILN_TESS}/Source/bucketalloc.c ${KILN_TESS}/Source/dict.c ${KILN_TESS}/Source/geom.c ${KILN_TESS}/Source/mesh.c
        ${KILN_TESS}/Source/priorityq.c ${KILN_TESS}/Source/sweep.c ${KILN_TESS}/Source/tess.c)
    target_include_directories(kiln_runtime PRIVATE ${KILN_TESS}/Include)
    target_compile_definitions(kiln_runtime PRIVATE KILN_FONT_DIR="${CMAKE_CURRENT_LIST_DIR}/../third_party/fonts")
    set_source_files_properties(runtime/rt_gui.cpp PROPERTIES OBJECT_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/../third_party/fonts/Arimo-Regular.ttf;${CMAKE_CURRENT_LIST_DIR}/../third_party/fonts/Arimo-Bold.ttf")
    target_include_directories(kiln_runtime PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../third_party/vkd3d/include)
    # Direct3D 10 (rt_d3d10.cpp) uses the 64-bit runtime's shader translator (runtime64/k64_dxbc.cpp)
    target_include_directories(kiln_runtime PRIVATE runtime64)
    # Vulkan headers for the DXVK renderer's window surface (DXVK's copy): rt_dxvk9.cpp
    target_include_directories(kiln_runtime PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../third_party/dxvk/include/vulkan/include)
    if(KILN_GL_INCLUDE)
        target_include_directories(kiln_runtime PUBLIC ${KILN_GL_INCLUDE})
    endif()
    target_link_libraries(kiln_runtime PUBLIC kiln_core Zydis)

    # DXVK (Direct3D 11 on Vulkan) for 64-bit games' DXVK renderer: libkilndxvk.so, loaded at run time when chosen
    option(KILN_DXVK "Build DXVK (libkilndxvk.so)" ON)
    if(KILN_DXVK)
        include(${CMAKE_CURRENT_LIST_DIR}/dxvk/CMakeLists.txt)
    endif()

    # 64-bit Windows games: the runtime the recompiled x86-64 code runs on
    add_library(kiln_runtime64 STATIC
        runtime64/k64_core.cpp
        runtime64/k64_cpu.cpp
        runtime64/k64_avx.cpp
        runtime64/k64_ps5.cpp
        runtime64/k64_kernel32.cpp
        runtime64/k64_user32.cpp
        runtime64/k64_misc.cpp
        runtime64/k64_d3d11.cpp
        runtime64/k64_dxbc.cpp
        runtime64/k64_audio.cpp
        runtime64/k64_steam.cpp
        runtime64/k64_winmore.cpp
        runtime64/k64_seh.cpp
        runtime64/k64_interp.cpp
        runtime64/k64_mono.cpp
        runtime64/k64_openvr.cpp
        runtime64/k64_vrhands.cpp
        runtime64/k64_dxvk.cpp
    )
    target_include_directories(kiln_runtime64 PUBLIC runtime64 runtime include)
    # Vulkan headers for the DXVK renderer's window surface (DXVK's copy)
    target_include_directories(kiln_runtime64 PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../third_party/dxvk/include/vulkan/include)
    if(KILN_GL_INCLUDE)
        target_include_directories(kiln_runtime64 PUBLIC ${KILN_GL_INCLUDE})
    endif()
    target_link_libraries(kiln_runtime64 PUBLIC kiln_core Zydis)
    # Android: custom Vulkan drivers (Turnip, Qualcomm's own) for DXVK are loaded under the system's Vulkan loader with
    # libadrenotools, as emulators do; its hook libraries go into the APK beside libpocketkiln.so
    if(ANDROID AND KILN_DXVK AND ANDROID_ABI STREQUAL "arm64-v8a")
        add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../third_party/libadrenotools ${CMAKE_BINARY_DIR}/libadrenotools)
        target_link_libraries(kiln_runtime64 PRIVATE adrenotools)
        target_compile_definitions(kiln_runtime64 PRIVATE KILN_ADRENOTOOLS=1)
        target_link_libraries(kiln_runtime PRIVATE adrenotools)
        target_compile_definitions(kiln_runtime PRIVATE KILN_ADRENOTOOLS=1)
    endif()
    set(KILN_GAME64_LIB "" CACHE FILEPATH "Static library with a recompiled 64-bit game (k64_*.o)")
    if(KILN_GAME64_LIB AND NOT ANDROID)
        find_library(EGL_LIB64 NAMES EGL libEGL.so.1 PATHS /usr/lib/x86_64-linux-gnu)
        find_library(GLES_LIB64 NAMES GLESv2 libGLESv2.so.2 PATHS /usr/lib/x86_64-linux-gnu)
        add_executable(kiln-run64 host/kiln_run64.cpp host/platform_host.cpp)
        # the whole game library: a game split over DLLs has k64_modules.c (its DLLs' tables), referenced only weakly
        target_link_libraries(kiln-run64 PRIVATE -Wl,--start-group kiln_runtime64 kiln_core Zydis Zycore
                              -Wl,--whole-archive ${KILN_GAME64_LIB} -Wl,--no-whole-archive -Wl,--end-group ${EGL_LIB64} ${GLES_LIB64} pthread m atomic dl)
    endif()

    # Desktop test runner: links a game library produced by kiln-recomp + clang
    # XNA games: the .NET runtime with PocketKiln's own XNA (kiln/xna is its C# half)
    add_library(kiln_runtimexna STATIC runtimexna/xna_host.cpp)
    target_include_directories(kiln_runtimexna PUBLIC runtimexna PRIVATE runtime)
    if(KILN_GL_INCLUDE)
        target_include_directories(kiln_runtimexna PRIVATE ${KILN_GL_INCLUDE})
    endif()
    target_link_libraries(kiln_runtimexna PUBLIC kiln_mspack)
    if(NOT ANDROID)
        find_library(EGL_LIBX NAMES EGL libEGL.so.1 PATHS /usr/lib/x86_64-linux-gnu)
        find_library(GLES_LIBX NAMES GLESv2 libGLESv2.so.2 PATHS /usr/lib/x86_64-linux-gnu)
        if(EGL_LIBX AND GLES_LIBX)   # (a machine that only builds the app has neither)
            add_executable(kiln-run-xna EXCLUDE_FROM_ALL host/kiln_run_xna.cpp host/platform_host.cpp)
            target_include_directories(kiln-run-xna PRIVATE runtime)
            target_link_libraries(kiln-run-xna PRIVATE kiln_runtimexna ${EGL_LIBX} ${GLES_LIBX} pthread m dl)
        endif()
    endif()
    set(KILN_GAME_LIB "" CACHE FILEPATH "Static library with the recompiled game (k_*.o)")
    if(KILN_GAME_LIB AND NOT ANDROID)
        find_library(EGL_LIB NAMES EGL libEGL.so.1 PATHS /usr/lib/x86_64-linux-gnu)
        find_library(GLES_LIB NAMES GLESv2 libGLESv2.so.2 PATHS /usr/lib/x86_64-linux-gnu)
        add_executable(kiln-run host/kiln_run.cpp host/platform_host.cpp)
        # the whole game library: a game split over DLLs has k_modules.c (its DLLs' tables), which nothing references
        # directly; a single-exe game has none (kiln_run.cpp's reference is weak)
        target_link_libraries(kiln-run PRIVATE -Wl,--start-group kiln_runtime kiln_runtime64 kiln_core Zydis Zycore
                              -Wl,--whole-archive ${KILN_GAME_LIB} -Wl,--no-whole-archive -Wl,--end-group ${EGL_LIB} ${GLES_LIB} pthread m)
    endif()
endif()

# PS3 runtime for recompiled PS3 games (PPU threads, LV2 system calls, HLE system modules, RSX FIFO, cellAudio)
add_library(kiln_runtime_ps3 STATIC runtimeppc/ppu_runtime.cpp runtimeppc/ppu_lv2.cpp runtimeppc/ppu_hle.cpp runtimeppc/ppu_savedata.cpp runtimeppc/ppu_trophy.cpp runtimeppc/ppu_boot.cpp runtimeppc/ppu_spu_thread.cpp
    runtimeppc/ppu_gcm.cpp runtimeppc/ppu_audio.cpp runtimeppc/ppu_movie.cpp runtimeppc/ppu_spurs.cpp runtimeppc/ppu_spurs_tasks.cpp runtimeppc/spu_interp.cpp
    runtimeppc/rsx_soft.cpp runtimeppc/rsx_gl.cpp)
target_include_directories(kiln_runtime_ps3 PUBLIC runtimeppc)
target_link_libraries(kiln_runtime_ps3 PUBLIC kiln_core)
# Desktop runner: links the game library made from kiln-recomp-ppu's output (-DKILN_PS3_GAME_LIB=/path/libgame.a)
if(NOT ANDROID AND KILN_PS3_GAME_LIB)
    add_executable(kiln-run-ps3 tools/kiln_run_ps3.cpp)
    target_link_libraries(kiln-run-ps3 PRIVATE kiln_runtime_ps3 ${KILN_PS3_GAME_LIB} kiln_core pthread EGL GLESv2)
endif()
# PS2 runtime for recompiled PS2 games (EE kernel, SIF / IOP services, DMA, VIF, VU, GS)
add_library(kiln_runtime_ps2 STATIC runtimeps2/ee_runtime.cpp runtimeps2/ee_kernel.cpp runtimeps2/ee_hw.cpp runtimeps2/iop_hle.cpp
    runtimeps2/ps2_disc.cpp runtimeps2/ps2_pad.cpp runtimeps2/ps2_boot.cpp runtimeps2/vu.cpp runtimeps2/vif.cpp runtimeps2/gs.cpp
    runtimeps2/ipu.cpp runtimeps2/mcserv.cpp runtimeps2/gs_gl.cpp runtimeps2/gs_mt.cpp runtimeps2/vk_probe.cpp)
target_include_directories(kiln_runtime_ps2 PUBLIC runtimeps2)
# OpenGOAL's reimplementation of Sony's 989snd / SCREAM sound driver (ISC, third_party/989snd), with the runtime's
# side of it (runtimeps2/scream.cpp). C++20.
set(SND989 ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/989snd)
file(GLOB SND989_SRC ${SND989}/game/sound/989snd/*.cpp ${SND989}/game/sound/common/*.cpp)
add_library(kiln_989snd STATIC ${SND989_SRC} runtimeps2/scream.cpp)
set_target_properties(kiln_989snd PROPERTIES CXX_STANDARD 20 POSITION_INDEPENDENT_CODE ON)
target_include_directories(kiln_989snd PRIVATE ${SND989} runtimeps2 include)
target_compile_options(kiln_989snd PRIVATE -include ${SND989}/prelude.h -w)
target_link_libraries(kiln_runtime_ps2 PUBLIC kiln_989snd kiln_core ${CMAKE_DL_LIBS})
# Desktop runner: links the game library made from kiln-recomp-ee's output (-DKILN_PS2_GAME_LIB=/path/libgame.a)
if(NOT ANDROID AND KILN_PS2_GAME_LIB)
    add_executable(kiln-run-ps2 tools/kiln_run_ps2.cpp)
    target_link_libraries(kiln-run-ps2 PRIVATE kiln_runtime_ps2 ${KILN_PS2_GAME_LIB} kiln_core pthread EGL GLESv2)
endif()
# kiln-gs-replay: a recording of a PS2 game's drawing (KILN_PS2_RECORD) through the software or the GPU renderer
if(NOT ANDROID)
    add_executable(kiln-gs-replay tools/kiln_gs_replay.cpp)
    target_link_libraries(kiln-gs-replay PRIVATE kiln_runtime_ps2 kiln_core pthread EGL GLESv2)
endif()
# kiln-spu-fuzz: recompiled SPU code against the SPU interpreter (needs a C compiler at run time)
if(NOT ANDROID)
    add_executable(kiln-spu-fuzz tools/kiln_spu_fuzz.cpp)
    target_compile_definitions(kiln-spu-fuzz PRIVATE KILN_RUNTIMEPPC_DIR="${CMAKE_CURRENT_SOURCE_DIR}/runtimeppc")
    target_link_libraries(kiln-spu-fuzz PRIVATE kiln_runtime_ps3 kiln_core pthread dl z EGL GLESv2)
endif()
