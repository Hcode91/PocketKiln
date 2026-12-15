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

add_library(pocketkiln SHARED jni.cpp jni_game.cpp platform_android.cpp crash.cpp ${CMAKE_BINARY_DIR}/rt_header.cpp)
target_include_directories(pocketkiln PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../../../../kiln/runtime)
target_link_libraries(pocketkiln PRIVATE
    kiln_core
    -Wl,--whole-archive kiln_runtime kiln_runtime64 -Wl,--no-whole-archive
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
add_library(kilnios SHARED
    ${IOS_RT}/core.c ${IOS_RT}/libc.c ${IOS_RT}/objc.c ${IOS_RT}/foundation.c ${IOS_RT}/uikit.c ${IOS_RT}/gl.c
    ${CMAKE_BINARY_DIR}/gl_gen.c ${IOS_RT}/pvrtc.c ${IOS_RT}/threads.c ${IOS_RT}/al.c ${IOS_RT}/main.c ${IOS_RT}/text.c
    ${IOS_RT}/nib.c ${IOS_RT}/audio.c ${IOS_RT}/cf.c ${IOS_RT}/net.c ${IOS_RT}/foundation2.c ${IOS_RT}/platform_android.c
    ${IOS_RT}/neon.c ${IOS_RT}/gl2.c ${IOS_RT}/objc2.c ${IOS_RT}/blocks.c ${IOS_RT}/cxx.c ${IOS_RT}/streams.c
    ${IOS_RT}/cg.c ${IOS_RT}/uiviews.c ${IOS_RT}/extras.c)
target_include_directories(kilnios PRIVATE ${IOS_RT} ${IOS_RT}/include)
target_compile_options(kilnios PRIVATE -w -O2)
target_link_options(kilnios PRIVATE -Wl,-z,max-page-size=16384)
target_link_libraries(kilnios PRIVATE EGL GLESv1_CM android log dl m z)

# cpu.h as a string: the header an iPhone game's C is compiled against
file(READ ${IOS_RT}/cpu.h IOS_CPU_H)
configure_file(${CMAKE_CURRENT_LIST_DIR}/ios_header.cpp.in ${CMAKE_BINARY_DIR}/ios_header.cpp @ONLY)
target_sources(pocketkiln PRIVATE ${CMAKE_BINARY_DIR}/ios_header.cpp jni_ios.cpp)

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
