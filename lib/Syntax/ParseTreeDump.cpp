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
     << node.EndToken.getRawEncoding() << "]\n";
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
  dumpNode(tokens, tree, tree.getRoot(), 0, os);
}

} // namespace pllvm
