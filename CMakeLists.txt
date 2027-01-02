cmake_minimum_required(VERSION 3.22)
project(rutis VERSION 0.26.0 LANGUAGES CXX)

include(cpp/cmake/msvc-dependencies.cmake)
include(CTest)
add_subdirectory(cpp)
