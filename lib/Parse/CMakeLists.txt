# SPDX-License-Identifier: Apache-2.0
add_library(pllvmParse STATIC Parse.cpp)
target_include_directories(pllvmParse PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(pllvmParse PUBLIC pllvmAST LLVMCore)
