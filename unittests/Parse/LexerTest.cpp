// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Lexer.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"

#include "gtest/gtest.h"

using namespace pllvm;

namespace {

struct LexResult {
  SourceManager source;
  DiagnosticEngine diagnostics;
  FileID file;
  TokenizedBuffer tokens;

  LexResult(llvm::StringRef text)
      : diagnostics(source), file(source.addBuffer("test.pll", text)),
        tokens(Lexer::tokenize(source, file, diagnostics)) {}
};

} // namespace

TEST(Lexer, NamesAndKeywords) {
  LexResult result("%local @global $meta !dbg #0 entry define i32");
  const auto &tokens = result.tokens;
  ASSERT_EQ(tokens.size(), 9u);
  EXPECT_EQ(tokens.getToken(TokenIndex(8)).Kind, TokenKind::Eof);
  EXPECT_EQ(tokens.getToken(TokenIndex(0)).Kind, TokenKind::LocalName);
  EXPECT_EQ(tokens.getSpelling(TokenIndex(0)), "%local");
  EXPECT_EQ(tokens.getToken(TokenIndex(1)).Kind, TokenKind::GlobalName);
  EXPECT_EQ(tokens.getToken(TokenIndex(2)).Kind, TokenKind::MetaName);
  EXPECT_EQ(tokens.getToken(TokenIndex(3)).Kind, TokenKind::MetadataName);
  EXPECT_EQ(tokens.getToken(TokenIndex(4)).Kind, TokenKind::AttrGroup);
  EXPECT_EQ(tokens.getToken(TokenIndex(5)).Kind, TokenKind::Identifier);
  EXPECT_EQ(tokens.getSpelling(TokenIndex(5)), "entry");
  EXPECT_EQ(tokens.getToken(TokenIndex(6)).Kind, TokenKind::Identifier);
  EXPECT_EQ(tokens.getToken(TokenIndex(7)).Kind, TokenKind::Identifier);
}

TEST(Lexer, NumbersStringsAndPunctuation) {
  LexResult result("42 -7 0x1F 1.5 0x1p3 c\"a\\00b\" \"x\\22y\" ... -> :: #3");
  const auto &tokens = result.tokens;
  EXPECT_EQ(tokens.getToken(TokenIndex(0)).Kind, TokenKind::Integer);
  EXPECT_EQ(tokens.getToken(TokenIndex(1)).Kind, TokenKind::Integer);
  EXPECT_EQ(tokens.getSpelling(TokenIndex(1)), "-7");
  EXPECT_EQ(tokens.getToken(TokenIndex(2)).Kind, TokenKind::Integer);
  EXPECT_EQ(tokens.getToken(TokenIndex(3)).Kind, TokenKind::Float);
  EXPECT_EQ(tokens.getToken(TokenIndex(4)).Kind, TokenKind::Float);
  EXPECT_EQ(tokens.getToken(TokenIndex(5)).Kind, TokenKind::CString);
  EXPECT_EQ(tokens.getToken(TokenIndex(6)).Kind, TokenKind::String);
  EXPECT_EQ(tokens.getToken(TokenIndex(7)).Kind, TokenKind::Ellipsis);
  EXPECT_EQ(tokens.getToken(TokenIndex(8)).Kind, TokenKind::Arrow);
  EXPECT_EQ(tokens.getToken(TokenIndex(9)).Kind, TokenKind::DoubleColon);
  EXPECT_EQ(tokens.getToken(TokenIndex(10)).Kind, TokenKind::AttrGroup);
  EXPECT_FALSE(result.diagnostics.hasErrors());
}

TEST(Lexer, BareSigilsKeepTheirSpelling) {
  LexResult result("% @ $ ! %a @b $c !dbg");
  const auto &tokens = result.tokens;
  ASSERT_EQ(tokens.size(), 9u);
  EXPECT_EQ(tokens.getToken(TokenIndex(0)).Kind, TokenKind::Percent);
  EXPECT_EQ(tokens.getSpelling(TokenIndex(0)), "%");
  EXPECT_EQ(tokens.getToken(TokenIndex(1)).Kind, TokenKind::At);
  EXPECT_EQ(tokens.getSpelling(TokenIndex(1)), "@");
  EXPECT_EQ(tokens.getToken(TokenIndex(2)).Kind, TokenKind::Dollar);
  EXPECT_EQ(tokens.getSpelling(TokenIndex(2)), "$");
  EXPECT_EQ(tokens.getToken(TokenIndex(3)).Kind, TokenKind::Exclaim);
  EXPECT_EQ(tokens.getSpelling(TokenIndex(3)), "!");
  EXPECT_EQ(tokens.getSpelling(TokenIndex(4)), "%a");
  EXPECT_EQ(tokens.getSpelling(TokenIndex(5)), "@b");
  EXPECT_EQ(tokens.getSpelling(TokenIndex(6)), "$c");
  EXPECT_EQ(tokens.getSpelling(TokenIndex(7)), "!dbg");
}

TEST(Lexer, CommentsAndNewlines) {
  LexResult result("; comment\n%a ; trailing\n%b");
  ASSERT_EQ(result.tokens.size(), 3u);
  EXPECT_EQ(result.tokens.getSpelling(TokenIndex(0)), "%a");
  EXPECT_EQ(result.tokens.getSpelling(TokenIndex(1)), "%b");
  EXPECT_EQ(result.tokens.getToken(TokenIndex(2)).Kind, TokenKind::Eof);
}

TEST(Lexer, InvalidEscapeAndUnterminatedString) {
  LexResult result("\"bad\\q\" \"open");
  EXPECT_TRUE(result.diagnostics.hasErrors());
  const auto &diagnostics = result.diagnostics.getDiagnostics();
  ASSERT_GE(diagnostics.size(), 2u);
  EXPECT_EQ(diagnostics[0].ID, DiagnosticID::err_invalid_escape);
  EXPECT_EQ(diagnostics[1].ID, DiagnosticID::err_unterminated_string);
}

TEST(Lexer, InvalidCharacterRecovers) {
  LexResult result("%a ` %b");
  ASSERT_TRUE(result.diagnostics.hasErrors());
  ASSERT_EQ(result.tokens.size(), 4u);
  EXPECT_EQ(result.tokens.getSpelling(TokenIndex(0)), "%a");
  EXPECT_EQ(result.tokens.getToken(TokenIndex(1)).Kind, TokenKind::Underscore);
  EXPECT_EQ(result.tokens.getSpelling(TokenIndex(2)), "%b");
  EXPECT_EQ(result.tokens.getToken(TokenIndex(3)).Kind, TokenKind::Eof);
}
