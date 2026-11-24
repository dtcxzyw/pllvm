// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Syntax/ParseTree.h"

#include "gtest/gtest.h"

#include <memory>

using namespace pllvm;

namespace {

struct TreeFixture {
  const TokenizedBuffer &tokens() const { return *Tokenized; }
  ParseTree Tree;
  SourceManager Source;
  std::unique_ptr<TokenizedBuffer> Tokenized;

  TreeFixture() {
    FileID File = Source.addBuffer("test.pll", "a b c");
    llvm::SmallVector<Token, 0> Lexed;
    Lexed.push_back(Token{TokenKind::Identifier, 0, 1});
    Lexed.push_back(Token{TokenKind::Identifier, 2, 1});
    Lexed.push_back(Token{TokenKind::Identifier, 4, 1});
    Lexed.push_back(Token{TokenKind::Eof, 5, 0});
    Tokenized =
        std::make_unique<TokenizedBuffer>(Source, File, std::move(Lexed));
  }
};

} // namespace

TEST(ParseTree, CompactNodeLayout) {
  EXPECT_LE(sizeof(Node), 16u);
  EXPECT_EQ(sizeof(NodeId), 4u);
  EXPECT_EQ(sizeof(TokenIndex), 4u);
}

TEST(ParseTree, PostorderChildrenAndSubtreeSkipping) {
  TreeFixture Fixture;
  ParseTree &Tree = Fixture.Tree;
  uint32_t RootStart = static_cast<uint32_t>(Tree.size());
  uint32_t ListStart = static_cast<uint32_t>(Tree.size());
  NodeId First = Tree.addTokenNode(NodeKind::Identifier, TokenIndex(0));
  Tree.addTokenNode(NodeKind::Identifier, TokenIndex(1));
  NodeId List = Tree.addNode(NodeKind::ParameterList, TokenIndex(0),
                             TokenIndex(1), ListStart);
  NodeId Third = Tree.addTokenNode(NodeKind::Identifier, TokenIndex(2));
  NodeId Root =
      Tree.addNode(NodeKind::File, TokenIndex(0), TokenIndex(2), RootStart);

  EXPECT_EQ(Tree.getRoot(), Root);
  EXPECT_EQ(Tree.getNode(Root).SubtreeSize, 5u);
  EXPECT_EQ(Tree.getNode(List).SubtreeSize, 3u);
  EXPECT_EQ(Tree.getChildCount(Root), 2u);
  EXPECT_EQ(Tree.getChildCount(List), 2u);

  auto RootRange = Tree.children(Root);
  llvm::SmallVector<NodeId, 4> RootChildren(RootRange.begin(), RootRange.end());
  ASSERT_EQ(RootChildren.size(), 2u);
  EXPECT_EQ(RootChildren[0], List);
  EXPECT_EQ(RootChildren[1], Third);
  EXPECT_EQ(First, First);

  auto Range = Tree.getTokenRange(Root);
  EXPECT_EQ(Range.first, TokenIndex(0));
  EXPECT_EQ(Range.second, TokenIndex(2));
  EXPECT_EQ(Tree.getSourceRange(Fixture.tokens(), Root).getBegin().getOffset(),
            0u);
}

TEST(ParseTree, EmptyTreeAndSingleNode) {
  ParseTree Tree;
  EXPECT_TRUE(Tree.empty());
  EXPECT_FALSE(Tree.getRoot().isValid());
  NodeId Node = Tree.addTokenNode(NodeKind::File, TokenIndex(0));
  EXPECT_EQ(Tree.getRoot(), Node);
  EXPECT_EQ(Tree.getNode(Node).SubtreeSize, 1u);
  EXPECT_EQ(Tree.getChildCount(Node), 0u);
}

TEST(ParseTree, AppendSubtreeRemapsTokens) {
  ParseTree Source;
  NodeId First = Source.addTokenNode(NodeKind::Identifier, TokenIndex(1));
  NodeId Second = Source.addTokenNode(NodeKind::Literal, TokenIndex(2));
  NodeId Group = Source.addNode(NodeKind::Operand, TokenIndex(1), TokenIndex(2),
                                static_cast<uint32_t>(First.getRawEncoding()));
  (void)Second;

  ParseTree Target;
  Target.addTokenNode(NodeKind::Punctuation, TokenIndex(0));
  NodeId Merged = Target.appendSubtree(Source, Group, [](TokenIndex Token) {
    return TokenIndex(Token.getRawEncoding() + 10);
  });
  ASSERT_TRUE(Merged.isValid());
  EXPECT_EQ(Target.getNode(Merged).Kind, NodeKind::Operand);
  EXPECT_EQ(Target.getNode(Merged).Token.getRawEncoding(), 11u);
  EXPECT_EQ(Target.getNode(Merged).EndToken.getRawEncoding(), 12u);
  EXPECT_EQ(Target.getChildCount(Merged), 2u);
}
