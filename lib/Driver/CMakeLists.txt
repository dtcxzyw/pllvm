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

set(PLLVM_LIBC_AREAS ctype limits string stdlib stdio math time errno posix)
set(PLLVM_LIBC_SOURCE_FILES "")
set(PLLVM_LIBC_SYMBOLS "")
foreach(AREA IN LISTS PLLVM_LIBC_AREAS)
  list(APPEND PLLVM_LIBC_SOURCE_FILES
       "${PROJECT_SOURCE_DIR}/library/libc/${AREA}.pll")
  string(SUBSTRING "${AREA}" 0 1 FIRST)
  string(TOUPPER "${FIRST}" FIRST)
  string(SUBSTRING "${AREA}" 1 -1 REST)
  list(APPEND PLLVM_LIBC_SYMBOLS "Libc${FIRST}${REST}SourceData")
endforeach()
string(REPLACE ";" "|" PLLVM_LIBC_SYMBOL_LIST "${PLLVM_LIBC_SYMBOLS}")
string(REPLACE ";" "|" PLLVM_LIBC_FILE_LIST "${PLLVM_LIBC_SOURCE_FILES}")

set(PLLVM_LIBC_SOURCES_INC
    "${CMAKE_CURRENT_BINARY_DIR}/LibcPackageSources.inc")
add_custom_command(
  OUTPUT "${PLLVM_LIBC_SOURCES_INC}"
  COMMAND "${CMAKE_COMMAND}"
          "-DSYMBOLS=${PLLVM_LIBC_SYMBOL_LIST}"
          "-DFILES=${PLLVM_LIBC_FILE_LIST}"
          "-DOUTPUT=${PLLVM_LIBC_SOURCES_INC}"
          -P "${PROJECT_SOURCE_DIR}/cmake/EmbedSources.cmake"
  DEPENDS ${PLLVM_LIBC_SOURCE_FILES}
          "${PROJECT_SOURCE_DIR}/cmake/EmbedSources.cmake"
  COMMENT "Embedding bundled libc modules"
  VERBATIM)
add_custom_target(pllvmLibcSources DEPENDS "${PLLVM_LIBC_SOURCES_INC}")

add_library(pllvmDriver STATIC
  Driver.cpp
  LibcPackage.cpp
  Options.cpp)
target_include_directories(pllvmDriver PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_include_directories(pllvmDriver PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
add_dependencies(pllvmDriver pllvmOptionsInc pllvmLibcSources)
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
