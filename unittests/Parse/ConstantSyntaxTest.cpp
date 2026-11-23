// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/ConstantSyntax.h"
#include "pllvm/Parse/Lexer.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"

#include "gtest/gtest.h"

using namespace pllvm;

namespace {

struct Parsed {
  SourceManager Source;
  DiagnosticEngine Diagnostics{Source};
  std::unique_ptr<TokenizedBuffer> Tokens;
};

std::unique_ptr<Parsed> parse(llvm::StringRef text) {
  auto result = std::make_unique<Parsed>();
  FileID file = result->Source.addBuffer("constant.pll", text);
  result->Tokens = std::make_unique<TokenizedBuffer>(
      Lexer::tokenize(result->Source, file, result->Diagnostics));
  return result;
}

} // namespace

TEST(ConstantSyntax, ParsesAggregateConstantsWithTypes) {
  auto state = parse("{ i32 1, double 2.0 }");
  TokenIndex next;
  auto syntax =
      parseConstantSyntax(*state->Tokens, TokenIndex(0),
                          TokenIndex(state->Tokens->size() - 1), next);
  ASSERT_NE(syntax, nullptr);
  ASSERT_TRUE(syntax->isAggregate());
  ASSERT_EQ(syntax->Children.size(), 4u);
  EXPECT_TRUE(syntax->Children[0]->isType());
  EXPECT_TRUE(syntax->Children[1]->isLeaf());
  EXPECT_TRUE(syntax->Children[2]->isType());
  EXPECT_TRUE(syntax->Children[3]->isLeaf());
  EXPECT_GT(next.getRawEncoding(), 0u);
}

TEST(ConstantSyntax, ParsesConstantExpressionsAndValues) {
  auto state = parse("add (i32 1, i32 2)");
  TokenIndex next;
  auto syntax =
      parseConstantSyntax(*state->Tokens, TokenIndex(0),
                          TokenIndex(state->Tokens->size() - 1), next);
  ASSERT_NE(syntax, nullptr);
  ASSERT_TRUE(syntax->isExpression());
  EXPECT_EQ(syntax->Opcode, "add");
  EXPECT_EQ(syntax->Children.size(), 4u);

  TokenIndex valueNext;
  auto value =
      parseValueSyntax(*state->Tokens, TokenIndex(0),
                       TokenIndex(state->Tokens->size() - 1), valueNext);
  ASSERT_NE(value, nullptr);
  EXPECT_TRUE(value->isExpression());
}

TEST(ConstantSyntax, ParsesNamedValuesAndKeywords) {
  auto state = parse("%value");
  TokenIndex next;
  auto value = parseValueSyntax(*state->Tokens, TokenIndex(0),
                                TokenIndex(state->Tokens->size() - 1), next);
  ASSERT_NE(value, nullptr);
  EXPECT_TRUE(value->isLeaf());

  auto keywordState = parse("zeroinitializer");
  TokenIndex keywordNext;
  auto keyword = parseConstantSyntax(
      *keywordState->Tokens, TokenIndex(0),
      TokenIndex(keywordState->Tokens->size() - 1), keywordNext);
  ASSERT_NE(keyword, nullptr);
  EXPECT_TRUE(keyword->isLeaf());
}
