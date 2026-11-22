# SPDX-License-Identifier: Apache-2.0
add_library(pllvmIR STATIC IR.cpp)
target_include_directories(pllvmIR PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(pllvmIR PUBLIC pllvmAST LLVMCore)
