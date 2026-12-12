find_program(LLVM_TABLEGEN_EXE NAMES llvm-tblgen
  HINTS "${LLVM_TOOLS_BINARY_DIR}" "${LLVM_PREFIX}/bin")
if(NOT LLVM_TABLEGEN_EXE)
  message(FATAL_ERROR "llvm-tblgen not found")
endif()

set(PLLVM_LLUBI_EXT_OPTIONS_INC
  "${CMAKE_CURRENT_BINARY_DIR}/LlubiExtOptions.inc")
add_custom_command(
  OUTPUT "${PLLVM_LLUBI_EXT_OPTIONS_INC}"
  COMMAND "${LLVM_TABLEGEN_EXE}" -I "${LLVM_INCLUDE_DIRS}"
          -gen-opt-parser-defs
          "${CMAKE_CURRENT_SOURCE_DIR}/Options.td"
          -o "${PLLVM_LLUBI_EXT_OPTIONS_INC}"
  DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/Options.td"
  COMMENT "Generating llubi-ext option parser"
  VERBATIM)
add_custom_target(pllvmLlubiExtOptionsInc
  DEPENDS "${PLLVM_LLUBI_EXT_OPTIONS_INC}")

add_executable(llubi-ext main.cpp)
target_include_directories(llubi-ext PRIVATE
  "${PROJECT_SOURCE_DIR}/include"
  "${CMAKE_CURRENT_BINARY_DIR}")
add_dependencies(llubi-ext pllvmLlubiExtOptionsInc)
target_link_libraries(llubi-ext PRIVATE pllvmUbi)
