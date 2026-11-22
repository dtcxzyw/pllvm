# SPDX-License-Identifier: Apache-2.0
add_library(pllvmAST STATIC AST.cpp)
target_include_directories(pllvmAST PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(pllvmAST PUBLIC pllvmSupport LLVMCore)
