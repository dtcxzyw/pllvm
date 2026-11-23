// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Syntax/ParseTree.h"

#include "llvm/ADT/StringSwitch.h"

namespace pllvm {

NodeId
ParseTree::appendSubtree(const ParseTree &source, NodeId root,
                         llvm::function_ref<TokenIndex(TokenIndex)> mapToken) {
  if (!root.isValid() || root.getRawEncoding() >= source.Nodes.size())
    return NodeId();
  uint32_t end = root.getRawEncoding();
  uint32_t start = end - source.Nodes[end].SubtreeSize + 1;
  uint32_t newRoot = static_cast<uint32_t>(Nodes.size()) + (end - start);
  for (uint32_t index = start; index <= end; ++index) {
    Node node = source.Nodes[index];
    node.Token = mapToken(node.Token);
    node.EndToken = mapToken(node.EndToken);
    Nodes.push_back(node);
  }
  return NodeId(newRoot);
}

NodeId ParseTree::addNode(NodeKind kind, TokenIndex token, TokenIndex endToken,
                          uint32_t firstChild) {
  uint32_t index = static_cast<uint32_t>(Nodes.size());
  uint32_t subtreeSize = index - firstChild + 1;
  Nodes.push_back(Node{kind, 0, token, endToken, subtreeSize});
  return NodeId(index);
}

NodeId ParseTree::addTokenNode(NodeKind kind, TokenIndex token) {
  return addNode(kind, token, token, static_cast<uint32_t>(Nodes.size()));
}

ChildRange ParseTree::children(NodeId id) const {
  ChildRange range;
  uint32_t parent = id.getRawEncoding();
  uint32_t parentStart = parent - Nodes[parent].SubtreeSize + 1;
  uint32_t cursor = parent;
  while (cursor > parentStart) {
    uint32_t child = cursor - 1;
    range.Children.push_back(NodeId(child));
    cursor = child - Nodes[child].SubtreeSize + 1;
  }
  std::reverse(range.Children.begin(), range.Children.end());
  return range;
}

uint32_t ParseTree::getChildCount(NodeId id) const {
  return static_cast<uint32_t>(children(id).size());
}

std::pair<TokenIndex, TokenIndex> ParseTree::getTokenRange(NodeId id) const {
  const Node &node = getNode(id);
  return {node.Token, node.EndToken};
}

SourceRange ParseTree::getSourceRange(const TokenizedBuffer &tokens,
                                      NodeId id) const {
  auto range = getTokenRange(id);
  if (range.first == range.second)
    return tokens.getRange(range.first);
  return tokens.getRange(range.first, range.second);
}

SourceLocation ParseTree::getLocation(const TokenizedBuffer &tokens,
                                      NodeId id) const {
  return tokens.getLocation(getNode(id).Token);
}

namespace {

struct NodeKindName {
  NodeKind Kind;
  llvm::StringLiteral Name;
};

const NodeKindName NodeKindNames[] = {
#define PLLVM_NODE(NAME) {NodeKind::NAME, #NAME},
    PLLVM_NODE(File) PLLVM_NODE(ModuleItem) PLLVM_NODE(ModuleAsm) PLLVM_NODE(
        TypeDefinition) PLLVM_NODE(Comdat) PLLVM_NODE(Global) PLLVM_NODE(FunctionDecl)
        PLLVM_NODE(FunctionDefinition) PLLVM_NODE(Alias) PLLVM_NODE(IFunc) PLLVM_NODE(
            AttributeGroup) PLLVM_NODE(MetadataDefinition) PLLVM_NODE(NamedMetadata)
            PLLVM_NODE(ModuleFlag) PLLVM_NODE(StandaloneMetadata) PLLVM_NODE(
                Declaration) PLLVM_NODE(Definition) PLLVM_NODE(BasicBlock)
                PLLVM_NODE(Instruction) PLLVM_NODE(InstructionSyntax) PLLVM_NODE(
                    Terminator) PLLVM_NODE(MetaImport) PLLVM_NODE(MetaImportC)
                    PLLVM_NODE(MetaConst) PLLVM_NODE(MetaStaticAssert) PLLVM_NODE(
                        MetaDefine) PLLVM_NODE(MetaTemplate) PLLVM_NODE(MetaMacro)
                        PLLVM_NODE(MetaProcMacro) PLLVM_NODE(MetaIf) PLLVM_NODE(
                            MetaItem) PLLVM_NODE(MetaQuote) PLLVM_NODE(MetaCfgGroup)
                            PLLVM_NODE(MetaSplice) PLLVM_NODE(MetaList) PLLVM_NODE(
                                TemplateParameters) PLLVM_NODE(TemplateParameter)
                                PLLVM_NODE(TemplateArguments) PLLVM_NODE(
                                    TemplateArgument) PLLVM_NODE(Type) PLLVM_NODE(TypeList)
                                    PLLVM_NODE(Value) PLLVM_NODE(Constant) PLLVM_NODE(
                                        ConstantList) PLLVM_NODE(Operand) PLLVM_NODE(OperandList)
                                        PLLVM_NODE(Parameter) PLLVM_NODE(
                                            ParameterList) PLLVM_NODE(Attribute)
                                            PLLVM_NODE(AttributeList) PLLVM_NODE(
                                                AttributeGroupRef) PLLVM_NODE(Metadata)
                                                PLLVM_NODE(MetadataList) PLLVM_NODE(
                                                    MetadataAttachment) PLLVM_NODE(OperandBundle)
                                                    PLLVM_NODE(BlockList) PLLVM_NODE(
                                                        Linkage) PLLVM_NODE(CallingConvention)
                                                        PLLVM_NODE(AddressSpace) PLLVM_NODE(
                                                            Alignment) PLLVM_NODE(Identifier)
                                                            PLLVM_NODE(
                                                                Keyword) PLLVM_NODE(Literal)
                                                                PLLVM_NODE(Punctuation) PLLVM_NODE(
                                                                    ComdatName)
                                                                    PLLVM_NODE(
                                                                        TemplateName)
                                                                        PLLVM_NODE(
                                                                            MacroName)
                                                                            PLLVM_NODE(
                                                                                Error)
                                                                                PLLVM_NODE(
                                                                                    Deleted)
#undef PLLVM_NODE
};

} // namespace

llvm::StringRef getNodeKindName(NodeKind kind) {
  for (const auto &entry : NodeKindNames) {
    if (entry.Kind == kind)
      return entry.Name;
  }
  return "Unknown";
}

} // namespace pllvm
