# The OHRRPGCE player (Game) for 64-bit Android, from its FreeBASIC sources transpiled to C (build_ohrrpgce.sh),
# with FreeBASIC's runtime library, on SDL2 and SDL2_mixer. Built as libohrrpgce.so, which OhrGameActivity loads.
cmake_minimum_required(VERSION 3.18)
project(ohrrpgce C CXX)
set(TX "" CACHE PATH "the engine's transpiled sources")
set(FBLIB "" CACHE PATH "FreeBASIC's runtime library for android-aarch64")
set(SDLPFX "" CACHE PATH "SDL2's install folder")
set(MIXLIB "" CACHE FILEPATH "libSDL2_mixer.so")

file(GLOB SRC ${TX}/*.c ${TX}/*.cpp ${TX}/lib/*.c ${TX}/lib/*.cpp ${TX}/fb/*.c)
add_library(ohrrpgce SHARED ${SRC} kiln_ohr_main.c ohr_android_shim.c)
target_include_directories(ohrrpgce PRIVATE ${TX} ${TX}/fb ${TX}/lib ${SDLPFX}/include ${SDLPFX}/include/SDL2)
# the transpiled code is full of harmless warnings; the flags are the ones the engine's own build gives (cflags.txt)
target_compile_options(ohrrpgce PRIVATE -w -O2 -fwrapv -frounding-math -ffunction-sections -fdata-sections
                       -fno-omit-frame-pointer -DFBCVERSION=1200)
target_link_options(ohrrpgce PRIVATE -Wl,--gc-sections -Wl,-z,max-page-size=16384)
target_link_libraries(ohrrpgce PRIVATE ${FBLIB}/fbrt0pic.o ${FBLIB}/libfbmtpic.a ${SDLPFX}/lib/libSDL2.so ${MIXLIB}
                      log m dl)
