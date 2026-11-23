add_library(pllvmSupport STATIC
  Diagnostics.cpp
  SourceManager.cpp
  Config.cpp
  Demangle.cpp
  Support.cpp)
target_compile_definitions(pllvmSupport PRIVATE
  PLLVM_VERSION="${PLLVM_VERSION_STRING}"
  PLLVM_LLVM_VERSION_FULL="${PLLVM_VERSION_STRING}")
target_include_directories(pllvmSupport PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(pllvmSupport PUBLIC LLVM)
