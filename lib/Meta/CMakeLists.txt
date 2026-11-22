# SPDX-License-Identifier: Apache-2.0
add_library(pllvmMeta STATIC Meta.cpp)
target_include_directories(pllvmMeta PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(pllvmMeta PUBLIC pllvmIR LLVMCore)
