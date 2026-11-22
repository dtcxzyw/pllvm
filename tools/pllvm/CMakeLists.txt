add_executable(pllvm main.cpp)
target_link_libraries(pllvm PRIVATE pllvmDriver LLVM)
target_compile_definitions(pllvm PRIVATE PLLVM_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
