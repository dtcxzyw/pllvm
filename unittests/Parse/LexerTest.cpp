// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Lexer.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"

#include "gtest/gtest.h"

using namespace llvm;

using namespace pllvm;

namespace {

struct LexResult {
  SourceManager Source;
  DiagnosticEngine Diagnostics;
  FileID File;
  TokenizedBuffer Tokens;

  explicit LexResult(StringRef Text)
      : Diagnostics(Source), File(Source.addBuffer("test.pll", Text)),
        Tokens(Lexer::tokenize(Source, File, Diagnostics)) {}
};

} // namespace

TEST(Lexer, NamesAndKeywords) {
  LexResult Result("%local @global $meta !dbg #0 entry define i32");
  const auto &Tokens = Result.Tokens;
  ASSERT_EQ(Tokens.size(), 9u);
  EXPECT_EQ(Tokens.getToken(TokenIndex(8)).Kind, TokenKind::Eof);
  EXPECT_EQ(Tokens.getToken(TokenIndex(0)).Kind, TokenKind::LocalName);
  EXPECT_EQ(Tokens.getSpelling(TokenIndex(0)), "%local");
  EXPECT_EQ(Tokens.getToken(TokenIndex(1)).Kind, TokenKind::GlobalName);
  EXPECT_EQ(Tokens.getToken(TokenIndex(2)).Kind, TokenKind::MetaName);
  EXPECT_EQ(Tokens.getToken(TokenIndex(3)).Kind, TokenKind::MetadataName);
  EXPECT_EQ(Tokens.getToken(TokenIndex(4)).Kind, TokenKind::AttrGroup);
  EXPECT_EQ(Tokens.getToken(TokenIndex(5)).Kind, TokenKind::Identifier);
  EXPECT_EQ(Tokens.getSpelling(TokenIndex(5)), "entry");
  EXPECT_EQ(Tokens.getToken(TokenIndex(6)).Kind, TokenKind::Identifier);
  EXPECT_EQ(Tokens.getToken(TokenIndex(7)).Kind, TokenKind::Identifier);
}

TEST(Lexer, NumbersStringsAndPunctuation) {
  LexResult Result("42 -7 0x1F 1.5 0x1p3 c\"a\\00b\" \"x\\22y\" ... -> :: #3");
  const auto &Tokens = Result.Tokens;
  EXPECT_EQ(Tokens.getToken(TokenIndex(0)).Kind, TokenKind::Integer);
  EXPECT_EQ(Tokens.getToken(TokenIndex(1)).Kind, TokenKind::Integer);
  EXPECT_EQ(Tokens.getSpelling(TokenIndex(1)), "-7");
  EXPECT_EQ(Tokens.getToken(TokenIndex(2)).Kind, TokenKind::Integer);
  EXPECT_EQ(Tokens.getToken(TokenIndex(3)).Kind, TokenKind::Float);
  EXPECT_EQ(Tokens.getToken(TokenIndex(4)).Kind, TokenKind::Float);
  EXPECT_EQ(Tokens.getToken(TokenIndex(5)).Kind, TokenKind::CString);
  EXPECT_EQ(Tokens.getToken(TokenIndex(6)).Kind, TokenKind::String);
  EXPECT_EQ(Tokens.getToken(TokenIndex(7)).Kind, TokenKind::Ellipsis);
  EXPECT_EQ(Tokens.getToken(TokenIndex(8)).Kind, TokenKind::Arrow);
  EXPECT_EQ(Tokens.getToken(TokenIndex(9)).Kind, TokenKind::DoubleColon);
  EXPECT_EQ(Tokens.getToken(TokenIndex(10)).Kind, TokenKind::AttrGroup);
  EXPECT_FALSE(Result.Diagnostics.hasErrors());
}

TEST(Lexer, BareSigilsKeepTheirSpelling) {
  LexResult Result("% @ $ ! %a @b $c !dbg");
  const auto &Tokens = Result.Tokens;
  ASSERT_EQ(Tokens.size(), 9u);
  EXPECT_EQ(Tokens.getToken(TokenIndex(0)).Kind, TokenKind::Percent);
  EXPECT_EQ(Tokens.getSpelling(TokenIndex(0)), "%");
  EXPECT_EQ(Tokens.getToken(TokenIndex(1)).Kind, TokenKind::At);
  EXPECT_EQ(Tokens.getSpelling(TokenIndex(1)), "@");
  EXPECT_EQ(Tokens.getToken(TokenIndex(2)).Kind, TokenKind::Dollar);
  EXPECT_EQ(Tokens.getSpelling(TokenIndex(2)), "$");
  EXPECT_EQ(Tokens.getToken(TokenIndex(3)).Kind, TokenKind::Exclaim);
  EXPECT_EQ(Tokens.getSpelling(TokenIndex(3)), "!");
  EXPECT_EQ(Tokens.getSpelling(TokenIndex(4)), "%a");
  EXPECT_EQ(Tokens.getSpelling(TokenIndex(5)), "@b");
  EXPECT_EQ(Tokens.getSpelling(TokenIndex(6)), "$c");
  EXPECT_EQ(Tokens.getSpelling(TokenIndex(7)), "!dbg");
}

TEST(Lexer, CommentsAndNewlines) {
  LexResult Result("; comment\n%a ; trailing\n%b");
  ASSERT_EQ(Result.Tokens.size(), 3u);
  EXPECT_EQ(Result.Tokens.getSpelling(TokenIndex(0)), "%a");
  EXPECT_EQ(Result.Tokens.getSpelling(TokenIndex(1)), "%b");
  EXPECT_EQ(Result.Tokens.getToken(TokenIndex(2)).Kind, TokenKind::Eof);
}

TEST(Lexer, UnknownEscapeAndUnterminatedString) {
  LexResult Result("\"bad\\q\" \"open");
  EXPECT_TRUE(Result.Diagnostics.hasErrors());
  const auto &Diagnostics = Result.Diagnostics.getDiagnostics();
  ASSERT_EQ(Diagnostics.size(), 1u);
  EXPECT_EQ(Diagnostics[0].ID, DiagnosticID::err_unterminated_string);
}

TEST(Lexer, StringSpansLinesAndKeepsUnknownEscapes) {
  LexResult Result("c\"a\nb\" \"a\\nb\"");
  const auto &Tokens = Result.Tokens;
  ASSERT_EQ(Tokens.size(), 3u);
  EXPECT_EQ(Tokens.getSpelling(TokenIndex(0)), "c\"a\nb\"");
  EXPECT_EQ(Tokens.getToken(TokenIndex(0)).Kind, TokenKind::CString);
  EXPECT_EQ(Tokens.getSpelling(TokenIndex(1)), "\"a\\nb\"");
  EXPECT_FALSE(Result.Diagnostics.hasErrors());
}

TEST(Lexer, InvalidCharacterRecovers) {
  LexResult Result("%a ` %b");
  ASSERT_TRUE(Result.Diagnostics.hasErrors());
  ASSERT_EQ(Result.Tokens.size(), 4u);
  EXPECT_EQ(Result.Tokens.getSpelling(TokenIndex(0)), "%a");
  EXPECT_EQ(Result.Tokens.getToken(TokenIndex(1)).Kind, TokenKind::Underscore);
  EXPECT_EQ(Result.Tokens.getSpelling(TokenIndex(2)), "%b");
  EXPECT_EQ(Result.Tokens.getToken(TokenIndex(3)).Kind, TokenKind::Eof);
}
