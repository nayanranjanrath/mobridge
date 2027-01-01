cmake_minimum_required(VERSION 3.22)
project(mobridge_audio_bridge LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(mobridge_audio_host audio_host.cpp)
target_include_directories(mobridge_audio_host PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../shared-bridge/include")
target_link_libraries(mobridge_audio_host PRIVATE ole32 advapi32)

add_executable(audio_ring_harness audio_ring_harness.cpp)
target_include_directories(audio_ring_harness PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../shared-bridge/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../audio-sysvad")
target_link_libraries(audio_ring_harness PRIVATE ole32)
