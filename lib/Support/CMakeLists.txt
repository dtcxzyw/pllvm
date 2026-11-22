add_library(pllvmSupport STATIC
  Diagnostics.cpp
  SourceManager.cpp
  Config.cpp
  Demangle.cpp
  Support.cpp)
target_compile_definitions(pllvmSupport PRIVATE PLLVM_VERSION="${PROJECT_VERSION}")
target_include_directories(pllvmSupport PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(pllvmSupport PUBLIC LLVMSupport LLVMTargetParser)
