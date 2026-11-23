// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/SyntaxBuilder.h"
#include "pllvm/Parse/Lexer.h"
#include "pllvm/Parse/Parser.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"

#include "gtest/gtest.h"

using namespace pllvm;

TEST(SyntaxBuilder, AppendsAndMaterializesTokens) {
  SourceManager source;
  FileID file = source.addBuffer("test.pll", "define void @f() {}\n");
  SyntaxBuilder builder;
  SyntaxFragment fragment;
  builder.append(fragment, Token{TokenKind::LocalName, 0, 2}, "%x", 4);
  builder.append(fragment, Token{TokenKind::Equal, 0, 1}, "=", 4);
  builder.append(fragment, Token{TokenKind::Identifier, 0, 3}, "add", 4);
  TokenizedBuffer tokens =
      builder.materialize(source, file, std::move(fragment), 0);
  ASSERT_EQ(tokens.size(), 4u);
  EXPECT_EQ(tokens.getSpelling(TokenIndex(0)), "%x");
  EXPECT_EQ(tokens.getSpelling(TokenIndex(1)), "=");
  EXPECT_EQ(tokens.getSpelling(TokenIndex(2)), "add");
  EXPECT_EQ(tokens.getLine(TokenIndex(0)), 4u);
  EXPECT_EQ(tokens.getLine(TokenIndex(2)), 4u);
}

TEST(SyntaxBuilder, SpliceRenamesLocals) {
  SyntaxBuilder builder;
  SyntaxFragment sourceFragment;
  builder.append(sourceFragment, Token{TokenKind::LocalName, 0, 2}, "%v", 9);
  builder.append(sourceFragment, Token{TokenKind::Equal, 0, 1}, "=", 9);
  SyntaxFragment destination;
  builder.splice(destination, sourceFragment, "__fresh_");
  ASSERT_EQ(destination.Tokens.size(), 2u);
  EXPECT_EQ(destination.Spellings[0], "__fresh_%v");
  EXPECT_EQ(destination.Spellings[1], "=");
  EXPECT_EQ(destination.Lines.lookup(0), 9u);
}

TEST(SyntaxBuilder, BuildsModuleAndFunctionBodyFragments) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  SyntaxBuilder builder;
  FileID moduleFile = source.addBuffer("module.pll", "@g = global i32 0\n");
  TokenizedBuffer moduleTokens =
      Lexer::tokenize(source, moduleFile, diagnostics);
  SyntaxFragment moduleFragment =
      builder.collect(moduleTokens, TokenIndex(0), moduleTokens.getEofIndex());
  ASSERT_TRUE(builder.buildParsedFragment(
      moduleFragment, source, moduleFile, diagnostics,
      SyntaxBuilder::FragmentContext::Module));
  ASSERT_NE(moduleFragment.Parsed, nullptr);
  EXPECT_FALSE(moduleFragment.ParsedAsFunctionBody);
  ASSERT_EQ(moduleFragment.ParsedToRaw.size(),
            moduleFragment.Parsed->Tokens.size());

  FileID bodyFile = source.addBuffer("body.pll", "%x = add i32 1, 2\n");
  TokenizedBuffer bodyTokens = Lexer::tokenize(source, bodyFile, diagnostics);
  SyntaxFragment bodyFragment =
      builder.collect(bodyTokens, TokenIndex(0), bodyTokens.getEofIndex());
  ASSERT_TRUE(builder.buildParsedFragment(
      bodyFragment, source, bodyFile, diagnostics,
      SyntaxBuilder::FragmentContext::FunctionBody));
  ASSERT_NE(bodyFragment.Parsed, nullptr);
  EXPECT_TRUE(bodyFragment.ParsedAsFunctionBody);
  ASSERT_EQ(bodyFragment.ParsedToRaw.size(),
            bodyFragment.Parsed->Tokens.size());
}
