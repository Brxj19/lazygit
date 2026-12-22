cmake_minimum_required(VERSION 3.20)
project(gitforge LANGUAGES CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(Threads REQUIRED)

add_library(gitforge_core STATIC src/git/watcher.cpp)
target_include_directories(gitforge_core PUBLIC src)
target_compile_options(gitforge_core PUBLIC
    -Wall -Wextra -Wpedantic
    $<$<CONFIG:Release>:-O3>
)
target_link_libraries(gitforge_core PUBLIC Threads::Threads)
if(APPLE)
    target_link_libraries(gitforge_core PUBLIC "-framework CoreServices")
endif()

add_executable(gitforge src/main.cpp)
target_link_libraries(gitforge PRIVATE gitforge_core)

include(CTest)
if(BUILD_TESTING)
    add_executable(gitforge_tests tests/main.cpp tests/git_test.cpp tests/ui_test.cpp)
    target_link_libraries(gitforge_tests PRIVATE gitforge_core)
    # Split into shards so `ctest -j` can run them side by side
    set(shards 6)
    foreach(i RANGE 1 ${shards})
        math(EXPR shard "${i} - 1")
        add_test(NAME unit_${i} COMMAND gitforge_tests "" ${shard} ${shards})
    endforeach()

    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_FOUND)
        add_test(NAME end_to_end COMMAND Python3::Interpreter
            ${CMAKE_SOURCE_DIR}/tests/e2e.py $<TARGET_FILE:gitforge>)
    endif()
endif()
