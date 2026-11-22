# SPDX-License-Identifier: Apache-2.0
add_executable(pllvm main.cpp)
target_link_libraries(pllvm PRIVATE pllvmDriver)
