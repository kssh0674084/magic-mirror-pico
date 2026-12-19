cmake_minimum_required(VERSION 3.22)
project(readback)

set(SAMPLE_SRCS
        ${CMAKE_CURRENT_LIST_DIR}/cpp/readback_file.cpp
        ${CMAKE_CURRENT_LIST_DIR}/cpp/readback_vulkan.cpp
        ${CMAKE_CURRENT_LIST_DIR}/cpp/readback_opengl.cpp
)
set(SAMPLE_DIR ${CMAKE_CURRENT_LIST_DIR}/cpp)
set(USE_SECURE_MR_UTILS ON)
set(THIRD_PARTY_DIRS ${CMAKE_CURRENT_LIST_DIR}/third_party)

include(../../base/base.cmake)

# Hardware video encoding for the streaming uplink (NDK MediaCodec).
target_link_libraries(${PROJECT_NAME} PRIVATE mediandk log jnigraphics)

# Pure image-processing hot paths; compile only this file with optimisation so the SecureMR
# framework sources (which must stay unoptimised) are unaffected.
target_sources(${PROJECT_NAME} PRIVATE ${CMAKE_CURRENT_LIST_DIR}/cpp/fast_image.cpp)
set_source_files_properties(${CMAKE_CURRENT_LIST_DIR}/cpp/fast_image.cpp PROPERTIES COMPILE_OPTIONS "-O2")
