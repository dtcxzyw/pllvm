cmake_minimum_required(VERSION 3.20)
project(pllvm LANGUAGES C CXX)

include(GNUInstallDirs)

# The dialect is defined against the LLVM IR of the linked toolchain, so the
# pllvm major version follows the linked LLVM major version. The latest LLVM
# development line is the default, while release lines remain buildable from
# the same source.
set(PLLVM_SUPPORTED_LLVM_MAJOR_MIN 23)
set(PLLVM_SUPPORTED_LLVM_MAJOR_MAX 24)

set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

option(PLLVM_ENABLE_WERROR "Treat warnings as errors" ON)
option(PLLVM_ENABLE_ASAN "Build with AddressSanitizer" OFF)
option(PLLVM_ENABLE_UBSAN "Build with UndefinedBehaviorSanitizer" OFF)
option(PLLVM_ENABLE_FUZZERS "Build libFuzzer targets" OFF)

set(PLLVM_LLVM_PREFIX "" CACHE PATH
  "LLVM installation prefix; defaults to the llvm-config on PATH")

# LLVM is not always on PATH: Homebrew keeps it keg-only on macOS, and the
# Windows installer does not add its bin directory by default. Probe the
# usual install locations before requiring llvm-config.
set(_pllvm_llvm_config_hints)
if(PLLVM_LLVM_PREFIX)
  list(APPEND _pllvm_llvm_config_hints "${PLLVM_LLVM_PREFIX}/bin")
elseif(DEFINED ENV{PLLVM_LLVM_PREFIX})
  list(APPEND _pllvm_llvm_config_hints "$ENV{PLLVM_LLVM_PREFIX}/bin")
endif()
if(APPLE)
  find_program(PLLVM_BREW_EXECUTABLE NAMES brew)
  if(PLLVM_BREW_EXECUTABLE)
    # Homebrew is not on CMake's default prefix path, so make Googletest and
    # other development packages visible to find_package.
    execute_process(
      COMMAND "${PLLVM_BREW_EXECUTABLE}" --prefix
      OUTPUT_VARIABLE _pllvm_brew_prefix
      ERROR_QUIET
      OUTPUT_STRIP_TRAILING_WHITESPACE
      RESULT_VARIABLE _pllvm_brew_result)
    if(_pllvm_brew_result EQUAL 0)
      list(APPEND CMAKE_PREFIX_PATH "${_pllvm_brew_prefix}")
    endif()
    foreach(_formula
        "llvm@${PLLVM_SUPPORTED_LLVM_MAJOR_MAX}"
        "llvm@${PLLVM_SUPPORTED_LLVM_MAJOR_MIN}"
        llvm)
      execute_process(
        COMMAND "${PLLVM_BREW_EXECUTABLE}" --prefix "${_formula}"
        OUTPUT_VARIABLE _brew_prefix
        ERROR_QUIET
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE _brew_result)
      if(_brew_result EQUAL 0 AND EXISTS "${_brew_prefix}/bin/llvm-config")
        list(APPEND _pllvm_llvm_config_hints "${_brew_prefix}/bin")
      endif()
    endforeach()
  endif()
elseif(WIN32 AND DEFINED ENV{ProgramFiles})
  file(TO_CMAKE_PATH "$ENV{ProgramFiles}/LLVM/bin" _pllvm_program_files_llvm)
  list(APPEND _pllvm_llvm_config_hints "${_pllvm_program_files_llvm}")
endif()
find_program(LLVM_CONFIG_EXECUTABLE NAMES llvm-config
  HINTS ${_pllvm_llvm_config_hints} REQUIRED)
execute_process(
  COMMAND ${LLVM_CONFIG_EXECUTABLE} --cmakedir
  OUTPUT_VARIABLE LLVM_CMAKE_DIR
  OUTPUT_STRIP_TRAILING_WHITESPACE
  RESULT_VARIABLE LLVM_CONFIG_RESULT)
if(NOT LLVM_CONFIG_RESULT EQUAL 0)
  message(FATAL_ERROR "llvm-config --cmakedir failed")
endif()
file(TO_CMAKE_PATH "${LLVM_CMAKE_DIR}" LLVM_CMAKE_DIR)
get_filename_component(LLVM_PREFIX "${LLVM_CMAKE_DIR}/../../.." ABSOLUTE)

if(NOT LLVM_DIR)
  set(LLVM_DIR "${LLVM_CMAKE_DIR}" CACHE PATH "LLVM CMake config directory")
endif()
if(NOT Clang_DIR)
  set(Clang_DIR "${LLVM_PREFIX}/lib/cmake/clang" CACHE PATH
    "Clang CMake config directory")
endif()
# MLIR is only needed when the linked Clang was built with ClangIR. Clang's
# own CMake package loads it when present, so pllvm does not use MLIR APIs.
if(NOT MLIR_DIR AND EXISTS "${LLVM_PREFIX}/lib/cmake/mlir/MLIRConfig.cmake")
  set(MLIR_DIR "${LLVM_PREFIX}/lib/cmake/mlir" CACHE PATH
    "MLIR CMake config directory")
endif()
if(WIN32 AND DEFINED ENV{MSVC_DIA_SDK_DIR})
  set(MSVC_DIA_SDK_DIR "$ENV{MSVC_DIA_SDK_DIR}")
endif()
# vcpkg supplies zlib and zstd for the static LLVM Windows archive. Prefer its
# config packages and load them first so LLVM's Find modules reuse the imported
# targets that match the installed archives.
if(WIN32 AND CMAKE_TOOLCHAIN_FILE MATCHES "vcpkg")
  set(CMAKE_FIND_PACKAGE_PREFER_CONFIG TRUE)
  find_package(ZLIB CONFIG QUIET)
  # vcpkg's static zlib config exposes ZLIB::ZLIBSTATIC, while LLVM's export
  # name is ZLIB::ZLIB.
  if(NOT TARGET ZLIB::ZLIB AND TARGET ZLIB::ZLIBSTATIC)
    add_library(ZLIB::ZLIB ALIAS ZLIB::ZLIBSTATIC)
  endif()
  if(NOT TARGET ZLIB::ZLIB)
    find_package(ZLIB MODULE QUIET)
  endif()
  find_package(zstd CONFIG QUIET)
endif()
find_package(LLVM CONFIG REQUIRED)
find_package(Clang CONFIG REQUIRED)
if(MLIR_DIR)
  find_package(MLIR CONFIG QUIET)
endif()

# Static-only LLVM distributions, such as the official Windows archive, do not
# install the libLLVM umbrella target. Link the components pllvm uses directly.
if(NOT TARGET LLVM)
  llvm_map_components_to_libnames(_pllvm_llvm_libs
    support core irreader bitreader bitwriter
    asmparser
    analysis transformutils scalaropts instcombine ipo vectorize
    codegen selectiondag asmprinter mc mcparser target
    orcjit jitlink executionengine runtimedyld
    debuginfodwarf debuginfopdb symbolize
    object objectyaml
    linker passes instrumentation profiledata
    option remarks
    AllTargetsCodeGens AllTargetsAsmParsers AllTargetsDescs AllTargetsInfos)
  add_library(LLVM INTERFACE)
  target_link_libraries(LLVM INTERFACE ${_pllvm_llvm_libs})
  unset(_pllvm_llvm_libs)
endif()

find_program(PLLVM_CLANG_EXECUTABLE NAMES clang
  HINTS "${LLVM_TOOLS_BINARY_DIR}" "${LLVM_PREFIX}/bin")
if(NOT PLLVM_CLANG_EXECUTABLE)
  find_program(PLLVM_CLANG_EXECUTABLE NAMES clang)
endif()
if(NOT PLLVM_CLANG_EXECUTABLE)
  message(FATAL_ERROR "clang executable not found")
endif()
file(TO_CMAKE_PATH "${PLLVM_CLANG_EXECUTABLE}" PLLVM_CLANG_EXECUTABLE)

if(LLVM_VERSION_MAJOR LESS PLLVM_SUPPORTED_LLVM_MAJOR_MIN OR
   LLVM_VERSION_MAJOR GREATER PLLVM_SUPPORTED_LLVM_MAJOR_MAX)
  message(FATAL_ERROR
    "pllvm supports LLVM ${PLLVM_SUPPORTED_LLVM_MAJOR_MIN} through "
    "${PLLVM_SUPPORTED_LLVM_MAJOR_MAX}, but the linked toolchain is "
    "LLVM ${LLVM_VERSION_MAJOR}")
endif()
set(PLLVM_VERSION_MAJOR "${LLVM_VERSION_MAJOR}")
set(PLLVM_VERSION "${PLLVM_VERSION_MAJOR}.0.0")

if(NOT MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  message(FATAL_ERROR
    "pllvm requires Clang, but CMake selected ${CMAKE_CXX_COMPILER_ID} "
    "${CMAKE_CXX_COMPILER_VERSION}. Run ./setup.sh and configure with a "
    "preset, which pins clang++.")
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND
   CMAKE_CXX_COMPILER_VERSION VERSION_LESS "${LLVM_VERSION_MAJOR}")
  message(FATAL_ERROR
    "pllvm requires Clang ${LLVM_VERSION_MAJOR} or newer to match the linked "
    "LLVM, but CMake selected Clang ${CMAKE_CXX_COMPILER_VERSION}.")
endif()

# The newest supported LLVM major is the development line; older supported
# majors are release lines. Release repositories also record an upstream
# revision, so the channel cannot be inferred from the revision alone.
set(PLLVM_CHANNEL "auto" CACHE STRING
  "Build channel: auto, nightly, or release")
set_property(CACHE PLLVM_CHANNEL PROPERTY STRINGS auto nightly release)
if(PLLVM_CHANNEL STREQUAL "auto")
  if(LLVM_VERSION_MAJOR EQUAL PLLVM_SUPPORTED_LLVM_MAJOR_MAX)
    set(PLLVM_CHANNEL "nightly")
  else()
    set(PLLVM_CHANNEL "release")
  endif()
endif()
if(NOT PLLVM_CHANNEL MATCHES "^(nightly|release)$")
  message(FATAL_ERROR "PLLVM_CHANNEL must be auto, nightly, or release")
endif()
if(PLLVM_CHANNEL STREQUAL "nightly")
  set(PLLVM_CHANNEL_IS_NIGHTLY 1)
else()
  set(PLLVM_CHANNEL_IS_NIGHTLY 0)
endif()

# Nightlies are identified by the upstream commit recorded in the LLVM build
# or package metadata. Release builds keep the plain release version.
set(PLLVM_LLVM_REVISION "")
file(STRINGS "${LLVM_INCLUDE_DIRS}/llvm/Config/llvm-config.h"
  _PLLVM_LLVM_REVISION_LINE REGEX "#define LLVM_REVISION ")
if(_PLLVM_LLVM_REVISION_LINE MATCHES "\"([^\"]+)\"")
  set(PLLVM_LLVM_REVISION "${CMAKE_MATCH_1}")
endif()
if(NOT PLLVM_LLVM_REVISION)
  find_program(PLLVM_DPKG_QUERY NAMES dpkg-query)
  if(PLLVM_DPKG_QUERY)
    execute_process(
      COMMAND "${PLLVM_DPKG_QUERY}" -W
              "-f=\${Version}" "llvm-${LLVM_VERSION_MAJOR}"
      OUTPUT_VARIABLE _PLLVM_LLVM_PACKAGE_VERSION
      OUTPUT_STRIP_TRAILING_WHITESPACE
      ERROR_QUIET)
    if(_PLLVM_LLVM_PACKAGE_VERSION MATCHES "\\+([0-9a-fA-F]+)-")
      set(PLLVM_LLVM_REVISION "${CMAKE_MATCH_1}")
    elseif(_PLLVM_LLVM_PACKAGE_VERSION MATCHES "\\+([0-9a-fA-F]+)")
      set(PLLVM_LLVM_REVISION "${CMAKE_MATCH_1}")
    endif()
  endif()
endif()
if(PLLVM_CHANNEL STREQUAL "nightly" AND PLLVM_LLVM_REVISION)
  set(PLLVM_VERSION_STRING
    "${PLLVM_VERSION}-dev+llvm.${PLLVM_LLVM_REVISION}")
else()
  set(PLLVM_VERSION_STRING "${PLLVM_VERSION}")
endif()
message(STATUS "pllvm version ${PLLVM_VERSION_STRING} (${PLLVM_CHANNEL} channel)")

execute_process(
  COMMAND ${LLVM_CONFIG_EXECUTABLE} --cxxflags
  OUTPUT_VARIABLE LLVM_CXX_FLAGS
  OUTPUT_STRIP_TRAILING_WHITESPACE)
if(LLVM_CXX_FLAGS MATCHES "[-/]std[=:]c\\+\\+([0-9]+)")
  set(CMAKE_CXX_STANDARD ${CMAKE_MATCH_1})
else()
  set(CMAKE_CXX_STANDARD 17)
endif()
message(STATUS "Using C++${CMAKE_CXX_STANDARD}, matching LLVM ${LLVM_PACKAGE_VERSION}")

include_directories(SYSTEM ${LLVM_INCLUDE_DIRS})
add_definitions(${LLVM_DEFINITIONS})
if(APPLE)
  # Imported Homebrew or unpacked nightly dylibs are not in a default dyld
  # search path for build-tree binaries.
  set(CMAKE_BUILD_RPATH "${LLVM_PREFIX}/lib")
endif()
if(NOT WIN32)
  # Installed binaries still load the shared LLVM libraries from the LLVM
  # installation, which is not necessarily on the default loader path.
  set(CMAKE_INSTALL_RPATH "${LLVM_LIBRARY_DIRS}")
endif()
# The supported Windows configuration uses clang++ (the GNU-style driver), so
# gate on the compiler ID rather than the simulated target toolchain.
if(WIN32)
  # The MSVC standard library defaults _HAS_EXCEPTIONS to 1 even when the
  # compiler has exceptions disabled, which makes its headers use try/catch.
  add_compile_definitions(_HAS_EXCEPTIONS=0 _CRT_SECURE_NO_WARNINGS)
endif()
if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
  add_compile_options(/W4 /EHs-c- /GR-)
else()
  add_compile_options(-Wall -Wextra -fno-exceptions -fno-rtti)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # Cover the GCC diagnostics that the supported Clang build otherwise does
    # not enable by default: unused member functions, enum/integer conditional
    # operands, and redundant moves.
    add_compile_options(
      -Wunused-member-function
      -Wenum-conversion
      -Wredundant-move)
  endif()
endif()
if(PLLVM_ENABLE_WERROR)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    add_compile_options(/WX)
  else()
    add_compile_options(-Werror)
  endif()
endif()
if(PLLVM_ENABLE_ASAN)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    add_compile_options(/fsanitize=address)
    add_link_options(/fsanitize=address)
  else()
    add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address)
  endif()
endif()
if(PLLVM_ENABLE_UBSAN)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    message(FATAL_ERROR "UndefinedBehaviorSanitizer is not available with MSVC")
  endif()
  add_compile_options(-fsanitize=undefined -fno-sanitize-recover=undefined)
  add_link_options(-fsanitize=undefined)
endif()

enable_testing()

add_subdirectory(lib)
add_subdirectory(tools/pllvm)
if(TARGET pllvmUbi)
  add_subdirectory(tools/llubi-ext)
endif()
add_subdirectory(unittests)
add_subdirectory(test)
add_subdirectory(fuzz)

install(TARGETS pllvm RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
if(TARGET llubi-ext)
  install(TARGETS llubi-ext RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
endif()
install(DIRECTORY "${PROJECT_SOURCE_DIR}/library"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/pllvm"
        FILES_MATCHING PATTERN "*.pll")
install(DIRECTORY "${PROJECT_SOURCE_DIR}/python/pllvm_pkg"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/pllvm/python"
        FILES_MATCHING PATTERN "*.py"
        PATTERN "__pycache__" EXCLUDE)
install(FILES "${PROJECT_SOURCE_DIR}/LICENSE"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/pllvm")
install(PROGRAMS "${PROJECT_SOURCE_DIR}/tools/portc/portc.py"
        DESTINATION "${CMAKE_INSTALL_BINDIR}"
        RENAME portc)
install(DIRECTORY "${PROJECT_SOURCE_DIR}/tools/portc"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/pllvm"
        FILES_MATCHING PATTERN "*.py")
