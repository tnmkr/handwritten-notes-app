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
# set(INK_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../ink"
set(INK_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/ink-cmake"
    CACHE PATH "Path to the local Ink fork")
if(NOT EXISTS "${INK_SOURCE_DIR}/CMakeLists.txt")
  message(FATAL_ERROR
    "Ink fork not found at INK_SOURCE_DIR=${INK_SOURCE_DIR}. "
    "Pass -DINK_SOURCE_DIR=<path-to-ink-fork> when configuring.")
endif()

# Ink is not the top-level project here, so INK_BUILD_TESTS defaults to OFF.
# Ink fetches Abseil and libtess2 itself, into this build's _deps folder.
add_subdirectory("${INK_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/_deps/ink")

# --- Static dependencies -----------------------------------------------------
set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build dependencies as static libraries" FORCE)

# FreeType (RmlUi font engine)
FetchContent_Declare(freetype
  GIT_REPOSITORY https://github.com/freetype/freetype.git
  GIT_TAG VER-2-13-3 GIT_SHALLOW TRUE SYSTEM EXCLUDE_FROM_ALL)
set(FT_DISABLE_ZLIB ON CACHE BOOL "" FORCE)
set(FT_DISABLE_BZIP2 ON CACHE BOOL "" FORCE)
set(FT_DISABLE_PNG ON CACHE BOOL "" FORCE)
set(FT_DISABLE_HARFBUZZ ON CACHE BOOL "" FORCE)
set(FT_DISABLE_BROTLI ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(freetype)
if(TARGET freetype)
  # We only need the static library; skip the Windows version resource (it is
  # for DLLs and its rc.exe invocation can stall on some SDK installs).
  get_target_property(_ft_sources freetype SOURCES)
  if(_ft_sources)
    list(FILTER _ft_sources EXCLUDE REGEX "\\.rc$")
    set_target_properties(freetype PROPERTIES SOURCES "${_ft_sources}")
  endif()
endif()
if(NOT TARGET Freetype::Freetype)
  add_library(Freetype::Freetype ALIAS freetype)
endif()

# RmlUi 6.3
set(CMAKE_DISABLE_FIND_PACKAGE_Freetype ON CACHE BOOL "" FORCE)
set(RMLUI_SAMPLES OFF CACHE BOOL "" FORCE)
set(RMLUI_LUA_BINDINGS OFF CACHE BOOL "" FORCE)   # host-owned sol2 bindings instead
FetchContent_Declare(RmlUi
  GIT_REPOSITORY https://github.com/mikke89/RmlUi.git
  GIT_TAG 6.3 GIT_SHALLOW TRUE SYSTEM EXCLUDE_FROM_ALL)
FetchContent_MakeAvailable(RmlUi)

# Lua 5.4, compiled as C++ so sol2/Lua errors unwind C++ frames properly
FetchContent_Declare(lua
  GIT_REPOSITORY https://github.com/lua/lua.git
  GIT_TAG v5.4.9 GIT_SHALLOW TRUE
  SOURCE_SUBDIR no-cmake-here)
FetchContent_MakeAvailable(lua)
file(GLOB LUA_SOURCES CONFIGURE_DEPENDS "${lua_SOURCE_DIR}/*.c")
list(FILTER LUA_SOURCES EXCLUDE REGEX "(lua|luac|ltests|onelua)\\.c$")
add_library(lua54 STATIC ${LUA_SOURCES})
set_source_files_properties(${LUA_SOURCES} PROPERTIES LANGUAGE CXX)
target_include_directories(lua54 PUBLIC "${lua_SOURCE_DIR}")
target_compile_definitions(lua54 PRIVATE _CRT_SECURE_NO_WARNINGS)

# sol2 (header-only)
FetchContent_Declare(sol2
  GIT_REPOSITORY https://github.com/ThePhD/sol2.git
  GIT_TAG v3.3.0 GIT_SHALLOW TRUE
  SOURCE_SUBDIR no-cmake-here)
FetchContent_MakeAvailable(sol2)
# sol2 3.3.0's bundled optional has an invalid emplace() body on optional<T&>
# that clang 22 rejects while parsing the template. Patch the fetched copy.
set(SOL2_OPTIONAL_IMPL "${sol2_SOURCE_DIR}/include/sol/optional_implementation.hpp")
if(EXISTS "${SOL2_OPTIONAL_IMPL}")
  file(READ "${SOL2_OPTIONAL_IMPL}" SOL2_OPTIONAL_SOURCE)
  string(FIND "${SOL2_OPTIONAL_SOURCE}" "this->construct(std::forward<Args>(args)...);" SOL2_OPTIONAL_POS)
  if(NOT SOL2_OPTIONAL_POS EQUAL -1)
    string(REPLACE "this->construct(std::forward<Args>(args)...);"
                   "static_cast<void>(sizeof...(Args)); // patched: optional<T&> emplace"
                   SOL2_OPTIONAL_SOURCE "${SOL2_OPTIONAL_SOURCE}")
    file(WRITE "${SOL2_OPTIONAL_IMPL}" "${SOL2_OPTIONAL_SOURCE}")
  endif()
endif()
add_library(sol2 INTERFACE)
target_include_directories(sol2 INTERFACE "${sol2_SOURCE_DIR}/include")
target_link_libraries(sol2 INTERFACE lua54)
# Lua is compiled as C++; sol2 must not wrap its headers in extern "C".
target_compile_definitions(sol2 INTERFACE SOL_USING_CXX_LUA=1)

# JSON (manifests + layout.json)
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
set(JSON_Install OFF CACHE BOOL "" FORCE)
FetchContent_Declare(json
  GIT_REPOSITORY https://github.com/nlohmann/json.git
  GIT_TAG v3.11.3 GIT_SHALLOW TRUE SYSTEM EXCLUDE_FROM_ALL)
FetchContent_MakeAvailable(json)

# --- Application -------------------------------------------------------------
if(ANDROID)
  set(NOTES_SDL_TARGET SDL3::SDL3)
else()
  set(NOTES_SDL_TARGET SDL3::SDL3-static)
endif()

add_library(notes_app STATIC
  src/app/pen_service.cpp
  src/canvas/canvas.cpp
  src/ui/sdl_file_interface.cpp
  src/ui/ui_host.cpp
  src/ui/host_models.cpp
  src/ui/presenter.cpp
  src/ui/layout_store.cpp
  src/ui/workbench.cpp
  src/plugin/plugin_host.cpp
  src/plugin/lua_api.cpp
  src/plugin/commands.cpp
  src/ui/rmlui/RmlUi_Platform_SDL.cpp
  src/ui/rmlui/RmlUi_Renderer_GL3.cpp
)
target_include_directories(notes_app PUBLIC src)
target_link_libraries(notes_app PUBLIC
  ${NOTES_SDL_TARGET}
  ink::rendering_opengl
  ink::brush
  RmlUi::Core
  sol2
  nlohmann_json::nlohmann_json
)
target_compile_definitions(notes_app PUBLIC RMLUI_SDL_VERSION_MAJOR=3)

if(ANDROID)
  target_sources(notes_app PRIVATE
    src/platform/android_pen_input.cpp
    src/platform/android_wet_pad.cpp
  )
  target_link_libraries(notes_app PUBLIC GLESv3 EGL android dl jnigraphics)
  add_library(main SHARED src/main.cpp)
  target_link_libraries(main PRIVATE notes_app ${NOTES_SDL_TARGET})
else()
  add_executable(notes src/main.cpp)
  target_link_libraries(notes PRIVATE notes_app ${NOTES_SDL_TARGET})
  add_custom_command(TARGET notes POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/assets"
            "$<TARGET_FILE_DIR:notes>/assets")
endif()

# clang-cl reports __cplusplus as 199711L without this; Ink's headers use
# __cplusplus to pick C++20 standard-library features.
if(NOT ANDROID AND (MSVC OR
    (CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND
     CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")))
  target_compile_options(notes_app PUBLIC
    "$<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus>")
endif()

# --- Unit tests (no window/GL needed; desktop only) -------------------------
if(NOT ANDROID)
  enable_testing()
  add_executable(notes_tests
    tests/test_pen_service.cpp
    tests/test_presenter.cpp
    tests/test_layout_store.cpp
    src/app/pen_service.cpp
    src/ui/presenter.cpp
    src/ui/layout_store.cpp
  )
  target_include_directories(notes_tests PRIVATE src)
  target_link_libraries(notes_tests PRIVATE
    ${NOTES_SDL_TARGET}
    ink::brush
    nlohmann_json::nlohmann_json
  )
  if(MSVC OR
      (CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND
       CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC"))
    target_compile_options(notes_tests PRIVATE
      "$<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus>")
  endif()
  add_test(NAME notes_tests COMMAND notes_tests)
endif()