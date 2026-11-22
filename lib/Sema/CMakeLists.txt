# SPDX-License-Identifier: Apache-2.0
add_library(pllvmSema STATIC Sema.cpp)
target_include_directories(pllvmSema PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(pllvmSema PUBLIC pllvmAST LLVMCore)
