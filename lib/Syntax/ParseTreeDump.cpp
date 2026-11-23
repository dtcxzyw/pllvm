// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Syntax/ParseTreeDump.h"

#include "llvm/Support/raw_ostream.h"

namespace pllvm {

namespace {

void dumpNode(const TokenizedBuffer &tokens, const ParseTree &tree, NodeId id,
              unsigned indent, llvm::raw_ostream &os) {
  const Node &node = tree.getNode(id);
  for (unsigned i = 0; i != indent; ++i)
    os << "  ";
  os << getNodeKindName(node.Kind);
  if (node.Token.isValid()) {
    llvm::StringRef spelling = tokens.getSpelling(node.Token);
    if (!spelling.empty() && spelling != "end of file")
      os << " '" << spelling << "'";
  }
  os << " [" << node.Token.getRawEncoding() << ".."
     << node.EndToken.getRawEncoding() << "]";
  if (node.Kind == NodeKind::Operand || node.Kind == NodeKind::Attribute ||
      node.Kind == NodeKind::Metadata || node.Kind == NodeKind::OperandBundle ||
      node.Kind == NodeKind::InstructionSyntax)
    os << " role=" << node.Flags;
  os << "\n";
  for (NodeId child : tree.children(id))
    dumpNode(tokens, tree, child, indent + 1, os);
}

} // namespace

void dumpParseTree(const TokenizedBuffer &tokens, const ParseTree &tree,
                   llvm::raw_ostream &os) {
  if (tree.empty()) {
    os << "<empty>\n";
    return;
  }
  NodeId root;
  for (size_t i = tree.size(); i != 0; --i) {
    NodeId candidate(static_cast<uint32_t>(i - 1));
    if (tree.getNodeKind(candidate) == NodeKind::File) {
      root = candidate;
      break;
    }
  }
  if (!root.isValid())
    root = tree.getRoot();
  dumpNode(tokens, tree, root, 0, os);
  for (size_t i = 0; i != tree.size(); ++i) {
    NodeId node(static_cast<uint32_t>(i));
    if (tree.getNodeKind(node) == NodeKind::InstructionSyntax)
      dumpNode(tokens, tree, node, 0, os);
  }
}

} // namespace pllvm
