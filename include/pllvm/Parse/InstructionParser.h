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

using namespace llvm;

namespace pllvm {

/// One parsed instruction. The opcode grammar fills this record; Sema lowers it
/// into SemIR. Operands are already resolved handles, but the record owns no
/// SemIR storage and can be inspected independently.
struct InstructionBundle {
  semir::NameId Tag;
  SmallVector<semir::ValueId, 2> Inputs;
};

struct InstructionEmission {
  semir::Opcode Kind = semir::Opcode::Unreachable;
  semir::TypeId Type;
  semir::BlockId Block;
  /// Index at which to insert the instruction. `SIZE_MAX` appends.
  size_t InsertIndex = static_cast<size_t>(-1);
  NodeId ParseNode;
  TokenIndex Location;
  TokenIndex OpcodeToken;
  std::string ResultName;
  SmallVector<semir::ValueId, 4> Operands;
  SmallVector<std::pair<TokenIndex, TokenIndex>, 4> OperandRanges;
  std::pair<TokenIndex, TokenIndex> TypeRange;
  SmallVector<semir::MetadataAttachment, 1> Metadata;
  SmallVector<InstructionBundle, 1> Bundles;
  SmallVector<semir::AttributeId, 4> Attributes;
  SmallVector<std::pair<TokenIndex, TokenIndex>, 4> AttributeRanges;
  SmallVector<semir::AttributeId, 4> ReturnAttributes;
  SmallVector<std::pair<TokenIndex, TokenIndex>, 4> ReturnAttributeRanges;
  SmallVector<SmallVector<semir::AttributeId, 4>, 2> ArgumentAttributes;
  SmallVector<SmallVector<std::pair<TokenIndex, TokenIndex>, 4>, 2>
      ArgumentAttributeRanges;
  SmallVector<std::pair<TokenIndex, TokenIndex>, 1> MetadataRanges;
  SmallVector<std::pair<TokenIndex, TokenIndex>, 1> BundleRanges;
  SmallVector<uint32_t, 4> Indices;
  uint16_t Flags = 0;
  uint16_t FastMathFlags = 0;
  uint16_t Predicate = 0;
  uint16_t CallingConv = 0;
  uint8_t TailCallKind = 0;
  uint32_t Alignment = 0;
  bool HasAlignment = false;
  uint32_t CallAddressSpace = ~0u;
  uint32_t Extra0 = 0;
  uint32_t Extra1 = 0;
  uint32_t Extra2 = 0;
};

/// Semantic services used by the opcode grammar.
class InstructionParserHost {
public:
  virtual ~InstructionParserHost() = default;

  virtual semir::TypeId parseTypeRange(TokenIndex Begin, TokenIndex End,
                                       TokenIndex &Next) = 0;
  virtual semir::ValueId parseValueRange(semir::TypeId Type, TokenIndex Begin,
                                         TokenIndex End, TokenIndex &Next) = 0;
  virtual semir::ConstantId parseConstantRange(semir::TypeId Type,
                                               TokenIndex Begin, TokenIndex End,
                                               TokenIndex &Next) = 0;
  virtual semir::ValueId makeConstantValue(semir::TypeId Type,
                                           semir::ConstantId Constant) = 0;
  virtual semir::ConstantId parseTemplateIntExpression(semir::TypeId Type,
                                                       TokenIndex Begin,
                                                       TokenIndex End,
                                                       TokenIndex &Next) = 0;
  virtual void
  parseAttributeRange(TokenIndex Begin, TokenIndex End,
                      SmallVectorImpl<semir::AttributeId> &Attributes) = 0;
  virtual void reportError(DiagnosticID Id, TokenIndex Location,
                           ArrayRef<std::string> Args) = 0;

  virtual semir::ValueId lookupValue(StringRef Name, TokenIndex Location,
                                     semir::TypeId Expected) = 0;
  virtual semir::FunctionId findFunction(StringRef Name) = 0;
  virtual semir::FunctionId
  findOrCreateDeferredFunction(StringRef Name, semir::TypeId ReturnType,
                               TokenIndex Location) = 0;
  virtual bool hasTemplate(StringRef Name) = 0;
  virtual bool templateParamIsType(StringRef Name, size_t Index) = 0;
  virtual semir::TypeId templateParamType(StringRef Name, size_t Index) = 0;
  virtual semir::FunctionId
  instantiateTemplate(StringRef Name, ArrayRef<semir::TypeId> TypeArgs,
                      ArrayRef<semir::ConstantId> ValueArgs,
                      TokenIndex Location) = 0;
  virtual bool validateInlineAsm(semir::TypeId FunctionType,
                                 StringRef Constraints,
                                 TokenIndex Location) = 0;
  virtual void validateIntrinsicTarget(StringRef Name, StringRef TargetCpu,
                                       StringRef TargetFeatures,
                                       TokenIndex Location) = 0;
  virtual StringRef functionTargetCPU() = 0;
  virtual StringRef functionTargetFeatures() = 0;
  virtual semir::ValueId emitInstruction(const InstructionEmission &) = 0;
};

struct InstructionParserContext {
  semir::Module &Module;
  semir::Function &Function;
  const TokenizedBuffer &Tokens;
  ParseTree &Tree;
  SourceManager &SourceManagerRef;
  InstructionParserHost &Host;
  StringMap<semir::ValueId> &NamedValues;
  StringMap<semir::MetadataId> &MetadataDefs;
  bool FileFastMathSeen = false;
  uint16_t FileFastMathFlags = 0;
};

/// Parses the opcode-specific operand grammar for one instruction.
class InstructionParser {
public:
  explicit InstructionParser(InstructionParserContext &Context)
      : Context(Context) {}

  void parse(NodeId Node, semir::BlockId Block);

private:
  void parseBody(NodeId Node, semir::BlockId Block);
  void flush();
  InstructionParserContext &Context;
  InstructionEmission Emission;
  bool HasEmission = false;
};

} // namespace pllvm

#endif // PLLVM_PARSE_INSTRUCTIONPARSER_H
