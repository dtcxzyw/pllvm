# SPDX-License-Identifier: Apache-2.0
add_library(pllvmDriver STATIC Driver.cpp)
target_include_directories(pllvmDriver PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(pllvmDriver PUBLIC
  pllvmCodeGen
  pllvmMeta
  pllvmIR
  pllvmSema
  pllvmParse
  pllvmAST
  pllvmSupport)
