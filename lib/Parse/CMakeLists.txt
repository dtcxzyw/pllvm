add_library(pllvmParse STATIC
  Conditional.cpp
  Macros.cpp
  Lexer.cpp
  ConstantSyntax.cpp
  InstructionParser.cpp
  Parser.cpp
  TypeParser.cpp
  SyntaxBuilder.cpp)
target_include_directories(pllvmParse PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(pllvmParse PUBLIC pllvmSyntax pllvmSemIR pllvmSupport LLVM)
