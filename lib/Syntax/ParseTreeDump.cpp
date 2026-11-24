// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Syntax/ParseTreeDump.h"

#include "llvm/Support/raw_ostream.h"

namespace pllvm {

static void dumpNode(const TokenizedBuffer &Tokens, const ParseTree &Tree,
                     NodeId Id, unsigned Indent, llvm::raw_ostream &Os) {
  const Node &Node = Tree.getNode(Id);
  for (unsigned I = 0; I != Indent; ++I)
    Os << "  ";
  Os << getNodeKindName(Node.Kind);
  if (Node.Token.isValid()) {
    llvm::StringRef Spelling = Tokens.getSpelling(Node.Token);
    if (!Spelling.empty() && Spelling != "end of file")
      Os << " '" << Spelling << "'";
  }
  Os << " [" << Node.Token.getRawEncoding() << ".."
     << Node.EndToken.getRawEncoding() << "]";
  if (Node.Kind == NodeKind::Operand || Node.Kind == NodeKind::Attribute ||
      Node.Kind == NodeKind::Metadata || Node.Kind == NodeKind::OperandBundle ||
      Node.Kind == NodeKind::InstructionSyntax)
    Os << " role=" << Node.Flags;
  Os << "\n";
  for (NodeId Child : Tree.children(Id))
    dumpNode(Tokens, Tree, Child, Indent + 1, Os);
}

void dumpParseTree(const TokenizedBuffer &Tokens, const ParseTree &Tree,
                   llvm::raw_ostream &Os) {
  if (Tree.empty()) {
    Os << "<empty>\n";
    return;
  }
  NodeId Root;
  for (size_t I = Tree.size(); I != 0; --I) {
    NodeId Candidate(static_cast<uint32_t>(I - 1));
    if (Tree.getNodeKind(Candidate) == NodeKind::File) {
      Root = Candidate;
      break;
    }
  }
  if (!Root.isValid())
    Root = Tree.getRoot();
  dumpNode(Tokens, Tree, Root, 0, Os);
  for (size_t I = 0; I != Tree.size(); ++I) {
    NodeId Node(static_cast<uint32_t>(I));
    if (Tree.getNodeKind(Node) == NodeKind::InstructionSyntax)
      dumpNode(Tokens, Tree, Node, 0, Os);
  }
}

} // namespace pllvm
