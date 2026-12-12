// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/ConstantParser.h"
#include "pllvm/Parse/Lexer.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"

#include "gtest/gtest.h"

using namespace llvm;

using namespace pllvm;

namespace {

struct Parsed {
  SourceManager Source;
  DiagnosticEngine Diagnostics{Source};
  std::unique_ptr<TokenizedBuffer> Tokens;
};

} // namespace

static std::unique_ptr<Parsed> parse(StringRef Text) {
  auto Result = std::make_unique<Parsed>();
  FileID File = Result->Source.addBuffer("constant.pll", Text);
  Result->Tokens = std::make_unique<TokenizedBuffer>(
      Lexer::tokenize(Result->Source, File, Result->Diagnostics));
  return Result;
}

TEST(ConstantSyntax, ParsesAggregateConstantsWithTypes) {
  auto State = parse("{ i32 1, double 2.0 }");
  ParseTree Tree;
  TokenIndex Next;
  NodeId Root = parseConstantNode(Tree, *State->Tokens, TokenIndex(0),
                                  TokenIndex(State->Tokens->size() - 1), Next);
  ASSERT_TRUE(Root.isValid());
  EXPECT_EQ(Tree.getNode(Root).Flags,
            static_cast<uint16_t>(ConstantNodeKind::Aggregate));
  auto Children = Tree.children(Root);
  ASSERT_EQ(Children.size(), 4u);
  EXPECT_EQ(Tree.getNodeKind(Children.Children[0]), NodeKind::Type);
  EXPECT_EQ(Tree.getNodeKind(Children.Children[1]), NodeKind::Constant);
  EXPECT_EQ(Tree.getNodeKind(Children.Children[2]), NodeKind::Type);
  EXPECT_EQ(Tree.getNodeKind(Children.Children[3]), NodeKind::Constant);
  EXPECT_GT(Next.getRawEncoding(), 0u);
}

TEST(ConstantSyntax, ParsesConstantExpressionsAndValues) {
  auto State = parse("add (i32 1, i32 2)");
  ParseTree Tree;
  TokenIndex Next;
  NodeId Root = parseConstantNode(Tree, *State->Tokens, TokenIndex(0),
                                  TokenIndex(State->Tokens->size() - 1), Next);
  ASSERT_TRUE(Root.isValid());
  EXPECT_EQ(Tree.getNode(Root).Flags,
            static_cast<uint16_t>(ConstantNodeKind::Expression));
  EXPECT_EQ(State->Tokens->getSpelling(Tree.getTokenIndex(Root)), "add");
  EXPECT_EQ(Tree.children(Root).size(), 4u);

  ParseTree ValueTree;
  TokenIndex ValueNext;
  NodeId Value =
      parseValueNode(ValueTree, *State->Tokens, TokenIndex(0),
                     TokenIndex(State->Tokens->size() - 1), ValueNext);
  ASSERT_TRUE(Value.isValid());
  EXPECT_EQ(ValueTree.getNode(Value).Flags,
            static_cast<uint16_t>(ConstantNodeKind::Expression));
}

TEST(ConstantSyntax, ParsesNamedValuesAndKeywords) {
  auto State = parse("%value");
  ParseTree Tree;
  TokenIndex Next;
  NodeId Value = parseValueNode(Tree, *State->Tokens, TokenIndex(0),
                                TokenIndex(State->Tokens->size() - 1), Next);
  ASSERT_TRUE(Value.isValid());
  EXPECT_EQ(Tree.getNode(Value).Flags,
            static_cast<uint16_t>(ConstantNodeKind::Leaf));

  auto KeywordState = parse("zeroinitializer");
  ParseTree KeywordTree;
  TokenIndex KeywordNext;
  NodeId Keyword = parseConstantNode(
      KeywordTree, *KeywordState->Tokens, TokenIndex(0),
      TokenIndex(KeywordState->Tokens->size() - 1), KeywordNext);
  ASSERT_TRUE(Keyword.isValid());
  EXPECT_EQ(KeywordTree.getNode(Keyword).Flags,
            static_cast<uint16_t>(ConstantNodeKind::Leaf));
}
