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

file(GLOB_RECURSE PLLVM_LIBRARY_SOURCE_FILES CONFIGURE_DEPENDS
     "${PROJECT_SOURCE_DIR}/library/*.pll")
list(SORT PLLVM_LIBRARY_SOURCE_FILES)
if(NOT PLLVM_LIBRARY_SOURCE_FILES)
  message(FATAL_ERROR "library/ has no .pll sources")
endif()

set(PLLVM_LIBRARY_MODULES "")
set(PLLVM_LIBRARY_PATHS "")
set(PLLVM_LIBRARY_SYMBOLS "")
set(PLLVM_LIBRARY_INDEX 0)
foreach(SOURCE IN LISTS PLLVM_LIBRARY_SOURCE_FILES)
  file(RELATIVE_PATH RELATIVE "${PROJECT_SOURCE_DIR}/library" "${SOURCE}")
  string(REPLACE "\\" "/" RELATIVE "${RELATIVE}")
  string(REGEX REPLACE "\\.pll$" "" STEM "${RELATIVE}")
  string(REPLACE "/" ";" PARTS "${STEM}")
  list(LENGTH PARTS PART_COUNT)
  math(EXPR LAST_PART_INDEX "${PART_COUNT} - 1")
  list(GET PARTS ${LAST_PART_INDEX} LAST_PART)
  if(LAST_PART STREQUAL "lib" OR LAST_PART STREQUAL "root")
    list(REMOVE_AT PARTS ${LAST_PART_INDEX})
    list(LENGTH PARTS PART_COUNT)
  endif()
  if(PART_COUNT EQUAL 0)
    set(MODULE "pllvm")
  else()
    list(JOIN PARTS "." MODULE_SUFFIX)
    set(MODULE "pllvm.${MODULE_SUFFIX}")
  endif()
  if(MODULE STREQUAL "pllvm.meta" OR MODULE MATCHES "^pllvm\\.meta\\.")
    message(FATAL_ERROR
            "library source '${RELATIVE}' maps to reserved module '${MODULE}'")
  endif()
  list(FIND PLLVM_LIBRARY_MODULES "${MODULE}" DUPLICATE)
  if(NOT DUPLICATE EQUAL -1)
    message(FATAL_ERROR "library sources map to duplicate module '${MODULE}'")
  endif()
  list(APPEND PLLVM_LIBRARY_MODULES "${MODULE}")
  list(APPEND PLLVM_LIBRARY_PATHS "${RELATIVE}")
  list(APPEND PLLVM_LIBRARY_SYMBOLS
       "PllvmLibrarySource${PLLVM_LIBRARY_INDEX}")
  math(EXPR PLLVM_LIBRARY_INDEX "${PLLVM_LIBRARY_INDEX} + 1")
endforeach()

string(REPLACE ";" "|" PLLVM_LIBRARY_MODULE_LIST "${PLLVM_LIBRARY_MODULES}")
string(REPLACE ";" "|" PLLVM_LIBRARY_PATH_LIST "${PLLVM_LIBRARY_PATHS}")
string(REPLACE ";" "|" PLLVM_LIBRARY_SYMBOL_LIST "${PLLVM_LIBRARY_SYMBOLS}")
string(REPLACE ";" "|" PLLVM_LIBRARY_FILE_LIST "${PLLVM_LIBRARY_SOURCE_FILES}")

set(PLLVM_LIBRARY_SOURCES_INC
    "${CMAKE_CURRENT_BINARY_DIR}/LibrarySources.inc")
add_custom_command(
  OUTPUT "${PLLVM_LIBRARY_SOURCES_INC}"
  COMMAND "${CMAKE_COMMAND}"
          "-DSYMBOLS=${PLLVM_LIBRARY_SYMBOL_LIST}"
          "-DFILES=${PLLVM_LIBRARY_FILE_LIST}"
          "-DMODULES=${PLLVM_LIBRARY_MODULE_LIST}"
          "-DPATHS=${PLLVM_LIBRARY_PATH_LIST}"
          "-DOUTPUT=${PLLVM_LIBRARY_SOURCES_INC}"
          -P "${PROJECT_SOURCE_DIR}/cmake/EmbedSources.cmake"
  DEPENDS ${PLLVM_LIBRARY_SOURCE_FILES}
          "${PROJECT_SOURCE_DIR}/cmake/EmbedSources.cmake"
  COMMENT "Embedding bundled library modules"
  VERBATIM)
add_custom_target(pllvmLibrarySources DEPENDS "${PLLVM_LIBRARY_SOURCES_INC}")

add_library(pllvmDriver STATIC
  Driver.cpp
  Library.cpp
  Options.cpp)
target_include_directories(pllvmDriver PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_include_directories(pllvmDriver PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
add_dependencies(pllvmDriver pllvmOptionsInc pllvmLibrarySources)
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
