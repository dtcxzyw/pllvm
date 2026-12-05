// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_META_JITEXECUTORINTERNAL_H
#define PLLVM_META_JITEXECUTORINTERNAL_H

#include "Layout.h"

#include "pllvm/IR/Builder.h"
#include "pllvm/Meta/Engine.h"
#include "pllvm/Meta/ValueABI.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pllvm::meta {

/// Cursor over a token range with the lookahead and skip operations the meta
/// parser needs.
class TokenCursor {
public:
  TokenCursor(const TokenizedBuffer &Tokens, TokenIndex Begin, TokenIndex End)
      : Tokens(&Tokens), Current(Begin), End(End) {}

  bool atEnd() const { return Current.getRawEncoding() > End.getRawEncoding(); }
  TokenIndex getIndex() const { return Current; }
  TokenIndex previousIndex() const {
    return Current.getRawEncoding() == 0
               ? TokenIndex(0)
               : TokenIndex(Current.getRawEncoding() - 1);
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
  void advance(size_t Count = 1) {
    for (size_t I = 0; I != Count && !atEnd(); ++I)
      Current = TokenIndex(Current.getRawEncoding() + 1);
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
  const TokenizedBuffer &getTokens() const { return *Tokens; }

private:
  const TokenizedBuffer *Tokens;
  TokenIndex Current;
  TokenIndex End;
};

/// Copies the pending meta JIT error into an owning string without assuming a
/// fixed maximum message length.
std::string takePendingMetaJitError();

/// Drops the sigil that prefixes a global, local, or meta name.
llvm::StringRef stripSigil(llvm::StringRef Spelling);

/// Parses an LLVM integer literal spelling at the declared bit width. The
/// width comes from the type token that precedes the value in IR syntax.
bool parseIntegerLiteral(llvm::StringRef Text, unsigned Width,
                         llvm::APInt &Value);

/// Maps a floating-point type spelling to the shared runtime encoding.
bool floatKindForName(llvm::StringRef Name, unsigned &Kind);

/// Parses the declared integer width from an `iN` type spelling.
bool integerTypeBits(llvm::StringRef Name, unsigned &Bits);

void skipBalanced(TokenCursor &Cursor, TokenKind Open, TokenKind Close);
void skipType(TokenCursor &Cursor);

/// Consumes an optional scalar type token and reports its integer width and
/// floating-point kind. The type is consumed even when it is neither.
void readScalarType(TokenCursor &Cursor, unsigned &IntegerBits,
                    unsigned &FloatType);

/// Parses a type spelling into the layout description shared with the
/// interpreter.
bool parseMetaType(TokenCursor &Cursor, MetaType &Type);

/// Reads a constant integer index, which structure getelementptr requires.
bool readConstantIndex(TokenCursor &Cursor, uint64_t &Value);

/// Serializes everything that determines the module a definition lowers to.
/// The runtime is fixed for a cache, and the definition name never reaches the
/// generated code, so neither participates in the key.
void appendDefinitionKey(llvm::SmallVectorImpl<char> &Key,
                         const FunctionDefinition &Definition);

/// Lowers meta operations to the runtime ABI through the builder. It owns the
/// per-module declaration and string-global caches, so every builder intrinsic
/// call and the values it needs pass through one dispatch component.
class BuilderEmitter {
public:
  BuilderEmitter(Runtime &Runtime, builder::Builder &Builder,
                 builder::Handle I64, builder::Handle Ptr, builder::Handle I8,
                 builder::Handle I1, llvm::StringRef FunctionName);

  builder::Handle makeString(llvm::StringRef Text);
  builder::Handle boxConstant(Value MetaValue);
  builder::Handle declareHost(llvm::StringRef Name, builder::Handle Result,
                              llvm::ArrayRef<builder::Handle> Params);
  builder::Handle emitHostCall(builder::Handle Block, llvm::StringRef Name,
                               builder::Handle Result,
                               llvm::ArrayRef<builder::Handle> Params,
                               llvm::ArrayRef<builder::Handle> Args);
  builder::Handle emitTruthy(builder::Handle Block, builder::Handle Value);
  builder::Handle emitIntegerData(builder::Handle Block, builder::Handle Value);
  builder::Handle emitFloatData(builder::Handle Block, builder::Handle Value);
  builder::Handle emitBoxInteger(builder::Handle Block, builder::Handle Value);
  builder::Handle emitBoxIntegerWidth(builder::Handle Block, unsigned Bits,
                                      builder::Handle Value);
  builder::Handle emitBoxFloat(builder::Handle Block, builder::Handle Value);
  builder::Handle emitFneg(builder::Handle Block, builder::Handle Value);
  builder::Handle emitFence(builder::Handle Block, unsigned Ordering);
  builder::Handle emitHasError(builder::Handle Block);
  builder::Handle emitLandingPad(builder::Handle Block);
  builder::Handle emitResume(builder::Handle Block, builder::Handle Value);
  builder::Handle emitIndirectIndex(builder::Handle Block,
                                    builder::Handle Address, uint64_t Count);
  builder::Handle emitAtomicRMW(builder::Handle Block, unsigned Operation,
                                builder::Handle Pointer, builder::Handle Value,
                                unsigned Ordering, bool RawPointer);
  builder::Handle emitCmpxchg(builder::Handle Block, builder::Handle Pointer,
                              builder::Handle Compare, builder::Handle NewValue,
                              unsigned SuccessOrdering,
                              unsigned FailureOrdering, bool Weak,
                              bool RawPointer);
  builder::Handle emitVaArg(builder::Handle Block, builder::Handle List,
                            builder::Handle Index);
  builder::Handle emitBinary(builder::Handle Block, unsigned Opcode,
                             builder::Handle Lhs, builder::Handle Rhs);
  builder::Handle emitICmp(builder::Handle Block, unsigned Predicate,
                           builder::Handle Lhs, builder::Handle Rhs);
  builder::Handle emitFCmp(builder::Handle Block, unsigned Predicate,
                           builder::Handle Lhs, builder::Handle Rhs);
  builder::Handle emitSelect(builder::Handle Block, builder::Handle Condition,
                             builder::Handle Yes, builder::Handle No);
  builder::Handle emitCast(builder::Handle Block, unsigned Opcode,
                           builder::Handle Value, unsigned Kind, unsigned Bits,
                           unsigned SourceFloat, unsigned TargetFloat);
  builder::Handle emitList(builder::Handle Block,
                           llvm::ArrayRef<builder::Handle> Elements);
  builder::Handle emitInsert(builder::Handle Block, builder::Handle Aggregate,
                             builder::Handle Value, unsigned Index);
  builder::Handle emitExtract(builder::Handle Block, builder::Handle Aggregate,
                              unsigned Index);
  builder::Handle emitShuffle(builder::Handle Block, builder::Handle First,
                              builder::Handle Second, builder::Handle Mask);
  builder::Handle emitGep(builder::Handle Block, builder::Handle Base,
                          llvm::ArrayRef<builder::Handle> Indices,
                          llvm::ArrayRef<uint64_t> Scales,
                          uint64_t ConstantOffset);
  builder::Handle zeroVector(uint64_t Count, bool IsFloat, unsigned Bits);
  builder::Handle emitRuntimeCall(builder::Handle Block, llvm::StringRef Callee,
                                  llvm::ArrayRef<builder::Handle> Arguments,
                                  TokenIndex Location);
  builder::Handle emitType(builder::Handle Block, llvm::StringRef Text,
                           TokenIndex Location);

private:
  Runtime &RuntimeRef;
  builder::Builder &Builder;
  builder::Handle I64;
  builder::Handle Ptr;
  builder::Handle I8;
  builder::Handle I1;
  llvm::StringRef FunctionName;
  unsigned StringCounter = 0;
  llvm::StringMap<builder::Handle> Declarations;
  /// String literals emitted for this module, keyed by their contents.
  llvm::StringMap<builder::Handle> StringGlobals;
};

/// Lowers one meta function body to a builder module.
class Compiler {
public:
  Compiler(Runtime &Runtime, builder::Builder &Builder)
      : RuntimeRef(Runtime), Layout(Runtime.dataLayout()), Builder(Builder) {}

  llvm::Error compile(const FunctionDefinition &Definition,
                      llvm::ArrayRef<Value> Arguments,
                      llvm::StringRef FunctionName, unsigned &ParameterCount,
                      bool &VarArg);

private:
  bool parseVectorType(TokenCursor &Cursor, uint64_t &Count, bool &IsFloat,
                       unsigned &Bits);

  std::optional<builder::Handle>
  operand(TokenCursor &Cursor, unsigned IntegerBits = 0,
          unsigned FloatType = static_cast<unsigned>(FloatKind::Double));
  builder::Handle zeroMetaValue(const MetaType &Type);
  builder::Handle builderType(const MetaType &Type);
  std::optional<builder::Handle> typeHandle(TokenCursor &Cursor);
  llvm::Expected<builder::Handle> unboxValue(builder::Handle Value,
                                             const MetaType &Type);
  llvm::Expected<builder::Handle> boxRawValue(builder::Handle Value,
                                              const MetaType &Type);
  llvm::Error emitIntrinsicCall(TokenCursor &Cursor, const MetaType &ResultType,
                                builder::Handle ResultTypeHandle,
                                llvm::StringRef Callee, bool ResultIsVoid,
                                builder::Handle &Value);
  llvm::Expected<bool> compileBody(const FunctionDefinition &Definition,
                                   builder::Handle Function,
                                   builder::Handle Entry,
                                   llvm::ArrayRef<Value> Arguments,
                                   unsigned &ParameterCount, bool &VarArg);
  builder::Handle evaluateQuote(TokenCursor &Cursor,
                                builder::Handle &ImplicitQuote,
                                bool &HasImplicitQuote, bool Accumulate);

  Runtime &RuntimeRef;
  MetaLayout Layout;
  builder::Builder &Builder;
  builder::Handle I64 = builder::InvalidHandle;
  builder::Handle Ptr = builder::InvalidHandle;
  builder::Handle I8 = builder::InvalidHandle;
  builder::Handle I1 = builder::InvalidHandle;
  std::unique_ptr<BuilderEmitter> Emitter;
  llvm::StringMap<builder::Handle> Values;
  llvm::StringMap<builder::Handle> Blocks;
  /// Source-order index of every block, used to lower blockaddress constants
  /// and indirectbr in meta functions.
  llvm::StringMap<unsigned> BlockIndices;
  /// Slot holding the boxed list of variadic arguments, when the definition is
  /// variadic.
  builder::Handle VarArgsSlot = builder::InvalidHandle;
  bool IsVarArg = false;
  struct DeferredPhiIncoming {
    builder::Handle Phi;
    unsigned Index;
    llvm::StringRef Name;
  };
  llvm::SmallVector<DeferredPhiIncoming, 0> DeferredPhiIncomings;
  /// Values that are real LLVM pointers (currently alloca results) rather than
  /// boxed meta value handles.
  llvm::DenseSet<builder::Handle> RawPointers;
  builder::Handle Current = builder::InvalidHandle;
  const FunctionDefinition *CurrentDefinition = nullptr;
  std::string CompileError;
};

} // namespace pllvm::meta

#endif // PLLVM_META_JITEXECUTORINTERNAL_H
