cmake_minimum_required(VERSION 3.22.1)
project(pocketkiln_jni CXX C)

set(KILN_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../../../../kiln ${CMAKE_BINARY_DIR}/kiln)

add_library(pocketkiln SHARED jni.cpp)
target_link_libraries(pocketkiln PRIVATE kiln_core log)
