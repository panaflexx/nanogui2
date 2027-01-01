cmake_minimum_required (VERSION 3.13..3.18)

# Before project(): CMake's Darwin module runs `xcrun --sdk macosx --show-sdk-path`,
# which picks the highest-numbered SDK, not the one that matches clang/ld.
# A leftover newer SDK (e.g. MacOSX27.0) ships TBD files with architectures
# (arm64e.x1) that the current CLT linker cannot parse, so the compiler ABI
# check fails. Prefer the MacOSX.sdk symlink, which tracks the installed tools.
if (CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin")
  set(_nanogui_macos_sdk "")
  # The active developer directory's own SDK first. With Xcode selected,
  # SDKROOT set to the Command Line Tools SDK makes the /usr/bin shims
  # (make, c++) fail with "unable to find utility ..., not a developer tool".
  set(_nanogui_dev_sdk "")
  execute_process(COMMAND xcode-select -p OUTPUT_VARIABLE _nanogui_dev_dir
                  OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE _nanogui_dev_rc)
  if (_nanogui_dev_rc EQUAL 0 AND _nanogui_dev_dir)
    if (_nanogui_dev_dir MATCHES "CommandLineTools$")
      set(_nanogui_dev_sdk "${_nanogui_dev_dir}/SDKs/MacOSX.sdk")
    else()
      set(_nanogui_dev_sdk "${_nanogui_dev_dir}/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk")
    endif()
  endif()
  foreach(_cand
      "${_nanogui_dev_sdk}"
      "/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk"
      "/Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk")
    if (IS_DIRECTORY "${_cand}")
      set(_nanogui_macos_sdk "${_cand}")
      break()
    endif()
  endforeach()
  if (_nanogui_macos_sdk)
    get_filename_component(_nanogui_macos_sdk "${_nanogui_macos_sdk}" REALPATH)
    set(_nanogui_req_sdk "")
    if (CMAKE_OSX_SYSROOT)
      set(_nanogui_req_sdk "${CMAKE_OSX_SYSROOT}")
    elseif (DEFINED ENV{SDKROOT} AND NOT "$ENV{SDKROOT}" STREQUAL "")
      set(_nanogui_req_sdk "$ENV{SDKROOT}")
    endif()
    set(_nanogui_sdk_unusable TRUE)
    if (_nanogui_req_sdk AND EXISTS "${_nanogui_req_sdk}/usr/lib/libSystem.B.tbd")
      file(READ "${_nanogui_req_sdk}/usr/lib/libSystem.B.tbd" _nanogui_tbd LIMIT 800)
      if (NOT _nanogui_tbd MATCHES "arm64e\\.x1")
        set(_nanogui_sdk_unusable FALSE)
      endif()
      unset(_nanogui_tbd)
    endif()
    if (_nanogui_sdk_unusable)
      message(STATUS "NanoGUI: using macOS SDK ${_nanogui_macos_sdk} (matches installed clang/ld)")
      set(CMAKE_OSX_SYSROOT "${_nanogui_macos_sdk}" CACHE PATH
        "The product will be built against the headers and libraries located inside the indicated SDK." FORCE)
      set(ENV{SDKROOT} "${_nanogui_macos_sdk}")
    endif()
    unset(_nanogui_req_sdk)
    unset(_nanogui_sdk_unusable)
  endif()
  unset(_nanogui_macos_sdk)
  unset(_nanogui_dev_sdk)
  unset(_nanogui_dev_dir)
  unset(_nanogui_dev_rc)
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON CACHE INTERNAL "")
project(nanogui
  DESCRIPTION
    "NanoGUI"
  LANGUAGES
    CXX C
)

if (NOT IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/ext/glfw/src")
  message(FATAL_ERROR "The NanoGUI dependency repositories (GLFW, etc.) are missing! "
    "You probably did not clone the project with --recursive. It is possible to recover "
    "by calling \"git submodule update --init --recursive\"")
endif()

if (NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  message(STATUS "Setting build type to 'Release' as none was specified.")
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Choose the type of build." FORCE)
  set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS "Debug" "Release"
    "MinSizeRel" "RelWithDebInfo")
endif()
string(TOUPPER "${CMAKE_BUILD_TYPE}" U_CMAKE_BUILD_TYPE)

set(NANOGUI_MASTER_PROJECT OFF)
if (${CMAKE_CURRENT_SOURCE_DIR} STREQUAL ${CMAKE_SOURCE_DIR})
  set(NANOGUI_MASTER_PROJECT ON)
endif()

if (WIN32)
  set(NANOGUI_BUILD_GLAD_DEFAULT ON)
else()
  set(NANOGUI_BUILD_GLAD_DEFAULT OFF)
endif()

set(NANOGUI_BUILD_SHARED_DEFAULT ON)
set(NANOGUI_BUILD_PYTHON_DEFAULT OFF)
set(NANOGUI_BUILD_GLFW_DEFAULT ON)

if (CMAKE_CXX_COMPILER MATCHES "/em\\+\\+(-[a-zA-Z0-9.])?$")
  set(CMAKE_CXX_COMPILER_ID "Emscripten")
  set(NANOGUI_BUILD_SHARED_DEFAULT OFF)
  set(NANOGUI_BUILD_PYTHON_DEFAULT OFF)
  set(NANOGUI_BUILD_GLAD_DEFAULT   OFF)
  set(NANOGUI_BUILD_GLFW_DEFAULT   OFF)

  set(CMAKE_STATIC_LIBRARY_SUFFIX ".bc")
  set(CMAKE_EXECUTABLE_SUFFIX ".bc")
  set(CMAKE_CXX_CREATE_STATIC_LIBRARY "<CMAKE_CXX_COMPILER> -o <TARGET> <LINK_FLAGS> <OBJECTS>")
  if (U_CMAKE_BUILD_TYPE MATCHES REL)
    add_compile_options(-O3 -DNDEBUG)
  endif()
endif()

option(NANOGUI_BUILD_EXAMPLES            "Build NanoGUI example application?" ON)
option(NANOGUI_BUILD_SHARED              "Build NanoGUI as a shared library?" ${NANOGUI_BUILD_SHARED_DEFAULT})
option(NANOGUI_BUILD_PYTHON              "Build a Python plugin for NanoGUI?" ${NANOGUI_BUILD_PYTHON_DEFAULT})
option(NANOGUI_BUILD_GLAD                "Build GLAD OpenGL loader library? (needed on Windows)" ${NANOGUI_BUILD_GLAD_DEFAULT})
option(NANOGUI_BUILD_GLFW                "Build GLFW?" ${NANOGUI_BUILD_GLFW_DEFAULT})
option(NANOGUI_INSTALL                   "Install NanoGUI on `make install`?" ON)
option(NANOGUI_USE_FREETYPE				 "Build with Freetype2" ON)
option(NANOGUI_USE_QUICKJS               "Build with QuickJS-NG scripting engine" OFF)
# Native Wayland windowing (Linux). Enables real touchpad pinch via
# zwp_pointer_gestures_v1. When OFF, GLFW uses X11/XWayland and pinch falls
# back to Ctrl+wheel (libinput often maps pinch that way under X11).
option(NANOGUI_USE_WAYLAND               "Use native Wayland + pinch gestures (Linux)" OFF)

if (NOT NANOGUI_BACKEND)
  if (CMAKE_SYSTEM_PROCESSOR MATCHES "armv7" OR
      CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64" OR
      CMAKE_CXX_COMPILER MATCHES "/em\\+\\+(-[a-zA-Z0-9.])?$")
    set(NANOGUI_BACKEND_DEFAULT "GLES 2")
  elseif (APPLE)
    # Metal shaders are compiled with xcrun metal, which ships in Xcode and
    # not in the Command Line Tools. Fall back to OpenGL when it is absent.
    set(NANOGUI_BACKEND_DEFAULT "Metal")
    execute_process(COMMAND xcrun -sdk macosx --find metal
      RESULT_VARIABLE _nanogui_metal_rc
      OUTPUT_QUIET ERROR_QUIET)
    if (NOT _nanogui_metal_rc EQUAL 0)
      set(NANOGUI_BACKEND_DEFAULT "OpenGL")
      message(STATUS "NanoGUI: metal compiler not found (install Xcode for Metal); using OpenGL.")
    endif()
  else()
    set(NANOGUI_BACKEND_DEFAULT "OpenGL")
  endif()

  set(NANOGUI_BACKEND ${NANOGUI_BACKEND_DEFAULT} CACHE STRING "Choose the backend used for rendering (OpenGL/GLES 2/GLES 3/Metal)" FORCE)
endif()

set_property(CACHE NANOGUI_BACKEND PROPERTY STRINGS "OpenGL" "GLES 2" "GLES 3" "Metal")

# Required libraries, flags, and include files for compiling and linking against nanogui (all targets)
set(NANOGUI_EXTRA_INCS "")

include(CheckCXXCompilerFlag)
include(CheckCXXSourceRuns)

macro(CHECK_CXX_COMPILER_AND_LINKER_FLAGS _RESULT _CXX_FLAGS _LINKER_FLAGS)
  set(CMAKE_REQUIRED_FLAGS ${_CXX_FLAGS})
  set(CMAKE_REQUIRED_LIBRARIES ${_LINKER_FLAGS})
  set(CMAKE_REQUIRED_QUIET TRUE)
  check_cxx_source_runs("#include <iostream>\nint main(int argc, char **argv) { std::cout << \"test\"; return 0; }" ${_RESULT})
  set(CMAKE_REQUIRED_FLAGS "")
  set(CMAKE_REQUIRED_LIBRARIES "")
endmacro()

if (NANOGUI_BACKEND MATCHES "(OpenGL|GLES 2|GLES 3)")
  list(APPEND NANOGUI_EXTRA
    src/texture_gl.cpp src/shader_gl.cpp
    src/renderpass_gl.cpp src/opengl.cpp
    src/opengl_check.h
  )
endif()

if (NANOGUI_BACKEND STREQUAL "OpenGL")
  set(NANOGUI_BACKEND_DEFS -DNANOGUI_USE_OPENGL)
  set(NANOGUI_GLOB "resources/*.gl")
  message(STATUS "NanoGUI: using OpenGL backend.")
elseif (NANOGUI_BACKEND STREQUAL "GLES 2")
  set(NANOGUI_BACKEND_DEFS -DNANOGUI_USE_GLES -DNANOGUI_GLES_VERSION=2)
  set(NANOGUI_GLOB "resources/*.gles")
  message(STATUS "NanoGUI: using GLES 2 backend.")
elseif (NANOGUI_BACKEND STREQUAL "GLES 3")
  set(NANOGUI_BACKEND_DEFS -DNANOGUI_USE_GLES -DNANOGUI_GLES_VERSION=3)
  set(NANOGUI_GLOB "resources/*.gles")
  message(STATUS "NanoGUI: using GLES 3 backend.")
elseif (NANOGUI_BACKEND STREQUAL "Metal")
  set(NANOGUI_BACKEND_DEFS -DNANOGUI_USE_METAL)
  list(APPEND NANOGUI_EXTRA
    ext/nanovg_metal/src/nanovg_mtl.m ext/nanovg_metal/src/nanovg_mtl.h
    src/texture_metal.mm src/shader_metal.mm src/renderpass_metal.mm
  )
  set(NANOGUI_GLOB "resources/*.metal")
  include_directories(ext/nanovg_metal/src)
  message(STATUS "NanoGUI: using Metal backend.")
endif()

# Shared library mode: add dllimport/dllexport flags to all symbols
if (NANOGUI_BUILD_SHARED)
  message(STATUS "NanoGUI: building shared library.")
else()
  message(STATUS "NanoGUI: building static library.")
endif()

if (MSVC)
  # Disable annoying MSVC warnings (all targets)
  add_definitions(/D "_CRT_SECURE_NO_WARNINGS" /D "_USE_MATH_DEFINES" /D "NOMINMAX")

  # Parallel build on MSVC (all targets)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /MP")
endif()

# Compile with compiler warnings turned on
if (MSVC)
  if (CMAKE_CXX_FLAGS MATCHES "/W[0-4]")
    string(REGEX REPLACE "/W[0-4]" "/W4" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
  else()
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /W4")
  endif()
elseif (CMAKE_CXX_COMPILER_ID MATCHES "Clang" OR CMAKE_CXX_COMPILER_ID MATCHES "GNU")
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall -Wextra -Wno-unused-parameter -Wno-unused-function")
endif()

# GCC 10.1+ emits a note (not a warning) for every by-value pass/return of
# a type derived from an empty base -- Array : ArrayBase, Matrix :
# MatrixBase -- under C++17, saying the passing changed to match C++14.
# Informational only; the ABI is fine. -Wno-abi silences it. GNU-only:
# Clang has no -Wabi group.
if (CMAKE_CXX_COMPILER_ID MATCHES "GNU")
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wno-abi")
endif()

# Use C++17 (C++20 on MSVC: designated initializers in window.h, etc.)
if (MSVC)
  set(CMAKE_CXX_STANDARD 20)
else()
  set(CMAKE_CXX_STANDARD 17)
endif()
set(CMAKE_CXX_VISIBILITY_PRESET hidden)

# Pin C to gnu17 so newer compilers (GCC 15+ defaults to C23) behave like
# Ubuntu 24.04's GCC 13 and Apple clang. CMake < 3.21 doesn't know "17";
# C11 is the same language (C17 only fixed defects), so fall back to it.
# Not REQUIRED: an older compiler just uses the newest standard it has.
# MSVC is left alone (it never defaults to C23).
if (NOT MSVC AND NOT DEFINED CMAKE_C_STANDARD)
  if (CMAKE_VERSION VERSION_LESS 3.21)
    set(CMAKE_C_STANDARD 11)
  else()
    set(CMAKE_C_STANDARD 17)
  endif()
  set(CMAKE_C_EXTENSIONS ON)  # gnu17/gnu11, matching the compilers' own defaults
endif()

# Prefer libc++ in conjunction with Clang
if (CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND NOT CMAKE_CXX_FLAGS MATCHES "-stdlib=libc\\+\\+")
  CHECK_CXX_COMPILER_AND_LINKER_FLAGS(HAS_LIBCPP "-stdlib=libc++" "-stdlib=libc++")
  if (HAS_LIBCPP)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -stdlib=libc++ -D_LIBCPP_VERSION")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -stdlib=libc++")
    set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -stdlib=libc++")
    message(STATUS "NanoGUI: using libc++.")
  else()
    CHECK_CXX_COMPILER_AND_LINKER_FLAGS(HAS_LIBCPP_AND_CPPABI "-stdlib=libc++" "-stdlib=libc++ -lc++abi")
    if (HAS_LIBCPP_AND_CPPABI)
      set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -stdlib=libc++ -D_LIBCPP_VERSION")
      set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -stdlib=libc++ -lc++abi")
      set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -stdlib=libc++ -lc++abi")
      message(STATUS "NanoGUI: using libc++ and libc++abi.")
    else()
      message(FATAL_ERROR "When Clang is used to compile NanoGUI, libc++ must be available -- GCC's libstdc++ is not supported! (please insteall the libc++ development headers, provided e.g. by the packages 'libc++-dev' and 'libc++abi-dev' on Debian/Ubuntu).")
    endif()
  endif()
endif()

# A clang that isn't Xcode's (Homebrew's LLVM: an old macOS whose Xcode
# lacks C++17's <variant> and <optional>) brings its own libc++. Link that
# one and find it at run time, and drop libc++'s availability checks, which
# assume the system's copy (std::get would be "unavailable" before 10.14).
if (APPLE AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  get_filename_component(_nanogui_llvm_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
  get_filename_component(_nanogui_llvm_lib "${_nanogui_llvm_bin}/../lib" ABSOLUTE)
  if (EXISTS "${_nanogui_llvm_lib}/libc++.dylib")
    message(STATUS "NanoGUI: using the libc++ in ${_nanogui_llvm_lib}")
    add_compile_definitions(_LIBCPP_DISABLE_AVAILABILITY)
    add_link_options("-L${_nanogui_llvm_lib}" "-Wl,-rpath,${_nanogui_llvm_lib}")
  endif()
  unset(_nanogui_llvm_bin)
  unset(_nanogui_llvm_lib)
endif()

# Compile GLFW (official 3.4+: single `glfw` target, multi-backend).
if (NANOGUI_BUILD_GLFW)
  set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL " " FORCE)
  set(GLFW_BUILD_TESTS OFF CACHE BOOL " " FORCE)
  set(GLFW_BUILD_DOCS OFF CACHE BOOL " " FORCE)
  set(GLFW_INSTALL OFF CACHE BOOL " " FORCE)
  # Embed as static PIC so we can link into shared libnanogui without a
  # separate libglfw.so. Official GLFW 3.4 drops the old glfw_objects target.
  set(GLFW_LIBRARY_TYPE "STATIC" CACHE STRING " " FORCE)

  if (UNIX AND NOT APPLE)
    # Prefer building both backends when Wayland is enabled so runtime can
    # select via GLFW_PLATFORM / WAYLAND_DISPLAY (libdecor used on GNOME).
    set(GLFW_BUILD_X11 ON CACHE BOOL "Build GLFW X11 support" FORCE)
    if (NANOGUI_USE_WAYLAND)
      set(GLFW_BUILD_WAYLAND ON CACHE BOOL "Build GLFW Wayland support" FORCE)
      message(STATUS "NanoGUI: enabling GLFW Wayland+X11 (libdecor decorations).")
    else()
      set(GLFW_BUILD_WAYLAND OFF CACHE BOOL "Build GLFW Wayland support" FORCE)
      message(STATUS "NanoGUI: enabling GLFW X11 backend only.")
    endif()
  endif()

  if (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # Quench annoying deprecation warnings when compiling GLFW on OSX
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wno-deprecated-declarations")
  endif()

  add_subdirectory(ext/glfw)
  set_property(TARGET glfw PROPERTY POSITION_INDEPENDENT_CODE ON)
  set_target_properties(glfw PROPERTIES EXCLUDE_FROM_ALL 1 EXCLUDE_FROM_DEFAULT_BUILD 1)
  # Link static glfw into nanogui (via NANOGUI_LIBS below).
  list(APPEND NANOGUI_LIBS glfw)

  mark_as_advanced(
    GLFW_BUILD_DOCS GLFW_BUILD_EXAMPLES GLFW_BUILD_TESTS GLFW_INSTALL
    GLFW_LIBRARY_TYPE GLFW_BUILD_WAYLAND GLFW_BUILD_X11 GLFW_BUILD_WIN32
    GLFW_BUILD_COCOA GLFW_USE_HYBRID_HPG USE_MSVC_RUNTIME_LIBRARY_DLL)
endif()

if (NANOGUI_BUILD_GLAD)
  # Build and include GLAD on Windows
  list(APPEND NANOGUI_EXTRA
    ext/glad/src/glad.c
    ext/glad/include/glad/glad.h
    ext/glad/include/KHR/khrplatform.h)
  if (MSVC)
    set_source_files_properties(ext/glad/src/glad.c
      PROPERTIES COMPILE_FLAGS /wd4055)
  endif()
endif()

if (${CMAKE_SYSTEM_NAME} MATCHES "BSD")
  include_directories(/usr/local/include)
  link_directories(/usr/local/lib)
  if (${CMAKE_SYSTEM_NAME} MATCHES "OpenBSD")
    include_directories(/usr/X11R6/include/)
    link_directories(/usr/X11R6/lib)
  endif()
endif()

# Required core libraries on various platforms
if (${CMAKE_CXX_COMPILER_ID} MATCHES "Emscripten")
  # No dependencies
elseif (WIN32)
  list(APPEND NANOGUI_LIBS opengl32)
elseif (APPLE)
  find_library(cocoa_library Cocoa)
  find_library(iokit_library IOKit)
  list(APPEND NANOGUI_LIBS ${cocoa_library} ${iokit_library} m)
  mark_as_advanced(cocoa_library iokit_library)

  if (NANOGUI_BACKEND STREQUAL "OpenGL")
    find_library(corevideo_library CoreVideo)
    find_library(opengl_library OpenGL)

    # Disable OpenGL deprecation warnings
    add_definitions(-DGL_SILENCE_DEPRECATION)
    list(APPEND NANOGUI_LIBS ${opengl_library} ${corevideo_library})
    mark_as_advanced(opengl_library corevideo_library)
  else()
    find_library(metal_library Metal)
    find_library(quartzcore_library QuartzCore)
    list(APPEND NANOGUI_LIBS ${metal_library} ${quartzcore_library})
    mark_as_advanced(metal_library quartzcore_library)
  endif()
  list(APPEND NANOGUI_EXTRA src/darwin.mm)
elseif (CMAKE_SYSTEM MATCHES "Linux" OR CMAKE_SYSTEM_NAME MATCHES "BSD")
  # X11 libs still useful when GLFW_BUILD_X11 is on (default). GLFW 3.4
  # dlopens Wayland libs at runtime, but we still need X11 at link time for
  # the X11 backend object code when both backends are compiled in.
  list(APPEND NANOGUI_LIBS X11 Xcursor Xinerama Xrandr Xi)
  list(APPEND NANOGUI_LIBS pthread)
  if (NANOGUI_BACKEND STREQUAL "OpenGL")
    list(APPEND NANOGUI_LIBS GL)
  elseif (NANOGUI_BACKEND STREQUAL "GLES 2")
    list(APPEND NANOGUI_LIBS GLESv2)
  elseif (NANOGUI_BACKEND STREQUAL "GLES 3")
    list(APPEND NANOGUI_LIBS GLESv3)
  endif()
  if (NOT CMAKE_SYSTEM_NAME MATCHES "OpenBSD")
    list(APPEND NANOGUI_LIBS rt)
  endif()
  if (CMAKE_SYSTEM MATCHES "Linux")
    list(APPEND NANOGUI_LIBS dl m)
  endif()

  # ---- Optional Wayland pinch / multitouch (src/wayland.cpp) -----------------
  # GLFW 3.4 provides windowing + libdecor; we still generate the pointer-
  # gestures protocol for touchpad pinch and compile src/wayland.cpp.
  if (NANOGUI_USE_WAYLAND)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(WAYLAND_CLIENT REQUIRED wayland-client)
    pkg_check_modules(WAYLAND_PROTOCOLS REQUIRED wayland-protocols>=1.15)
    find_program(WAYLAND_SCANNER_EXECUTABLE NAMES wayland-scanner REQUIRED)
    pkg_get_variable(WAYLAND_PROTOCOLS_BASE wayland-protocols pkgdatadir)

    set(_PG_XML "${WAYLAND_PROTOCOLS_BASE}/unstable/pointer-gestures/pointer-gestures-unstable-v1.xml")
    if (NOT EXISTS "${_PG_XML}")
      message(FATAL_ERROR "pointer-gestures protocol not found at ${_PG_XML}. "
        "Install wayland-protocols (e.g. apt install wayland-protocols).")
    endif()

    set(_PG_HDR "${CMAKE_CURRENT_BINARY_DIR}/pointer-gestures-unstable-v1-client-protocol.h")
    set(_PG_SRC "${CMAKE_CURRENT_BINARY_DIR}/pointer-gestures-unstable-v1-protocol.c")
    add_custom_command(
      OUTPUT "${_PG_HDR}" "${_PG_SRC}"
      COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" client-header "${_PG_XML}" "${_PG_HDR}"
      COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" private-code  "${_PG_XML}" "${_PG_SRC}"
      DEPENDS "${_PG_XML}"
      COMMENT "Generating Wayland pointer-gestures protocol"
      VERBATIM)

    list(APPEND NANOGUI_EXTRA
      src/wayland.cpp
      "${_PG_SRC}"
      "${_PG_HDR}")
    list(APPEND NANOGUI_LIBS ${WAYLAND_CLIENT_LIBRARIES})
    include_directories(${WAYLAND_CLIENT_INCLUDE_DIRS})
    add_definitions(-DNANOGUI_WAYLAND)
    message(STATUS "NanoGUI: Wayland pinch gestures enabled (src/wayland.cpp).")
  endif()
endif()

# SQLite support on all desktop platforms
if (NOT ${CMAKE_CXX_COMPILER_ID} MATCHES "Emscripten")
  if (WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/ext/sqlite/sqlite3.c")
    add_library(sqlite3 STATIC ext/sqlite/sqlite3.c)
    target_include_directories(sqlite3 PUBLIC ext/sqlite)
    target_compile_definitions(sqlite3 PRIVATE SQLITE_OMIT_LOAD_EXTENSION SQLITE_THREADSAFE=1)
    set_target_properties(sqlite3 PROPERTIES POSITION_INDEPENDENT_CODE ON)
    if (MSVC)
      target_compile_options(sqlite3 PRIVATE /W0)
    endif()
    message(STATUS "NanoGUI: using vendored SQLite amalgamation (ext/sqlite).")
  endif()
  list(APPEND NANOGUI_LIBS sqlite3)
endif()

# Use freetype library (required by this tree's fontstash.h).
if (NANOGUI_USE_FREETYPE)
  find_package(Freetype QUIET)
  if (NOT Freetype_FOUND AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/ext/freetype/CMakeLists.txt")
    set(FT_DISABLE_HARFBUZZ ON CACHE BOOL "" FORCE)
    set(FT_DISABLE_BZIP2 ON CACHE BOOL "" FORCE)
    set(FT_DISABLE_PNG ON CACHE BOOL "" FORCE)
    set(FT_DISABLE_ZLIB ON CACHE BOOL "" FORCE)
    set(FT_DISABLE_BROTLI ON CACHE BOOL "" FORCE)
    set(SKIP_INSTALL_ALL ON CACHE BOOL "" FORCE)
    add_subdirectory(ext/freetype EXCLUDE_FROM_ALL)
    set(FREETYPE_LIBRARIES freetype)
    set(Freetype_FOUND TRUE)
    message(STATUS "NanoGUI: using vendored FreeType (ext/freetype).")
  endif()
  if (NOT Freetype_FOUND)
    find_package(Freetype REQUIRED)
  endif()
  add_definitions(-DFONS_USE_FREETYPE)
  list(APPEND NANOGUI_LIBS ${FREETYPE_LIBRARIES})
  if (FREETYPE_INCLUDE_DIRS)
    include_directories(${FREETYPE_INCLUDE_DIRS})
  endif()

  # A HarfBuzz installed in its own prefix is searched first: its
  # lib/pkgconfig goes ahead of the system's. On macOS, with no prefix
  # given, the newest ~/opt/harfbuzz-* is used (Homebrew's can be too old
  # for hb-subset). Libraries link by full path, so the binaries carry an
  # rpath to that prefix.
  set(NANOGUI_HARFBUZZ_PREFIX "" CACHE PATH "Prefix of a HarfBuzz install to prefer (its lib/pkgconfig)")
  if (NOT NANOGUI_HARFBUZZ_PREFIX AND APPLE AND DEFINED ENV{HOME})
    file(GLOB _nanogui_hb_prefixes "$ENV{HOME}/opt/harfbuzz-*")
    if (_nanogui_hb_prefixes)
      list(SORT _nanogui_hb_prefixes)
      list(GET _nanogui_hb_prefixes -1 _nanogui_hb_prefix)
      set(NANOGUI_HARFBUZZ_PREFIX "${_nanogui_hb_prefix}" CACHE PATH
          "Prefix of a HarfBuzz install to prefer (its lib/pkgconfig)" FORCE)
    endif()
    unset(_nanogui_hb_prefixes)
    unset(_nanogui_hb_prefix)
  endif()
  if (NANOGUI_HARFBUZZ_PREFIX)
    message(STATUS "HarfBuzz: preferring ${NANOGUI_HARFBUZZ_PREFIX}")
    set(ENV{PKG_CONFIG_PATH} "${NANOGUI_HARFBUZZ_PREFIX}/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")
  endif()

  find_package(PkgConfig QUIET)
  if (PkgConfig_FOUND)
    pkg_check_modules(HARFBUZZ harfbuzz)
    if (HARFBUZZ_FOUND)
      message(STATUS "HarfBuzz ${HARFBUZZ_VERSION}: ${HARFBUZZ_LINK_LIBRARIES}")
      message(STATUS "HARFBUZZ_INCLUDE_DIRS (pkg-config): ${HARFBUZZ_INCLUDE_DIRS}")
      list(APPEND NANOGUI_LIBS ${HARFBUZZ_LINK_LIBRARIES})
      include_directories(${HARFBUZZ_INCLUDE_DIRS})
    endif()
  endif()
endif()

# Run simple cmake converter to put font files into the data segment

# Glob up resource files
file(GLOB resources
  "${CMAKE_CURRENT_SOURCE_DIR}/resources/*.ttf"
  "${NANOGUI_GLOB}")

file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/resources")

# Precompile .metal shaders to .metallib files
foreach(fname_in IN LISTS resources)
  if (NANOGUI_BACKEND STREQUAL "Metal" AND fname_in MATCHES "\\.metal")
    get_filename_component(fname_out ${fname_in} NAME)
    set(fname_out "${CMAKE_CURRENT_BINARY_DIR}/resources/${fname_out}lib")
    add_custom_command(
        OUTPUT ${fname_out}
        DEPENDS ${fname_in}
        COMMAND xcrun -sdk macosx metal -std=osx-metal2.0 -O3 "${fname_in}" -o "${fname_out}"
        VERBATIM
    )
  else()
    set(fname_out "${fname_in}")
  endif()
  list(APPEND resources_processed ${fname_out})
endforeach()

# Concatenate resource files into a comma separated string
string(REGEX REPLACE "([^\\]|^);" "\\1," resources_string "${resources_processed}")
string(REGEX REPLACE "[\\](.)" "\\1" resources_string "${resources_string}")

# Create command line for running bin2c cmake script
set(bin2c_cmdline
  -DOUTPUT_C=nanogui_resources.cpp
  -DOUTPUT_H=nanogui_resources.h
  "-DINPUT_FILES=${resources_string}"
  -P "${CMAKE_CURRENT_SOURCE_DIR}/resources/bin2c.cmake")


# Run bin2c on resource files
add_custom_command(
  OUTPUT nanogui_resources.cpp nanogui_resources.h
  COMMAND ${CMAKE_COMMAND} ARGS ${bin2c_cmdline}
  DEPENDS ${resources} ${resources_processed}
  COMMENT "Running bin2c"
  PRE_BUILD VERBATIM)

# Needed to generated files
include_directories(${CMAKE_CURRENT_BINARY_DIR})

# Set library type
if (NANOGUI_BUILD_SHARED)
  set(NANOGUI_LIBRARY_TYPE "SHARED")
else()
  set(NANOGUI_LIBRARY_TYPE "STATIC")
endif()

if (APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  # Use automatic reference counting for Objective-C portions
  add_compile_options(-fobjc-arc)
endif()

# Disable noisy warnings from header-only libraries
if (CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang")
    add_compile_options(-Wno-unused-function -Wno-missing-braces -Wno-unused-parameter)
elseif (CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    add_compile_options(-Wno-unused-function -Wno-unused-parameter)
endif()

# Compile main NanoGUI library
add_library(nanogui ${NANOGUI_LIBRARY_TYPE}
  # Merge NanoVG into the NanoGUI library
  ext/nanovgd/src/nanovg.c
  ext/nanovgd/src/stb_image.h

  # Merge GLAD into the NanoGUI library (only if needed)
  ${NANOGUI_EXTRA}

  # Fonts etc.
  nanogui_resources.cpp
  include/nanogui/common.h src/common.cpp
  include/nanogui/widget.h src/widget.cpp
  include/nanogui/theme.h src/theme.cpp
  include/nanogui/layout.h src/layout.cpp
  include/nanogui/screen.h src/screen.cpp
  include/nanogui/label.h src/label.cpp
  include/nanogui/window.h src/window.cpp
  include/nanogui/popup.h src/popup.cpp
  include/nanogui/menu.h src/menu.cpp
  include/nanogui/checkbox.h src/checkbox.cpp
  include/nanogui/button.h src/button.cpp
  include/nanogui/popupbutton.h src/popupbutton.cpp
  include/nanogui/combobox.h src/combobox.cpp
  include/nanogui/progressbar.h src/progressbar.cpp
  include/nanogui/spinner.h src/spinner.cpp
  include/nanogui/slider.h src/slider.cpp
  include/nanogui/messagedialog.h src/messagedialog.cpp
  include/nanogui/folderdialog.h src/folderdialog.cpp
  include/nanogui/textbox.h src/textbox.cpp
  include/nanogui/autocomplete.h src/autocomplete.cpp
  include/nanogui/textarea.h src/textarea.cpp
  include/nanogui/document.h src/document.cpp
  include/nanogui/texteditor.h src/texteditor.cpp
  include/nanogui/imagepanel.h src/imagepanel.cpp
  include/nanogui/imagestash.h src/imagestash.cpp
  include/nanogui/dragdrop.h src/dragdrop.cpp
  include/nanogui/clipboard.h src/clipboard.cpp
  include/nanogui/scrollpanel.h src/scrollpanel.cpp
    include/nanogui/zoomscrollpanel.h src/zoomscrollpanel.cpp
  include/nanogui/colorwheel.h src/colorwheel.cpp
  include/nanogui/colorpicker.h src/colorpicker.cpp
  include/nanogui/graph.h src/graph.cpp
  include/nanogui/tabwidget.h src/tabwidget.cpp
  include/nanogui/canvas.h src/canvas.cpp
  include/nanogui/texture.h src/texture.cpp
  include/nanogui/shader.h src/shader.cpp
  include/nanogui/imageview.h src/imageview.cpp
  include/nanogui/treeview.h src/treeview.cpp
  include/nanogui/treelistview.h src/treelistview.cpp
  include/nanogui/toolbar.h src/toolbar.cpp
  include/nanogui/toolpalette.h src/toolpalette.cpp
  include/nanogui/datagrid.h src/datagrid.cpp
  include/nanogui/dataadapter.h src/dataadapter.cpp
  include/nanogui/sqliteadapter.h src/sqliteadapter.cpp
  include/nanogui/csvadapter.h src/csvadapter.cpp
  include/nanogui/traits.h src/traits.cpp
  include/nanogui/renderpass.h
  include/nanogui/formhelper.h
  include/nanogui/icons.h
  include/nanogui/toolbutton.h
  include/nanogui/opengl.h
  include/nanogui/nanogui.h
)

target_compile_definitions(nanogui
  PUBLIC
    ${NANOGUI_BACKEND_DEFS}

  PRIVATE
    -DNANOGUI_BUILD
    -DNVG_STB_IMAGE_IMPLEMENTATION
)

target_include_directories(nanogui
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include

  PRIVATE
    ext/nanovgd/src
    ${CMAKE_CURRENT_BINARY_DIR}
)

# windows.h macros near/far/small collide with identifiers in this tree.
if (MSVC)
  target_compile_options(nanogui PRIVATE
    "/FI${CMAKE_CURRENT_SOURCE_DIR}/include/nanogui/win32_nolegacy.h")
endif()

if (NANOGUI_BUILD_SHARED)
  target_compile_definitions(nanogui
    PUBLIC
      -DNANOGUI_SHARED -DNVG_SHARED
    PRIVATE
      -DNVG_BUILD
  )

  if (NANOGUI_BUILD_GLAD)
    target_compile_definitions(nanogui
      PUBLIC
        -DGLAD_GLAPI_EXPORT
      PRIVATE
        -DGLAD_GLAPI_EXPORT_BUILD
    )
  endif()

  # Static embedded GLFW: do not define _GLFW_BUILD_DLL / GLFW_DLL.
endif()

target_include_directories(nanogui PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/ext/nanovgd/src")

if (NANOGUI_BUILD_GLAD)
  target_compile_definitions(nanogui PUBLIC -DNANOGUI_GLAD)
  target_include_directories(nanogui
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/ext/glad/include")
endif()

if (NANOGUI_BUILD_GLFW)
  target_include_directories(nanogui
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/ext/glfw/include")
endif()

# dlopen (libdbus-1 for the XDG portal file chooser); libc on glibc >= 2.34.
if (UNIX AND NOT APPLE)
  list(APPEND NANOGUI_LIBS ${CMAKE_DL_LIBS})
endif()

if (NANOGUI_BUILD_SHARED)
  target_link_libraries(nanogui PRIVATE ${NANOGUI_LIBS})
  set_property(TARGET nanogui PROPERTY INTERPROCEDURAL_OPTIMIZATION ON)
  set_property(TARGET nanogui PROPERTY DEFINE_SYMBOL "")
else()
  target_link_libraries(nanogui PUBLIC ${NANOGUI_LIBS})
endif()

# Auto-detect GLES include directory on Raspberry PI
if (EXISTS /opt/vc/include)
  target_include_directories(nanogui PUBLIC /opt/vc/include)
endif()

if (NANOGUI_INSTALL)
  install(TARGETS nanogui
          LIBRARY DESTINATION lib
          ARCHIVE DESTINATION lib)

  install(DIRECTORY include/nanogui DESTINATION include
          FILES_MATCHING PATTERN "*.h")
endif()

# Quench warnings while compiling NanoVG
if (CMAKE_COMPILER_IS_GNUCC)
  set_source_files_properties(ext/nanovgd/src/nanovg.c PROPERTIES COMPILE_FLAGS -Wno-unused-result)
elseif(MSVC)
  set_source_files_properties(ext/nanovgd/src/nanovg.c PROPERTIES COMPILE_FLAGS "/wd4005 /wd4456 /wd4457 /FIwindows.h")
endif()

# Optional QuickJS-NG scripting engine
if (NANOGUI_USE_QUICKJS)
  if (NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/ext/quickjs-ng/CMakeLists.txt")
    message(FATAL_ERROR "QuickJS-NG submodule is missing. "
      "Run: git submodule update --init ext/quickjs-ng")
  endif()

  # Build quickjs-ng as a static library with -fPIC so it can be absorbed
  # into libnanogui.so when building a shared nanogui.
  set(BUILD_SHARED_LIBS_SAVED ${BUILD_SHARED_LIBS})
  set(BUILD_SHARED_LIBS OFF)
  set(QJS_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
  set(QJS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(QJS_BUILD_WERROR   OFF CACHE BOOL "" FORCE)
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
  add_subdirectory(ext/quickjs-ng EXCLUDE_FROM_ALL)
  set(BUILD_SHARED_LIBS ${BUILD_SHARED_LIBS_SAVED})

  # JS widget binding sources (C++ → QuickJS bridge)
  set(NANOGUI_JS_SOURCES
    src/js/js_widget.cpp
    src/js/js_screen.cpp
    src/js/js_window.cpp
    src/js/js_label.cpp
    src/js/js_button.cpp
    src/js/js_layout.cpp
    src/js/js_module.cpp
    src/nanojs/nanojs.cpp
  )

  target_sources(nanogui PRIVATE ${NANOGUI_JS_SOURCES})
  target_link_libraries(nanogui PUBLIC qjs)

  # Consumers of nanogui get quickjs.h and our JS headers on their include path
  target_include_directories(nanogui
    PUBLIC
      ${CMAKE_CURRENT_SOURCE_DIR}/ext/quickjs-ng
      ${CMAKE_CURRENT_SOURCE_DIR}/src/nanojs
    PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src/js
  )

  target_compile_definitions(nanogui PUBLIC NANOGUI_USE_QUICKJS)

  # nanojs — standalone JS script runner (uses NanoJS runtime)
  add_executable(nanojs src/nanojs/nanojs_cli.cpp)
  target_link_libraries(nanojs PRIVATE nanogui)

  # Headless smoke-test for the NanoJS runtime (no GL window needed)
  add_executable(test_nanojs testapp/test_nanojs.cpp)
  target_link_libraries(test_nanojs PRIVATE nanogui)

  message(STATUS "QuickJS-NG: enabled (ext/quickjs-ng)")
  message(STATUS "  JS binding sources: ${NANOGUI_JS_SOURCES}")
else()
  message(STATUS "QuickJS-NG: disabled (pass -DNANOGUI_USE_QUICKJS=ON to enable)")
endif()

# Build example application if desired
if (NANOGUI_BUILD_EXAMPLES)
  add_executable(example1      src/example1.cpp)
  add_executable(example2      src/example2.cpp)
  add_executable(example3      src/example3.cpp)
  add_executable(example4      src/example4.cpp)
  add_executable(example_icons src/example_icons.cpp)
  add_executable(ngserver      examples/ngserver.cpp examples/guieditor_json.cpp)
  add_executable(nslabels      examples/nslabels.cpp)
  add_executable(nanovg-colorfont-atlas examples/nanovg-colorfont-atlas.cpp)
  add_executable(imagestash_test examples/imagestash_test.cpp)
  # Headless: packs both atlas packers to the cap and validates every step.
  add_executable(imagestash_atlas_check examples/imagestash_atlas_check.cpp)
  target_include_directories(imagestash_atlas_check PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/ext/nanovgd/src)
  add_executable(flexdemo 	   examples/flexdemo.cpp)
  add_executable(flexsample    examples/flexsample.cpp)
  add_executable(screentest    examples/screentest.cpp)
  add_executable(flowsheet     examples/flowsheet.cpp)
  add_executable(flextest 	   examples/flextest.cpp)
  add_executable(guieditor     examples/guieditor.cpp examples/guieditor_json.cpp examples/guieditor_json_editor.cpp)
  add_executable(json2cpp      examples/json2cpp.cpp)
  # json2cpp deliberately doesn't link nanogui; it only needs include/dict.h.
  target_include_directories(json2cpp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
  add_executable(folderview    examples/folderview.cpp)
  add_executable(datatest      examples/datatest.cpp)
  # Vendored Gumbo HTML5 parser (ext/gumbo submodule), used by nmail to
  # render text/html message bodies.
  file(GLOB GUMBO_SOURCES CONFIGURE_DEPENDS ext/gumbo/src/*.c)
  add_library(gumbo STATIC ${GUMBO_SOURCES})
  target_include_directories(gumbo PUBLIC ext/gumbo/src)
  if (MSVC AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/ext/gumbo/visualc/include")
    target_include_directories(gumbo PRIVATE ext/gumbo/visualc/include)
  endif()
  set_target_properties(gumbo PROPERTIES POSITION_INDEPENDENT_CODE ON)
  if (MSVC)
    target_compile_options(gumbo PRIVATE /W0)
  endif()

  if (WIN32)
    set(NMAIL_SOCKET nmail/nmail_socket_win.c)
    set(NMAIL_SYS_LIBS ws2_32 shell32 crypt32)
  else()
    set(NMAIL_SOCKET nmail/nmail_socket.c)
    set(NMAIL_SYS_LIBS pthread)
  endif()

  # Vendored miniz: DEFLATE for nmail's IMAP COMPRESS, and the zip reader
  # and writer for pagemade publications (miniz_zip.c).
  add_library(miniz STATIC ext/miniz/miniz.c ext/miniz/miniz_tdef.c
      ext/miniz/miniz_tinfl.c ext/miniz/miniz_zip.c)
  # Upstream generates miniz_export.h via generate_export_header(); for this
  # static build the empty-decoration equivalent is all miniz.h needs.
  file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/miniz_gen/miniz_export.h"
"#ifndef MINIZ_EXPORT_H\n"
"#define MINIZ_EXPORT_H\n"
"#define MINIZ_EXPORT\n"
"#define MINIZ_NO_EXPORT\n"
"#define MINIZ_DEPRECATED\n"
"#define MINIZ_DEPRECATED_EXPORT MINIZ_EXPORT\n"
"#define MINIZ_DEPRECATED_NO_EXPORT MINIZ_NO_EXPORT\n"
"#endif\n")
  target_include_directories(miniz PUBLIC ext/miniz "${CMAKE_CURRENT_BINARY_DIR}/miniz_gen")
  set_target_properties(miniz PROPERTIES POSITION_INDEPENDENT_CODE ON)

  set(NMAIL_HTML_SOURCES
      nmail/htmldocument.cpp
      nmail/html_css.cpp
      nmail/html_widgets.cpp
      nmail/html_build.cpp
      nmail/html_edit.cpp)
  add_executable(nmail         nmail/nmail.cpp nmail/nmail_config.cpp nmail/mail_worker.cpp nmail/mail_widgets.cpp nmail/mail_format.cpp nmail/imap_client.cpp nmail/smtp_client.cpp nmail/contacts.cpp nmail/outgoing_mail.cpp ${NMAIL_SOCKET} ${NMAIL_HTML_SOURCES})
  add_executable(nmail_view    nmail/nmail_view.cpp ${NMAIL_HTML_SOURCES} nmail/imap_client.cpp ${NMAIL_SOCKET})
  if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/nmail/sketch/htmldoc_test.cpp)
    add_executable(htmldoc_test  nmail/sketch/htmldoc_test.cpp ${NMAIL_HTML_SOURCES} ${NMAIL_SOCKET})
    target_include_directories(htmldoc_test PRIVATE nmail/ ${CMAKE_CURRENT_SOURCE_DIR})
    set_target_properties(htmldoc_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/bin)
    target_link_libraries(htmldoc_test  nanogui ${NMAIL_SYS_LIBS} gumbo ${NANOGUI_LIBS})
    if(OPENSSL_FOUND)
      target_compile_definitions(htmldoc_test PRIVATE HAVE_OPENSSL)
      target_link_libraries(htmldoc_test OpenSSL::SSL OpenSSL::Crypto)
    endif()
  endif()
  if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/nmail/sketch/spinner_test.cpp)
    add_executable(spinner_test  nmail/sketch/spinner_test.cpp)
    target_include_directories(spinner_test PRIVATE nmail/ ${CMAKE_CURRENT_SOURCE_DIR})
    set_target_properties(spinner_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/bin)
    target_link_libraries(spinner_test  nanogui pthread ${NANOGUI_LIBS})
  endif()
  if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tst/gold_diff.cpp)
    add_executable(gold_diff tst/gold_diff.cpp)
    target_include_directories(gold_diff PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ext/nanovg/src)
    set_target_properties(gold_diff PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/bin)
    target_link_libraries(gold_diff m)
  endif()

  target_link_libraries(example1      nanogui)
  target_link_libraries(example2      nanogui)
  target_link_libraries(example3      nanogui ${NANOGUI_LIBS}) # For OpenGL
  target_link_libraries(example4      nanogui)
  target_link_libraries(example_icons nanogui)
  target_link_libraries(ngserver      nanogui)
  target_link_libraries(nslabels      nanogui)
  target_link_libraries(flexdemo	  nanogui)
  target_link_libraries(flexsample	  nanogui)
  target_link_libraries(screentest   nanogui)
  target_link_libraries(flowsheet	  nanogui)
  target_link_libraries(flextest	  nanogui)
  target_link_libraries(folderview    nanogui)
  target_link_libraries(datatest      nanogui)
  target_include_directories(nmail PRIVATE
      nmail/
      ${CMAKE_CURRENT_SOURCE_DIR})
  # Output name "nmail" would collide with the nmail/ source directory
  set_target_properties(nmail PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/bin
      RUNTIME_OUTPUT_DIRECTORY_DEBUG ${CMAKE_CURRENT_BINARY_DIR}/bin
      RUNTIME_OUTPUT_DIRECTORY_RELEASE ${CMAKE_CURRENT_BINARY_DIR}/bin
      RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO ${CMAKE_CURRENT_BINARY_DIR}/bin)
  set_target_properties(nmail_view PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/bin
      RUNTIME_OUTPUT_DIRECTORY_DEBUG ${CMAKE_CURRENT_BINARY_DIR}/bin
      RUNTIME_OUTPUT_DIRECTORY_RELEASE ${CMAKE_CURRENT_BINARY_DIR}/bin
      RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO ${CMAKE_CURRENT_BINARY_DIR}/bin)
  target_include_directories(nmail_view PRIVATE
      nmail/
      ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(nmail         nanogui ${NMAIL_SYS_LIBS} gumbo miniz ${NANOGUI_LIBS})
  target_link_libraries(nmail_view    nanogui ${NMAIL_SYS_LIBS} gumbo miniz ${NANOGUI_LIBS})

  # Keep in step with the -DNMAIL_VERSION passed to makensis by build_win_pkg.ps1.
  set(NMAIL_VERSION "0.1.0" CACHE STRING "nmail version (Info.plist, installer)")

  # -------------------------------------------------------------------------
  # nmail packaging: GUI subsystem on Windows, .app bundle on macOS, and the
  # nmail logo as the application icon on all three.  nmail_view is a command
  # line tool (--dump/--gold/--screenshot), so it keeps its console and stays
  # an unbundled binary.
  # -------------------------------------------------------------------------
  if (WIN32)
    # Without this the exe links /SUBSYSTEM:CONSOLE and Windows opens a console
    # window behind the app.  /ENTRY keeps the portable int main(): MSVC's
    # /SUBSYSTEM:WINDOWS otherwise demands a WinMain.
    set_target_properties(nmail PROPERTIES WIN32_EXECUTABLE TRUE)
    if (MSVC)
      target_link_options(nmail PRIVATE "/ENTRY:mainCRTStartup")
    endif()
    target_sources(nmail PRIVATE resources/nmail.rc)
  elseif (APPLE)
    # A Dock/Finder icon requires a bundle; glfwSetWindowIcon is a no-op here.
    set_target_properties(nmail PROPERTIES
      MACOSX_BUNDLE TRUE
      MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/resources/nmail-Info.plist.in"
      MACOSX_BUNDLE_BUNDLE_NAME "nmail"
      MACOSX_BUNDLE_EXECUTABLE_NAME "nmail"
      MACOSX_BUNDLE_GUI_IDENTIFIER "org.adamantine.nmail"
      MACOSX_BUNDLE_ICON_FILE "nmail.icns"
      MACOSX_BUNDLE_SHORT_VERSION_STRING "${NMAIL_VERSION}"
      MACOSX_BUNDLE_BUNDLE_VERSION "${NMAIL_VERSION}"
      BUILD_WITH_INSTALL_RPATH TRUE
      INSTALL_RPATH "@executable_path/../Frameworks")

    # Contents/Resources/nmail.icns
    target_sources(nmail PRIVATE resources/nmail.icns)
    set_source_files_properties(resources/nmail.icns PROPERTIES
      MACOSX_PACKAGE_LOCATION "Resources")

    # theme.cpp loads "resources/NotoColorEmoji.ttf" relative to the working
    # directory.  Ship the faces at Contents/Resources/resources/ so the chdir
    # that nmail does at startup finds them when launched from Finder.
    file(GLOB NMAIL_BUNDLE_FONTS "${CMAKE_CURRENT_SOURCE_DIR}/resources/*.ttf")
    target_sources(nmail PRIVATE ${NMAIL_BUNDLE_FONTS})
    set_source_files_properties(${NMAIL_BUNDLE_FONTS} PROPERTIES
      MACOSX_PACKAGE_LOCATION "Resources/resources"
      HEADER_FILE_ONLY TRUE)

    # Copy libnanogui plus Homebrew deps (freetype, openssl, libpng, …) into
    # Contents/Frameworks and rewrite install names to @rpath so the .app
    # runs on machines without those prefixes.
    add_custom_command(TARGET nmail POST_BUILD
      COMMAND ${CMAKE_COMMAND}
        -DAPP=$<TARGET_BUNDLE_DIR:nmail>
        -DEXE=$<TARGET_FILE:nmail>
        -DSEARCH_DIRS=$<TARGET_FILE_DIR:nanogui>
        -P ${CMAKE_CURRENT_SOURCE_DIR}/resources/macos_bundle_dylibs.cmake
      VERBATIM)
    set_property(TARGET nmail APPEND PROPERTY LINK_DEPENDS
      "${CMAKE_CURRENT_SOURCE_DIR}/resources/macos_bundle_dylibs.cmake")
  else()
    # Freedesktop launcher entry; Icon=nmail resolves through the hicolor theme.
    install(TARGETS nmail RUNTIME DESTINATION bin)
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/resources/nmail.desktop"
            DESTINATION share/applications)
    foreach (_sz 16 24 32 48 64 128 256 512)
      install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/resources/icons/nmail-${_sz}.png"
              DESTINATION "share/icons/hicolor/${_sz}x${_sz}/apps"
              RENAME "nmail.png")
    endforeach()
  endif()
  # STARTTLS / imaps support in nmail_socket.c / nmail_socket_win.c
  if (WIN32 AND EXISTS "C:/Program Files/OpenSSL-Win64/lib/VC/x64/MD/libssl.lib")
    set(_NMAIL_SSL_LIB "C:/Program Files/OpenSSL-Win64/lib/VC/x64/MD/libssl.lib")
    set(_NMAIL_CRYPTO_LIB "C:/Program Files/OpenSSL-Win64/lib/VC/x64/MD/libcrypto.lib")
    set(_NMAIL_SSL_INC "C:/Program Files/OpenSSL-Win64/include")
    if (NOT TARGET OpenSSL::Crypto)
      add_library(OpenSSL::Crypto UNKNOWN IMPORTED)
      set_target_properties(OpenSSL::Crypto PROPERTIES
        IMPORTED_LOCATION "${_NMAIL_CRYPTO_LIB}"
        INTERFACE_INCLUDE_DIRECTORIES "${_NMAIL_SSL_INC}")
    endif()
    if (NOT TARGET OpenSSL::SSL)
      add_library(OpenSSL::SSL UNKNOWN IMPORTED)
      set_target_properties(OpenSSL::SSL PROPERTIES
        IMPORTED_LOCATION "${_NMAIL_SSL_LIB}"
        INTERFACE_INCLUDE_DIRECTORIES "${_NMAIL_SSL_INC}"
        INTERFACE_LINK_LIBRARIES OpenSSL::Crypto)
    endif()
    set(OPENSSL_FOUND TRUE)
    message(STATUS "nmail: using OpenSSL from C:/Program Files/OpenSSL-Win64")
  else()
    find_package(OpenSSL)
  endif()
  if (OPENSSL_FOUND)
    target_compile_definitions(nmail PRIVATE HAVE_OPENSSL)
    target_link_libraries(nmail OpenSSL::SSL OpenSSL::Crypto)
    target_compile_definitions(nmail_view PRIVATE HAVE_OPENSSL)
    target_link_libraries(nmail_view OpenSSL::SSL OpenSSL::Crypto)
    if (WIN32)
      file(GLOB _NMAIL_SSL_DLLS
        "C:/Program Files/OpenSSL-Win64/bin/libssl*.dll"
        "C:/Program Files/OpenSSL-Win64/bin/libcrypto*.dll")
      foreach(_t nmail nmail_view)
        foreach(_dll ${_NMAIL_SSL_DLLS})
          add_custom_command(TARGET ${_t} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
              "${_dll}" "$<TARGET_FILE_DIR:${_t}>"
            VERBATIM)
        endforeach()
      endforeach()
    endif()
  endif()
  # HEIC/AVIF photo attachments (phone pictures). Optional: without libheif
  # nmail previews only the formats stb_image knows (JPEG/PNG/GIF/BMP).
  find_package(PkgConfig QUIET)
  if (PkgConfig_FOUND)
    pkg_check_modules(LIBHEIF libheif)
  endif()
  if (LIBHEIF_FOUND)
    foreach(_t nmail nmail_view)
      target_compile_definitions(${_t} PRIVATE NMAIL_HAVE_HEIF=1)
      target_include_directories(${_t} PRIVATE ${LIBHEIF_INCLUDE_DIRS})
      target_link_directories(${_t} PRIVATE ${LIBHEIF_LIBRARY_DIRS})
      target_link_libraries(${_t} ${LIBHEIF_LIBRARIES})
    endforeach()
  else()
    message(STATUS "nmail: libheif not found, HEIC/AVIF attachment previews disabled.")
  endif()
  # nvgCreateFont("emoji") loads resources/NotoColorEmoji.ttf from disk
  # (other faces are embedded). Keep TTFs next to the executables.
  file(GLOB _NMAIL_FONTS "${CMAKE_CURRENT_SOURCE_DIR}/resources/*.ttf")
  if (_NMAIL_FONTS)
    foreach(_t nmail nmail_view)
      add_custom_command(TARGET ${_t} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
          "$<TARGET_FILE_DIR:${_t}>/resources"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${_NMAIL_FONTS} "$<TARGET_FILE_DIR:${_t}>/resources"
        VERBATIM)
    endforeach()
  endif()
  target_link_libraries(nanovg-colorfont-atlas nanogui ${NANOGUI_LIBS})
  target_link_libraries(imagestash_test nanogui ${NANOGUI_LIBS})
  target_link_libraries(guieditor nanogui ${NANOGUI_LIBS})

  # pagemade: page layout. The composer is HarfBuzz only (no NanoVG); the
  # app draws it in a NanoGUI view. Moves to pagemade/CMakeLists.txt later.
  # Windows has no pkg-config HarfBuzz. Build the vendored release the same
  # way FreeType and SQLite are: source in ext/, static, and out of the
  # default target so nmail does not build it.
  if (WIN32 AND NOT HARFBUZZ_FOUND AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/ext/harfbuzz/CMakeLists.txt")
    set(HB_BUILD_SUBSET ON CACHE BOOL "" FORCE)
    set(HB_BUILD_UTILS OFF CACHE BOOL "" FORCE)
    set(HB_BUILD_RASTER OFF CACHE BOOL "" FORCE)
    set(HB_BUILD_VECTOR OFF CACHE BOOL "" FORCE)
    set(HB_BUILD_GPU OFF CACHE BOOL "" FORCE)
    set(HB_HAVE_GLIB OFF CACHE BOOL "" FORCE)
    set(HB_HAVE_GOBJECT OFF CACHE BOOL "" FORCE)
    set(HB_HAVE_ICU OFF CACHE BOOL "" FORCE)
    set(HB_HAVE_GRAPHITE2 OFF CACHE BOOL "" FORCE)
    set(HB_HAVE_CAIRO OFF CACHE BOOL "" FORCE)
    set(HB_HAVE_UNISCRIBE OFF CACHE BOOL "" FORCE)
    set(HB_HAVE_GDI OFF CACHE BOOL "" FORCE)
    set(HB_HAVE_DIRECTWRITE OFF CACHE BOOL "" FORCE)
    set(SKIP_INSTALL_ALL ON CACHE BOOL "" FORCE)
    add_subdirectory(ext/harfbuzz EXCLUDE_FROM_ALL)
    if (NOT TARGET harfbuzz OR NOT TARGET harfbuzz-subset)
      message(FATAL_ERROR "pagemade: ext/harfbuzz did not produce harfbuzz and harfbuzz-subset")
    endif()
    # hb.h includes the generated hb-features.h, which is not next to the sources.
    target_include_directories(harfbuzz PUBLIC
        $<BUILD_INTERFACE:${harfbuzz_BINARY_DIR}/src>)
    if (MSVC)
      target_compile_options(harfbuzz PRIVATE /W0)
      target_compile_options(harfbuzz-subset PRIVATE /W0)
    endif()
    set(HARFBUZZ_FOUND TRUE)
    set(HARFBUZZ_INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/ext/harfbuzz/src"
        "${harfbuzz_BINARY_DIR}/src")
    set(HARFBUZZ_LIBRARY_DIRS "")
    set(HARFBUZZ_LINK_LIBRARIES harfbuzz)
    set(HARFBUZZ_SUBSET_FOUND TRUE)
    set(HARFBUZZ_SUBSET_INCLUDE_DIRS "${HARFBUZZ_INCLUDE_DIRS}")
    set(HARFBUZZ_SUBSET_LINK_LIBRARIES harfbuzz-subset)
    message(STATUS "pagemade: using vendored HarfBuzz (ext/harfbuzz).")
  endif()
  if (HARFBUZZ_FOUND)
    # Vendored libunibreak (ext/libunibreak, zlib licence): UAX #14 line
    # breaking plus grapheme and word boundaries for the editor.
    file(GLOB UNIBREAK_SOURCES CONFIGURE_DEPENDS ext/libunibreak/src/*.c)
    # eastasianwidthdata.c is #included by eastasianwidthdef.c; compiling it
    # standalone yields a duplicate `ub_is_op_east_asian` symbol at link time.
    list(FILTER UNIBREAK_SOURCES EXCLUDE REGEX "eastasianwidthdata\\.c$")
    add_library(unibreak STATIC ${UNIBREAK_SOURCES})
    target_include_directories(unibreak PUBLIC ext/libunibreak/src)
    set_target_properties(unibreak PROPERTIES POSITION_INDEPENDENT_CODE ON)
    if (MSVC)
      target_compile_options(unibreak PRIVATE /W0)
    endif()

    add_library(pagemade_composer STATIC
        pagemade/src/composer/font.cpp
        pagemade/src/composer/composer.cpp
        pagemade/src/composer/hyphenator.cpp
        pagemade/src/composer/edit.cpp)
    target_include_directories(pagemade_composer PUBLIC
        pagemade/src ${HARFBUZZ_INCLUDE_DIRS})
    target_link_directories(pagemade_composer PUBLIC ${HARFBUZZ_LIBRARY_DIRS})
    target_link_libraries(pagemade_composer PUBLIC unibreak ${HARFBUZZ_LINK_LIBRARIES})

    # The vendored build (Windows) makes the harfbuzz-subset target. Test
    # that, not HARFBUZZ_SUBSET_FOUND: pkg-config caches _FOUND, so on a
    # second configure the check would be skipped and the link list empty.
    if (NOT TARGET harfbuzz-subset)
      pkg_check_modules(HARFBUZZ_SUBSET harfbuzz-subset)
    endif()
    if (NOT HARFBUZZ_SUBSET_FOUND)
      message(STATUS "pagemade: harfbuzz-subset not found, PDF export needs it.")
    endif()

    # HEIC and AVIF pictures (phone photos). Optional: without it pagemade
    # opens PNG and JPEG only.
    if (PkgConfig_FOUND)
      pkg_check_modules(LIBHEIF libheif)
    endif()
    if (NOT LIBHEIF_FOUND)
      message(STATUS "pagemade: libheif not found, HEIC/AVIF pictures disabled.")
    endif()
    # libjpeg(-turbo) decodes screen views of JPEGs at 1/2, 1/4 or 1/8 size.
    # Without it they are fully decoded by stb, then shrunk.
    find_package(JPEG)
    if (NOT JPEG_FOUND)
      message(STATUS "pagemade: libjpeg not found, JPEG previews decode at full size.")
    endif()

    add_executable(pagemade_app
        pagemade/src/main.cpp
        pagemade/src/composerview.cpp
        pagemade/src/story_editor.cpp
        pagemade/src/styles_panel.cpp
        pagemade/src/render_nvg.cpp
        pagemade/src/raster_nvg.cpp
        pagemade/src/plugin/pdf_export.cpp
        pagemade/src/default_fonts.cpp
        pagemade/src/system_fonts.cpp
        pagemade/src/font_menu.cpp
        pagemade/src/font_menu_ui.cpp
        pagemade/src/page.cpp
        pagemade/src/masters.cpp
        pagemade/src/geometry.cpp
        pagemade/src/drawlist.cpp
        pagemade/src/uri.cpp
        pagemade/src/docfile.cpp
        pagemade/src/file_replace.cpp
        pagemade/src/image.cpp
        pagemade/src/image_color.cpp
        pagemade/src/vector.cpp
        pagemade/src/plugin/xml.cpp
        pagemade/src/plugin/svg_import.cpp
        pagemade/src/plugin/svg_place.cpp
        pagemade/src/plugin/plugin.cpp
        pagemade/src/plugin/pdf_parse.cpp
        pagemade/src/plugin/pdf_import.cpp
        pagemade/src/setup_adjust.cpp
        pagemade/src/dialogs.cpp
        pagemade/src/image_assets.cpp
        pagemade/src/layout_templates.cpp
        pagemade/src/layouts_panel.cpp
        pagemade/src/masters_panel.cpp
        pagemade/src/gradient_dialog.cpp
        pagemade/src/plugin/svg_export.cpp
        pagemade/src/tool_tabs.cpp
        pagemade/src/dock_window.cpp
        pagemade/src/layers_panel.cpp
        pagemade/src/find_panel.cpp
        pagemade/src/find_replace.cpp
        pagemade/src/pdf_dialog.cpp
        pagemade/src/print_dialog.cpp
        pagemade/src/ruler.cpp
        pagemade/src/paragraph_panel.cpp
        pagemade/src/swatch_library.cpp
        pagemade/src/swatch_menu.cpp
        pagemade/src/sample.cpp
        $<IF:$<BOOL:${WIN32}>,pagemade/src/print_none.cpp,pagemade/src/print_spool.cpp>)
    add_executable(pagemade_book
        pagemade/src/book_gen.cpp
        pagemade/src/default_fonts.cpp
        pagemade/src/system_fonts.cpp
        pagemade/src/font_menu.cpp
        pagemade/src/page.cpp
        pagemade/src/masters.cpp
        pagemade/src/geometry.cpp
        pagemade/src/drawlist.cpp
        pagemade/src/uri.cpp
        pagemade/src/docfile.cpp
        pagemade/src/file_replace.cpp
        pagemade/src/image.cpp
        pagemade/src/image_color.cpp
        pagemade/src/vector.cpp
        pagemade/src/plugin/xml.cpp
        pagemade/src/plugin/svg_import.cpp
        pagemade/src/plugin/svg_place.cpp
        pagemade/src/plugin/plugin.cpp
        pagemade/src/plugin/pdf_parse.cpp
        pagemade/src/plugin/pdf_import.cpp
        pagemade/src/setup_adjust.cpp
        pagemade/src/image_stb.cpp
        pagemade/src/swatch_library.cpp
        pagemade/src/sample.cpp)
    add_executable(pagemade_compose_test
        pagemade/src/compose_test.cpp
        pagemade/src/find_replace.cpp
        pagemade/src/layout_templates.cpp
        pagemade/src/plugin/svg_export.cpp
        pagemade/src/plugin/pdf_export.cpp
        pagemade/src/default_fonts.cpp
        pagemade/src/system_fonts.cpp
        pagemade/src/font_menu.cpp
        pagemade/src/page.cpp
        pagemade/src/masters.cpp
        pagemade/src/geometry.cpp
        pagemade/src/drawlist.cpp
        pagemade/src/uri.cpp
        pagemade/src/docfile.cpp
        pagemade/src/file_replace.cpp
        pagemade/src/image.cpp
        pagemade/src/image_color.cpp
        pagemade/src/vector.cpp
        pagemade/src/plugin/xml.cpp
        pagemade/src/plugin/svg_import.cpp
        pagemade/src/plugin/svg_place.cpp
        pagemade/src/plugin/plugin.cpp
        pagemade/src/plugin/pdf_parse.cpp
        pagemade/src/plugin/pdf_import.cpp
        pagemade/src/setup_adjust.cpp
        pagemade/src/image_stb.cpp
        pagemade/src/swatch_library.cpp
        pagemade/src/sample.cpp)
    # Times the screen draw path for a publication, without a window.
    add_executable(pagemade_render_bench
        pagemade/src/render_bench.cpp
        pagemade/src/render_nvg.cpp
        pagemade/src/default_fonts.cpp
        pagemade/src/system_fonts.cpp
        pagemade/src/page.cpp
        pagemade/src/masters.cpp
        pagemade/src/geometry.cpp
        pagemade/src/drawlist.cpp
        pagemade/src/uri.cpp
        pagemade/src/docfile.cpp
        pagemade/src/file_replace.cpp
        pagemade/src/image.cpp
        pagemade/src/image_color.cpp
        pagemade/src/vector.cpp
        pagemade/src/plugin/xml.cpp
        pagemade/src/plugin/svg_import.cpp
        pagemade/src/plugin/svg_place.cpp
        pagemade/src/plugin/plugin.cpp
        pagemade/src/plugin/pdf_parse.cpp
        pagemade/src/plugin/pdf_import.cpp
        pagemade/src/image_stb.cpp
        pagemade/src/sample.cpp)
    foreach(_t pagemade_app pagemade_compose_test pagemade_book pagemade_render_bench)
      # dict.h (the JSON reader) and fscompat.h are under include/, which
      # pagemade_compose_test doesn't get via libnanogui. nanovg_exif.h and
      # stb_image.h live with nanovgd.
      target_include_directories(${_t} PRIVATE
          ${CMAKE_CURRENT_SOURCE_DIR}/include
          ${CMAKE_CURRENT_SOURCE_DIR}/ext/nanovgd/src)
      # FreeType reads the fonts embedded in placed PDFs (plugin/pdf_import.cpp)
      if (FREETYPE_INCLUDE_DIRS)
        target_include_directories(${_t} PRIVATE ${FREETYPE_INCLUDE_DIRS})
      endif()
      target_link_libraries(${_t} ${FREETYPE_LIBRARIES})
      target_compile_definitions(${_t} PRIVATE
          PAGEMADE_RESOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/resources"
          PAGEMADE_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/pagemade/resources")
      if (JPEG_FOUND)
        target_compile_definitions(${_t} PRIVATE PAGEMADE_HAVE_LIBJPEG=1)
        target_include_directories(${_t} PRIVATE ${JPEG_INCLUDE_DIRS})
        target_link_libraries(${_t} ${JPEG_LIBRARIES})
      endif()
      if (LIBHEIF_FOUND)
        target_compile_definitions(${_t} PRIVATE PAGEMADE_HAVE_HEIF=1)
        target_include_directories(${_t} PRIVATE ${LIBHEIF_INCLUDE_DIRS})
        target_link_directories(${_t} PRIVATE ${LIBHEIF_LIBRARY_DIRS})
        target_link_libraries(${_t} ${LIBHEIF_LIBRARIES})
      endif()
      if (WIN32)
        target_link_libraries(${_t} dwrite)
      endif()
      if (MSVC)
        target_compile_options(${_t} PRIVATE
          "/FI${CMAKE_CURRENT_SOURCE_DIR}/include/nanogui/win32_nolegacy.h")
      endif()
    endforeach()
    target_link_libraries(pagemade_app pagemade_composer nanogui miniz
        ${HARFBUZZ_SUBSET_LINK_LIBRARIES} ${NANOGUI_LIBS})
    target_link_libraries(pagemade_compose_test pagemade_composer miniz
        ${HARFBUZZ_SUBSET_LINK_LIBRARIES})
    target_link_libraries(pagemade_book pagemade_composer miniz
        ${HARFBUZZ_SUBSET_LINK_LIBRARIES})
    target_link_libraries(pagemade_render_bench pagemade_composer nanogui miniz
        ${HARFBUZZ_SUBSET_LINK_LIBRARIES} ${NANOGUI_LIBS})
    # Output name "pagemade" would collide with the pagemade/ source directory
    set_target_properties(pagemade_app PROPERTIES OUTPUT_NAME pagemade)
    set_target_properties(pagemade_app pagemade_compose_test pagemade_book pagemade_render_bench PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/bin
        RUNTIME_OUTPUT_DIRECTORY_DEBUG ${CMAKE_CURRENT_BINARY_DIR}/bin
        RUNTIME_OUTPUT_DIRECTORY_RELEASE ${CMAKE_CURRENT_BINARY_DIR}/bin
        RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO ${CMAKE_CURRENT_BINARY_DIR}/bin)

    # macOS application bundle, same shape as nmail.app. Fonts and hyphenation
    # data go in Contents/Resources. HarfBuzz, libheif, libjpeg, FreeType and
    # their dependencies are copied into Contents/Frameworks and rewritten to
    # @rpath, so the app does not need Homebrew on the machine that runs it.
    # libheif codec plugins are dlopen'd; they are seeded separately and land
    # in Contents/Frameworks/heif.
    if (APPLE)
      target_sources(pagemade_app PRIVATE pagemade/src/mac_open.mm)
      target_link_libraries(pagemade_app "-framework Cocoa")
      set(PAGEMADE_VERSION "1.1.0" CACHE STRING "PageMade version (Info.plist)")
      set_target_properties(pagemade_app PROPERTIES
        MACOSX_BUNDLE TRUE
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/resources/pagemade-Info.plist.in"
        MACOSX_BUNDLE_BUNDLE_NAME "PageMade"
        MACOSX_BUNDLE_EXECUTABLE_NAME "pagemade"
        MACOSX_BUNDLE_GUI_IDENTIFIER "org.adamantine.pagemade"
        MACOSX_BUNDLE_ICON_FILE "pagemade.icns"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${PAGEMADE_VERSION}"
        MACOSX_BUNDLE_BUNDLE_VERSION "${PAGEMADE_VERSION}"
        BUILD_WITH_INSTALL_RPATH TRUE
        INSTALL_RPATH "@executable_path/../Frameworks")

      # Dock and Finder read Contents/Resources/pagemade.icns. The PNG may be
      # portrait; the script keeps the center square.
      set(_pm_icns "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/pagemade.icns")
      add_custom_command(
        OUTPUT "${_pm_icns}"
        COMMAND ${CMAKE_COMMAND}
          -DSRC=${CMAKE_CURRENT_SOURCE_DIR}/resources/pagemade-icon.png
          -DDST=${_pm_icns}
          -P ${CMAKE_CURRENT_SOURCE_DIR}/resources/macos_make_icns.cmake
        DEPENDS
          "${CMAKE_CURRENT_SOURCE_DIR}/resources/pagemade-icon.png"
          "${CMAKE_CURRENT_SOURCE_DIR}/resources/macos_make_icns.cmake"
        COMMENT "Building pagemade.icns"
        VERBATIM)
      target_sources(pagemade_app PRIVATE "${_pm_icns}")
      set_source_files_properties("${_pm_icns}" PROPERTIES
        MACOSX_PACKAGE_LOCATION "Resources"
        GENERATED TRUE)

      file(GLOB PAGEMADE_BUNDLE_FONTS "${CMAKE_CURRENT_SOURCE_DIR}/resources/*.ttf")
      target_sources(pagemade_app PRIVATE ${PAGEMADE_BUNDLE_FONTS})
      set_source_files_properties(${PAGEMADE_BUNDLE_FONTS} PROPERTIES
        MACOSX_PACKAGE_LOCATION "Resources/resources"
        HEADER_FILE_ONLY TRUE)

      file(GLOB PAGEMADE_HYPH_FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/pagemade/resources/hyphenation/*")
      target_sources(pagemade_app PRIVATE ${PAGEMADE_HYPH_FILES})
      set_source_files_properties(${PAGEMADE_HYPH_FILES} PROPERTIES
        MACOSX_PACKAGE_LOCATION "Resources/pagemade/resources/hyphenation"
        HEADER_FILE_ONLY TRUE)

      set(_pm_search "$<TARGET_FILE_DIR:nanogui>")
      if (IS_DIRECTORY "/opt/homebrew/lib")
        string(APPEND _pm_search ":/opt/homebrew/lib")
      endif()
      if (IS_DIRECTORY "/usr/local/lib")
        string(APPEND _pm_search ":/usr/local/lib")
      endif()
      foreach (_d ${HARFBUZZ_LIBRARY_DIRS} ${LIBHEIF_LIBRARY_DIRS})
        if (_d)
          string(APPEND _pm_search ":${_d}")
        endif()
      endforeach()

      set(_pm_plugins "")
      if (LIBHEIF_FOUND AND PKG_CONFIG_EXECUTABLE)
        execute_process(
          COMMAND ${PKG_CONFIG_EXECUTABLE} --variable=pluginsdir libheif
          OUTPUT_VARIABLE _pm_plugindir
          OUTPUT_STRIP_TRAILING_WHITESPACE
          ERROR_QUIET)
        set(_pm_plug_dirs "")
        if (_pm_plugindir)
          list(APPEND _pm_plug_dirs "${_pm_plugindir}")
        endif()
        foreach (_d ${LIBHEIF_LIBRARY_DIRS})
          list(APPEND _pm_plug_dirs "${_d}/libheif")
        endforeach()
        list(APPEND _pm_plug_dirs "/opt/homebrew/lib/libheif" "/usr/local/lib/libheif")
        foreach (_d ${_pm_plug_dirs})
          file(GLOB _found "${_d}/*.dylib")
          list(APPEND _pm_plugins ${_found})
        endforeach()
        if (_pm_plugins)
          list(REMOVE_DUPLICATES _pm_plugins)
          message(STATUS "pagemade: bundling libheif plugins ${_pm_plugins}")
        endif()
      endif()
      string(REPLACE ";" ":" _pm_plugins_arg "${_pm_plugins}")
      set(_pm_plugin_subdir "")
      if (_pm_plugins)
        set(_pm_plugin_subdir "heif")
      endif()

      add_custom_command(TARGET pagemade_app POST_BUILD
        COMMAND ${CMAKE_COMMAND}
          -DAPP=$<TARGET_BUNDLE_DIR:pagemade_app>
          -DEXE=$<TARGET_FILE:pagemade_app>
          "-DSEARCH_DIRS=${_pm_search}"
          "-DEXTRA_BINS=${_pm_plugins_arg}"
          "-DPLUGIN_SUBDIR=${_pm_plugin_subdir}"
          -P ${CMAKE_CURRENT_SOURCE_DIR}/resources/macos_bundle_dylibs.cmake
        VERBATIM)
      set_property(TARGET pagemade_app APPEND PROPERTY LINK_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/resources/macos_bundle_dylibs.cmake")
    endif()

    # Same Windows packaging as nmail: no console window, and the faces
    # NanoGUI loads from resources/ sit next to the executable.
    if (WIN32)
      set_target_properties(pagemade_app PROPERTIES WIN32_EXECUTABLE TRUE)
      if (MSVC)
        target_link_options(pagemade_app PRIVATE "/ENTRY:mainCRTStartup")
      endif()
      # Explorer uses the lowest icon id; GLFW looks up the name GLFW_ICON.
      target_sources(pagemade_app PRIVATE resources/pagemade.rc)
      set(_PAGEMADE_HYPH
          ${CMAKE_CURRENT_SOURCE_DIR}/pagemade/resources/hyphenation/hyph-en-us.pat.txt
          ${CMAKE_CURRENT_SOURCE_DIR}/pagemade/resources/hyphenation/hyph-en-us.hyp.txt
          ${CMAKE_CURRENT_SOURCE_DIR}/pagemade/resources/hyphenation/hyph-en-us.LICENSE.txt)
      add_custom_command(TARGET pagemade_app POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
          "$<TARGET_FILE_DIR:pagemade_app>/resources/hyphenation"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${_PAGEMADE_HYPH} "$<TARGET_FILE_DIR:pagemade_app>/resources/hyphenation"
        VERBATIM)
      if (_NMAIL_FONTS)
        add_custom_command(TARGET pagemade_app POST_BUILD
          COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_FILE_DIR:pagemade_app>/resources"
          COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${_NMAIL_FONTS} "$<TARGET_FILE_DIR:pagemade_app>/resources"
          VERBATIM)
      endif()
    endif()
  else()
    message(STATUS "pagemade: HarfBuzz not found, skipping.")
  endif()

  # ---- SafeWatch: multi-room patient monitoring console ----
  set(LIBRE_BUILD_SHARED OFF)
  set(LIBRE_BUILD_STATIC ON)
  set(RE_LIBRARY re)
  set(RE_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/safewatch/ext/re/include")
  set(STATIC ON)
  set(MODULES "dtls_srtp;g711;ice;opus")
  if(WIN32)
    list(APPEND MODULES wasapi)
  elseif(APPLE)
    list(APPEND MODULES coreaudio)
  else()
    list(APPEND MODULES pulse)
  endif()
  add_subdirectory(safewatch/ext/re)
  add_subdirectory(safewatch/ext/baresip)

  find_package(CURL QUIET)
  if (NOT CURL_FOUND)
    message(FATAL_ERROR "safewatch: libcurl is required for server API access.")
  endif()
  add_executable(safewatch_app
      safewatch/main.cpp
      safewatch/client_config.cpp
      safewatch/server_api.cpp
      safewatch/sip_client.cpp
      safewatch/feed_grid.cpp
      safewatch/video_stream.cpp
      safewatch/video_renderer.cpp
      safewatch/audio_output.cpp)
  target_compile_definitions(safewatch_app PRIVATE
      SAFEWATCH_RESOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/safewatch/resources"
      SAFEWATCH_DEFAULT_CONFIG="${CMAKE_CURRENT_SOURCE_DIR}/safewatch/safewatch.toml")
  target_include_directories(safewatch_app PRIVATE safewatch/ext/re/include)
  target_link_libraries(safewatch_app nanogui CURL::libcurl baresip ${NANOGUI_LIBS})

  # Optional FFmpeg (libavformat/libavcodec/libavutil) for hardware-accelerated
  # RTSP H.264/H.265 decoding on Linux (VAAPI/CUDA/Vulkan/V4L2M2M), Windows 11
  # (D3D11VA/DXVA2/CUDA/Vulkan), and macOS (VideoToolbox).
  set(_SW_FFMPEG_FOUND FALSE)
  set(_SW_FFMPEG_INCS "")
  set(_SW_FFMPEG_LIBS "")
  find_package(PkgConfig QUIET)
  if (PkgConfig_FOUND)
    pkg_check_modules(SAFEWATCH_FFMPEG QUIET libavformat libavcodec libavutil libswresample)
    if (SAFEWATCH_FFMPEG_FOUND)
      set(_SW_FFMPEG_FOUND TRUE)
      set(_SW_FFMPEG_INCS ${SAFEWATCH_FFMPEG_INCLUDE_DIRS})
      set(_SW_FFMPEG_LIBS ${SAFEWATCH_FFMPEG_LINK_LIBRARIES})
    endif()
  endif()
  if (NOT _SW_FFMPEG_FOUND)
    set(_SW_FFMPEG_HINTS
        "${FFMPEG_ROOT}"
        "$ENV{FFMPEG_ROOT}"
        "${CMAKE_PREFIX_PATH}")
    find_path(_SW_AVFORMAT_INC libavformat/avformat.h HINTS ${_SW_FFMPEG_HINTS} PATH_SUFFIXES include)
    find_library(_SW_AVFORMAT_LIB   NAMES avformat   HINTS ${_SW_FFMPEG_HINTS} PATH_SUFFIXES lib)
    find_library(_SW_AVCODEC_LIB    NAMES avcodec    HINTS ${_SW_FFMPEG_HINTS} PATH_SUFFIXES lib)
    find_library(_SW_AVUTIL_LIB     NAMES avutil     HINTS ${_SW_FFMPEG_HINTS} PATH_SUFFIXES lib)
    find_library(_SW_SWRESAMPLE_LIB NAMES swresample HINTS ${_SW_FFMPEG_HINTS} PATH_SUFFIXES lib)
    if (_SW_AVFORMAT_INC AND _SW_AVFORMAT_LIB AND _SW_AVCODEC_LIB AND _SW_AVUTIL_LIB AND _SW_SWRESAMPLE_LIB)
      set(_SW_FFMPEG_FOUND TRUE)
      set(_SW_FFMPEG_INCS "${_SW_AVFORMAT_INC}")
      set(_SW_FFMPEG_LIBS "${_SW_AVFORMAT_LIB}" "${_SW_AVCODEC_LIB}" "${_SW_AVUTIL_LIB}" "${_SW_SWRESAMPLE_LIB}")
    endif()
  endif()
  if (_SW_FFMPEG_FOUND)
    message(STATUS "safewatch: FFmpeg RTSP hardware decoding enabled.")
    target_compile_definitions(safewatch_app PRIVATE SAFEWATCH_HAS_FFMPEG=1)
    if (_SW_FFMPEG_INCS)
      target_include_directories(safewatch_app PRIVATE ${_SW_FFMPEG_INCS})
    endif()
    target_link_libraries(safewatch_app ${_SW_FFMPEG_LIBS})
    if (WIN32)
      target_link_libraries(safewatch_app ws2_32 d3d11 winmm)
    endif()
  else()
    message(STATUS "safewatch: FFmpeg not found; building with placeholder feeds only.")
  endif()

  set_target_properties(safewatch_app PROPERTIES
      OUTPUT_NAME safewatch
      RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/bin
      RUNTIME_OUTPUT_DIRECTORY_DEBUG ${CMAKE_CURRENT_BINARY_DIR}/bin
      RUNTIME_OUTPUT_DIRECTORY_RELEASE ${CMAKE_CURRENT_BINARY_DIR}/bin
      RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO ${CMAKE_CURRENT_BINARY_DIR}/bin)

  # ---- Fourty-Two: web browser (NanoGUI + Gumbo + libcurl + QuickJS-NG) ----
  find_package(CURL QUIET)
  if (CURL_FOUND AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/ext/quickjs-ng/CMakeLists.txt")
    if (NOT TARGET qjs)
      set(_FT_BUILD_SHARED_SAVED ${BUILD_SHARED_LIBS})
      set(BUILD_SHARED_LIBS OFF)
      set(QJS_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
      set(QJS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
      set(QJS_BUILD_WERROR   OFF CACHE BOOL "" FORCE)
      set(CMAKE_POSITION_INDEPENDENT_CODE ON)
      add_subdirectory(ext/quickjs-ng EXCLUDE_FROM_ALL)
      set(BUILD_SHARED_LIBS ${_FT_BUILD_SHARED_SAVED})
    endif()

    add_executable(fourty_two
        fourty-two/main.cpp
        fourty-two/url.cpp
        fourty-two/net.cpp
        fourty-two/dom.cpp
        fourty-two/css.cpp
        fourty-two/js_quickjs.cpp
        fourty-two/media_player.cpp
        fourty-two/page_view.cpp
        fourty-two/svg_raster.cpp
        fourty-two/browser_tab.cpp
        fourty-two/browser_app.cpp
        pagemade/src/plugin/xml.cpp
        pagemade/src/plugin/svg_import.cpp
        pagemade/src/geometry.cpp)
    target_include_directories(fourty_two PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/fourty-two
        ${CMAKE_CURRENT_SOURCE_DIR}/pagemade/src
        ${CMAKE_CURRENT_SOURCE_DIR}/ext/quickjs-ng
        ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(fourty_two PRIVATE
        nanogui gumbo qjs CURL::libcurl ${NANOGUI_LIBS})

    if (_SW_FFMPEG_FOUND)
      target_sources(fourty_two PRIVATE
          safewatch/video_stream.cpp
          safewatch/video_renderer.cpp
          safewatch/audio_output.cpp)
      target_compile_definitions(fourty_two PRIVATE FT_HAVE_FFMPEG=1 SAFEWATCH_HAS_FFMPEG=1)
      if (_SW_FFMPEG_INCS)
        target_include_directories(fourty_two PRIVATE ${_SW_FFMPEG_INCS})
      endif()
      target_link_libraries(fourty_two PRIVATE ${_SW_FFMPEG_LIBS} ${CMAKE_DL_LIBS})
      if (WIN32)
        target_link_libraries(fourty_two PRIVATE ws2_32 d3d11 winmm)
      endif()
      message(STATUS "fourty-two: HTML5 video/audio enabled via SafeWatch FFmpeg stack.")
    endif()

    if (PkgConfig_FOUND)
      pkg_check_modules(FT_LIBWEBP QUIET libwebp)
    endif()
    if (FT_LIBWEBP_FOUND)
      target_compile_definitions(fourty_two PRIVATE FT_HAVE_WEBP=1)
      target_include_directories(fourty_two PRIVATE ${FT_LIBWEBP_INCLUDE_DIRS})
      target_link_directories(fourty_two PRIVATE ${FT_LIBWEBP_LIBRARY_DIRS})
      target_link_libraries(fourty_two PRIVATE ${FT_LIBWEBP_LIBRARIES})
    endif()

    if (LIBHEIF_FOUND)
      target_compile_definitions(fourty_two PRIVATE FT_HAVE_HEIF=1 NMAIL_HAVE_HEIF=1)
      target_include_directories(fourty_two PRIVATE ${LIBHEIF_INCLUDE_DIRS})
      target_link_directories(fourty_two PRIVATE ${LIBHEIF_LIBRARY_DIRS})
      target_link_libraries(fourty_two PRIVATE ${LIBHEIF_LIBRARIES})
    endif()

    set_target_properties(fourty_two PROPERTIES
        OUTPUT_NAME fourty-two
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/bin
        RUNTIME_OUTPUT_DIRECTORY_DEBUG ${CMAKE_CURRENT_BINARY_DIR}/bin
        RUNTIME_OUTPUT_DIRECTORY_RELEASE ${CMAKE_CURRENT_BINARY_DIR}/bin
        RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO ${CMAKE_CURRENT_BINARY_DIR}/bin)
    message(STATUS "fourty-two: browser enabled (libcurl + QuickJS-NG).")
  else()
    message(STATUS "fourty-two: skipped (requires libcurl and ext/quickjs-ng).")
  endif()

  # Copy icons for example application
  file(COPY resources/icons DESTINATION ${CMAKE_CURRENT_BINARY_DIR})
endif()

if (NANOGUI_BUILD_PYTHON)
  message(STATUS "NanoGUI: building the Python plugin.")
  if (NOT TARGET pybind11::module)
    find_package(Python COMPONENTS Interpreter Development REQUIRED)

    # Allow overriding the pybind11 library used to compile NanoGUI
    set(NANOGUI_PYBIND11_DIR "${CMAKE_CURRENT_SOURCE_DIR}/ext/pybind11"
      CACHE STRING "Path containing the 'pybind11' library used to compile nanogui.")

    add_subdirectory(${NANOGUI_PYBIND11_DIR} ext/pybind11)

    mark_as_advanced(
      USE_PYTHON_INCLUDE_DIR PYBIND11_INSTALL PYBIND11_TEST PYBIND11_NOPYTHON
      PYBIND11_FINDPYTHON PYBIND11_PYTHON_VERSION PYBIND11_WERROR
      NANOGUI_PYBIND11_DIR
    )
  endif()

  add_subdirectory(python)
else()
  message(STATUS "NanoGUI: not building the Python plugin.")
endif()

if (NANOGUI_BUILD_PYTHON AND NANOGUI_MASTER_PROJECT)
  # Create documentation for python plugin (optional target for developers)
  string(REPLACE " " ";" MKDOC_CXX_FLAGS_LIST ${CMAKE_CXX_FLAGS})
  get_property(MKDOC_INCLUDE_DIRECTORIES DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} PROPERTY INCLUDE_DIRECTORIES)
  get_property(MKDOC_COMPILE_DEFINITIONS DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} PROPERTY COMPILE_DEFINITIONS)

  foreach (value ${MKDOC_INCLUDE_DIRECTORIES})
    list(APPEND MKDOC_CXX_FLAGS_LIST -I${value})
  endforeach()

  # Make sure platform specific code gets kept in py_doc.h (specifically __doc_nanogui_chdir_to_bundle_parent)
  list(APPEND MKDOC_COMPILE_DEFINITIONS "DOXYGEN_DOCUMENTATION_BUILD")
  foreach (value ${MKDOC_COMPILE_DEFINITIONS})
    list(APPEND MKDOC_CXX_FLAGS_LIST -D${value})
  endforeach()

  add_custom_target(mkdoc USES_TERMINAL COMMAND
    python3 ${PROJECT_SOURCE_DIR}/docs/mkdoc_rst.py
      ${MKDOC_CXX_FLAGS_LIST}
      ${PROJECT_SOURCE_DIR}/include/nanogui/*.h
      > ${CMAKE_CURRENT_SOURCE_DIR}/python/py_doc.h)
endif()

# vim: set et ts=2 sw=2 ft=cmake nospell:
