// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SYNTAX_PARSETREE_H
#define PLLVM_SYNTAX_PARSETREE_H

#include "pllvm/Syntax/TokenizedBuffer.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SmallVector.h"

#include <cstdint>

namespace pllvm {

enum class NodeKind : uint16_t {
  File,
  ModuleItem,
  ModuleAsm,
  TypeDefinition,
  Comdat,
  Global,
  FunctionDecl,
  FunctionDefinition,
  Alias,
  IFunc,
  AttributeGroup,
  MetadataDefinition,
  NamedMetadata,
  ModuleFlag,
  StandaloneMetadata,

  Declaration,
  Definition,
  BasicBlock,
  Instruction,
  InstructionSyntax,
  Terminator,

  MetaImport,
  MetaImportC,
  MetaConst,
  MetaStaticAssert,
  MetaDefine,
  MetaTemplate,
  MetaMacro,
  MetaProcMacro,
  MetaIf,
  MetaItem,
  MetaQuote,
  MetaCfgGroup,
  MetaSplice,
  MetaList,

  TemplateParameters,
  TemplateParameter,
  TemplateArguments,
  TemplateArgument,
  Type,
  TypeList,
  Value,
  Constant,
  ConstantList,
  Operand,
  OperandList,
  Parameter,
  ParameterList,
  Attribute,
  AttributeList,
  AttributeGroupRef,
  Metadata,
  MetadataList,
  MetadataAttachment,
  OperandBundle,
  BlockList,

  Linkage,
  CallingConvention,
  AddressSpace,
  Alignment,
  Identifier,
  Keyword,
  Literal,
  Punctuation,
  ComdatName,
  TemplateName,
  MacroName,
  Error,
  Deleted,
};

class NodeId {
public:
  constexpr NodeId() = default;
  explicit constexpr NodeId(uint32_t index) : Index(index) {}

  uint32_t getRawEncoding() const { return Index; }
  bool isValid() const { return Index != InvalidIndex; }

  friend bool operator==(NodeId lhs, NodeId rhs) {
    return lhs.Index == rhs.Index;
  }
  friend bool operator!=(NodeId lhs, NodeId rhs) { return !(lhs == rhs); }
  friend bool operator<(NodeId lhs, NodeId rhs) {
    return lhs.Index < rhs.Index;
  }

  static constexpr uint32_t InvalidIndex = ~0u;

private:
  uint32_t Index = InvalidIndex;
};

/// Type forms recorded in Node::Flags on Type nodes.
enum class TypeNodeKind : uint16_t {
  Unknown = 0,
  Named,
  Void,
  Integer,
  Float,
  Pointer,
  Array,
  Vector,
  Struct,
  Function,
  TargetExt,
};

/// Role of one lowered instruction operand in an InstructionSyntax subtree.
enum class OperandRole : uint16_t {
  Value = 1,
  Block = 2,
  Function = 3,
  Type = 4,
  Constant = 5,
  Attribute = 6,
  Metadata = 7,
  Bundle = 8,
};

/// A postorder parse-tree node. Children immediately precede their parent and
/// are skipped in constant time through SubtreeSize.
struct Node {
  NodeKind Kind = NodeKind::Error;
  uint16_t Flags = 0;
  TokenIndex Token;
  TokenIndex EndToken;
  uint32_t SubtreeSize = 1;

  bool is(NodeKind kind) const { return Kind == kind; }
};

static_assert(sizeof(Node) <= 16, "parse-tree node header must stay compact");

class ParseTree;

struct ChildRange {
  llvm::SmallVector<NodeId, 4> Children;

  llvm::ArrayRef<NodeId>::const_iterator begin() const {
    return Children.begin();
  }
  llvm::ArrayRef<NodeId>::const_iterator end() const { return Children.end(); }
  bool empty() const { return Children.empty(); }
  size_t size() const { return Children.size(); }
};

/// A dense postorder syntax tree. It stores no semantic information.
class ParseTree {
public:
  ParseTree() = default;

  NodeId addNode(NodeKind kind, TokenIndex token, TokenIndex endToken,
                 uint32_t firstChild);
  NodeId addTokenNode(NodeKind kind, TokenIndex token);

  llvm::ArrayRef<Node> nodes() const { return Nodes; }
  size_t size() const { return Nodes.size(); }
  bool empty() const { return Nodes.empty(); }

  const Node &getNode(NodeId id) const { return Nodes[id.getRawEncoding()]; }
  Node &getNode(NodeId id) { return Nodes[id.getRawEncoding()]; }
  NodeKind getNodeKind(NodeId id) const { return getNode(id).Kind; }
  TokenIndex getTokenIndex(NodeId id) const { return getNode(id).Token; }
  TokenIndex getEndTokenIndex(NodeId id) const { return getNode(id).EndToken; }

  SourceRange getSourceRange(const TokenizedBuffer &tokens, NodeId id) const;
  SourceLocation getLocation(const TokenizedBuffer &tokens, NodeId id) const;

  ChildRange children(NodeId id) const;

  /// Returns the number of direct children.
  uint32_t getChildCount(NodeId id) const;

  /// Returns the token range covered by the node's subtree. The end token is
  /// the last token of the last leaf below the node.
  std::pair<TokenIndex, TokenIndex> getTokenRange(NodeId id) const;

  NodeId getRoot() const {
    return Nodes.empty() ? NodeId()
                         : NodeId(static_cast<uint32_t>(Nodes.size() - 1));
  }

  void clear() { Nodes.clear(); }

  /// Appends a subtree from another tree, remapping token indices through
  /// `mapToken`, and returns the new root. Existing nodes are unchanged.
  NodeId appendSubtree(const ParseTree &source, NodeId root,
                       llvm::function_ref<TokenIndex(TokenIndex)> mapToken);

private:
  llvm::SmallVector<Node, 0> Nodes;
};

llvm::StringRef getNodeKindName(NodeKind kind);

} // namespace pllvm

#endif // PLLVM_SYNTAX_PARSETREE_H
