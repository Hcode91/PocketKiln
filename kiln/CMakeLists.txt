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
)
target_include_directories(kiln_core PUBLIC include)
target_link_libraries(kiln_core PUBLIC Zydis)

option(KILN_BUILD_TOOLS "Build host command-line tools" ON)
if(KILN_BUILD_TOOLS AND NOT ANDROID)
    add_executable(kiln-analyse tools/kiln_analyse.cpp)
    target_link_libraries(kiln-analyse PRIVATE kiln_core)
endif()
