find_program(LLVM_TABLEGEN_EXE NAMES llvm-tblgen
  HINTS "${LLVM_TOOLS_BINARY_DIR}" "${LLVM_PREFIX}/bin")
if(NOT LLVM_TABLEGEN_EXE)
  message(FATAL_ERROR "llvm-tblgen not found")
endif()

set(PLLVM_OPTIONS_INC "${CMAKE_CURRENT_BINARY_DIR}/Options.inc")
add_custom_command(
  OUTPUT "${PLLVM_OPTIONS_INC}"
  COMMAND "${LLVM_TABLEGEN_EXE}" -I "${LLVM_INCLUDE_DIRS}"
          -gen-opt-parser-defs
          "${PROJECT_SOURCE_DIR}/include/pllvm/Driver/Options.td"
          -o "${PLLVM_OPTIONS_INC}"
  DEPENDS "${PROJECT_SOURCE_DIR}/include/pllvm/Driver/Options.td"
  COMMENT "Generating pllvm option parser"
  VERBATIM)
add_custom_target(pllvmOptionsInc DEPENDS "${PLLVM_OPTIONS_INC}")

add_library(pllvmDriver STATIC
  Driver.cpp
  DriverCache.cpp
  DriverCodeGen.cpp
  DriverModules.cpp
  DriverTarget.cpp
  Library.cpp
  Options.cpp)
target_include_directories(pllvmDriver PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_include_directories(pllvmDriver PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
add_dependencies(pllvmDriver pllvmOptionsInc)
target_link_libraries(pllvmDriver PUBLIC
  pllvmCodeGen
  pllvmMeta
  pllvmIR
  pllvmSema
  pllvmSemIR
  pllvmParse
  pllvmSyntax
  pllvmSupport
  LLVM)
if(TARGET pllvmUbi)
  target_link_libraries(pllvmDriver PUBLIC pllvmUbi)
endif()
