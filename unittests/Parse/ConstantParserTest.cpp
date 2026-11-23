// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/ConstantParser.h"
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
  ParseTree tree;
  TokenIndex next;
  NodeId root = parseConstantNode(tree, *state->Tokens, TokenIndex(0),
                                  TokenIndex(state->Tokens->size() - 1), next);
  ASSERT_TRUE(root.isValid());
  EXPECT_EQ(tree.getNode(root).Flags,
            static_cast<uint16_t>(ConstantNodeKind::Aggregate));
  auto children = tree.children(root);
  ASSERT_EQ(children.size(), 4u);
  EXPECT_EQ(tree.getNodeKind(children.Children[0]), NodeKind::Type);
  EXPECT_EQ(tree.getNodeKind(children.Children[1]), NodeKind::Constant);
  EXPECT_EQ(tree.getNodeKind(children.Children[2]), NodeKind::Type);
  EXPECT_EQ(tree.getNodeKind(children.Children[3]), NodeKind::Constant);
  EXPECT_GT(next.getRawEncoding(), 0u);
}

TEST(ConstantSyntax, ParsesConstantExpressionsAndValues) {
  auto state = parse("add (i32 1, i32 2)");
  ParseTree tree;
  TokenIndex next;
  NodeId root = parseConstantNode(tree, *state->Tokens, TokenIndex(0),
                                  TokenIndex(state->Tokens->size() - 1), next);
  ASSERT_TRUE(root.isValid());
  EXPECT_EQ(tree.getNode(root).Flags,
            static_cast<uint16_t>(ConstantNodeKind::Expression));
  EXPECT_EQ(state->Tokens->getSpelling(tree.getTokenIndex(root)), "add");
  EXPECT_EQ(tree.children(root).size(), 4u);

  ParseTree valueTree;
  TokenIndex valueNext;
  NodeId value =
      parseValueNode(valueTree, *state->Tokens, TokenIndex(0),
                     TokenIndex(state->Tokens->size() - 1), valueNext);
  ASSERT_TRUE(value.isValid());
  EXPECT_EQ(valueTree.getNode(value).Flags,
            static_cast<uint16_t>(ConstantNodeKind::Expression));
}

TEST(ConstantSyntax, ParsesNamedValuesAndKeywords) {
  auto state = parse("%value");
  ParseTree tree;
  TokenIndex next;
  NodeId value = parseValueNode(tree, *state->Tokens, TokenIndex(0),
                                TokenIndex(state->Tokens->size() - 1), next);
  ASSERT_TRUE(value.isValid());
  EXPECT_EQ(tree.getNode(value).Flags,
            static_cast<uint16_t>(ConstantNodeKind::Leaf));

  auto keywordState = parse("zeroinitializer");
  ParseTree keywordTree;
  TokenIndex keywordNext;
  NodeId keyword = parseConstantNode(
      keywordTree, *keywordState->Tokens, TokenIndex(0),
      TokenIndex(keywordState->Tokens->size() - 1), keywordNext);
  ASSERT_TRUE(keyword.isValid());
  EXPECT_EQ(keywordTree.getNode(keyword).Flags,
            static_cast<uint16_t>(ConstantNodeKind::Leaf));
}
