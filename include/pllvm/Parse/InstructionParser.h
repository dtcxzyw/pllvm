// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_PARSE_INSTRUCTIONPARSER_H
#define PLLVM_PARSE_INSTRUCTIONPARSER_H

#include "pllvm/SemIR/SemIR.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"
#include "pllvm/Syntax/ParseTree.h"
#include "pllvm/Syntax/TokenizedBuffer.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"

#include <string>

namespace pllvm {

/// One parsed instruction. The opcode grammar fills this record; Sema lowers it
/// into SemIR. Operands are already resolved handles, but the record owns no
/// SemIR storage and can be inspected independently.
struct InstructionBundle {
  semir::NameId Tag;
  llvm::SmallVector<semir::ValueId, 0> Inputs;
};

struct InstructionEmission {
  semir::Opcode Kind = semir::Opcode::Unreachable;
  semir::TypeId Type;
  semir::BlockId Block;
  NodeId ParseNode;
  TokenIndex Location;
  TokenIndex OpcodeToken;
  std::string ResultName;
  llvm::SmallVector<semir::ValueId, 0> Operands;
  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 0> OperandRanges;
  std::pair<TokenIndex, TokenIndex> TypeRange;
  llvm::SmallVector<semir::MetadataAttachment, 0> Metadata;
  llvm::SmallVector<InstructionBundle, 0> Bundles;
  llvm::SmallVector<semir::AttributeId, 0> Attributes;
  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 0> AttributeRanges;
  llvm::SmallVector<semir::AttributeId, 0> ReturnAttributes;
  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 0> ReturnAttributeRanges;
  llvm::SmallVector<llvm::SmallVector<semir::AttributeId, 0>, 0>
      ArgumentAttributes;
  llvm::SmallVector<llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 0>, 0>
      ArgumentAttributeRanges;
  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 0> MetadataRanges;
  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 0> BundleRanges;
  llvm::SmallVector<uint32_t, 0> Indices;
  uint16_t Flags = 0;
  uint16_t FastMathFlags = 0;
  uint16_t Predicate = 0;
  uint16_t CallingConv = 0;
  uint8_t TailCallKind = 0;
  uint32_t Alignment = 0;
  uint32_t CallAddressSpace = ~0u;
  uint32_t Extra0 = 0;
  uint32_t Extra1 = 0;
  uint32_t Extra2 = 0;
};

/// Semantic services used by the opcode grammar.
class InstructionParserHost {
public:
  virtual ~InstructionParserHost() = default;

  virtual semir::TypeId parseTypeRange(TokenIndex begin, TokenIndex end,
                                       TokenIndex &next) = 0;
  virtual semir::ValueId parseValueRange(semir::TypeId type, TokenIndex begin,
                                         TokenIndex end, TokenIndex &next) = 0;
  virtual semir::ConstantId parseConstantRange(semir::TypeId type,
                                               TokenIndex begin, TokenIndex end,
                                               TokenIndex &next) = 0;
  virtual semir::ConstantId parseTemplateIntExpression(semir::TypeId type,
                                                       TokenIndex begin,
                                                       TokenIndex end,
                                                       TokenIndex &next) = 0;
  virtual void parseAttributeRange(
      TokenIndex begin, TokenIndex end,
      llvm::SmallVectorImpl<semir::AttributeId> &attributes) = 0;
  virtual void reportError(DiagnosticID id, TokenIndex location,
                           llvm::ArrayRef<std::string> args) = 0;

  virtual semir::ValueId lookupValue(llvm::StringRef name, TokenIndex location,
                                     semir::TypeId expected) = 0;
  virtual semir::FunctionId findFunction(llvm::StringRef name) = 0;
  virtual semir::FunctionId
  findOrCreateDeferredFunction(llvm::StringRef name, semir::TypeId returnType,
                               TokenIndex location) = 0;
  virtual bool hasTemplate(llvm::StringRef name) = 0;
  virtual bool templateParamIsType(llvm::StringRef name, size_t index) = 0;
  virtual semir::TypeId templateParamType(llvm::StringRef name,
                                          size_t index) = 0;
  virtual semir::FunctionId instantiateTemplate(
      llvm::StringRef name, llvm::ArrayRef<semir::TypeId> typeArgs,
      llvm::ArrayRef<semir::ConstantId> valueArgs, TokenIndex location) = 0;
  virtual bool validateInlineAsm(semir::TypeId functionType,
                                 llvm::StringRef constraints,
                                 TokenIndex location) = 0;
  virtual void validateIntrinsicTarget(llvm::StringRef name,
                                       llvm::StringRef targetCPU,
                                       llvm::StringRef targetFeatures,
                                       TokenIndex location) = 0;
  virtual llvm::StringRef functionTargetCPU() = 0;
  virtual llvm::StringRef functionTargetFeatures() = 0;
  virtual semir::ValueId emitInstruction(const InstructionEmission &) = 0;
};

struct InstructionParserContext {
  semir::Module &Module;
  semir::Function &Function;
  const TokenizedBuffer &Tokens;
  ParseTree &Tree;
  SourceManager &SourceManagerRef;
  InstructionParserHost &Host;
  llvm::StringMap<semir::ValueId> &NamedValues;
  llvm::StringMap<semir::MetadataId> &MetadataDefs;
  bool FileFastMathSeen = false;
  uint16_t FileFastMathFlags = 0;
};

/// Parses the opcode-specific operand grammar for one instruction.
class InstructionParser {
public:
  explicit InstructionParser(InstructionParserContext &context)
      : Context(context) {}

  void parse(NodeId node, semir::BlockId block);

private:
  void parseBody(NodeId node, semir::BlockId block);
  void flush();
  InstructionParserContext &Context;
  InstructionEmission Emission;
  bool HasEmission = false;
};

} // namespace pllvm

#endif // PLLVM_PARSE_INSTRUCTIONPARSER_H
