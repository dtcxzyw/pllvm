// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/JITExecutor.h"

#include "EngineCache.h"
#include "Layout.h"

#include "pllvm/IR/Builder.h"
#include "pllvm/Meta/JIT.h"
#include "pllvm/Meta/ValueABI.h"

#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instruction.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/raw_ostream.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

extern "C" {
uint64_t pllvmMetaJitPendingError(char *Buffer, size_t Capacity);
void pllvmMetaJitResetError();
}

namespace pllvm::meta {

/// Copies the pending meta JIT error into an owning string without assuming a
/// fixed maximum message length.
static std::string takePendingMetaJitError() {
  size_t Length = static_cast<size_t>(pllvmMetaJitPendingError(nullptr, 0));
  if (Length == 0)
    return {};
  std::string Message(Length + 1, '\0');
  pllvmMetaJitPendingError(Message.data(), Message.size());
  Message.resize(Length);
  return Message;
}

static llvm::StringRef stripSigil(llvm::StringRef Spelling) {
  if (!Spelling.empty() && (Spelling.front() == '@' ||
                            Spelling.front() == '%' || Spelling.front() == '$'))
    Spelling = Spelling.drop_front();
  return Spelling;
}

/// Parses an LLVM integer literal spelling at the declared bit width. The
/// width comes from the type token that precedes the value in IR syntax.
static bool parseIntegerLiteral(llvm::StringRef Text, unsigned Width,
                                llvm::APInt &Value) {
  bool Negative = Text.consume_front("-");
  if (!Negative)
    Text.consume_front("+");
  unsigned Radix = 10;
  if (Text.consume_front("u0x") || Text.consume_front("s0x") ||
      Text.consume_front("u0X") || Text.consume_front("s0X") ||
      Text.consume_front("0x") || Text.consume_front("0X"))
    Radix = 16;
  uint64_t Magnitude = 0;
  if (Text.empty() || Text.getAsInteger(Radix, Magnitude))
    return false;
  Value = llvm::APInt(Width ? Width : 64, Magnitude,
                      /*isSigned=*/false, /*implicitTrunc=*/true);
  if (Negative)
    Value = -Value;
  return true;
}

/// Maps a floating-point type spelling to the shared runtime encoding.
static bool floatKindForName(llvm::StringRef Name, unsigned &Kind) {
  if (Name == "half")
    Kind = static_cast<unsigned>(FloatKind::Half);
  else if (Name == "bfloat")
    Kind = static_cast<unsigned>(FloatKind::BFloat);
  else if (Name == "float")
    Kind = static_cast<unsigned>(FloatKind::Float);
  else if (Name == "double")
    Kind = static_cast<unsigned>(FloatKind::Double);
  else if (Name == "x86_fp80")
    Kind = static_cast<unsigned>(FloatKind::X86_FP80);
  else if (Name == "fp128")
    Kind = static_cast<unsigned>(FloatKind::FP128);
  else if (Name == "ppc_fp128")
    Kind = static_cast<unsigned>(FloatKind::PPC_FP128);
  else
    return false;
  return true;
}

/// Parses the declared integer width from an `iN` type spelling.
static bool integerTypeBits(llvm::StringRef Name, unsigned &Bits) {
  if (!Name.starts_with("i") || Name.size() == 1)
    return false;
  uint64_t Width = 0;
  if (Name.drop_front().getAsInteger(10, Width) || Width == 0)
    return false;
  Bits = static_cast<unsigned>(Width);
  return true;
}

static const llvm::fltSemantics &floatSemanticsForKind(unsigned Kind) {
  switch (static_cast<FloatKind>(Kind)) {
  case FloatKind::Half:
    return llvm::APFloat::IEEEhalf();
  case FloatKind::BFloat:
    return llvm::APFloat::BFloat();
  case FloatKind::Float:
    return llvm::APFloat::IEEEsingle();
  case FloatKind::Double:
    return llvm::APFloat::IEEEdouble();
  case FloatKind::X86_FP80:
    return llvm::APFloat::x87DoubleExtended();
  case FloatKind::FP128:
    return llvm::APFloat::IEEEquad();
  case FloatKind::PPC_FP128:
    return llvm::APFloat::PPCDoubleDouble();
  }
  llvm_unreachable("unknown meta floating-point kind");
}

namespace {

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

} // namespace

static void skipBalanced(TokenCursor &Cursor, TokenKind Open, TokenKind Close) {
  if (!Cursor.at(Open))
    return;
  unsigned Depth = 0;
  do {
    if (Cursor.at(Open))
      ++Depth;
    else if (Cursor.at(Close)) {
      --Depth;
      if (Depth == 0) {
        Cursor.advance();
        return;
      }
    }
    Cursor.advance();
  } while (!Cursor.atEnd());
}

static void skipType(TokenCursor &Cursor) {
  if (Cursor.at(TokenKind::LBrace)) {
    skipBalanced(Cursor, TokenKind::LBrace, TokenKind::RBrace);
    return;
  }
  if (Cursor.at(TokenKind::LBracket)) {
    skipBalanced(Cursor, TokenKind::LBracket, TokenKind::RBracket);
    return;
  }
  if (!Cursor.at(TokenKind::Identifier))
    return;
  Cursor.advance();
  if (Cursor.at(TokenKind::Less))
    skipBalanced(Cursor, TokenKind::Less, TokenKind::Greater);
  if (Cursor.at(TokenKind::LParen))
    skipBalanced(Cursor, TokenKind::LParen, TokenKind::RParen);
}

/// Consumes an optional scalar type token and reports its integer width and
/// floating-point kind. The type is consumed even when it is neither.
static void readScalarType(TokenCursor &Cursor, unsigned &IntegerBits,
                           unsigned &FloatType) {
  IntegerBits = 0;
  FloatType = static_cast<unsigned>(FloatKind::Double);
  if (!Cursor.at(TokenKind::Identifier))
    return;
  llvm::StringRef Name = Cursor.spelling();
  (void)integerTypeBits(Name, IntegerBits);
  (void)floatKindForName(Name, FloatType);
  skipType(Cursor);
}

static semir::FloatKind semirFloatKind(unsigned Kind) {
  switch (static_cast<FloatKind>(Kind)) {
  case FloatKind::Half:
    return semir::FloatKind::Half;
  case FloatKind::BFloat:
    return semir::FloatKind::BFloat;
  case FloatKind::Float:
    return semir::FloatKind::Float;
  case FloatKind::Double:
    return semir::FloatKind::Double;
  case FloatKind::X86_FP80:
    return semir::FloatKind::X86_FP80;
  case FloatKind::FP128:
    return semir::FloatKind::FP128;
  case FloatKind::PPC_FP128:
    return semir::FloatKind::PPC_FP128;
  }
  llvm_unreachable("unknown meta floating-point kind");
}

/// Parses a type spelling into the layout description shared with the
/// interpreter.
static bool parseMetaType(TokenCursor &Cursor, MetaType &Type) {
  Type = MetaType();
  if (Cursor.atEnd())
    return false;
  if (Cursor.atKeyword("void")) {
    Type.Kind = MetaType::Kind::Void;
    Cursor.advance();
    return true;
  }
  if (Cursor.atKeyword("ptr")) {
    Type.Kind = MetaType::Kind::Pointer;
    Cursor.advance();
    if (Cursor.consumeKeyword("addrspace")) {
      Cursor.consume(TokenKind::LParen);
      if (Cursor.at(TokenKind::Integer)) {
        uint64_t AddressSpace = 0;
        Cursor.spelling().getAsInteger(10, AddressSpace);
        Type.AddressSpace = static_cast<unsigned>(AddressSpace);
        Cursor.advance();
      }
      Cursor.consume(TokenKind::RParen);
    }
    return true;
  }
  if (Cursor.at(TokenKind::LBrace)) {
    Type.Kind = MetaType::Kind::Aggregate;
    Type.Complete = true;
    Cursor.advance();
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBrace)) {
      MetaType Element;
      if (!parseMetaType(Cursor, Element))
        break;
      Type.Elements.push_back(std::move(Element));
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    Cursor.consume(TokenKind::RBrace);
    return true;
  }
  if (Cursor.at(TokenKind::LBracket)) {
    Type.Kind = MetaType::Kind::Aggregate;
    Type.Complete = true;
    Type.IsArray = true;
    Cursor.advance();
    if (Cursor.at(TokenKind::Integer)) {
      Cursor.spelling().getAsInteger(10, Type.ArrayCount);
      Cursor.advance();
    }
    (void)Cursor.consumeKeyword("x");
    MetaType Element;
    if (parseMetaType(Cursor, Element))
      Type.Elements.push_back(std::move(Element));
    else
      Type.Complete = false;
    Cursor.consume(TokenKind::RBracket);
    return true;
  }
  if (Cursor.at(TokenKind::Less)) {
    Type.Kind = MetaType::Kind::Aggregate;
    if (Cursor.peek(1).Kind == TokenKind::LBrace) {
      Type.Complete = true;
      Type.Packed = true;
      Cursor.advance(2);
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBrace)) {
        MetaType Element;
        if (!parseMetaType(Cursor, Element))
          break;
        Type.Elements.push_back(std::move(Element));
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      Cursor.consume(TokenKind::RBrace);
      Cursor.consume(TokenKind::Greater);
      return true;
    }
    if (Cursor.peek(1).Kind == TokenKind::Integer) {
      Type.Complete = true;
      Type.IsVector = true;
      Cursor.advance();
      Cursor.spelling().getAsInteger(10, Type.ArrayCount);
      Cursor.advance();
      (void)Cursor.consumeKeyword("x");
      MetaType Element;
      if (parseMetaType(Cursor, Element))
        Type.Elements.push_back(std::move(Element));
      else
        Type.Complete = false;
      Cursor.consume(TokenKind::Greater);
      return true;
    }
    skipBalanced(Cursor, TokenKind::Less, TokenKind::Greater);
    return true;
  }
  if (Cursor.at(TokenKind::LocalName)) {
    Type.Kind = MetaType::Kind::Aggregate;
    Cursor.advance();
    return true;
  }
  if (!Cursor.at(TokenKind::Identifier))
    return false;
  unsigned FloatType = static_cast<unsigned>(FloatKind::Double);
  if (integerTypeBits(Cursor.spelling(), Type.Bits)) {
    Type.Kind = MetaType::Kind::Integer;
    Cursor.advance();
    return true;
  }
  if (floatKindForName(Cursor.spelling(), FloatType)) {
    Type.Kind = MetaType::Kind::Float;
    Type.FloatKind = semirFloatKind(FloatType);
    Type.Bits =
        llvm::APFloat::semanticsSizeInBits(floatSemanticsForKind(FloatType));
    Cursor.advance();
    return true;
  }
  Type.Kind = MetaType::Kind::Aggregate;
  Cursor.advance();
  if (Cursor.at(TokenKind::LParen))
    skipBalanced(Cursor, TokenKind::LParen, TokenKind::RParen);
  return true;
}

/// Reads a constant integer index, which structure getelementptr requires.
static bool readConstantIndex(TokenCursor &Cursor, uint64_t &Value) {
  if (!Cursor.at(TokenKind::Integer))
    return false;
  llvm::APInt Integer;
  if (!parseIntegerLiteral(Cursor.spelling(), 64, Integer))
    return false;
  Cursor.advance();
  Value = Integer.getZExtValue();
  return true;
}

static void tokenText(const TokenizedBuffer &Tokens, TokenIndex Begin,
                      TokenIndex End, llvm::SmallVectorImpl<char> &Text) {
  for (uint32_t I = Begin.getRawEncoding(); I <= End.getRawEncoding(); ++I) {
    if (!Text.empty())
      Text.push_back(' ');
    llvm::StringRef Spelling = Tokens.getSpelling(TokenIndex(I));
    Text.append(Spelling.begin(), Spelling.end());
  }
}

/// Serializes everything that determines the module a definition lowers to.
/// The runtime is fixed for a cache, and the definition name never reaches the
/// generated code, so neither participates in the key.
static void appendDefinitionKey(llvm::SmallVectorImpl<char> &Key,
                                const FunctionDefinition &Definition) {
  llvm::raw_svector_ostream Stream(Key);
  Stream << reinterpret_cast<uintptr_t>(Definition.Tokens) << ':'
         << Definition.BodyOpen.getRawEncoding() << ':'
         << Definition.BodyClose.getRawEncoding() << ':'
         << Definition.ParamsBegin.getRawEncoding() << ':'
         << Definition.ParamsEnd.getRawEncoding() << ':'
         << static_cast<unsigned>(Definition.ReturnKind) << ':'
         << Definition.ReturnBits << ':' << Definition.AccumulateQuoteStatements
         << ':';
  for (const Parameter &Parameter : Definition.Parameters)
    Stream << Parameter.Name.size() << ',' << Parameter.Name << ','
           << static_cast<unsigned>(Parameter.ParamKind) << ','
           << Parameter.Bits << ','
           << static_cast<unsigned>(Parameter.HandleKind) << ';';
  Stream << '|';
  for (const auto &Template : Definition.QuoteTemplates)
    Stream << Template.first << '=' << Template.second << ';';
}

namespace {

class Compiler {
public:
  Compiler(Runtime &Runtime, builder::Builder &Builder)
      : RuntimeRef(Runtime), Layout(Runtime.dataLayout()), Builder(Builder) {}

  llvm::Expected<Value> compile(const FunctionDefinition &Definition,
                                llvm::ArrayRef<Value> Arguments,
                                llvm::StringRef FunctionName,
                                unsigned &ParameterCount);

private:
  builder::Handle makeString(llvm::StringRef Text);
  builder::Handle boxConstant(Value MetaValue);
  builder::Handle declareHost(llvm::StringRef Name, builder::Handle Result,
                              llvm::ArrayRef<builder::Handle> Params);
  builder::Handle emitHostCall(llvm::StringRef Name, builder::Handle Result,
                               llvm::ArrayRef<builder::Handle> Params,
                               llvm::ArrayRef<builder::Handle> Args);
  builder::Handle emitTruthy(builder::Handle Value);
  builder::Handle emitBinary(unsigned Opcode, builder::Handle Lhs,
                             builder::Handle Rhs);
  builder::Handle emitICmp(unsigned Predicate, builder::Handle Lhs,
                           builder::Handle Rhs);
  builder::Handle emitFCmp(unsigned Predicate, builder::Handle Lhs,
                           builder::Handle Rhs);
  builder::Handle emitSelect(builder::Handle Condition, builder::Handle Yes,
                             builder::Handle No);
  builder::Handle emitCast(unsigned Opcode, builder::Handle Value,
                           unsigned Kind, unsigned Bits, unsigned SourceFloat,
                           unsigned TargetFloat);
  builder::Handle emitList(llvm::ArrayRef<builder::Handle> Elements);
  builder::Handle emitInsert(builder::Handle Aggregate, builder::Handle Value,
                             unsigned Index);
  builder::Handle emitExtract(builder::Handle Aggregate, unsigned Index);
  builder::Handle emitShuffle(builder::Handle First, builder::Handle Second,
                              builder::Handle Mask);
  builder::Handle emitGep(builder::Handle Base,
                          llvm::ArrayRef<builder::Handle> Indices,
                          llvm::ArrayRef<uint64_t> Scales,
                          uint64_t ConstantOffset);
  bool parseVectorType(TokenCursor &Cursor, uint64_t &Count, bool &IsFloat,
                       unsigned &Bits);
  builder::Handle zeroVector(uint64_t Count, bool IsFloat, unsigned Bits);
  builder::Handle emitRuntimeCall(llvm::StringRef Callee,
                                  llvm::ArrayRef<builder::Handle> Arguments,
                                  TokenIndex Location);
  builder::Handle emitType(llvm::StringRef Text, TokenIndex Location);
  builder::Handle evaluateQuote(TokenCursor &Cursor, TokenIndex Location,
                                builder::Handle &ImplicitQuote,
                                bool &HasImplicitQuote, bool Accumulate);

  std::optional<builder::Handle>
  operand(TokenCursor &Cursor, unsigned IntegerBits = 0,
          unsigned FloatType = static_cast<unsigned>(FloatKind::Double));
  llvm::Expected<bool> compileBody(const FunctionDefinition &Definition,
                                   builder::Handle Function,
                                   builder::Handle Entry,
                                   llvm::ArrayRef<Value> Arguments,
                                   unsigned &ParameterCount);

  Runtime &RuntimeRef;
  MetaLayout Layout;
  builder::Builder &Builder;
  builder::Handle I64 = builder::InvalidHandle;
  builder::Handle Ptr = builder::InvalidHandle;
  builder::Handle I8 = builder::InvalidHandle;
  builder::Handle I1 = builder::InvalidHandle;
  llvm::StringMap<builder::Handle> Values;
  llvm::StringMap<builder::Handle> Blocks;
  llvm::StringMap<builder::Handle> Declarations;
  /// String literals emitted for this module, keyed by their contents.
  llvm::StringMap<builder::Handle> StringGlobals;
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
  /// JIT symbol of the function being compiled; names string globals so
  /// several meta modules can share one JIT dylib.
  llvm::StringRef FunctionName;
  unsigned StringCounter = 0;
  std::string CompileError;
};

} // namespace

builder::Handle Compiler::makeString(llvm::StringRef Text) {
  auto Existing = StringGlobals.find(Text);
  if (Existing != StringGlobals.end())
    return Existing->second;
  builder::Handle ArrayType = Builder.arrayType(I8, Text.size() + 1);
  if (ArrayType == builder::InvalidHandle)
    return builder::InvalidHandle;
  std::string Name =
      FunctionName.str() + "_str_" + std::to_string(StringCounter++);
  builder::Handle Global = Builder.global(ArrayType, Name);
  if (Global == builder::InvalidHandle)
    return builder::InvalidHandle;
  builder::Handle Initializer = Builder.constantString(ArrayType, Text);
  if (Initializer == builder::InvalidHandle ||
      !Builder.setGlobalInitializer(Global, Initializer))
    return builder::InvalidHandle;
  StringGlobals[Text] = Global;
  return Global;
}

builder::Handle Compiler::boxConstant(Value MetaValue) {
  return Builder.constantInteger(I64, boxValue(std::move(MetaValue)));
}

builder::Handle Compiler::declareHost(llvm::StringRef Name,
                                      builder::Handle Result,
                                      llvm::ArrayRef<builder::Handle> Params) {
  auto Existing = Declarations.find(Name);
  if (Existing != Declarations.end())
    return Existing->second;
  builder::Handle Type = Builder.functionType(Result, Params);
  if (Type == builder::InvalidHandle)
    return builder::InvalidHandle;
  builder::Handle Function = Builder.function(Type, Name);
  if (Function == builder::InvalidHandle)
    return builder::InvalidHandle;
  Declarations[Name] = Function;
  return Function;
}

builder::Handle Compiler::emitHostCall(llvm::StringRef Name,
                                       builder::Handle Result,
                                       llvm::ArrayRef<builder::Handle> Params,
                                       llvm::ArrayRef<builder::Handle> Args) {
  builder::Handle Function = declareHost(Name, Result, Params);
  if (Function == builder::InvalidHandle)
    return builder::InvalidHandle;
  return Builder.call(Current, Function, Args);
}

builder::Handle Compiler::emitTruthy(builder::Handle Value) {
  return emitHostCall("pllvm_meta_jit_truthy", I1, {I64}, {Value});
}

builder::Handle Compiler::emitBinary(unsigned Opcode, builder::Handle Lhs,
                                     builder::Handle Rhs) {
  builder::Handle Op = Builder.constantInteger(I64, Opcode);
  return emitHostCall("pllvm_meta_jit_binary", I64, {I64, I64, I64},
                      {Op, Lhs, Rhs});
}

builder::Handle Compiler::emitICmp(unsigned Predicate, builder::Handle Lhs,
                                   builder::Handle Rhs) {
  builder::Handle Pred = Builder.constantInteger(I64, Predicate);
  return emitHostCall("pllvm_meta_jit_icmp", I64, {I64, I64, I64},
                      {Pred, Lhs, Rhs});
}

builder::Handle Compiler::emitFCmp(unsigned Predicate, builder::Handle Lhs,
                                   builder::Handle Rhs) {
  builder::Handle Pred = Builder.constantInteger(I64, Predicate);
  return emitHostCall("pllvm_meta_jit_fcmp", I64, {I64, I64, I64},
                      {Pred, Lhs, Rhs});
}

builder::Handle Compiler::emitSelect(builder::Handle Condition,
                                     builder::Handle Yes, builder::Handle No) {
  return emitHostCall("pllvm_meta_jit_select", I64, {I64, I64, I64},
                      {Condition, Yes, No});
}

builder::Handle Compiler::emitCast(unsigned Opcode, builder::Handle Value,
                                   unsigned Kind, unsigned Bits,
                                   unsigned SourceFloat, unsigned TargetFloat) {
  builder::Handle Op = Builder.constantInteger(I64, Opcode);
  builder::Handle KindValue = Builder.constantInteger(I64, Kind);
  builder::Handle BitsValue = Builder.constantInteger(I64, Bits);
  builder::Handle SourceFloatValue = Builder.constantInteger(I64, SourceFloat);
  builder::Handle TargetFloatValue = Builder.constantInteger(I64, TargetFloat);
  return emitHostCall(
      "pllvm_meta_jit_cast", I64, {I64, I64, I64, I64, I64, I64},
      {Op, Value, KindValue, BitsValue, SourceFloatValue, TargetFloatValue});
}

builder::Handle Compiler::emitList(llvm::ArrayRef<builder::Handle> Elements) {
  builder::Handle Count = Builder.constantInteger(I64, Elements.size());
  builder::Handle Array = builder::InvalidHandle;
  if (Elements.empty()) {
    Array = Builder.constantNull(Ptr);
  } else {
    Array = Builder.createAlloca(Current, I64, Count);
    for (size_t I = 0; I != Elements.size(); ++I) {
      builder::Handle Index = Builder.constantInteger(I64, I);
      builder::Handle Slot = Builder.gep(Current, I64, Array, {Index});
      Builder.store(Current, Elements[I], Slot);
    }
  }
  return emitHostCall("pllvm_meta_jit_list", I64, {Ptr, I64}, {Array, Count});
}

builder::Handle Compiler::emitInsert(builder::Handle Aggregate,
                                     builder::Handle Value, unsigned Index) {
  builder::Handle IndexValue = Builder.constantInteger(I64, Index);
  return emitHostCall("pllvm_meta_jit_insert", I64, {I64, I64, I64},
                      {Aggregate, Value, IndexValue});
}

builder::Handle Compiler::emitExtract(builder::Handle Aggregate,
                                      unsigned Index) {
  builder::Handle IndexValue = Builder.constantInteger(I64, Index);
  return emitHostCall("pllvm_meta_jit_extract", I64, {I64, I64},
                      {Aggregate, IndexValue});
}

builder::Handle Compiler::emitShuffle(builder::Handle First,
                                      builder::Handle Second,
                                      builder::Handle Mask) {
  return emitHostCall("pllvm_meta_jit_shuffle", I64, {I64, I64, I64},
                      {First, Second, Mask});
}

builder::Handle Compiler::emitGep(builder::Handle Base,
                                  llvm::ArrayRef<builder::Handle> Indices,
                                  llvm::ArrayRef<uint64_t> Scales,
                                  uint64_t ConstantOffset) {
  builder::Handle IndicesArray = builder::InvalidHandle;
  builder::Handle ScalesArray = builder::InvalidHandle;
  if (!Indices.empty()) {
    builder::Handle Count = Builder.constantInteger(I64, Indices.size());
    IndicesArray = Builder.createAlloca(Current, I64, Count);
    ScalesArray = Builder.createAlloca(Current, I64, Count);
    if (IndicesArray == builder::InvalidHandle ||
        ScalesArray == builder::InvalidHandle)
      return builder::InvalidHandle;
    for (size_t I = 0; I != Indices.size(); ++I) {
      builder::Handle Index = Builder.constantInteger(I64, I);
      builder::Handle IndexSlot =
          Builder.gep(Current, I64, IndicesArray, {Index});
      Builder.store(Current, Indices[I], IndexSlot);
      builder::Handle ScaleSlot =
          Builder.gep(Current, I64, ScalesArray, {Index});
      builder::Handle Scale = Builder.constantInteger(I64, Scales[I]);
      Builder.store(Current, Scale, ScaleSlot);
    }
  } else {
    IndicesArray = Builder.constantNull(Ptr);
    ScalesArray = Builder.constantNull(Ptr);
  }
  builder::Handle Count = Builder.constantInteger(I64, Indices.size());
  builder::Handle Constant = Builder.constantInteger(I64, ConstantOffset);
  return emitHostCall("pllvm_meta_jit_gep", I64, {I64, Ptr, Ptr, I64, I64},
                      {Base, IndicesArray, ScalesArray, Count, Constant});
}

bool Compiler::parseVectorType(TokenCursor &Cursor, uint64_t &Count,
                               bool &IsFloat, unsigned &Bits) {
  if (!Cursor.at(TokenKind::Less) || Cursor.peek(1).Kind != TokenKind::Integer)
    return false;
  TokenCursor Probe = Cursor;
  Probe.advance();
  uint64_t ElementCount = 0;
  if (Probe.spelling().getAsInteger(10, ElementCount))
    return false;
  Probe.advance();
  if (!Probe.consumeKeyword("x"))
    return false;
  if (!Probe.at(TokenKind::Identifier))
    return false;
  llvm::StringRef Element = Probe.spelling();
  Probe.advance();
  unsigned Width = 64;
  bool Floats = Element == "float" || Element == "double" ||
                Element == "half" || Element == "bfloat" ||
                Element == "x86_fp80" || Element == "fp128" ||
                Element == "ppc_fp128";
  if (Element.starts_with("i")) {
    uint64_t Parsed = 0;
    if (!Element.drop_front().getAsInteger(10, Parsed))
      Width = static_cast<unsigned>(Parsed);
  }
  if (!Probe.consume(TokenKind::Greater))
    return false;
  Cursor = Probe;
  Count = ElementCount;
  IsFloat = Floats;
  Bits = Width;
  return true;
}

builder::Handle Compiler::zeroVector(uint64_t Count, bool IsFloat,
                                     unsigned Bits) {
  std::vector<Value> Elements;
  Elements.reserve(Count);
  for (uint64_t I = 0; I != Count; ++I) {
    if (IsFloat)
      Elements.push_back(Value::floating(llvm::APFloat(0.0)));
    else
      Elements.push_back(Value::integer(llvm::APInt(Bits ? Bits : 64, 0)));
  }
  return boxConstant(Value::list(std::move(Elements)));
}

builder::Handle
Compiler::emitRuntimeCall(llvm::StringRef Callee,
                          llvm::ArrayRef<builder::Handle> Arguments,
                          TokenIndex Location) {
  builder::Handle CalleeString = makeString(Callee);
  builder::Handle Length = Builder.constantInteger(I64, Callee.size());
  builder::Handle Count = Builder.constantInteger(I64, Arguments.size());
  builder::Handle Array = builder::InvalidHandle;
  if (Arguments.empty()) {
    Array = Builder.constantNull(Ptr);
  } else {
    Array = Builder.createAlloca(Current, I64, Count);
    for (size_t I = 0; I != Arguments.size(); ++I) {
      builder::Handle Index = Builder.constantInteger(I64, I);
      builder::Handle Slot = Builder.gep(Current, I64, Array, {Index});
      Builder.store(Current, Arguments[I], Slot);
    }
  }
  builder::Handle Runtime =
      Builder.constantInteger(I64, reinterpret_cast<uint64_t>(&RuntimeRef));
  builder::Handle LocationValue =
      Builder.constantInteger(I64, Location.getRawEncoding());
  return emitHostCall(
      "pllvm_meta_jit_call", I64, {I64, Ptr, I64, Ptr, I64, I64},
      {Runtime, CalleeString, Length, Array, Count, LocationValue});
}

builder::Handle Compiler::emitType(llvm::StringRef Text, TokenIndex Location) {
  builder::Handle TextString = makeString(Text);
  builder::Handle Length = Builder.constantInteger(I64, Text.size());
  builder::Handle Runtime =
      Builder.constantInteger(I64, reinterpret_cast<uint64_t>(&RuntimeRef));
  builder::Handle LocationValue =
      Builder.constantInteger(I64, Location.getRawEncoding());
  return emitHostCall("pllvm_meta_jit_type", I64, {I64, Ptr, I64, I64},
                      {Runtime, TextString, Length, LocationValue});
}

std::optional<builder::Handle> Compiler::operand(TokenCursor &Cursor,
                                                 unsigned IntegerBits,
                                                 unsigned FloatType) {
  bool Negative = Cursor.at(TokenKind::Minus);
  if (Negative)
    Cursor.advance();
  if (Cursor.at(TokenKind::LocalName) || Cursor.at(TokenKind::MetaName)) {
    llvm::StringRef Name = stripSigil(Cursor.spelling());
    Cursor.advance();
    auto Found = Values.find(Name);
    if (Found == Values.end())
      return std::nullopt;
    return Found->second;
  }
  if (Cursor.at(TokenKind::Integer)) {
    llvm::APInt Integer;
    if (!parseIntegerLiteral(Cursor.spelling(), IntegerBits, Integer))
      return std::nullopt;
    Cursor.advance();
    if (Negative)
      Integer = -Integer;
    return boxConstant(Value::integer(std::move(Integer)));
  }
  if (Cursor.at(TokenKind::Float)) {
    llvm::StringRef Spelling = Cursor.spelling();
    Cursor.advance();
    llvm::APFloat Floating(llvm::APFloat::IEEEdouble());
    if (Spelling.starts_with("f0x") || Spelling.starts_with("f0X")) {
      llvm::StringRef Digits = Spelling.drop_front(3);
      const llvm::fltSemantics &Semantics = floatSemanticsForKind(FloatType);
      unsigned Width = llvm::APFloat::semanticsSizeInBits(Semantics);
      if (Digits.size() * 4 != Width ||
          !llvm::all_of(Digits, [](char C) { return llvm::isHexDigit(C); }))
        return std::nullopt;
      llvm::APFloat Pattern(Semantics, llvm::APInt(Width, Digits, 16));
      bool LosesInfo = false;
      Pattern.convert(llvm::APFloat::IEEEdouble(),
                      llvm::APFloat::rmNearestTiesToEven, &LosesInfo);
      Floating = Pattern;
    } else {
      double Value = 0.0;
      if (Spelling.getAsDouble(Value))
        return std::nullopt;
      Floating = llvm::APFloat(Value);
    }
    if (Negative)
      Floating.changeSign();
    return boxConstant(Value::floating(std::move(Floating)));
  }
  if (Cursor.at(TokenKind::String) || Cursor.at(TokenKind::CString)) {
    llvm::StringRef Text = Cursor.spelling();
    if (Text.size() >= 2 && Text.front() == '"' && Text.back() == '"')
      Text = Text.slice(1, Text.size() - 1);
    Cursor.advance();
    return boxConstant(Value::text(ValueKind::String, Text.str()));
  }
  if (Cursor.atKeyword("true")) {
    Cursor.advance();
    return boxConstant(Value::integer(llvm::APInt(1, 1)));
  }
  if (Cursor.atKeyword("false")) {
    Cursor.advance();
    return boxConstant(Value::integer(llvm::APInt(1, 0)));
  }
  if (Cursor.atKeyword("null")) {
    Cursor.advance();
    Value NullValue;
    NullValue.Kind = ValueKind::Null;
    return boxConstant(std::move(NullValue));
  }
  if (Cursor.atKeyword("zeroinitializer") || Cursor.atKeyword("undef") ||
      Cursor.atKeyword("poison")) {
    Cursor.advance();
    return boxConstant(Value::integer(llvm::APInt(64, 0)));
  }
  if (Cursor.atKeyword("type")) {
    Cursor.advance();
    TokenIndex Begin = Cursor.getIndex();
    skipType(Cursor);
    TokenIndex End = Cursor.previousIndex();
    if (Begin.getRawEncoding() > End.getRawEncoding())
      return std::nullopt;
    llvm::SmallString<64> Text;
    tokenText(Cursor.getTokens(), Begin, End, Text);
    return emitType(Text, Begin);
  }
  if (Cursor.atKeyword("symbol")) {
    Cursor.advance();
    if (Cursor.at(TokenKind::GlobalName) || Cursor.at(TokenKind::LocalName)) {
      llvm::StringRef Text = stripSigil(Cursor.spelling());
      Cursor.advance();
      return boxConstant(Value::text(ValueKind::Symbol, Text.str()));
    }
    if (Cursor.at(TokenKind::String) || Cursor.at(TokenKind::CString)) {
      llvm::StringRef Text = Cursor.spelling();
      if (Text.size() >= 2 && Text.front() == '"' && Text.back() == '"')
        Text = Text.slice(1, Text.size() - 1);
      Cursor.advance();
      return boxConstant(Value::text(ValueKind::Symbol, Text.str()));
    }
    return std::nullopt;
  }
  if (Cursor.at(TokenKind::GlobalName)) {
    llvm::StringRef Name = stripSigil(Cursor.spelling());
    TokenIndex Location = Cursor.getIndex();
    Cursor.advance();
    if (Cursor.at(TokenKind::LParen)) {
      Cursor.advance();
      llvm::SmallVector<builder::Handle, 4> Arguments;
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RParen)) {
        auto Argument = operand(Cursor);
        if (!Argument)
          return std::nullopt;
        Arguments.push_back(*Argument);
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      if (!Cursor.consume(TokenKind::RParen))
        return std::nullopt;
      return emitRuntimeCall(Name, Arguments, Location);
    }
    return boxConstant(Value::text(ValueKind::Symbol, Name.str()));
  }
  if (Cursor.at(TokenKind::Less)) {
    uint64_t Count = 0;
    bool IsFloat = false;
    unsigned Bits = 64;
    if (parseVectorType(Cursor, Count, IsFloat, Bits)) {
      if (Cursor.consumeKeyword("zeroinitializer"))
        return zeroVector(Count, IsFloat, Bits);
      if (Cursor.at(TokenKind::LocalName) || Cursor.at(TokenKind::MetaName))
        return operand(Cursor);
    }
    if (Cursor.consume(TokenKind::Less)) {
      llvm::SmallVector<builder::Handle, 4> Elements;
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::Greater)) {
        auto Element = operand(Cursor);
        if (!Element)
          return std::nullopt;
        Elements.push_back(*Element);
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      if (!Cursor.consume(TokenKind::Greater))
        return std::nullopt;
      return emitList(Elements);
    }
    return std::nullopt;
  }
  if (Cursor.at(TokenKind::LBracket)) {
    Cursor.advance();
    llvm::SmallVector<builder::Handle, 4> Elements;
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
      auto Element = operand(Cursor);
      if (!Element)
        return std::nullopt;
      Elements.push_back(*Element);
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    if (!Cursor.consume(TokenKind::RBracket))
      return std::nullopt;
    return emitList(Elements);
  }
  if (Cursor.at(TokenKind::LBrace)) {
    Cursor.advance();
    llvm::SmallVector<builder::Handle, 4> Elements;
    while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBrace)) {
      auto Element = operand(Cursor);
      if (!Element)
        return std::nullopt;
      Elements.push_back(*Element);
      if (!Cursor.consume(TokenKind::Comma))
        break;
    }
    if (!Cursor.consume(TokenKind::RBrace))
      return std::nullopt;
    return emitList(Elements);
  }
  if (Cursor.at(TokenKind::Identifier)) {
    llvm::StringRef Name = Cursor.spelling();
    bool Predicate = Name == "cfg" || Name == "llvm_version" ||
                     Name == "target_arch" || Name == "target_os" ||
                     Name == "target_env" || Name == "target_pointer_width" ||
                     Name == "target_feature" || Name == "feature";
    if (Predicate) {
      TokenIndex Begin = Cursor.getIndex();
      unsigned Depth = 0;
      while (!Cursor.atEnd()) {
        TokenKind Kind = Cursor.peek().Kind;
        if (Kind == TokenKind::LParen)
          ++Depth;
        else if (Kind == TokenKind::RParen) {
          if (Depth == 0)
            break;
          --Depth;
        } else if (Depth == 0 &&
                   (Kind == TokenKind::Comma || Kind == TokenKind::RBrace)) {
          break;
        }
        Cursor.advance();
      }
      TokenIndex End = Cursor.previousIndex();
      llvm::SmallString<64> Text;
      tokenText(Cursor.getTokens(), Begin, End, Text);
      auto Result = RuntimeRef.evaluatePredicate(Text, Begin);
      if (!Result)
        return std::nullopt;
      return boxConstant(*Result);
    }
    TokenIndex TypeBegin = Cursor.getIndex();
    unsigned LiteralBits = 0;
    unsigned LiteralFloat = static_cast<unsigned>(FloatKind::Double);
    (void)integerTypeBits(Name, LiteralBits);
    (void)floatKindForName(Name, LiteralFloat);
    skipType(Cursor);
    TokenKind Next = Cursor.peek().Kind;
    bool BareType = Next == TokenKind::Comma || Next == TokenKind::RParen ||
                    Next == TokenKind::RBracket || Next == TokenKind::RBrace ||
                    Cursor.atEnd();
    if (BareType) {
      llvm::SmallString<64> Text;
      tokenText(Cursor.getTokens(), TypeBegin, Cursor.previousIndex(), Text);
      return emitType(Text, TypeBegin);
    }
    return operand(Cursor, LiteralBits, LiteralFloat);
  }
  return std::nullopt;
}

builder::Handle Compiler::evaluateQuote(TokenCursor &Cursor,
                                        TokenIndex Location,
                                        builder::Handle &ImplicitQuote,
                                        bool &HasImplicitQuote,
                                        bool Accumulate) {
  (void)Location;
  Cursor.consumeKeyword("quote");
  if (!Cursor.consume(TokenKind::LBrace))
    return builder::InvalidHandle;
  uint32_t Open = Cursor.getIndex().getRawEncoding() - 1;
  unsigned Depth = 1;
  uint32_t Close = Open;
  const TokenizedBuffer &Tokens = Cursor.getTokens();
  for (uint32_t I = Open + 1; I < Tokens.size(); ++I) {
    TokenKind Kind = Tokens.getToken(TokenIndex(I)).Kind;
    if (Kind == TokenKind::LBrace)
      ++Depth;
    else if (Kind == TokenKind::RBrace) {
      if (--Depth == 0) {
        Close = I;
        break;
      }
    }
  }
  if (Close == Open)
    return builder::InvalidHandle;
  uint64_t TemplateId = 0;
  if (CurrentDefinition)
    TemplateId = CurrentDefinition->QuoteTemplates.lookup(Open);
  builder::Handle TemplateIdValue = Builder.constantInteger(I64, TemplateId);
  builder::Handle Begin = declareHost("pllvm.meta.quote_begin", I64, {I64});
  builder::Handle Quote = Builder.call(Current, Begin, {TemplateIdValue});
  for (uint32_t I = Open + 1; I < Close; ++I) {
    TokenIndex Token(I);
    if (Tokens.getToken(Token).Kind == TokenKind::Identifier &&
        Tokens.getSpelling(Token) == "quote" && I + 1 < Close &&
        Tokens.getToken(TokenIndex(I + 1)).Kind == TokenKind::LBrace) {
      CompileError = "quotes do not nest";
      return builder::InvalidHandle;
    }
    if (Tokens.getToken(Token).Kind == TokenKind::MetaName) {
      llvm::StringRef Name = stripSigil(Tokens.getSpelling(Token));
      auto Found = Values.find(Name);
      if (Found == Values.end()) {
        CompileError = ("unknown macro parameter '$" + Name + "'").str();
        return builder::InvalidHandle;
      }
      builder::Handle Line =
          Builder.constantInteger(I64, Tokens.getLine(Token));
      builder::Handle Splice =
          emitHostCall("pllvm.meta.quote_splice", I64, {I64, I64, I64},
                       {Quote, Found->second, Line});
      (void)Splice;
      continue;
    }
    llvm::StringRef Spelling = Tokens.getSpelling(Token);
    builder::Handle Text = makeString(Spelling);
    builder::Handle Kind = Builder.constantInteger(
        I64, static_cast<uint64_t>(Tokens.getToken(Token).Kind));
    builder::Handle Length = Builder.constantInteger(I64, Spelling.size());
    builder::Handle Line = Builder.constantInteger(I64, Tokens.getLine(Token));
    builder::Handle Append =
        emitHostCall("pllvm.meta.quote_append", I64, {I64, I64, Ptr, I64, I64},
                     {Quote, Kind, Text, Length, Line});
    (void)Append;
  }
  builder::Handle Finish = declareHost("pllvm.meta.quote_finish", I64, {I64});
  builder::Handle Result = Builder.call(Current, Finish, {Quote});
  if (Accumulate) {
    if (HasImplicitQuote) {
      builder::Handle Merge =
          declareHost("pllvm.meta.quote_merge_values", I64, {I64, I64});
      ImplicitQuote = Builder.call(Current, Merge, {ImplicitQuote, Result});
    } else {
      ImplicitQuote = Result;
      HasImplicitQuote = true;
    }
  }
  while (!Cursor.atEnd() && Cursor.getIndex().getRawEncoding() <= Close)
    Cursor.advance();
  return Result;
}

llvm::Expected<bool> Compiler::compileBody(const FunctionDefinition &Definition,
                                           builder::Handle Function,
                                           builder::Handle Entry,
                                           llvm::ArrayRef<Value> Arguments,
                                           unsigned &ParameterCount) {
  (void)Function;
  CurrentDefinition = &Definition;
  llvm::ArrayRef<Parameter> ParameterList = Definition.Parameters;
  llvm::SmallVector<Parameter, 0> ParsedParameters;
  if (ParameterList.empty()) {
    auto Parsed = parseParameters(*Definition.Tokens, Definition.ParamsBegin,
                                  Definition.ParamsEnd, false);
    if (!Parsed)
      return Parsed.takeError();
    ParsedParameters = std::move(*Parsed);
    ParameterList = ParsedParameters;
  }
  ParameterCount = ParameterList.size();
  if (ParameterList.size() != Arguments.size())
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "meta argument count mismatch");
  builder::Handle ArgsPointer = Builder.parameter(Entry, Ptr, "args");
  for (size_t I = 0; I != ParameterList.size(); ++I) {
    builder::Handle Index = Builder.constantInteger(I64, I);
    builder::Handle Slot = Builder.gep(Entry, I64, ArgsPointer, {Index});
    builder::Handle Value = Builder.load(Entry, I64, Slot);
    if (Value == builder::InvalidHandle)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "cannot load meta argument");
    Values[ParameterList[I].Name] = Value;
  }

  Blocks["entry"] = Entry;
  {
    TokenCursor Scan(*Definition.Tokens,
                     TokenIndex(Definition.BodyOpen.getRawEncoding() + 1),
                     Definition.BodyClose);
    while (!Scan.atEnd()) {
      // Labels inside a quote belong to the fragment, not to the meta
      // function. Skip the quoted region so its blocks are not created here.
      if (Scan.at(TokenKind::Identifier) && Scan.spelling() == "quote" &&
          Scan.peek(1).Kind == TokenKind::LBrace) {
        Scan.advance(2);
        unsigned Depth = 1;
        while (!Scan.atEnd() && Depth != 0) {
          if (Scan.at(TokenKind::LBrace))
            ++Depth;
          else if (Scan.at(TokenKind::RBrace))
            --Depth;
          Scan.advance();
        }
        continue;
      }
      if (Scan.at(TokenKind::Identifier) &&
          Scan.peek(1).Kind == TokenKind::Colon) {
        llvm::StringRef Label = Scan.spelling();
        Scan.advance(2);
        auto Inserted = Blocks.try_emplace(Label);
        if (Inserted.second) {
          builder::Handle Block = Builder.block(Function, Label);
          if (Block == builder::InvalidHandle)
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "cannot create meta block");
          Inserted.first->second = Block;
        }
        continue;
      }
      Scan.advance();
    }
  }

  Current = Entry;
  bool CurrentTerminated = false;
  builder::Handle ImplicitQuote = builder::InvalidHandle;
  bool HasImplicitQuote = false;
  bool SawReturn = false;
  TokenCursor Body(*Definition.Tokens,
                   TokenIndex(Definition.BodyOpen.getRawEncoding() + 1),
                   Definition.BodyClose);
  while (!Body.atEnd()) {
    if (Body.at(TokenKind::Identifier) &&
        Body.peek(1).Kind == TokenKind::Colon) {
      llvm::StringRef Label = Body.spelling();
      auto Found = Blocks.find(Label);
      if (Found == Blocks.end())
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "unknown meta block");
      if (Found->second != Current) {
        if (!CurrentTerminated) {
          if (Definition.AccumulateQuoteStatements && HasImplicitQuote) {
            Builder.ret(Current, ImplicitQuote);
          } else {
            return llvm::createStringError(
                llvm::inconvertibleErrorCode(),
                "meta block fell off the end without a terminator");
          }
        }
        Current = Found->second;
        CurrentTerminated = false;
        ImplicitQuote = builder::InvalidHandle;
        HasImplicitQuote = false;
      }
      Body.advance(2);
      continue;
    }
    if (Body.atKeyword("const") || Body.atKeyword("static_assert")) {
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      while (!Body.atEnd() && Body.getTokens().getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.atKeyword("quote")) {
      TokenIndex Location = Body.getIndex();
      if (evaluateQuote(Body, Location, ImplicitQuote, HasImplicitQuote,
                        true) == builder::InvalidHandle)
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       CompileError.empty()
                                           ? "cannot evaluate quote"
                                           : CompileError.c_str());
      continue;
    }
    if (Body.atKeyword("ret")) {
      TokenIndex Location = Body.getIndex();
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      Body.advance();
      if (Body.atKeyword("void")) {
        Body.advance();
        // The JIT wrapper always returns i64; use a zero handle for a void
        // meta result.
        builder::Handle Zero = Builder.constantInteger(I64, 0);
        Builder.ret(Current, Zero);
      } else {
        unsigned ValueBits = 0;
        unsigned ValueFloat = static_cast<unsigned>(FloatKind::Double);
        // `ret type <spelling>` returns the type as a meta value. Parsing it
        // through the scalar-type path would consume the `type` keyword and
        // leave an aggregate spelling to be read as a value list. A `%value`
        // after `type` is a meta handle, not a type spelling.
        bool TypeKeyword = Body.atKeyword("type");
        bool TypeValue =
            TypeKeyword && (Body.peek(1).Kind == TokenKind::MetaName ||
                            Body.peek(1).Kind == TokenKind::LocalName);
        if (TypeValue)
          Body.advance();
        else if (!TypeKeyword)
          readScalarType(Body, ValueBits, ValueFloat);
        if (Body.atKeyword("quote")) {
          builder::Handle Quote = evaluateQuote(Body, Location, ImplicitQuote,
                                                HasImplicitQuote, false);
          if (Quote == builder::InvalidHandle)
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           CompileError.empty()
                                               ? "cannot evaluate quote"
                                               : CompileError.c_str());
          Builder.ret(Current, Quote);
        } else {
          auto Value = operand(Body, ValueBits, ValueFloat);
          if (!Value || Builder.ret(Current, *Value) != builder::InvalidHandle)
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "cannot emit return");
        }
      }
      SawReturn = true;
      CurrentTerminated = true;
      (void)Location;
      while (!Body.atEnd() && Body.getTokens().getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.atKeyword("unreachable")) {
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      Body.advance();
      Builder.unreachable(Current);
      CurrentTerminated = true;
      while (!Body.atEnd() && Body.getTokens().getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.atKeyword("store")) {
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      Body.advance();
      unsigned ValueBits = 0;
      unsigned ValueFloat = static_cast<unsigned>(FloatKind::Double);
      readScalarType(Body, ValueBits, ValueFloat);
      auto Value = operand(Body, ValueBits, ValueFloat);
      if (!Value || !Body.consume(TokenKind::Comma))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed store");
      if (Body.at(TokenKind::Identifier))
        skipType(Body);
      auto Pointer = operand(Body);
      if (!Pointer ||
          Builder.store(Current, *Value, *Pointer) != builder::InvalidHandle)
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "cannot emit store");
      while (!Body.atEnd() && Body.getTokens().getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.atKeyword("br")) {
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      Body.advance();
      if (Body.consumeKeyword("label")) {
        if (!Body.at(TokenKind::LocalName))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "expected branch target");
        llvm::StringRef Target = stripSigil(Body.spelling());
        Body.advance();
        auto Found = Blocks.find(Target);
        if (Found == Blocks.end() ||
            Builder.br(Current, Found->second) != builder::InvalidHandle)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "cannot emit branch");
        CurrentTerminated = true;
      } else {
        unsigned ConditionBits = 0;
        unsigned ConditionFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, ConditionBits, ConditionFloat);
        auto Condition = operand(Body, ConditionBits, ConditionFloat);
        if (!Condition || !Body.consume(TokenKind::Comma) ||
            !Body.consumeKeyword("label") || !Body.at(TokenKind::LocalName))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed conditional branch");
        llvm::StringRef YesName = stripSigil(Body.spelling());
        Body.advance();
        if (!Body.consume(TokenKind::Comma) || !Body.consumeKeyword("label") ||
            !Body.at(TokenKind::LocalName))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed conditional branch");
        llvm::StringRef NoName = stripSigil(Body.spelling());
        Body.advance();
        auto Yes = Blocks.find(YesName);
        auto No = Blocks.find(NoName);
        if (Yes == Blocks.end() || No == Blocks.end())
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "unknown branch target");
        builder::Handle Truthy = emitTruthy(*Condition);
        if (Truthy == builder::InvalidHandle ||
            Builder.condBr(Current, Truthy, Yes->second, No->second) !=
                builder::InvalidHandle)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "cannot emit conditional branch");
        CurrentTerminated = true;
      }
      while (!Body.atEnd() && Body.getTokens().getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.at(TokenKind::LocalName) || Body.at(TokenKind::MetaName)) {
      if (Body.peek(1).Kind != TokenKind::Equal) {
        Body.advance();
        continue;
      }
      llvm::StringRef Result = stripSigil(Body.spelling());
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      Body.advance(2);
      if (Body.atKeyword("quote")) {
        TokenIndex Location = Body.getIndex();
        builder::Handle Quote = evaluateQuote(Body, Location, ImplicitQuote,
                                              HasImplicitQuote, false);
        if (Quote == builder::InvalidHandle)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         CompileError.empty()
                                             ? "cannot evaluate quote"
                                             : CompileError.c_str());
        Values[Result] = Quote;
        while (!Body.atEnd() &&
               Body.getTokens().getLine(Body.getIndex()) == Line)
          Body.advance();
        continue;
      }
      llvm::StringRef Opcode = Body.spelling();
      Body.advance();
      builder::Handle Value = builder::InvalidHandle;
      if (Opcode == "alloca") {
        if (Body.at(TokenKind::Identifier))
          skipType(Body);
        Value = Builder.createAlloca(Current, I64);
        if (Value != builder::InvalidHandle)
          RawPointers.insert(Value);
      } else if (Opcode == "load") {
        if (Body.at(TokenKind::Identifier))
          skipType(Body);
        Body.consume(TokenKind::Comma);
        auto Pointer = operand(Body);
        if (!Pointer)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed load");
        Value = Builder.load(Current, I64, *Pointer);
      } else if (Opcode == "icmp") {
        llvm::StringRef Predicate = Body.spelling();
        Body.advance();
        unsigned OperandBits = 0;
        unsigned OperandFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, OperandBits, OperandFloat);
        auto Lhs = operand(Body, OperandBits, OperandFloat);
        if (!Lhs || !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed icmp");
        auto Rhs = operand(Body, OperandBits, OperandFloat);
        if (!Rhs)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed icmp");
        unsigned Pred = 0;
        if (Predicate == "eq")
          Pred = llvm::CmpInst::ICMP_EQ;
        else if (Predicate == "ne")
          Pred = llvm::CmpInst::ICMP_NE;
        else if (Predicate == "slt")
          Pred = llvm::CmpInst::ICMP_SLT;
        else if (Predicate == "sle")
          Pred = llvm::CmpInst::ICMP_SLE;
        else if (Predicate == "sgt")
          Pred = llvm::CmpInst::ICMP_SGT;
        else if (Predicate == "sge")
          Pred = llvm::CmpInst::ICMP_SGE;
        else if (Predicate == "ult")
          Pred = llvm::CmpInst::ICMP_ULT;
        else if (Predicate == "ule")
          Pred = llvm::CmpInst::ICMP_ULE;
        else if (Predicate == "ugt")
          Pred = llvm::CmpInst::ICMP_UGT;
        else if (Predicate == "uge")
          Pred = llvm::CmpInst::ICMP_UGE;
        else
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "unknown icmp predicate");
        Value = emitICmp(Pred, *Lhs, *Rhs);
      } else if (Opcode == "fcmp") {
        llvm::StringRef Predicate = Body.spelling();
        Body.advance();
        unsigned OperandBits = 0;
        unsigned OperandFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, OperandBits, OperandFloat);
        auto Lhs = operand(Body, OperandBits, OperandFloat);
        if (!Lhs || !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed fcmp");
        auto Rhs = operand(Body, OperandBits, OperandFloat);
        if (!Rhs)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed fcmp");
        unsigned Pred = 0;
        if (Predicate == "oeq")
          Pred = llvm::CmpInst::FCMP_OEQ;
        else if (Predicate == "one")
          Pred = llvm::CmpInst::FCMP_ONE;
        else if (Predicate == "olt")
          Pred = llvm::CmpInst::FCMP_OLT;
        else if (Predicate == "ole")
          Pred = llvm::CmpInst::FCMP_OLE;
        else if (Predicate == "ogt")
          Pred = llvm::CmpInst::FCMP_OGT;
        else if (Predicate == "oge")
          Pred = llvm::CmpInst::FCMP_OGE;
        else if (Predicate == "ueq")
          Pred = llvm::CmpInst::FCMP_UEQ;
        else if (Predicate == "une")
          Pred = llvm::CmpInst::FCMP_UNE;
        else if (Predicate == "ult")
          Pred = llvm::CmpInst::FCMP_ULT;
        else if (Predicate == "ule")
          Pred = llvm::CmpInst::FCMP_ULE;
        else if (Predicate == "ugt")
          Pred = llvm::CmpInst::FCMP_UGT;
        else if (Predicate == "uge")
          Pred = llvm::CmpInst::FCMP_UGE;
        else
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "unknown fcmp predicate");
        Value = emitFCmp(Pred, *Lhs, *Rhs);
      } else if (Opcode == "select") {
        auto Condition = operand(Body);
        if (!Condition || !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed select");
        auto Yes = operand(Body);
        if (!Yes || !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed select");
        auto No = operand(Body);
        if (!No)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed select");
        Value = emitSelect(*Condition, *Yes, *No);
      } else if (Opcode == "insertelement") {
        uint64_t Count = 0;
        bool IsFloat = false;
        unsigned Bits = 64;
        if (!parseVectorType(Body, Count, IsFloat, Bits))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed insertelement type");
        builder::Handle Aggregate = builder::InvalidHandle;
        if (Body.atKeyword("zeroinitializer")) {
          Body.advance();
          Aggregate = zeroVector(Count, IsFloat, Bits);
        } else {
          auto Found = operand(Body);
          if (!Found)
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "malformed insertelement");
          Aggregate = *Found;
        }
        if (!Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed insertelement");
        auto Element = operand(Body);
        if (!Element || !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed insertelement");
        if (Body.at(TokenKind::Identifier))
          skipType(Body);
        if (!Body.at(TokenKind::Integer))
          return llvm::createStringError(
              llvm::inconvertibleErrorCode(),
              "insertelement needs a constant index");
        uint64_t Index = 0;
        Body.spelling().getAsInteger(10, Index);
        Body.advance();
        Value = emitInsert(Aggregate, *Element, static_cast<unsigned>(Index));
      } else if (Opcode == "extractelement") {
        uint64_t Count = 0;
        bool IsFloat = false;
        unsigned Bits = 64;
        if (!parseVectorType(Body, Count, IsFloat, Bits))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed extractelement type");
        auto Aggregate = operand(Body);
        if (!Aggregate || !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed extractelement");
        if (Body.at(TokenKind::Identifier))
          skipType(Body);
        if (!Body.at(TokenKind::Integer))
          return llvm::createStringError(
              llvm::inconvertibleErrorCode(),
              "extractelement needs a constant index");
        uint64_t Index = 0;
        Body.spelling().getAsInteger(10, Index);
        Body.advance();
        Value = emitExtract(*Aggregate, static_cast<unsigned>(Index));
      } else if (Opcode == "shufflevector") {
        uint64_t Count = 0;
        bool IsFloat = false;
        unsigned Bits = 64;
        if (!parseVectorType(Body, Count, IsFloat, Bits))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed shufflevector type");
        auto First = operand(Body);
        if (!First || !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed shufflevector");
        if (!parseVectorType(Body, Count, IsFloat, Bits))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed shufflevector type");
        auto Second = operand(Body);
        if (!Second || !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed shufflevector");
        if (!parseVectorType(Body, Count, IsFloat, Bits))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed shufflevector mask");
        auto Mask = operand(Body);
        if (!Mask)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed shufflevector mask");
        Value = emitShuffle(*First, *Second, *Mask);
      } else if (Opcode == "extractvalue") {
        if (Body.at(TokenKind::Identifier))
          skipType(Body);
        auto Aggregate = operand(Body);
        if (!Aggregate || !Body.consume(TokenKind::Comma) ||
            !Body.at(TokenKind::Integer))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed extractvalue");
        uint64_t Index = 0;
        Body.spelling().getAsInteger(10, Index);
        Body.advance();
        Value = emitExtract(*Aggregate, static_cast<unsigned>(Index));
      } else if (Opcode == "insertvalue") {
        if (Body.at(TokenKind::Identifier))
          skipType(Body);
        auto Aggregate = operand(Body);
        if (!Aggregate || !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed insertvalue");
        if (Body.at(TokenKind::Identifier))
          skipType(Body);
        auto Element = operand(Body);
        if (!Element || !Body.consume(TokenKind::Comma) ||
            !Body.at(TokenKind::Integer))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed insertvalue");
        uint64_t Index = 0;
        Body.spelling().getAsInteger(10, Index);
        Body.advance();
        Value = emitInsert(*Aggregate, *Element, static_cast<unsigned>(Index));
      } else if (Opcode == "call") {
        if (Body.at(TokenKind::Identifier))
          skipType(Body);
        if (!Body.at(TokenKind::GlobalName))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "expected meta callee");
        llvm::StringRef Callee = stripSigil(Body.spelling());
        TokenIndex Location = Body.getIndex();
        Body.advance();
        if (!Body.consume(TokenKind::LParen))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "expected call arguments");
        llvm::SmallVector<builder::Handle, 4> Arguments;
        while (!Body.atEnd() && !Body.at(TokenKind::RParen)) {
          auto Argument = operand(Body);
          if (!Argument)
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "malformed call argument");
          Arguments.push_back(*Argument);
          if (!Body.consume(TokenKind::Comma))
            break;
        }
        if (!Body.consume(TokenKind::RParen))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed call");
        Value = emitRuntimeCall(Callee, Arguments, Location);
      } else if (Opcode == "phi") {
        unsigned PhiBits = 0;
        unsigned PhiFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, PhiBits, PhiFloat);
        llvm::SmallVector<builder::Handle, 4> Incoming;
        llvm::SmallVector<builder::Handle, 4> IncomingBlocks;
        llvm::SmallVector<std::pair<unsigned, llvm::StringRef>, 4> Deferred;
        while (Body.consume(TokenKind::LBracket)) {
          builder::Handle IncomingValue = builder::InvalidHandle;
          llvm::StringRef DeferredName;
          if (Body.at(TokenKind::LocalName) || Body.at(TokenKind::MetaName)) {
            llvm::StringRef Name = stripSigil(Body.spelling());
            auto Found = Values.find(Name);
            Body.advance();
            if (Found != Values.end()) {
              IncomingValue = Found->second;
            } else {
              DeferredName = Name;
              IncomingValue = Builder.constantInteger(I64, 0);
            }
          } else {
            auto Operand = operand(Body, PhiBits, PhiFloat);
            if (!Operand)
              return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                             "malformed phi");
            IncomingValue = *Operand;
          }
          if (!Body.consume(TokenKind::Comma) || !Body.at(TokenKind::LocalName))
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "malformed phi");
          llvm::StringRef Label = stripSigil(Body.spelling());
          Body.advance();
          if (!Body.consume(TokenKind::RBracket))
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "malformed phi");
          auto Block = Blocks.find(Label);
          if (Block == Blocks.end())
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "unknown phi block");
          Incoming.push_back(IncomingValue);
          IncomingBlocks.push_back(Block->second);
          if (!DeferredName.empty())
            Deferred.push_back({Incoming.size() - 1, DeferredName});
          if (!Body.consume(TokenKind::Comma))
            break;
        }
        builder::Handle Phi =
            Builder.phi(Current, I64, Incoming, IncomingBlocks);
        if (Phi == builder::InvalidHandle)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "cannot create phi");
        for (auto &Entry : Deferred)
          DeferredPhiIncomings.push_back({Phi, Entry.first, Entry.second});
        Value = Phi;
      } else if (Opcode == "getelementptr") {
        while (Body.at(TokenKind::Identifier) &&
               (Body.spelling() == "inbounds" || Body.spelling() == "nusw" ||
                Body.spelling() == "nuw" || Body.spelling() == "nsw"))
          Body.advance();
        MetaType SourceType;
        if (!parseMetaType(Body, SourceType))
          return llvm::createStringError(
              llvm::inconvertibleErrorCode(),
              "expected a getelementptr source type");
        auto SourceSize = Layout.typeSize(SourceType);
        if (!SourceSize)
          return llvm::createStringError(
              llvm::inconvertibleErrorCode(),
              "cannot compute getelementptr offset for this type");
        if (!Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed getelementptr");
        auto Base = operand(Body);
        if (!Base)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed getelementptr base");
        if (RawPointers.contains(*Base))
          return llvm::createStringError(
              llvm::inconvertibleErrorCode(),
              "getelementptr over an alloca pointer is not supported by the "
              "meta JIT");
        llvm::SmallVector<builder::Handle, 4> Indices;
        llvm::SmallVector<uint64_t, 4> Scales;
        uint64_t ConstantOffset = 0;
        bool FirstIndex = true;
        const MetaType *Current = &SourceType;
        while (Body.consume(TokenKind::Comma)) {
          unsigned IndexBits = 0;
          unsigned IndexFloat = static_cast<unsigned>(FloatKind::Double);
          readScalarType(Body, IndexBits, IndexFloat);
          if (FirstIndex) {
            auto Index = operand(Body, IndexBits, IndexFloat);
            if (!Index)
              return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                             "malformed getelementptr index");
            Indices.push_back(*Index);
            Scales.push_back(*SourceSize);
            FirstIndex = false;
            continue;
          }
          if (!Current->Complete)
            return llvm::createStringError(
                llvm::inconvertibleErrorCode(),
                "cannot compute getelementptr offset for this type");
          if ((Current->IsArray || Current->IsVector) &&
              Current->Elements.size() == 1) {
            auto ElementSize = Layout.typeSize(Current->Elements[0]);
            if (!ElementSize)
              return llvm::createStringError(
                  llvm::inconvertibleErrorCode(),
                  "cannot compute getelementptr offset for this type");
            auto Index = operand(Body, IndexBits, IndexFloat);
            if (!Index)
              return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                             "malformed getelementptr index");
            Indices.push_back(*Index);
            Scales.push_back(*ElementSize);
            Current = &Current->Elements[0];
            continue;
          }
          uint64_t IndexValue = 0;
          if (!readConstantIndex(Body, IndexValue))
            return llvm::createStringError(
                llvm::inconvertibleErrorCode(),
                "getelementptr structure index must be a constant integer");
          if (IndexValue >= Current->Elements.size()) {
            if (Current->Elements.empty() && IndexValue == 0)
              continue;
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                           "getelementptr index out of range");
          }
          auto FieldOffset = Layout.structFieldOffset(*Current, IndexValue);
          if (!FieldOffset)
            return llvm::createStringError(
                llvm::inconvertibleErrorCode(),
                "cannot compute getelementptr offset for this type");
          ConstantOffset += *FieldOffset;
          Current = &Current->Elements[IndexValue];
        }
        Value = emitGep(*Base, Indices, Scales, ConstantOffset);
        if (Value == builder::InvalidHandle)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "cannot emit getelementptr");
      } else if (Opcode == "trunc" || Opcode == "zext" || Opcode == "sext" ||
                 Opcode == "fptosi" || Opcode == "fptoui" ||
                 Opcode == "sitofp" || Opcode == "uitofp" ||
                 Opcode == "bitcast" || Opcode == "fptrunc" ||
                 Opcode == "fpext" || Opcode == "ptrtoint" ||
                 Opcode == "ptrtoaddr" || Opcode == "inttoptr" ||
                 Opcode == "addrspacecast") {
        llvm::StringRef SourceType;
        unsigned SourceFloat = static_cast<unsigned>(FloatKind::Double);
        unsigned SourceBits = 0;
        if (Body.at(TokenKind::Identifier)) {
          SourceType = Body.spelling();
          floatKindForName(SourceType, SourceFloat);
          (void)integerTypeBits(SourceType, SourceBits);
          skipType(Body);
        }
        auto Source = operand(Body, SourceBits, SourceFloat);
        if (!Source || !Body.consumeKeyword("to"))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed cast");
        unsigned TargetFloat = static_cast<unsigned>(FloatKind::Double);
        unsigned Bits = 64;
        llvm::StringRef Target = Body.spelling();
        Body.advance();
        bool TargetIsFloat = floatKindForName(Target, TargetFloat);
        if (!TargetIsFloat)
          (void)integerTypeBits(Target, Bits);
        unsigned Kind = static_cast<unsigned>(CastKind::Integer);
        unsigned CastOpcode = llvm::Instruction::BitCast;
        if (Opcode == "trunc") {
          CastOpcode = llvm::Instruction::Trunc;
        } else if (Opcode == "zext") {
          CastOpcode = llvm::Instruction::ZExt;
        } else if (Opcode == "sext") {
          CastOpcode = llvm::Instruction::SExt;
        } else if (Opcode == "fptosi") {
          Kind = static_cast<unsigned>(CastKind::FloatToSignedInteger);
        } else if (Opcode == "fptoui") {
          Kind = static_cast<unsigned>(CastKind::FloatToUnsignedInteger);
        } else if (Opcode == "sitofp") {
          Kind = static_cast<unsigned>(CastKind::SignedIntegerToFloat);
        } else if (Opcode == "uitofp") {
          Kind = static_cast<unsigned>(CastKind::UnsignedIntegerToFloat);
        } else if (Opcode == "fptrunc" || Opcode == "fpext") {
          Kind = static_cast<unsigned>(CastKind::FloatToFloat);
        } else if (Opcode == "bitcast") {
          unsigned Ignored = 0;
          bool SourceIsFloat = floatKindForName(SourceType, Ignored);
          if (SourceIsFloat && !TargetIsFloat)
            Kind = static_cast<unsigned>(CastKind::FloatToIntegerBits);
          else if (!SourceIsFloat && TargetIsFloat)
            Kind = static_cast<unsigned>(CastKind::IntegerToFloatBits);
          else if (SourceIsFloat)
            Kind = static_cast<unsigned>(CastKind::FloatToFloat);
        }
        Value =
            emitCast(CastOpcode, *Source, Kind, Bits, SourceFloat, TargetFloat);
      } else {
        unsigned InstructionOpcode = 0;
        if (Opcode == "add")
          InstructionOpcode = llvm::Instruction::Add;
        else if (Opcode == "sub")
          InstructionOpcode = llvm::Instruction::Sub;
        else if (Opcode == "mul")
          InstructionOpcode = llvm::Instruction::Mul;
        else if (Opcode == "udiv")
          InstructionOpcode = llvm::Instruction::UDiv;
        else if (Opcode == "sdiv")
          InstructionOpcode = llvm::Instruction::SDiv;
        else if (Opcode == "urem")
          InstructionOpcode = llvm::Instruction::URem;
        else if (Opcode == "srem")
          InstructionOpcode = llvm::Instruction::SRem;
        else if (Opcode == "and")
          InstructionOpcode = llvm::Instruction::And;
        else if (Opcode == "or")
          InstructionOpcode = llvm::Instruction::Or;
        else if (Opcode == "xor")
          InstructionOpcode = llvm::Instruction::Xor;
        else if (Opcode == "shl")
          InstructionOpcode = llvm::Instruction::Shl;
        else if (Opcode == "lshr")
          InstructionOpcode = llvm::Instruction::LShr;
        else if (Opcode == "ashr")
          InstructionOpcode = llvm::Instruction::AShr;
        else if (Opcode == "fadd")
          InstructionOpcode = llvm::Instruction::FAdd;
        else if (Opcode == "fsub")
          InstructionOpcode = llvm::Instruction::FSub;
        else if (Opcode == "fmul")
          InstructionOpcode = llvm::Instruction::FMul;
        else if (Opcode == "fdiv")
          InstructionOpcode = llvm::Instruction::FDiv;
        else if (Opcode == "frem")
          InstructionOpcode = llvm::Instruction::FRem;
        else
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "unsupported meta opcode '" + Opcode +
                                             "'");
        unsigned OperandBits = 0;
        unsigned OperandFloat = static_cast<unsigned>(FloatKind::Double);
        readScalarType(Body, OperandBits, OperandFloat);
        auto Lhs = operand(Body, OperandBits, OperandFloat);
        if (!Lhs || !Body.consume(TokenKind::Comma))
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed binary operation");
        auto Rhs = operand(Body, OperandBits, OperandFloat);
        if (!Rhs)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed binary operation");
        Value = emitBinary(InstructionOpcode, *Lhs, *Rhs);
      }
      if (Value == builder::InvalidHandle)
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "meta instruction failed");
      Values[Result] = Value;
      while (!Body.atEnd() && Body.getTokens().getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    if (Body.atKeyword("call")) {
      uint32_t Line = Body.getTokens().getLine(Body.getIndex());
      Body.advance();
      if (Body.at(TokenKind::Identifier))
        skipType(Body);
      if (!Body.at(TokenKind::GlobalName))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "expected meta callee");
      llvm::StringRef Callee = stripSigil(Body.spelling());
      TokenIndex Location = Body.getIndex();
      Body.advance();
      if (!Body.consume(TokenKind::LParen))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "expected call arguments");
      llvm::SmallVector<builder::Handle, 4> Arguments;
      while (!Body.atEnd() && !Body.at(TokenKind::RParen)) {
        auto Argument = operand(Body);
        if (!Argument)
          return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                         "malformed call argument");
        Arguments.push_back(*Argument);
        if (!Body.consume(TokenKind::Comma))
          break;
      }
      if (!Body.consume(TokenKind::RParen))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "malformed call");
      if (emitRuntimeCall(Callee, Arguments, Location) ==
          builder::InvalidHandle)
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "call failed");
      while (!Body.atEnd() && Body.getTokens().getLine(Body.getIndex()) == Line)
        Body.advance();
      continue;
    }
    Body.advance();
  }

  if (!SawReturn && HasImplicitQuote) {
    if (!CurrentTerminated)
      Builder.ret(Current, ImplicitQuote);
    SawReturn = true;
  }
  if (!SawReturn && Definition.ReturnKind == ValueKind::Void) {
    builder::Handle Zero = Builder.constantInteger(I64, 0);
    if (!CurrentTerminated)
      Builder.ret(Current, Zero);
    SawReturn = true;
  }
  return SawReturn;
}

llvm::Expected<Value> Compiler::compile(const FunctionDefinition &Definition,
                                        llvm::ArrayRef<Value> Arguments,
                                        llvm::StringRef FunctionName,
                                        unsigned &ParameterCount) {
  CompileError.clear();
  this->FunctionName = FunctionName;
  I8 = Builder.integerType(8);
  I1 = Builder.integerType(1);
  I64 = Builder.integerType(64);
  Ptr = Builder.pointerType();
  if (I8 == builder::InvalidHandle || I1 == builder::InvalidHandle ||
      I64 == builder::InvalidHandle || Ptr == builder::InvalidHandle)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "cannot create meta JIT types");
  builder::Handle FunctionType = Builder.functionType(I64, {Ptr});
  builder::Handle Function = Builder.function(FunctionType, FunctionName);
  if (Function == builder::InvalidHandle)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "cannot create meta JIT function");
  builder::Handle Entry = Builder.block(Function, "entry");
  if (Entry == builder::InvalidHandle)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "cannot create meta JIT entry");
  auto Compiled =
      compileBody(Definition, Function, Entry, Arguments, ParameterCount);
  if (!Compiled)
    return Compiled.takeError();
  if (!*Compiled)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "meta function has no return");
  for (const DeferredPhiIncoming &Deferred : DeferredPhiIncomings) {
    auto Found = Values.find(Deferred.Name);
    if (Found == Values.end())
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "unresolved phi incoming value '" +
                                         Deferred.Name + "'");
    if (!Builder.setPhiIncoming(Deferred.Phi, Deferred.Index, Found->second))
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "cannot resolve phi incoming value '" +
                                         Deferred.Name + "'");
  }
  std::string Error;
  if (!Builder.verify(Error))
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "meta JIT verification: " + Error);
  return llvm::Expected<Value>(Value{});
}

JITExecutor::JITExecutor(Runtime &Runtime, DiagnosticEngine &Diagnostics)
    : RuntimeRef(Runtime) {
  (void)Diagnostics;
}

llvm::Expected<Value> JITExecutor::execute(const FunctionDefinition &Definition,
                                           llvm::ArrayRef<Value> Arguments) {
  EngineCache Cache;
  return executeWithCache(RuntimeRef, Cache, Definition, Arguments);
}

llvm::Expected<Value> executeWithCache(Runtime &Runtime, EngineCache &Cache,
                                       const FunctionDefinition &Definition,
                                       llvm::ArrayRef<Value> Arguments) {
  if (!Cache.Jit) {
    auto JitOrErr = JIT::create();
    if (!JitOrErr)
      return JitOrErr.takeError();
    Cache.Jit = std::move(*JitOrErr);
  }

  llvm::SmallString<128> Key;
  appendDefinitionKey(Key, Definition);
  auto Cached = Cache.Functions.find(Key);
  uint64_t Address = 0;
  if (Cached != Cache.Functions.end()) {
    // The parameter count is fixed by the definition, so a cached body only
    // accepts the argument count it was compiled with.
    if (Cached->second.ParameterCount != Arguments.size())
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "meta argument count mismatch");
    Address = Cached->second.Address;
  } else {
    llvm::SmallString<32> SymbolName;
    llvm::raw_svector_ostream(SymbolName)
        << "__pllvm_meta_jit_" << Cache.NextFunctionId++;
    builder::Builder Builder(Cache.Jit->getContext(), "pllvm-meta");
    Compiler Compiler(Runtime, Builder);
    unsigned ParameterCount = 0;
    auto Compiled =
        Compiler.compile(Definition, Arguments, SymbolName, ParameterCount);
    if (!Compiled)
      return Compiled.takeError();
    auto Module = Builder.takeModule();
    if (llvm::Error Error = Cache.Jit->addModule(std::move(Module)))
      return Error;
    // Resolve the entry once so warm executions do not repeat the symbol
    // lookup.
    auto AddressOrErr = Cache.Jit->lookup(SymbolName);
    if (!AddressOrErr)
      return AddressOrErr.takeError();
    Address = *AddressOrErr;
    Cache.Functions.try_emplace(Key,
                                CompiledDefinition{Address, ParameterCount});
  }

  llvm::SmallVector<uint64_t, 8> Boxed;
  Boxed.reserve(Arguments.size());
  for (const Value &Argument : Arguments)
    Boxed.push_back(boxValue(Argument));
  pllvmMetaJitResetError();
  auto Result = Cache.Jit->callUInt(
      Address,
      {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Boxed.data()))});
  if (!Result)
    return Result.takeError();
  if (std::string ErrorMessage = takePendingMetaJitError();
      !ErrorMessage.empty())
    return llvm::createStringError(llvm::inconvertibleErrorCode(), "%s",
                                   ErrorMessage.c_str());
  if (Definition.ReturnKind == ValueKind::Void)
    return Value{};
  Value *MetaValue = getValue(*Result);
  if (!MetaValue)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "meta JIT returned an invalid value");
  Value ResultValue = *MetaValue;
  if (Definition.ReturnKind == ValueKind::Integer &&
      ResultValue.Kind == ValueKind::Integer && Definition.ReturnBits != 0)
    ResultValue.Integer =
        ResultValue.Integer.sextOrTrunc(Definition.ReturnBits);
  return ResultValue;
}

} // namespace pllvm::meta
