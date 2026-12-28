cmake_minimum_required(VERSION 3.22)
project(mobridge_shared_bridge LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(mobridge_shared_bridge INTERFACE)
target_include_directories(mobridge_shared_bridge INTERFACE include)

enable_testing()
add_executable(ring_buffer_test tests/ring_buffer_test.cpp)
target_link_libraries(ring_buffer_test PRIVATE mobridge_shared_bridge)
add_test(NAME ring_buffer_test COMMAND ring_buffer_test)
