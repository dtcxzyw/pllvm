set(PLLVM_META_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/PlvmMeta.pll")
set(PLLVM_META_SOURCE_INC "${CMAKE_CURRENT_BINARY_DIR}/PlvmMetaSource.inc")
add_custom_command(
  OUTPUT "${PLLVM_META_SOURCE_INC}"
  COMMAND "${CMAKE_COMMAND}"
          -DSYMBOLS=PlvmMetaSourceData
          -DFILES=${PLLVM_META_SOURCE}
          -DOUTPUT=${PLLVM_META_SOURCE_INC}
          -P "${PROJECT_SOURCE_DIR}/cmake/EmbedSources.cmake"
  DEPENDS "${PLLVM_META_SOURCE}" "${PROJECT_SOURCE_DIR}/cmake/EmbedSources.cmake"
  COMMENT "Embedding pllvm.meta source"
  VERBATIM)
add_custom_target(pllvmMetaSource DEPENDS "${PLLVM_META_SOURCE_INC}")

add_library(pllvmMeta STATIC
  Engine.cpp
  Interpreter.cpp
  JIT.cpp
  JITExecutor.cpp
  JITRuntime.cpp
  MetaPackage.cpp
  ValueABI.cpp)
add_dependencies(pllvmMeta pllvmMetaSource)
target_include_directories(pllvmMeta PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_include_directories(pllvmMeta PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(pllvmMeta PUBLIC pllvmIR pllvmSemIR pllvmSyntax pllvmSupport LLVM)
