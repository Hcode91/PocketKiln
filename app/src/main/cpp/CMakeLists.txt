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
    -Wl,--whole-archive kiln_runtime -Wl,--no-whole-archive
    Zydis EGL GLESv3 aaudio android log dl)
