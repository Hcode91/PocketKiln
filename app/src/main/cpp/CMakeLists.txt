cmake_minimum_required(VERSION 3.22.1)
project(pocketkiln_jni CXX C)

set(KILN_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../../../kiln ${CMAKE_BINARY_DIR}/kiln)

# libpocketkiln.so: JNI + analyser + the whole runtime. Recompiled game libraries link against it,
# so every runtime symbol must be exported (whole-archive).
# kiln_rt.h as a string, for building games on the phone
set(KILN_RT_HEADER ${CMAKE_CURRENT_LIST_DIR}/../../../../kiln/runtime/kiln_rt.h)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${KILN_RT_HEADER})
file(READ ${KILN_RT_HEADER} KILN_RT_H)
configure_file(${CMAKE_CURRENT_LIST_DIR}/rt_header.cpp.in ${CMAKE_BINARY_DIR}/rt_header.cpp @ONLY)

add_library(pocketkiln SHARED jni.cpp jni_game.cpp jni_xna.cpp platform_android.cpp crash.cpp ${CMAKE_BINARY_DIR}/rt_header.cpp)
target_include_directories(pocketkiln PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../../../../kiln/runtime)
target_link_libraries(pocketkiln PRIVATE
    kiln_core
    -Wl,--whole-archive kiln_runtime kiln_runtime64 kiln_runtimexna -Wl,--no-whole-archive
    Zydis EGL GLESv3 aaudio android log dl)

# ---------------------------------------------------------------- iPhone games
# libkilnios.so: the player recompiled iPhone games run on (ios/runtime, from PocketPear's Compile to
# Native). A game's library links against it. OpenAL Soft (libopenal.so) is loaded at run time.
set(IOS_RT ${CMAKE_CURRENT_LIST_DIR}/../../../../ios/runtime)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${IOS_RT}/gen_gl.py ${IOS_RT}/cpu.h)
execute_process(COMMAND ${Python3_EXECUTABLE} -I ${IOS_RT}/gen_gl.py WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
                RESULT_VARIABLE GEN_GL_RESULT)
if(NOT GEN_GL_RESULT EQUAL 0)
    message(FATAL_ERROR "gen_gl.py failed")
endif()
set(ALAC ${CMAKE_CURRENT_LIST_DIR}/../../../../third_party/alac)   # Apple Lossless decoder (Asphalt 4's music)
add_library(kilnios SHARED
    ${IOS_RT}/core.c ${IOS_RT}/libc.c ${IOS_RT}/objc.c ${IOS_RT}/foundation.c ${IOS_RT}/uikit.c ${IOS_RT}/gl.c
    ${CMAKE_BINARY_DIR}/gl_gen.c ${IOS_RT}/pvrtc.c ${IOS_RT}/threads.c ${IOS_RT}/al.c ${IOS_RT}/main.c ${IOS_RT}/text.c
    ${IOS_RT}/nib.c ${IOS_RT}/audio.c ${IOS_RT}/cf.c ${IOS_RT}/net.c ${IOS_RT}/foundation2.c ${IOS_RT}/platform_android.c
    ${IOS_RT}/neon.c ${IOS_RT}/gl2.c ${IOS_RT}/objc2.c ${IOS_RT}/blocks.c ${IOS_RT}/cxx.c ${IOS_RT}/stdcxx.c ${IOS_RT}/streams.c
    ${IOS_RT}/cg.c ${IOS_RT}/uiviews.c ${IOS_RT}/extras.c ${IOS_RT}/alac_glue.cpp ${IOS_RT}/texscale.cpp
    ${ALAC}/ALACDecoder.cpp ${ALAC}/ag_dec.c ${ALAC}/dp_dec.c ${ALAC}/matrix_dec.c ${ALAC}/ALACBitUtilities.c ${ALAC}/EndianPortable.c)
target_include_directories(kilnios PRIVATE ${IOS_RT} ${IOS_RT}/include)
target_compile_options(kilnios PRIVATE -w -O2)
target_link_options(kilnios PRIVATE -Wl,-z,max-page-size=16384)
target_link_libraries(kilnios PRIVATE EGL GLESv1_CM android log dl m z mediandk pkscalers)

# cpu.h as a string: the header an iPhone game's C is compiled against
file(READ ${IOS_RT}/cpu.h IOS_CPU_H)
configure_file(${CMAKE_CURRENT_LIST_DIR}/ios_header.cpp.in ${CMAKE_BINARY_DIR}/ios_header.cpp @ONLY)
target_sources(pocketkiln PRIVATE ${CMAKE_BINARY_DIR}/ios_header.cpp jni_ios.cpp)

# ---------------------------------------------------------------- PS Vita games
# libkilnvita.so: the player recompiled PS Vita games run on (vita/runtime): the Vita's system libraries, and
# GXM drawn with GLES 3.2 or Vulkan (gxm_vk.inc) through Vita3K's shader recompiler (GPL-2.0, third_party/vita3k) and SPIRV-Cross.
# A game's library links against it.
set(VITA_RT ${CMAKE_CURRENT_LIST_DIR}/../../../../vita/runtime)
set(TP ${CMAKE_CURRENT_LIST_DIR}/../../../../third_party)
file(GLOB VITA3K_SRC ${TP}/vita3k/src/shader/*.cpp ${TP}/vita3k/src/shader/translator/*.cpp
     ${TP}/vita3k/src/gxm/*.cpp ${TP}/vita3k/src/renderer/*.cpp)
add_library(kilnvita SHARED
    ${VITA_RT}/core.c ${VITA_RT}/kernel.c ${VITA_RT}/libc.c ${VITA_RT}/io.c ${VITA_RT}/misc.c ${VITA_RT}/nids.c
    ${VITA_RT}/platform_android.c ${IOS_RT}/neon.c ${VITA_RT}/gxm.cpp
    ${VITA3K_SRC}
    ${TP}/glslang-spirv/SPIRV/SpvBuilder.cpp ${TP}/glslang-spirv/SPIRV/SpvPostProcess.cpp
    ${TP}/glslang-spirv/SPIRV/InReadableOrder.cpp ${TP}/glslang-spirv/SPIRV/Logger.cpp
    ${TP}/glslang-spirv/SPIRV/disassemble.cpp ${TP}/glslang-spirv/SPIRV/doc.cpp
    ${TP}/spirv-cross/spirv_cross.cpp ${TP}/spirv-cross/spirv_parser.cpp ${TP}/spirv-cross/spirv_cross_parsed_ir.cpp
    ${TP}/spirv-cross/spirv_cfg.cpp ${TP}/spirv-cross/spirv_glsl.cpp
    ${TP}/fmt/src/format.cc)
target_include_directories(kilnvita PRIVATE ${VITA_RT} ${TP}/vita3k/include ${TP}/glslang-spirv ${TP}/spirv-cross
                           ${TP}/fmt/include)
target_compile_definitions(kilnvita PRIVATE NDEBUG)
target_compile_options(kilnvita PRIVATE -w -O2 $<$<COMPILE_LANGUAGE:CXX>:-std=c++23> $<$<COMPILE_LANGUAGE:C>:-std=gnu11>)
target_link_options(kilnvita PRIVATE -Wl,-z,max-page-size=16384)
target_link_libraries(kilnvita PRIVATE EGL GLESv3 vulkan android log dl m z)

# vita/runtime/cpu.h as one string (with the iPhone CPU it builds on put in its place) and vita_abi.h: the
# headers a Vita game's C is compiled against on the phone
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${VITA_RT}/cpu.h ${VITA_RT}/vita_abi.h)
file(READ ${VITA_RT}/cpu.h VITA_CPU_H)
string(REPLACE "#include \"../../ios/runtime/cpu.h\"" "${IOS_CPU_H}" VITA_CPU_H "${VITA_CPU_H}")
file(READ ${VITA_RT}/vita_abi.h VITA_ABI_H)
configure_file(${CMAKE_CURRENT_LIST_DIR}/vita_header.cpp.in ${CMAKE_BINARY_DIR}/vita_header.cpp @ONLY)
target_sources(pocketkiln PRIVATE ${CMAKE_BINARY_DIR}/vita_header.cpp jni_vita.cpp)

# ---------------------------------------------------------------- PS2 games
# libkilnps2.so: the player recompiled PS2 games run on (kiln/runtimeps2: the EE kernel, the SIF and IOP services,
# DMA, VIF, VU, the GS) with ps2_player.cpp's JNI. A game's library links against it.
add_library(kilnps2 SHARED ps2_player.cpp)
target_link_libraries(kilnps2 PRIVATE -Wl,--whole-archive kiln_runtime_ps2 -Wl,--no-whole-archive kiln_core aaudio android log dl EGL GLESv3)
target_link_options(kilnps2 PRIVATE -Wl,-z,max-page-size=16384)
# ee_rt.h and ee_mmi.h as strings: the headers a PS2 game's C is compiled against on the phone
set(PS2_RT ${CMAKE_CURRENT_LIST_DIR}/../../../../kiln/runtimeps2)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${PS2_RT}/ee_rt.h ${PS2_RT}/ee_mmi.h)
file(READ ${PS2_RT}/ee_rt.h PS2_RT_H)
file(READ ${PS2_RT}/ee_mmi.h PS2_MMI_H)
configure_file(${CMAKE_CURRENT_LIST_DIR}/ps2_header.cpp.in ${CMAKE_BINARY_DIR}/ps2_header.cpp @ONLY)
target_sources(pocketkiln PRIVATE ${CMAKE_BINARY_DIR}/ps2_header.cpp jni_ps2.cpp)

# ---------------------------------------------------------------- PS3 games
# libkilnps3.so: the player recompiled PS3 games run on (kiln/runtimeppc: PPU threads, LV2 system calls, HLE system
# modules, SPURS with the SPU interpreter, the software RSX) with ps3_player.cpp's JNI. A game's library links against
# it, so every runtime symbol is exported (whole-archive).
add_library(kilnps3 SHARED ps3_player.cpp)
target_link_libraries(kilnps3 PRIVATE -Wl,--whole-archive kiln_runtime_ps3 -Wl,--no-whole-archive kiln_core EGL GLESv3 aaudio android log dl z)
target_link_options(kilnps3 PRIVATE -Wl,-z,max-page-size=16384)
# ppu_rt.h, ppu_vmx.h and spu_rec.h as strings: the headers a PS3 game's C is compiled against on the phone
set(PS3_RT ${CMAKE_CURRENT_LIST_DIR}/../../../../kiln/runtimeppc)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${PS3_RT}/ppu_rt.h ${PS3_RT}/ppu_vmx.h ${PS3_RT}/spu_rec.h)
file(READ ${PS3_RT}/ppu_rt.h PS3_RT_H)
file(READ ${PS3_RT}/ppu_vmx.h PS3_VMX_H)
file(READ ${PS3_RT}/spu_rec.h PS3_SPU_H)
configure_file(${CMAKE_CURRENT_LIST_DIR}/ps3_header.cpp.in ${CMAKE_BINARY_DIR}/ps3_header.cpp @ONLY)
target_sources(pocketkiln PRIVATE ${CMAKE_BINARY_DIR}/ps3_header.cpp jni_ps3.cpp)

# ---------------------------------------------------------------- 64-bit Windows games
# The 64-bit runtime (kiln/runtime64) is in libpocketkiln.so too; k64_rt.h as a string for building games on the phone.
set(K64_RT ${CMAKE_CURRENT_LIST_DIR}/../../../../kiln/runtime64/k64_rt.h)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${K64_RT})
file(READ ${K64_RT} K64_RT_H)
configure_file(${CMAKE_CURRENT_LIST_DIR}/k64_header.cpp.in ${CMAKE_BINARY_DIR}/k64_header.cpp @ONLY)
target_sources(pocketkiln PRIVATE ${CMAKE_BINARY_DIR}/k64_header.cpp jni_game64.cpp)

# ---------------------------------------------------------------- Godot games
# A stand-in for the GodotSteam plugin (godot_steam_stub.cpp). Godot on Android loads a plugin library by its file
# name from the app's own libraries, so it has GodotSteam's Android release file name.
add_library(godotsteam_stub SHARED godot_steam_stub.cpp)
set_target_properties(godotsteam_stub PROPERTIES OUTPUT_NAME "godotsteam.android.template_release.arm64")
target_include_directories(godotsteam_stub PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../../../../third_party/gdextension)
target_compile_options(godotsteam_stub PRIVATE -O2 -fvisibility=hidden)
target_link_options(godotsteam_stub PRIVATE -Wl,-z,max-page-size=16384)

# ---------------------------------------------------------------- pixel-art scalers
# xBRZ (GPL-3.0, third_party/xbrz) and hqx (LGPL-2.1, third_party/hqx): the J2ME runtime's filters (libpkscale.so,
# j2me/Scaler.java) and the iPhone player's texture upscaling
set(SCALERS ${CMAKE_CURRENT_LIST_DIR}/../../../../third_party)
add_library(pkscalers STATIC ${SCALERS}/xbrz/xbrz.cpp ${SCALERS}/hqx/hq2x.c ${SCALERS}/hqx/hq3x.c ${SCALERS}/hqx/hq4x.c ${SCALERS}/hqx/init.c)
target_include_directories(pkscalers PUBLIC ${SCALERS}/xbrz ${SCALERS}/hqx)
target_compile_options(pkscalers PRIVATE -O3 -fPIC -w)
add_library(pkscale SHARED scale_jni.cpp)
target_link_libraries(pkscale PRIVATE pkscalers)
target_compile_options(pkscale PRIVATE -O2 -fvisibility=hidden)
target_link_options(pkscale PRIVATE -Wl,-z,max-page-size=16384)
