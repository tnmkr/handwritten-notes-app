cmake_minimum_required(VERSION 3.28)

project(handwritten_notes LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)

# SDL3 options (no SDL tests/tools/examples on any platform).
set(SDL_TEST_LIBRARY OFF CACHE BOOL "Build the SDL3_test library" FORCE)
set(SDL_TESTS OFF CACHE BOOL "Build SDL3 tests" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "Build SDL3 examples" FORCE)

if(ANDROID)
  # Android's SDLActivity loads libSDL3.so by name, so SDL3 must be shared.
  set(SDL_SHARED ON CACHE BOOL "Build SDL3 as a shared library" FORCE)
  set(SDL_STATIC OFF CACHE BOOL "Build SDL3 as a static library" FORCE)
else()
  # Windows and Linux: one self-contained executable, no SDL library to ship.
  set(SDL_SHARED OFF CACHE BOOL "Build SDL3 as a shared library" FORCE)
  set(SDL_STATIC ON CACHE BOOL "Build SDL3 as a static library" FORCE)
endif()

FetchContent_Declare(
  SDL3
  GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
  GIT_TAG release-3.4.22
  GIT_SHALLOW TRUE
  SYSTEM
  EXCLUDE_FROM_ALL
)
FetchContent_MakeAvailable(SDL3)

# Ink: the local CMake fork, in a sibling folder by default.
set(INK_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../ink"
    CACHE PATH "Path to the local Ink fork")
if(NOT EXISTS "${INK_SOURCE_DIR}/CMakeLists.txt")
  message(FATAL_ERROR
    "Ink fork not found at INK_SOURCE_DIR=${INK_SOURCE_DIR}. "
    "Pass -DINK_SOURCE_DIR=<path-to-ink-fork> when configuring.")
endif()

# Ink is not the top-level project here, so INK_BUILD_TESTS defaults to OFF.
# Ink fetches Abseil and libtess2 itself, into this build's _deps folder.
add_subdirectory("${INK_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/_deps/ink")

if(ANDROID)
  # SDLActivity loads libSDL3.so, then libmain.so, and calls the function
  # `SDL_main` in it. SDL3/SDL_main.h renames our main() to SDL_main when
  # targeting Android, so the same main.cpp becomes a shared library.
  add_library(main SHARED src/main.cpp)
  target_link_libraries(main PRIVATE
    SDL3::SDL3
    ink::rendering_opengl
  )
else()
  add_executable(notes src/main.cpp)
  target_link_libraries(notes PRIVATE
    SDL3::SDL3-static
    ink::rendering_opengl
  )
endif()

# clang-cl reports __cplusplus as 199711L without this; Ink's headers use
# __cplusplus to pick C++20 standard-library features.
if(NOT ANDROID AND (MSVC OR
    (CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND
     CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")))
  target_compile_options(notes PRIVATE
    "$<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus>")
endif()