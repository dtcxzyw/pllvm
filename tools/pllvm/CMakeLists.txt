add_executable(pllvm main.cpp)
target_link_libraries(pllvm PRIVATE pllvmDriver LLVM)
file(TO_CMAKE_PATH "${PROJECT_SOURCE_DIR}" PLLVM_SOURCE_DIR_ESCAPED)
target_compile_definitions(pllvm PRIVATE
  PLLVM_SOURCE_DIR="${PLLVM_SOURCE_DIR_ESCAPED}")
