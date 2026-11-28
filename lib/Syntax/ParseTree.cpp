// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Syntax/ParseTree.h"

#include "llvm/ADT/StringSwitch.h"

namespace pllvm {

NodeId
ParseTree::appendSubtree(const ParseTree &Source, NodeId Root,
                         llvm::function_ref<TokenIndex(TokenIndex)> MapToken) {
  if (!Root.isValid() || Root.getRawEncoding() >= Source.Nodes.size())
    return NodeId();
  uint32_t End = Root.getRawEncoding();
  uint32_t Start = End - Source.Nodes[End].SubtreeSize + 1;
  Nodes.reserve(Nodes.size() + (End - Start) + 1);
  uint32_t NewRoot = static_cast<uint32_t>(Nodes.size()) + (End - Start);
  for (uint32_t Index = Start; Index <= End; ++Index) {
    Node Node = Source.Nodes[Index];
    Node.Token = MapToken(Node.Token);
    Node.EndToken = MapToken(Node.EndToken);
    Nodes.push_back(Node);
  }
  return NodeId(NewRoot);
}

NodeId ParseTree::addNode(NodeKind Kind, TokenIndex Token, TokenIndex EndToken,
                          uint32_t FirstChild) {
  uint32_t Index = static_cast<uint32_t>(Nodes.size());
  uint32_t SubtreeSize = Index - FirstChild + 1;
  Nodes.push_back(Node{Kind, 0, Token, EndToken, SubtreeSize});
  return NodeId(Index);
}

NodeId ParseTree::addTokenNode(NodeKind Kind, TokenIndex Token) {
  return addNode(Kind, Token, Token, static_cast<uint32_t>(Nodes.size()));
}

ChildRange ParseTree::children(NodeId Id) const {
  ChildRange Range;
  uint32_t Parent = Id.getRawEncoding();
  uint32_t ParentStart = Parent - Nodes[Parent].SubtreeSize + 1;
  uint32_t Cursor = Parent;
  while (Cursor > ParentStart) {
    uint32_t Child = Cursor - 1;
    Range.Children.push_back(NodeId(Child));
    Cursor = Child - Nodes[Child].SubtreeSize + 1;
  }
  std::reverse(Range.Children.begin(), Range.Children.end());
  return Range;
}

uint32_t ParseTree::getChildCount(NodeId Id) const {
  uint32_t Parent = Id.getRawEncoding();
  uint32_t ParentStart = Parent - Nodes[Parent].SubtreeSize + 1;
  uint32_t Cursor = Parent;
  uint32_t Count = 0;
  while (Cursor > ParentStart) {
    uint32_t Child = Cursor - 1;
    ++Count;
    Cursor = Child - Nodes[Child].SubtreeSize + 1;
  }
  return Count;
}

std::pair<TokenIndex, TokenIndex> ParseTree::getTokenRange(NodeId Id) const {
  const Node &Node = getNode(Id);
  return {Node.Token, Node.EndToken};
}

SourceRange ParseTree::getSourceRange(const TokenizedBuffer &Tokens,
                                      NodeId Id) const {
  auto Range = getTokenRange(Id);
  if (Range.first == Range.second)
    return Tokens.getRange(Range.first);
  return Tokens.getRange(Range.first, Range.second);
}

SourceLocation ParseTree::getLocation(const TokenizedBuffer &Tokens,
                                      NodeId Id) const {
  return Tokens.getLocation(getNode(Id).Token);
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

llvm::StringRef getNodeKindName(NodeKind Kind) {
  for (const auto &Entry : NodeKindNames) {
    if (Entry.Kind == Kind)
      return Entry.Name;
  }
  return "Unknown";
}

} // namespace pllvm
