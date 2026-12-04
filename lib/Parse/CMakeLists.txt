add_library(pllvmParse STATIC
  Conditional.cpp
  MacroArguments.cpp
  MacroDefinitions.cpp
  MacroExpansion.cpp
  Macros.cpp
  Lexer.cpp
  ConstantParser.cpp
  InstructionParser.cpp
  InstructionParserAggregate.cpp
  InstructionParserArithmetic.cpp
  InstructionParserCall.cpp
  InstructionParserControlFlow.cpp
  InstructionParserMemory.cpp
  InstructionParserOperands.cpp
  InstructionParserSupport.cpp
  Parser.cpp
  ParserFunction.cpp
  ParserSplice.cpp
  ParserType.cpp
  TypeParser.cpp
  SyntaxBuilder.cpp)
target_include_directories(pllvmParse PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(pllvmParse PUBLIC pllvmSyntax pllvmSemIR pllvmSupport pllvmMeta LLVM)
