cmake_minimum_required(VERSION 3.22)
project(mobridge_camera_source LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(mobridge_cam_source SHARED cam_source.cpp cam_source.def)
target_link_libraries(mobridge_cam_source PRIVATE mfplat mfuuid ole32 advapi32)

add_executable(mobridge_cam_host cam_host.cpp)
target_link_libraries(mobridge_cam_host PRIVATE mfplat mf mfuuid mfsensorgroup ole32 advapi32)
