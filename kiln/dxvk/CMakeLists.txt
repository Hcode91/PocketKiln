# PocketKiln: DXVK (third_party/dxvk, zlib licence) built as libkilndxvk.so: Direct3D 9, Direct3D 11 and DXGI on Vulkan,
# for PC games' DXVK renderer (32-bit games' Direct3D 9 through rt_dxvk9.cpp). Native build (no Wine) with PocketKiln's window system (wsi_kiln.cpp). Its
# internal shaders are compiled to SPIR-V headers ahead of time (third_party/dxvk/generated, from glslang).
set(DXVK ${CMAKE_CURRENT_LIST_DIR}/../../third_party/dxvk)
file(GLOB_RECURSE DXVK_SRC
    ${DXVK}/src/dxvk/*.cpp ${DXVK}/src/d3d9/*.cpp ${DXVK}/src/d3d10/*.cpp ${DXVK}/src/d3d11/*.cpp ${DXVK}/src/dxgi/*.cpp
    ${DXVK}/src/util/*.cpp ${DXVK}/src/util/*.c ${DXVK}/src/spirv/*.cpp ${DXVK}/src/vulkan/*.cpp ${DXVK}/src/wsi/*.cpp
    ${DXVK}/subprojects/dxbc-spirv/dxbc/*.cpp ${DXVK}/subprojects/dxbc-spirv/ir/*.cpp ${DXVK}/subprojects/dxbc-spirv/sm3/*.cpp
    ${DXVK}/subprojects/dxbc-spirv/spirv/*.cpp ${DXVK}/subprojects/dxbc-spirv/util/*.cpp)
add_library(kilndxvk SHARED ${DXVK_SRC} ${CMAKE_CURRENT_LIST_DIR}/wsi_kiln.cpp)
set_target_properties(kilndxvk PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
configure_file(${CMAKE_CURRENT_LIST_DIR}/version.h.in ${CMAKE_CURRENT_BINARY_DIR}/dxvk_gen/version.h)
configure_file(${CMAKE_CURRENT_LIST_DIR}/buildenv.h.in ${CMAKE_CURRENT_BINARY_DIR}/dxvk_gen/buildenv.h)
target_include_directories(kilndxvk PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}/dxvk_gen ${DXVK}/generated ${DXVK}/include ${DXVK}/include/vulkan/include
    ${DXVK}/include/spirv/include ${DXVK}/include/native ${DXVK}/include/native/windows ${DXVK}/include/native/directx
    ${DXVK}/subprojects/dxbc-spirv ${DXVK}/src/dxvk)
target_compile_definitions(kilndxvk PRIVATE DXVK_WSI_KILN _FILE_OFFSET_BITS=64 DXBC_SPV_ENABLE_SM3 DXBC_SPV_ENABLE_SM5
    DXBC_SPV_ENABLE_SPIRV)
target_compile_options(kilndxvk PRIVATE -w)   # inline members stay exported: k64_dxvk names calls by symbol
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    target_compile_options(kilndxvk PRIVATE -msse -msse2 -msse3)
endif()
if(ANDROID)
  target_link_libraries(kilndxvk PRIVATE ${CMAKE_DL_LIBS} log)
else()
  target_link_libraries(kilndxvk PRIVATE ${CMAKE_DL_LIBS} pthread)
endif()
