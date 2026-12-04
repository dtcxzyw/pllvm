// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_LIB_PARSE_INSTRUCTIONPARSERINTERNAL_H
#define PLLVM_LIB_PARSE_INSTRUCTIONPARSERINTERNAL_H

#include "pllvm/Parse/InstructionParser.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"

#include <optional>
#include <string>
#include <utility>

namespace pllvm::detail {

constexpr uint16_t FMFFast = 0x7f;
constexpr uint16_t FMFNoNaNs = 1 << 1;
constexpr uint16_t FMFNoInfs = 1 << 2;
constexpr uint16_t FMFNoSignedZeros = 1 << 3;
constexpr uint16_t FMFAllowReciprocal = 1 << 4;
constexpr uint16_t FMFAllowContract = 1 << 5;
constexpr uint16_t FMFApproxFunc = 1 << 6;
constexpr uint16_t FMFReassoc = 1;

constexpr uint16_t FlagNUW = 1u << 0;
constexpr uint16_t FlagNSW = 1u << 1;
constexpr uint16_t FlagExact = 1u << 2;
constexpr uint16_t FlagInBounds = 1u << 3;
constexpr uint16_t FlagVolatile = 1u << 4;
constexpr uint16_t FlagAtomic = 1u << 5;
constexpr uint16_t FlagInAlloca = 1u << 6;
constexpr uint16_t FlagExplicitFastMath = 1u << 7;
constexpr uint16_t FlagSwiftError = 1u << 8;
constexpr uint16_t FlagNUSW = 1u << 9;
constexpr uint16_t FlagNNeg = 1u << 10;
constexpr uint16_t FlagDisjoint = 1u << 11;
constexpr uint16_t FlagSameSign = 1u << 12;
constexpr uint16_t FlagElementwise = semir::InstFlagElementwise;

/// Bounded token cursor for one instruction operand range.
class TokenCursor {
public:
  TokenCursor(const TokenizedBuffer &Tokens, TokenIndex Begin, TokenIndex End)
      : Tokens(&Tokens), Current(Begin), End(End) {}
  bool atEnd() const {
    return Current.getRawEncoding() > End.getRawEncoding() ||
           Tokens->getToken(Current).Kind == TokenKind::Eof;
  }
  const Token &peek(size_t Offset = 0) const {
    uint32_t Index = Current.getRawEncoding() + static_cast<uint32_t>(Offset);
    if (Index > End.getRawEncoding())
      return eofToken();
    return Tokens->getToken(TokenIndex(Index));
  }
  llvm::StringRef spelling(size_t Offset = 0) const {
    uint32_t Index = Current.getRawEncoding() + static_cast<uint32_t>(Offset);
    if (Index > End.getRawEncoding())
      return {};
    return Tokens->getSpelling(TokenIndex(Index));
  }
  bool at(TokenKind Kind) const { return peek().Kind == Kind; }
  bool atKeyword(llvm::StringRef Text) const {
    return peek().Kind == TokenKind::Identifier && spelling() == Text;
  }
  void advance() {
    if (!atEnd())
      Current = TokenIndex(Current.getRawEncoding() + 1);
  }
  void advance(size_t Count) {
    for (size_t I = 0; I != Count; ++I)
      advance();
  }
  void advanceTo(TokenIndex Target) {
    while (!atEnd() && getIndex() < Target)
      advance();
  }
  TokenIndex previousIndex() const {
    uint32_t Index = getIndex().getRawEncoding();
    return TokenIndex(Index == 0 ? 0 : Index - 1);
  }
  bool consume(TokenKind Kind) {
    if (!at(Kind))
      return false;
    advance();
    return true;
  }
  bool consumeKeyword(llvm::StringRef Text) {
    if (!atKeyword(Text))
      return false;
    advance();
    return true;
  }
  TokenIndex getIndex() const { return Current; }
  TokenIndex getEnd() const { return End; }

private:
  const TokenizedBuffer *Tokens;
  TokenIndex Current;
  TokenIndex End;
};

llvm::StringRef stripSigil(llvm::StringRef Name);
bool parseFastMath(TokenCursor &Cursor, uint16_t &Flags);
std::optional<uint16_t> parseCallingConvName(llvm::StringRef Name);
uint16_t parseInstructionFlags(TokenCursor &Cursor);
uint16_t allowedInstructionFlags(llvm::StringRef Opcode);
llvm::StringRef firstInstructionFlagName(uint16_t Flags);
bool allowsFastMath(semir::Opcode Kind);
bool isFloatingPointType(semir::Module &Module, semir::TypeId Type);
uint16_t parseAtomicOrdering(TokenCursor &Cursor, TokenIndex &InvalidAt);
std::optional<uint32_t> atomicOperation(llvm::StringRef Name);
bool expect(TokenCursor &Cursor, TokenKind Kind, llvm::StringRef What);
std::string parseString(TokenCursor &Cursor);
semir::ValueId makeConstantValue(semir::Module &Module, semir::TypeId Type,
                                 semir::ConstantId Constant);
std::optional<unsigned> getPredicate(llvm::StringRef Name, bool IsFloat);

/// Parses one instruction into an InstructionEmission. The public
/// InstructionParser owns the emission and the flush; this object only holds
/// the operand grammar state for a single instruction.
class InstructionParserImpl {
public:
  InstructionParserImpl(InstructionParserContext &Context, NodeId Node,
                        semir::BlockId Block)
      : Context(Context), Node(Node), Block(Block),
        Cursor(Context.Tokens, TokenIndex(0), TokenIndex(0)) {}

  void run();
  bool hasEmission() const { return HasEmission; }
  InstructionEmission takeEmission() {
    HasEmission = false;
    InstructionEmission Result = std::move(Emission);
    return Result;
  }

private:
  bool parseControlFlow();
  bool parseMemory();
  bool parseCall();
  bool parseArithmetic();
  bool parseAggregate();

  uint32_t parseSyncScope();
  void parseAlignment(uint32_t &Alignment, bool &HasAlignment);
  uint16_t parseOrdering();
  semir::TypeId parseInstructionType();
  semir::ValueId parseInstructionValue(semir::TypeId Type);
  std::pair<semir::TypeId, semir::ValueId> parseInstructionTypedValue();
  semir::ConstantId parseInstructionConstant(semir::TypeId Type);
  std::string typeDisplay(semir::TypeId Type);
  bool parseFieldName(std::string &Name);
  semir::ValueId makeIndexValue(semir::TypeId IndexType, uint64_t Index);
  semir::TypeId indexedType(semir::TypeId Type, uint64_t Index);
  bool isSizedType(semir::TypeId Id);
  std::optional<unsigned> resolveField(semir::TypeId Type, llvm::StringRef Name,
                                       TokenIndex Location);
  void parseAggregateIndices(semir::TypeId &Current,
                             llvm::SmallVectorImpl<unsigned> &Indices);
  bool isTypeKeyword();
  static bool isValueKeyword(llvm::StringRef Word);
  bool atCallAttribute();
  void skipBalancedParen();
  void parseCallAttributes(
      llvm::SmallVectorImpl<semir::AttributeId> &Attributes,
      llvm::SmallVectorImpl<std::pair<TokenIndex, TokenIndex>> *Ranges);
  void reportInvalidInstructionFlags(uint16_t Flags);
  semir::MetadataId parseMetadataValue(TokenCursor &MetadataCursor);
  bool metadataHasLocalValue(semir::MetadataId Id, unsigned Depth);
  InstructionEmission &add(semir::Opcode Kind, semir::TypeId Type,
                           llvm::ArrayRef<semir::ValueId> Operands,
                           uint16_t Flags = 0, uint16_t ExtraFlags = 0,
                           std::pair<TokenIndex, TokenIndex> TypeRange = {});

  InstructionParserContext &Context;
  NodeId Node;
  semir::BlockId Block;
  TokenCursor Cursor;
  InstructionEmission Emission;
  bool HasEmission = false;
  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4> PendingRanges;
  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4> PendingTypeRanges;
  std::string ResultName;
  uint8_t TailCallKind = 0;
  uint16_t FastMath = 0;
  bool HasFastMath = false;
  bool StrictFp = false;
  bool InheritFastMath = false;
  uint16_t InheritedFastMath = 0;
  TokenIndex OpcodeToken;
  llvm::StringRef OpcodeName;
};

} // namespace pllvm::detail

#endif // PLLVM_LIB_PARSE_INSTRUCTIONPARSERINTERNAL_H
