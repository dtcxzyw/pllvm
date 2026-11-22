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
