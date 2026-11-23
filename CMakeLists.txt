cmake_minimum_required(VERSION 3.20)
project(pllvm VERSION 24.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

option(PLLVM_ENABLE_WERROR "Treat warnings as errors" OFF)
option(PLLVM_ENABLE_ASAN "Build with AddressSanitizer" OFF)
option(PLLVM_ENABLE_UBSAN "Build with UndefinedBehaviorSanitizer" OFF)
option(PLLVM_ENABLE_FUZZERS "Build libFuzzer targets" OFF)

find_program(LLVM_CONFIG_EXECUTABLE NAMES llvm-config REQUIRED)
execute_process(
  COMMAND ${LLVM_CONFIG_EXECUTABLE} --cmakedir
  OUTPUT_VARIABLE LLVM_CMAKE_DIR
  OUTPUT_STRIP_TRAILING_WHITESPACE
  RESULT_VARIABLE LLVM_CONFIG_RESULT)
if(NOT LLVM_CONFIG_RESULT EQUAL 0)
  message(FATAL_ERROR "llvm-config --cmakedir failed")
endif()
get_filename_component(LLVM_PREFIX "${LLVM_CMAKE_DIR}/../../.." ABSOLUTE)

set(LLVM_DIR "${LLVM_CMAKE_DIR}" CACHE PATH "")
set(Clang_DIR "${LLVM_PREFIX}/lib/cmake/clang" CACHE PATH "")
set(MLIR_DIR "${LLVM_PREFIX}/lib/cmake/mlir" CACHE PATH "")
find_package(LLVM CONFIG REQUIRED)
find_package(Clang CONFIG REQUIRED)
find_package(MLIR CONFIG REQUIRED)

# pllvm's major version follows the linked LLVM major version. The dialect is
# defined against the LLVM IR of that toolchain, so a mismatch is a configure
# error rather than a runtime surprise.
if(NOT "${PROJECT_VERSION_MAJOR}" STREQUAL "${LLVM_VERSION_MAJOR}")
  message(FATAL_ERROR
    "pllvm ${PROJECT_VERSION} requires LLVM ${PROJECT_VERSION_MAJOR}, "
    "but the linked toolchain is LLVM ${LLVM_VERSION_MAJOR}")
endif()

# Nightlies are identified by the upstream commit recorded in the LLVM build
# or package metadata. Release builds have no revision and keep the plain
# version string.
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
if(PLLVM_LLVM_REVISION)
  set(PLLVM_VERSION_STRING
    "${PROJECT_VERSION}-dev+llvm.${PLLVM_LLVM_REVISION}")
else()
  set(PLLVM_VERSION_STRING "${PROJECT_VERSION}")
endif()
set(PLLVM_CHANNEL "auto" CACHE STRING
  "Build channel: auto, nightly, or release")
set_property(CACHE PLLVM_CHANNEL PROPERTY STRINGS auto nightly release)
if(PLLVM_CHANNEL STREQUAL "auto")
  if(PLLVM_LLVM_REVISION)
    set(PLLVM_CHANNEL "nightly")
  else()
    set(PLLVM_CHANNEL "release")
  endif()
endif()
if(NOT PLLVM_CHANNEL MATCHES "^(nightly|release)$")
  message(FATAL_ERROR "PLLVM_CHANNEL must be auto, nightly, or release")
endif()
if(PLLVM_CHANNEL STREQUAL "release" AND PLLVM_LLVM_REVISION)
  message(FATAL_ERROR
    "release channel requires an LLVM release branch, but the linked "
    "toolchain is nightly (${PLLVM_LLVM_REVISION})")
endif()
if(PLLVM_CHANNEL STREQUAL "nightly")
  set(PLLVM_CHANNEL_IS_NIGHTLY 1)
else()
  set(PLLVM_CHANNEL_IS_NIGHTLY 0)
endif()
message(STATUS "pllvm version ${PLLVM_VERSION_STRING} (${PLLVM_CHANNEL} channel)")

execute_process(
  COMMAND ${LLVM_CONFIG_EXECUTABLE} --cxxflags
  OUTPUT_VARIABLE LLVM_CXX_FLAGS
  OUTPUT_STRIP_TRAILING_WHITESPACE)
if(LLVM_CXX_FLAGS MATCHES "-std=c\\+\\+([0-9]+)")
  set(CMAKE_CXX_STANDARD ${CMAKE_MATCH_1})
else()
  set(CMAKE_CXX_STANDARD 17)
endif()
message(STATUS "Using C++${CMAKE_CXX_STANDARD}, matching LLVM ${LLVM_PACKAGE_VERSION}")

include_directories(SYSTEM ${LLVM_INCLUDE_DIRS})
add_definitions(${LLVM_DEFINITIONS})
add_compile_options(-Wall -Wextra -fno-exceptions -fno-rtti)
if(PLLVM_ENABLE_WERROR)
  add_compile_options(-Werror)
endif()
if(PLLVM_ENABLE_ASAN)
  add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address)
endif()
if(PLLVM_ENABLE_UBSAN)
  add_compile_options(-fsanitize=undefined -fno-sanitize-recover=undefined)
  add_link_options(-fsanitize=undefined)
endif()

enable_testing()

add_subdirectory(lib)
add_subdirectory(tools/pllvm)
add_subdirectory(unittests)
add_subdirectory(test)
add_subdirectory(fuzz)
