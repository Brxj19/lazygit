cmake_minimum_required(VERSION 3.20)
project(gitforge LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_executable(gitforge
    src/main.cpp
)

target_include_directories(gitforge PRIVATE src)

target_compile_options(gitforge PRIVATE
    -Wall -Wextra -Wpedantic
    $<$<CONFIG:Release>:-O3>
)

find_package(Threads REQUIRED)
target_link_libraries(gitforge PRIVATE Threads::Threads)
