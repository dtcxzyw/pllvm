add_library(pllvmSyntax STATIC
  Attributes.cpp
  ParseTree.cpp
  ParseTreeDump.cpp
  TokenKinds.cpp
  TokenizedBuffer.cpp)
target_include_directories(pllvmSyntax PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(pllvmSyntax PUBLIC pllvmSupport LLVM)
