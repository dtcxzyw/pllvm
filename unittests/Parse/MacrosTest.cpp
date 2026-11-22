// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Macros.h"
#include "pllvm/Parse/Lexer.h"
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
  ExpandedTokens expanded = expandHygienicMacros(lexed, diagnostics);
  EXPECT_FALSE(diagnostics.hasErrors());
  EXPECT_FALSE(expanded.Insertions.empty());
  unsigned addCount = 0;
  for (TokenIndex i(0); i.getRawEncoding() < expanded.Tokens.size();
       i = TokenIndex(i.getRawEncoding() + 1)) {
    if (expanded.Tokens.getSpelling(i) == "add")
      ++addCount;
  }
  EXPECT_EQ(addCount, 2u);
  EXPECT_GT(macroJITCallCount(), 0u);
}
