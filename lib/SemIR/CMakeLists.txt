add_library(pllvmSemIR STATIC
  SemIR.cpp
  Stores.cpp
  SemIRDump.cpp
  Interface.cpp)
target_include_directories(pllvmSemIR PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(pllvmSemIR PUBLIC pllvmSupport pllvmSyntax LLVM)
