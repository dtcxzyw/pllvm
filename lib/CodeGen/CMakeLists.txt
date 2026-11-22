# SPDX-License-Identifier: Apache-2.0
add_library(pllvmCodeGen STATIC CodeGen.cpp)
target_include_directories(pllvmCodeGen PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(pllvmCodeGen PUBLIC pllvmMeta PRIVATE clangBasic MLIRIR LLVMCore)
