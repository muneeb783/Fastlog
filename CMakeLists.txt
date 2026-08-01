cmake_minimum_required(VERSION 3.18)
project(fastlog LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# spdlog is a baseline contender, not a dependency of the logger itself.
include(FetchContent)
FetchContent_Declare(
  spdlog
  URL https://github.com/gabime/spdlog/archive/refs/tags/v1.14.1.tar.gz
)
FetchContent_MakeAvailable(spdlog)

add_executable(bench bench/bench_main.cpp)
target_link_libraries(bench PRIVATE spdlog::spdlog)
# fastlog is header-only for now (src/fastlog_mutex.hpp); just expose the path.
target_include_directories(bench PRIVATE src)
