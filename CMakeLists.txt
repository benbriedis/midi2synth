# SPDX-FileCopyrightText: Ben Briedis
# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.16)
project(midi2synth LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(JACK REQUIRED IMPORTED_TARGET jack)
find_package(Threads REQUIRED)

# The sound engine, with no JACK in it, so tests can drive it directly.
add_library(synth_core STATIC src/synth.cpp)
target_include_directories(synth_core PUBLIC src)
target_compile_options(synth_core PRIVATE -Wall -Wextra)

add_executable(midi2synth src/main.cpp)
target_link_libraries(midi2synth PRIVATE synth_core PkgConfig::JACK Threads::Threads)
target_compile_options(midi2synth PRIVATE -Wall -Wextra)

enable_testing()
add_executable(synth_test tests/synthTest.cpp)
target_link_libraries(synth_test PRIVATE synth_core)
add_test(NAME synth COMMAND synth_test)
