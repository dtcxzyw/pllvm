// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Macros.h"
#include "pllvm/Parse/Lexer.h"
#include "pllvm/Parse/Parser.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"

#include "gtest/gtest.h"

using namespace pllvm;

TEST(Macros, ExpandsAndRenamesLocalBindings) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  FileID file = source.addBuffer(
      "test.pll",
      "macro @twice($body: code) -> code { quote { $body $body } }\n"
      "define void @f() {\n"
      "entry:\n"
      "  @twice!({ %x = add i32 1, 2\n"
      "            call void @g(i32 %x) })\n"
      "  ret void\n"
      "}\n");
  TokenizedBuffer lexed = Lexer::tokenize(source, file, diagnostics);
  resetMacroJITCallCount();
  TokenizedBuffer expanded = expandHygienicMacros(lexed, diagnostics);
  EXPECT_FALSE(diagnostics.hasErrors());
  unsigned addCount = 0;
  for (TokenIndex i(0); i.getRawEncoding() < expanded.size();
       i = TokenIndex(i.getRawEncoding() + 1)) {
    if (expanded.getSpelling(i) == "add")
      ++addCount;
  }
  EXPECT_EQ(addCount, 2u);
  EXPECT_GT(macroJITCallCount(), 0u);

  ParsedFile parsed =
      Parser::parseTokens(source, std::move(expanded), diagnostics);
  EXPECT_FALSE(diagnostics.hasErrors());
  ASSERT_EQ(parsed.Items.size(), 1u);
  EXPECT_EQ(parsed.Tree.getNodeKind(parsed.Items[0]),
            NodeKind::FunctionDefinition);
}

TEST(Macros, ExpandsModuleLevelQuoteFragment) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  FileID file = source.addBuffer(
      "test.pll", "macro @declare($ty: type, $name: symbol) -> code {\n"
                  "  quote { $name = global $ty 0 }\n"
                  "}\n"
                  "@declare!(type i32, symbol @g)\n");
  TokenizedBuffer lexed = Lexer::tokenize(source, file, diagnostics);
  TokenizedBuffer expanded = expandHygienicMacros(lexed, diagnostics);
  ASSERT_FALSE(diagnostics.hasErrors());
  bool sawGlobal = false;
  for (TokenIndex i(0); i.getRawEncoding() < expanded.size();
       i = TokenIndex(i.getRawEncoding() + 1)) {
    if (expanded.getSpelling(i) == "@g")
      sawGlobal = true;
  }
  EXPECT_TRUE(sawGlobal);

  ParsedFile parsed =
      Parser::parseTokens(source, std::move(expanded), diagnostics);
  ASSERT_FALSE(diagnostics.hasErrors());
  ASSERT_EQ(parsed.Items.size(), 1u);
  EXPECT_EQ(parsed.Tree.getNodeKind(parsed.Items[0]), NodeKind::Global);
}

TEST(Macros, ExpandsMultiBlockFunctionBodyQuoteFragment) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  FileID file = source.addBuffer(
      "test.pll", "macro @splice($body: code) -> code { quote { $body } }\n"
                  "define void @f() {\n"
                  "entry:\n"
                  "  @splice!({\n"
                  "    %c = icmp eq i32 0, 0\n"
                  "    br i1 %c, label %zero, label %nonzero\n"
                  "  zero:\n"
                  "    br label %end\n"
                  "  nonzero:\n"
                  "    br label %end\n"
                  "  end:\n"
                  "    %v = add i32 1, 1\n"
                  "  })\n"
                  "  ret void\n"
                  "}\n");
  TokenizedBuffer lexed = Lexer::tokenize(source, file, diagnostics);
  TokenizedBuffer expanded = expandHygienicMacros(lexed, diagnostics);
  ASSERT_FALSE(diagnostics.hasErrors());

  ParsedFile parsed =
      Parser::parseTokens(source, std::move(expanded), diagnostics);
  ASSERT_FALSE(diagnostics.hasErrors());
  ASSERT_EQ(parsed.Items.size(), 1u);
  NodeId function = parsed.Items[0];
  ASSERT_EQ(parsed.Tree.getNodeKind(function), NodeKind::FunctionDefinition);
  unsigned blockCount = 0;
  unsigned instructionCount = 0;
  for (NodeId block : parsed.Tree.children(function)) {
    if (parsed.Tree.getNodeKind(block) != NodeKind::BasicBlock)
      continue;
    ++blockCount;
    for (NodeId instruction : parsed.Tree.children(block)) {
      NodeKind kind = parsed.Tree.getNodeKind(instruction);
      if (kind == NodeKind::Instruction || kind == NodeKind::Terminator)
        ++instructionCount;
    }
  }
  EXPECT_EQ(blockCount, 4u);
  EXPECT_GE(instructionCount, 6u);
}
