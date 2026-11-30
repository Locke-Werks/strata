cmake_minimum_required(VERSION 3.28)
project(Strata VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(STRATA_BUILD_GUI "Build the Qt desktop GUI" ON)
option(STRATA_BUILD_SHELL "Build the Explorer shell extension (Windows)" ON)
option(STRATA_BUILD_TESTS "Build tests" ON)

if(MSVC)
  add_compile_options(/W4 /permissive- /utf-8 /Zc:__cplusplus /EHsc)
  add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
else()
  add_compile_options(-Wall -Wextra)
endif()

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

find_package(FFMPEG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)

# One engine library from every analysis module. Globs keep module owners out
# of this file: a new .cpp under a module directory is picked up on reconfigure.
file(GLOB_RECURSE STRATA_ENGINE_SOURCES CONFIGURE_DEPENDS
  core/src/*.cpp
  parsers/*.cpp
  codec/*.cpp
  infer/*.cpp
  diag/*.cpp
  report/*.cpp)

add_library(strata_engine STATIC ${STRATA_ENGINE_SOURCES})
target_include_directories(strata_engine
  PUBLIC core/include report/include
  PRIVATE parsers codec infer diag ${FFMPEG_INCLUDE_DIRS})
target_link_directories(strata_engine PUBLIC ${FFMPEG_LIBRARY_DIRS})
target_link_libraries(strata_engine PUBLIC ${FFMPEG_LIBRARIES} nlohmann_json::nlohmann_json)
target_compile_definitions(strata_engine PUBLIC STRATA_VERSION="${PROJECT_VERSION}")

add_subdirectory(cli)

if(STRATA_BUILD_GUI)
  add_subdirectory(gui)
endif()

if(STRATA_BUILD_SHELL AND WIN32)
  add_subdirectory(shell)
endif()

if(STRATA_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
