// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Syntax/ParseTree.h"

#include "gtest/gtest.h"

#include <memory>

using namespace pllvm;

namespace {

struct TreeFixture {
  const TokenizedBuffer &tokens() const { return *Tokenized; }
  ParseTree tree;
  SourceManager source;
  std::unique_ptr<TokenizedBuffer> Tokenized;

  TreeFixture() {
    FileID file = source.addBuffer("test.pll", "a b c");
    llvm::SmallVector<Token, 0> lexed;
    lexed.push_back(Token{TokenKind::Identifier, 0, 1});
    lexed.push_back(Token{TokenKind::Identifier, 2, 1});
    lexed.push_back(Token{TokenKind::Identifier, 4, 1});
    lexed.push_back(Token{TokenKind::Eof, 5, 0});
    Tokenized =
        std::make_unique<TokenizedBuffer>(source, file, std::move(lexed));
  }
};

} // namespace

TEST(ParseTree, CompactNodeLayout) {
  EXPECT_LE(sizeof(Node), 16u);
  EXPECT_EQ(sizeof(NodeId), 4u);
  EXPECT_EQ(sizeof(TokenIndex), 4u);
}

TEST(ParseTree, PostorderChildrenAndSubtreeSkipping) {
  TreeFixture fixture;
  ParseTree &tree = fixture.tree;
  uint32_t rootStart = static_cast<uint32_t>(tree.size());
  uint32_t listStart = static_cast<uint32_t>(tree.size());
  NodeId first = tree.addTokenNode(NodeKind::Identifier, TokenIndex(0));
  tree.addTokenNode(NodeKind::Identifier, TokenIndex(1));
  NodeId list = tree.addNode(NodeKind::ParameterList, TokenIndex(0),
                             TokenIndex(1), listStart);
  NodeId third = tree.addTokenNode(NodeKind::Identifier, TokenIndex(2));
  NodeId root =
      tree.addNode(NodeKind::File, TokenIndex(0), TokenIndex(2), rootStart);

  EXPECT_EQ(tree.getRoot(), root);
  EXPECT_EQ(tree.getNode(root).SubtreeSize, 5u);
  EXPECT_EQ(tree.getNode(list).SubtreeSize, 3u);
  EXPECT_EQ(tree.getChildCount(root), 2u);
  EXPECT_EQ(tree.getChildCount(list), 2u);

  auto rootRange = tree.children(root);
  llvm::SmallVector<NodeId, 4> rootChildren(rootRange.begin(), rootRange.end());
  ASSERT_EQ(rootChildren.size(), 2u);
  EXPECT_EQ(rootChildren[0], list);
  EXPECT_EQ(rootChildren[1], third);
  EXPECT_EQ(first, first);

  auto range = tree.getTokenRange(root);
  EXPECT_EQ(range.first, TokenIndex(0));
  EXPECT_EQ(range.second, TokenIndex(2));
  EXPECT_EQ(tree.getSourceRange(fixture.tokens(), root).getBegin().getOffset(),
            0u);
}

TEST(ParseTree, EmptyTreeAndSingleNode) {
  ParseTree tree;
  EXPECT_TRUE(tree.empty());
  EXPECT_FALSE(tree.getRoot().isValid());
  NodeId node = tree.addTokenNode(NodeKind::File, TokenIndex(0));
  EXPECT_EQ(tree.getRoot(), node);
  EXPECT_EQ(tree.getNode(node).SubtreeSize, 1u);
  EXPECT_EQ(tree.getChildCount(node), 0u);
}

TEST(ParseTree, AppendSubtreeRemapsTokens) {
  ParseTree source;
  NodeId first = source.addTokenNode(NodeKind::Identifier, TokenIndex(1));
  NodeId second = source.addTokenNode(NodeKind::Literal, TokenIndex(2));
  NodeId group = source.addNode(NodeKind::Operand, TokenIndex(1), TokenIndex(2),
                                static_cast<uint32_t>(first.getRawEncoding()));
  (void)second;

  ParseTree target;
  target.addTokenNode(NodeKind::Punctuation, TokenIndex(0));
  NodeId merged = target.appendSubtree(source, group, [](TokenIndex token) {
    return TokenIndex(token.getRawEncoding() + 10);
  });
  ASSERT_TRUE(merged.isValid());
  EXPECT_EQ(target.getNode(merged).Kind, NodeKind::Operand);
  EXPECT_EQ(target.getNode(merged).Token.getRawEncoding(), 11u);
  EXPECT_EQ(target.getNode(merged).EndToken.getRawEncoding(), 12u);
  EXPECT_EQ(target.getChildCount(merged), 2u);
}
