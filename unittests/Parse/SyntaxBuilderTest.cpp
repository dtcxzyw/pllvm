// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/SyntaxBuilder.h"
#include "pllvm/Parse/Lexer.h"
#include "pllvm/Parse/Parser.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"

#include "gtest/gtest.h"

using namespace llvm;

using namespace pllvm;

TEST(SyntaxBuilder, AppendsAndMaterializesTokens) {
  SourceManager Source;
  FileID File = Source.addBuffer("test.pll", "define void @f() {}\n");
  SyntaxBuilder Builder;
  SyntaxFragment Fragment;
  Builder.append(Fragment, Token{TokenKind::LocalName, 0, 2}, "%x", 4);
  Builder.append(Fragment, Token{TokenKind::Equal, 0, 1}, "=", 4);
  Builder.append(Fragment, Token{TokenKind::Identifier, 0, 3}, "add", 4);
  TokenizedBuffer Tokens =
      Builder.materialize(Source, File, std::move(Fragment), 0);
  ASSERT_EQ(Tokens.size(), 4u);
  EXPECT_EQ(Tokens.getSpelling(TokenIndex(0)), "%x");
  EXPECT_EQ(Tokens.getSpelling(TokenIndex(1)), "=");
  EXPECT_EQ(Tokens.getSpelling(TokenIndex(2)), "add");
  EXPECT_EQ(Tokens.getLine(TokenIndex(0)), 4u);
  EXPECT_EQ(Tokens.getLine(TokenIndex(2)), 4u);
}

TEST(SyntaxBuilder, SpliceRenamesLocals) {
  SyntaxBuilder Builder;
  SyntaxFragment SourceFragment;
  Builder.append(SourceFragment, Token{TokenKind::LocalName, 0, 2}, "%v", 9);
  Builder.append(SourceFragment, Token{TokenKind::Equal, 0, 1}, "=", 9);
  SyntaxFragment Destination;
  Builder.splice(Destination, SourceFragment, "__fresh_");
  ASSERT_EQ(Destination.Tokens.size(), 2u);
  EXPECT_EQ(Destination.Spellings[0], "__fresh_%v");
  EXPECT_EQ(Destination.Spellings[1], "=");
  EXPECT_EQ(Destination.Lines.lookup(0), 9u);
}

TEST(SyntaxBuilder, BuildsModuleAndFunctionBodyFragments) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  SyntaxBuilder Builder;
  FileID ModuleFile = Source.addBuffer("module.pll", "@g = global i32 0\n");
  TokenizedBuffer ModuleTokens =
      Lexer::tokenize(Source, ModuleFile, Diagnostics);
  SyntaxFragment ModuleFragment =
      Builder.collect(ModuleTokens, TokenIndex(0), ModuleTokens.getEofIndex());
  ASSERT_TRUE(Builder.buildParsedFragment(
      ModuleFragment, Source, ModuleFile, Diagnostics,
      SyntaxBuilder::FragmentContext::Module));
  ASSERT_NE(ModuleFragment.Parsed, nullptr);
  EXPECT_FALSE(ModuleFragment.ParsedAsFunctionBody);
  ASSERT_EQ(ModuleFragment.ParsedToRaw.size(),
            ModuleFragment.Parsed->Tokens.size());

  FileID BodyFile = Source.addBuffer("body.pll", "%x = add i32 1, 2\n");
  TokenizedBuffer BodyTokens = Lexer::tokenize(Source, BodyFile, Diagnostics);
  SyntaxFragment BodyFragment =
      Builder.collect(BodyTokens, TokenIndex(0), BodyTokens.getEofIndex());
  ASSERT_TRUE(Builder.buildParsedFragment(
      BodyFragment, Source, BodyFile, Diagnostics,
      SyntaxBuilder::FragmentContext::FunctionBody));
  ASSERT_NE(BodyFragment.Parsed, nullptr);
  EXPECT_TRUE(BodyFragment.ParsedAsFunctionBody);
  ASSERT_EQ(BodyFragment.ParsedToRaw.size(),
            BodyFragment.Parsed->Tokens.size());
}
