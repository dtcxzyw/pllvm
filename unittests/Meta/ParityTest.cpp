// SPDX-License-Identifier: Apache-2.0
#include "pllvm/IR/Builder.h"
#include "pllvm/Meta/Interpreter.h"
#include "pllvm/Meta/JIT.h"
#include "pllvm/Parse/Lexer.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"

#include "llvm/ADT/StringMap.h"
#include "llvm/IR/Instruction.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/Error.h"
#include "gtest/gtest.h"

#include <memory>
#include <string>

using namespace pllvm;

namespace {

struct ParityHost : meta::InterpreterHost {
  llvm::StringMap<MetaFunctionDefinition> Functions;

  const MetaFunctionDefinition *
  findMetaFunction(llvm::StringRef Name) const override {
    auto Found = Functions.find(Name);
    return Found == Functions.end() ? nullptr : &Found->second;
  }
  std::optional<llvm::APInt>
  findMetaConstant(llvm::StringRef Name) const override {
    (void)Name;
    return std::nullopt;
  }
  llvm::StringRef dataLayout() const override {
    return "e-p:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128";
  }
};

class ParityTest : public ::testing::Test {
protected:
  MetaFunctionDefinition define(llvm::StringRef Name) {
    MetaFunctionDefinition Definition;
    Definition.Name = Name.str();
    Definition.Tokens = new TokenizedBuffer(
        Lexer::tokenize(SourceManagerRef, File, Diagnostics));
    Owned.push_back(Definition.Tokens);
    const TokenizedBuffer &Buffer = *Definition.Tokens;
    std::string Sigil = "@" + Name.str();
    uint32_t NameIndex = 0;
    for (uint32_t I = 0; I < Buffer.size(); ++I)
      if (Buffer.getToken(TokenIndex(I)).Kind == TokenKind::GlobalName &&
          Buffer.getSpelling(TokenIndex(I)) == Sigil) {
        NameIndex = I;
        break;
      }
    uint32_t ParamsOpen = NameIndex;
    for (uint32_t I = NameIndex; I < Buffer.size(); ++I)
      if (Buffer.getToken(TokenIndex(I)).Kind == TokenKind::LParen) {
        ParamsOpen = I;
        break;
      }
    unsigned Depth = 0;
    uint32_t ParamsClose = ParamsOpen;
    for (uint32_t I = ParamsOpen; I < Buffer.size(); ++I) {
      TokenKind Kind = Buffer.getToken(TokenIndex(I)).Kind;
      if (Kind == TokenKind::LParen)
        ++Depth;
      else if (Kind == TokenKind::RParen) {
        if (--Depth == 0) {
          ParamsClose = I;
          break;
        }
      }
    }
    Definition.ParamsBegin = TokenIndex(ParamsOpen + 1);
    Definition.ParamsEnd = TokenIndex(ParamsClose - 1);
    uint32_t Open = NameIndex;
    for (uint32_t I = NameIndex; I < Buffer.size(); ++I)
      if (Buffer.getToken(TokenIndex(I)).Kind == TokenKind::LBrace) {
        Open = I;
        break;
      }
    Depth = 0;
    uint32_t Close = Open;
    for (uint32_t I = Open; I < Buffer.size(); ++I) {
      TokenKind Kind = Buffer.getToken(TokenIndex(I)).Kind;
      if (Kind == TokenKind::LBrace)
        ++Depth;
      else if (Kind == TokenKind::RBrace) {
        if (--Depth == 0) {
          Close = I;
          break;
        }
      }
    }
    Definition.BodyOpen = TokenIndex(Open);
    Definition.BodyClose = TokenIndex(Close);
    return Definition;
  }

  void setSource(llvm::StringRef Text) {
    Source = Text.str();
    File = SourceManagerRef.addBuffer("parity.pll", Source);
  }

  std::optional<int64_t>
  evaluateInterpreter(llvm::StringRef Name, llvm::ArrayRef<int64_t> Args = {}) {
    Host.Functions[Name] = define(Name);
    llvm::SmallVector<llvm::APInt, 4> Arguments;
    for (int64_t Argument : Args)
      Arguments.push_back(llvm::APInt(64, static_cast<uint64_t>(Argument)));
    meta::Interpreter Interpreter(Host, Diagnostics);
    auto Result = Interpreter.evaluate(Name, Arguments);
    if (!Result) {
      llvm::consumeError(Result.takeError());
      return std::nullopt;
    }
    return static_cast<int64_t>(Result->getZExtValue());
  }

  struct JITState {
    std::unique_ptr<meta::JIT> JIT;
    std::unique_ptr<builder::Builder> Builder;
    bool Valid = false;

    JITState() {
      auto JitOrErr = meta::JIT::create();
      if (!JitOrErr)
        return;
      JIT = std::move(*JitOrErr);
      Builder = std::make_unique<builder::Builder>(JIT->getContext(), "parity");
      Valid = true;
    }
  };

  ParityHost Host;
  std::string Source;
  SourceManager SourceManagerRef;
  DiagnosticEngine Diagnostics{SourceManagerRef};
  FileID File = SourceManagerRef.addBuffer(
      "parity.pll", "meta define void @x() {\nentry:\n  ret void\n}\n");
  llvm::SmallVector<const TokenizedBuffer *, 0> Owned;

  void TearDown() override {
    for (const TokenizedBuffer *Tokens : Owned)
      delete Tokens;
  }
};

TEST_F(ParityTest, IntegerBinaryOperationsMatchJIT) {
  struct Case {
    const char *Name;
    unsigned Opcode;
    int64_t A;
    int64_t B;
    int64_t Expected;
  };
  const Case Cases[] = {
      {"add", llvm::Instruction::Add, 40, 2, 42},
      {"sub", llvm::Instruction::Sub, 40, 2, 38},
      {"mul", llvm::Instruction::Mul, 21, 2, 42},
      {"udiv", llvm::Instruction::UDiv, 84, 2, 42},
      {"sdiv", llvm::Instruction::SDiv, -84, 2, -42},
      {"urem", llvm::Instruction::URem, 85, 2, 1},
      {"srem", llvm::Instruction::SRem, -85, 2, -1},
      {"shl", llvm::Instruction::Shl, 21, 1, 42},
      {"lshr", llvm::Instruction::LShr, 84, 1, 42},
      {"ashr", llvm::Instruction::AShr, -84, 1, -42},
      {"and", llvm::Instruction::And, 0x2a, 0x2a, 0x2a},
      {"or", llvm::Instruction::Or, 0x28, 0x02, 0x2a},
      {"xor", llvm::Instruction::Xor, 0x2b, 0x01, 0x2a},
  };

  JITState Jit;
  ASSERT_TRUE(Jit.Valid);
  builder::Builder &Builder = *Jit.Builder;
  builder::Handle I64 = Builder.integerType(64);
  builder::Handle FnType = Builder.functionType(I64, {I64, I64});
  struct Built {
    std::string Name;
    builder::Handle Function;
    int64_t A;
    int64_t B;
    int64_t Expected;
  };
  llvm::SmallVector<Built, 0> Entries;

  for (const Case &TestCase : Cases) {
    setSource(std::string("meta define i64 @f(i64 %a, i64 %b) {\nentry:\n  "
                          "%r = ") +
              TestCase.Name + " i64 %a, %b\n  ret i64 %r\n}\n");
    auto Interpreted = evaluateInterpreter("f", {TestCase.A, TestCase.B});
    ASSERT_TRUE(Interpreted.has_value()) << TestCase.Name;
    EXPECT_EQ(*Interpreted, TestCase.Expected) << TestCase.Name;

    builder::Handle Function = Builder.function(FnType, TestCase.Name);
    builder::Handle Block = Builder.block(Function, "entry");
    builder::Handle A = Builder.parameter(Block, I64, "a");
    builder::Handle B = Builder.parameter(Block, I64, "b");
    builder::Handle Operands[] = {A, B};
    builder::Handle Result =
        Builder.instruction(TestCase.Opcode, Block, Operands, I64, "r");
    ASSERT_NE(Result, builder::InvalidHandle) << TestCase.Name;
    EXPECT_EQ(Builder.ret(Block, Result), builder::InvalidHandle)
        << TestCase.Name;
    Entries.push_back(
        {TestCase.Name, Function, TestCase.A, TestCase.B, TestCase.Expected});
  }

  std::string Error;
  ASSERT_TRUE(Builder.verify(Error)) << Error;
  ASSERT_FALSE(Jit.JIT->addModule(Builder.takeModule()));
  for (const Built &Entry : Entries) {
    auto Result = Jit.JIT->callInt(Entry.Name, {Entry.A, Entry.B});
    ASSERT_TRUE(static_cast<bool>(Result)) << Entry.Name;
    EXPECT_EQ(*Result, Entry.Expected) << Entry.Name;
  }
}

TEST_F(ParityTest, ControlFlowCallsMemoryAndAggregatesMatchJIT) {
  setSource("meta define i64 @helper(i64 %x) {\nentry:\n  ret i64 %x\n}\n"
            "meta define i64 @control(i64 %x) {\nentry:\n"
            "  %a = call i64 @helper(i64 %x)\n"
            "  %c = icmp eq i64 %a, 7\n"
            "  br i1 %c, label %yes, label %no\n"
            "yes:\n  ret i64 11\nno:\n  ret i64 22\n}\n"
            "meta define i64 @memory(i64 %x) {\nentry:\n"
            "  %p = alloca i64\n  store i64 %x, ptr %p\n"
            "  %v = load i64, ptr %p\n  ret i64 %v\n}\n"
            "meta define i64 @aggregate(i64 %x) {\nentry:\n"
            "  %a = insertvalue { i64, i64 } zeroinitializer, i64 %x, 0\n"
            "  %b = insertvalue { i64, i64 } %a, i64 2, 1\n"
            "  %v = extractvalue { i64, i64 } %b, 1\n  ret i64 %v\n}\n");

  Host.Functions["helper"] = define("helper");
  std::optional<int64_t> ControlYes = evaluateInterpreter("control", {7});
  std::optional<int64_t> ControlNo = evaluateInterpreter("control", {8});
  std::optional<int64_t> Memory = evaluateInterpreter("memory", {42});
  std::optional<int64_t> Aggregate = evaluateInterpreter("aggregate", {40});
  ASSERT_TRUE(ControlYes && ControlNo && Memory && Aggregate);
  EXPECT_EQ(*ControlYes, 11);
  EXPECT_EQ(*ControlNo, 22);
  EXPECT_EQ(*Memory, 42);
  EXPECT_EQ(*Aggregate, 2);

  JITState Jit;
  ASSERT_TRUE(Jit.Valid);
  builder::Builder &Builder = *Jit.Builder;
  builder::Handle I64 = Builder.integerType(64);
  builder::Handle FnType = Builder.functionType(I64, {I64});
  builder::Handle Helper = Builder.function(FnType, "helper");
  builder::Handle HelperBlock = Builder.block(Helper, "entry");
  builder::Handle HelperArg = Builder.parameter(HelperBlock, I64, "x");
  EXPECT_EQ(Builder.ret(HelperBlock, HelperArg), builder::InvalidHandle);

  builder::Handle Control = Builder.function(FnType, "control");
  builder::Handle Entry = Builder.block(Control, "entry");
  builder::Handle Yes = Builder.block(Control, "yes");
  builder::Handle No = Builder.block(Control, "no");
  builder::Handle Argument = Builder.parameter(Entry, I64, "x");
  builder::Handle Called = Builder.call(Entry, Helper, {Argument});
  builder::Handle Seven = Builder.constantInteger(I64, 7);
  builder::Handle Condition =
      Builder.icmp(llvm::CmpInst::ICMP_EQ, Entry, Called, Seven);
  builder::Handle Branches[] = {Condition, Yes, No};
  EXPECT_EQ(Builder.instruction(llvm::Instruction::CondBr, Entry, Branches,
                                builder::InvalidHandle),
            builder::InvalidHandle);
  builder::Handle Eleven = Builder.constantInteger(I64, 11);
  builder::Handle TwentyTwo = Builder.constantInteger(I64, 22);
  EXPECT_EQ(Builder.ret(Yes, Eleven), builder::InvalidHandle);
  EXPECT_EQ(Builder.ret(No, TwentyTwo), builder::InvalidHandle);

  builder::Handle JitMemory = Builder.function(FnType, "memory");
  builder::Handle MemoryBlock = Builder.block(JitMemory, "entry");
  builder::Handle MemoryArg = Builder.parameter(MemoryBlock, I64, "x");
  builder::Handle Slot = Builder.createAlloca(MemoryBlock, I64);
  builder::Handle StoreOperands[] = {MemoryArg, Slot};
  EXPECT_EQ(Builder.instruction(llvm::Instruction::Store, MemoryBlock,
                                StoreOperands, builder::InvalidHandle),
            builder::InvalidHandle);
  builder::Handle Loaded = Builder.load(MemoryBlock, I64, Slot);
  EXPECT_EQ(Builder.ret(MemoryBlock, Loaded), builder::InvalidHandle);

  builder::Handle JitAggregate = Builder.function(FnType, "aggregate");
  builder::Handle AggregateBlock = Builder.block(JitAggregate, "entry");
  builder::Handle AggregateArg = Builder.parameter(AggregateBlock, I64, "x");
  builder::Handle StructType = Builder.structType({I64, I64}, false);
  builder::Handle Zero = Builder.constantZero(StructType);
  builder::Handle First =
      Builder.insertValue(AggregateBlock, Zero, AggregateArg, 0);
  builder::Handle Two = Builder.constantInteger(I64, 2);
  builder::Handle Second = Builder.insertValue(AggregateBlock, First, Two, 1);
  builder::Handle Extracted = Builder.extractValue(AggregateBlock, Second, 1);
  EXPECT_EQ(Builder.ret(AggregateBlock, Extracted), builder::InvalidHandle);

  std::string Error;
  ASSERT_TRUE(Builder.verify(Error)) << Error;
  ASSERT_FALSE(Jit.JIT->addModule(Builder.takeModule()));
  auto JitControlYes = Jit.JIT->callInt("control", {7});
  auto JitControlNo = Jit.JIT->callInt("control", {8});
  auto JitMemoryResult = Jit.JIT->callInt("memory", {42});
  auto JitAggregateResult = Jit.JIT->callInt("aggregate", {40});
  ASSERT_TRUE(static_cast<bool>(JitControlYes));
  ASSERT_TRUE(static_cast<bool>(JitControlNo));
  ASSERT_TRUE(static_cast<bool>(JitMemoryResult));
  ASSERT_TRUE(static_cast<bool>(JitAggregateResult));
  EXPECT_EQ(*JitControlYes, *ControlYes);
  EXPECT_EQ(*JitControlNo, *ControlNo);
  EXPECT_EQ(*JitMemoryResult, *Memory);
  EXPECT_EQ(*JitAggregateResult, *Aggregate);
}

TEST_F(ParityTest, CastsVectorsAndFreezeMatchJIT) {
  setSource("meta define i64 @casts(i64 %x) {\nentry:\n"
            "  %a = trunc i64 %x to i32\n  %b = zext i32 %a to i64\n"
            "  %c = sitofp i64 %b to double\n  %d = fptosi double %c to i64\n"
            "  ret i64 %d\n}\n"
            "meta define i64 @vector(i64 %x) {\nentry:\n"
            "  %v = insertelement <2 x i64> zeroinitializer, i64 %x, i32 0\n"
            "  %w = insertelement <2 x i64> %v, i64 2, i32 1\n"
            "  %a = extractelement <2 x i64> %w, i32 0\n"
            "  %b = extractelement <2 x i64> %w, i32 1\n"
            "  %s = add i64 %a, %b\n  ret i64 %s\n}\n"
            "meta define i64 @freeze_value(i64 %x) {\nentry:\n"
            "  %f = freeze i64 %x\n  ret i64 %f\n}\n");
  auto Casts = evaluateInterpreter("casts", {300});
  auto Vector = evaluateInterpreter("vector", {40});
  auto Frozen = evaluateInterpreter("freeze_value", {42});
  ASSERT_TRUE(Casts && Vector && Frozen);
  EXPECT_EQ(*Casts, 300);
  EXPECT_EQ(*Vector, 42);
  EXPECT_EQ(*Frozen, 42);

  JITState Jit;
  ASSERT_TRUE(Jit.Valid);
  builder::Builder &Builder = *Jit.Builder;
  builder::Handle I32 = Builder.integerType(32);
  builder::Handle I64 = Builder.integerType(64);
  builder::Handle F64 = Builder.floatType(3);
  builder::Handle FnType = Builder.functionType(I64, {I64});

  builder::Handle JitCastsFn = Builder.function(FnType, "casts");
  builder::Handle CastBlock = Builder.block(JitCastsFn, "entry");
  builder::Handle CastArg = Builder.parameter(CastBlock, I64, "x");
  builder::Handle Truncated =
      Builder.cast(llvm::Instruction::Trunc, CastBlock, CastArg, I32);
  builder::Handle Extended =
      Builder.cast(llvm::Instruction::ZExt, CastBlock, Truncated, I64);
  builder::Handle Floating =
      Builder.cast(llvm::Instruction::SIToFP, CastBlock, Extended, F64);
  builder::Handle Integer =
      Builder.cast(llvm::Instruction::FPToSI, CastBlock, Floating, I64);
  EXPECT_EQ(Builder.ret(CastBlock, Integer), builder::InvalidHandle);

  builder::Handle JitVectorFn = Builder.function(FnType, "vector");
  builder::Handle VectorBlock = Builder.block(JitVectorFn, "entry");
  builder::Handle VectorArg = Builder.parameter(VectorBlock, I64, "x");
  builder::Handle VectorType = Builder.vectorType(I64, 2);
  builder::Handle VectorZero = Builder.constantZero(VectorType);
  builder::Handle IndexZero = Builder.constantInteger(I32, 0);
  builder::Handle Inserted =
      Builder.insertElement(VectorBlock, VectorZero, VectorArg, IndexZero);
  builder::Handle Two = Builder.constantInteger(I64, 2);
  builder::Handle IndexOne = Builder.constantInteger(I32, 1);
  builder::Handle InsertedTwo =
      Builder.insertElement(VectorBlock, Inserted, Two, IndexOne);
  builder::Handle First =
      Builder.extractElement(VectorBlock, InsertedTwo, IndexZero);
  builder::Handle Second =
      Builder.extractElement(VectorBlock, InsertedTwo, IndexOne);
  builder::Handle SumOperands[] = {First, Second};
  builder::Handle Sum = Builder.instruction(llvm::Instruction::Add, VectorBlock,
                                            SumOperands, I64);
  EXPECT_EQ(Builder.ret(VectorBlock, Sum), builder::InvalidHandle);

  builder::Handle Freeze = Builder.function(FnType, "freeze_value");
  builder::Handle FreezeBlock = Builder.block(Freeze, "entry");
  builder::Handle FreezeArg = Builder.parameter(FreezeBlock, I64, "x");
  builder::Handle FrozenValue = Builder.freeze(FreezeBlock, FreezeArg);
  EXPECT_EQ(Builder.ret(FreezeBlock, FrozenValue), builder::InvalidHandle);

  std::string Error;
  ASSERT_TRUE(Builder.verify(Error)) << Error;
  ASSERT_FALSE(Jit.JIT->addModule(Builder.takeModule()));
  auto JitCastsResult = Jit.JIT->callInt("casts", {300});
  auto JitVectorResult = Jit.JIT->callInt("vector", {40});
  auto JitFrozen = Jit.JIT->callInt("freeze_value", {42});
  ASSERT_TRUE(static_cast<bool>(JitCastsResult));
  ASSERT_TRUE(static_cast<bool>(JitVectorResult));
  ASSERT_TRUE(static_cast<bool>(JitFrozen));
  EXPECT_EQ(*JitCastsResult, *Casts);
  EXPECT_EQ(*JitVectorResult, *Vector);
  EXPECT_EQ(*JitFrozen, *Frozen);
}

TEST_F(ParityTest, ErrorPathsAreReported) {
  setSource("meta define i64 @bad() {\nentry:\n"
            "  %a = udiv i64 1, 0\n  ret i64 %a\n}\n");
  Host.Functions["bad"] = define("bad");
  meta::Interpreter Interpreter(Host, Diagnostics);
  auto Result = Interpreter.evaluate("bad");
  ASSERT_FALSE(static_cast<bool>(Result));
  std::string InterpreterError = llvm::toString(Result.takeError());
  EXPECT_NE(InterpreterError.find("line 3:"), std::string::npos)
      << InterpreterError;

  setSource("meta define i64 @dead() {\nentry:\n  unreachable\n}\n");
  Host.Functions["dead"] = define("dead");
  auto Dead = Interpreter.evaluate("dead");
  ASSERT_FALSE(static_cast<bool>(Dead));
  std::string DeadError = llvm::toString(Dead.takeError());
  EXPECT_NE(DeadError.find("unreachable"), std::string::npos) << DeadError;

  setSource("meta define i64 @badblock() {\nentry:\n  br label %missing\n}\n");
  Host.Functions["badblock"] = define("badblock");
  auto BadBlock = Interpreter.evaluate("badblock");
  ASSERT_FALSE(static_cast<bool>(BadBlock));
  std::string BadBlockError = llvm::toString(BadBlock.takeError());
  EXPECT_NE(BadBlockError.find("unknown block"), std::string::npos)
      << BadBlockError;

  JITState Jit;
  ASSERT_TRUE(Jit.Valid);
  auto Missing = Jit.JIT->lookup("missing_symbol");
  ASSERT_FALSE(static_cast<bool>(Missing));
  std::string JitError = llvm::toString(Missing.takeError());
  EXPECT_FALSE(JitError.empty());
}

TEST_F(ParityTest, FloatingArithmeticAndComparisonMatchJIT) {
  struct BinaryCase {
    const char *Name;
    unsigned Opcode;
    int64_t A;
    int64_t B;
  };
  const BinaryCase BinaryCases[] = {
      {"fadd", llvm::Instruction::FAdd, 0x3ff0000000000000ll,
       0x4000000000000000ll},
      {"fsub", llvm::Instruction::FSub, 0x4008000000000000ll,
       0x3ff0000000000000ll},
      {"fmul", llvm::Instruction::FMul, 0x4000000000000000ll,
       0x4008000000000000ll},
      {"fdiv", llvm::Instruction::FDiv, 0x4010000000000000ll,
       0x4000000000000000ll},
      {"frem", llvm::Instruction::FRem, 0x4016000000000000ll,
       0x4000000000000000ll},
  };
  const char *Predicates[] = {"false", "oeq", "ogt", "oge", "olt", "ole",
                              "one",   "ord", "ueq", "ugt", "uge", "ult",
                              "ule",   "une", "uno", "true"};
  const unsigned PredicatesValues[] = {
      llvm::CmpInst::FCMP_FALSE, llvm::CmpInst::FCMP_OEQ,
      llvm::CmpInst::FCMP_OGT,   llvm::CmpInst::FCMP_OGE,
      llvm::CmpInst::FCMP_OLT,   llvm::CmpInst::FCMP_OLE,
      llvm::CmpInst::FCMP_ONE,   llvm::CmpInst::FCMP_ORD,
      llvm::CmpInst::FCMP_UEQ,   llvm::CmpInst::FCMP_UGT,
      llvm::CmpInst::FCMP_UGE,   llvm::CmpInst::FCMP_ULT,
      llvm::CmpInst::FCMP_ULE,   llvm::CmpInst::FCMP_UNE,
      llvm::CmpInst::FCMP_UNO,   llvm::CmpInst::FCMP_TRUE};

  JITState Jit;
  ASSERT_TRUE(Jit.Valid);
  builder::Builder &Builder = *Jit.Builder;
  builder::Handle I64 = Builder.integerType(64);
  builder::Handle F64 = Builder.floatType(3);
  builder::Handle FnType = Builder.functionType(I64, {I64, I64});

  struct Built {
    std::string Name;
    int64_t A;
    int64_t B;
    int64_t Expected;
  };
  llvm::SmallVector<Built, 0> Entries;

  for (const BinaryCase &TestCase : BinaryCases) {
    setSource(std::string("meta define i64 @") + TestCase.Name +
              "(i64 %a, i64 %b) {\nentry:\n"
              "  %x = bitcast i64 %a to double\n"
              "  %y = bitcast i64 %b to double\n" +
              "  %r = " + TestCase.Name + " double %x, %y\n" +
              "  %o = bitcast double %r to i64\n  ret i64 %o\n}\n");
    auto Interpreted =
        evaluateInterpreter(TestCase.Name, {TestCase.A, TestCase.B});
    ASSERT_TRUE(Interpreted.has_value()) << TestCase.Name;

    builder::Handle Function = Builder.function(FnType, TestCase.Name);
    builder::Handle Entry = Builder.block(Function, "entry");
    builder::Handle A = Builder.parameter(Entry, I64, "a");
    builder::Handle B = Builder.parameter(Entry, I64, "b");
    builder::Handle X = Builder.cast(llvm::Instruction::BitCast, Entry, A, F64);
    builder::Handle Y = Builder.cast(llvm::Instruction::BitCast, Entry, B, F64);
    builder::Handle Operands[] = {X, Y};
    builder::Handle Result =
        Builder.instruction(TestCase.Opcode, Entry, Operands, F64, "r");
    ASSERT_NE(Result, builder::InvalidHandle) << TestCase.Name;
    builder::Handle Out =
        Builder.cast(llvm::Instruction::BitCast, Entry, Result, I64);
    EXPECT_EQ(Builder.ret(Entry, Out), builder::InvalidHandle);
    Entries.push_back({TestCase.Name, TestCase.A, TestCase.B, *Interpreted});
  }

  struct CompareCase {
    std::string Name;
    unsigned Predicate;
    int64_t A;
    int64_t B;
  };
  llvm::SmallVector<CompareCase, 0> CompareCases;
  for (unsigned I = 0; I != 16; ++I) {
    setSource(std::string("meta define i64 @fcmp_") + Predicates[I] +
              "(i64 %a, i64 %b) {\nentry:\n"
              "  %x = bitcast i64 %a to double\n"
              "  %y = bitcast i64 %b to double\n"
              "  %c = fcmp " +
              Predicates[I] +
              " double %x, %y\n"
              "  %r = zext i1 %c to i64\n  ret i64 %r\n}\n");
    std::string Name = std::string("fcmp_") + Predicates[I];
    auto Interpreted =
        evaluateInterpreter(Name, {0x3ff0000000000000ll, 0x4000000000000000ll});
    ASSERT_TRUE(Interpreted.has_value()) << Name;

    builder::Handle Function = Builder.function(FnType, Name);
    builder::Handle Entry = Builder.block(Function, "entry");
    builder::Handle A = Builder.parameter(Entry, I64, "a");
    builder::Handle B = Builder.parameter(Entry, I64, "b");
    builder::Handle X = Builder.cast(llvm::Instruction::BitCast, Entry, A, F64);
    builder::Handle Y = Builder.cast(llvm::Instruction::BitCast, Entry, B, F64);
    builder::Handle Compare = Builder.fcmp(PredicatesValues[I], Entry, X, Y);
    builder::Handle Out =
        Builder.cast(llvm::Instruction::ZExt, Entry, Compare, I64);
    EXPECT_EQ(Builder.ret(Entry, Out), builder::InvalidHandle);
    Entries.push_back(
        {Name, 0x3ff0000000000000ll, 0x4000000000000000ll, *Interpreted});
    CompareCases.push_back(
        {Name, I, 0x3ff0000000000000ll, 0x4000000000000000ll});
  }

  // NaN exercises the unordered predicates.
  setSource("meta define i64 @fcmp_nan(i64 %a, i64 %b) {\nentry:\n"
            "  %x = bitcast i64 %a to double\n"
            "  %y = bitcast i64 %b to double\n"
            "  %c = fcmp uno double %x, %y\n"
            "  %r = zext i1 %c to i64\n  ret i64 %r\n}\n");
  auto NanInterpreted = evaluateInterpreter(
      "fcmp_nan", {0x3ff0000000000000ll, 0x7ff8000000000000ll});
  ASSERT_TRUE(NanInterpreted.has_value());
  builder::Handle NanFunction = Builder.function(FnType, "fcmp_nan");
  builder::Handle NanEntry = Builder.block(NanFunction, "entry");
  builder::Handle NanA = Builder.parameter(NanEntry, I64, "a");
  builder::Handle NanB = Builder.parameter(NanEntry, I64, "b");
  builder::Handle NanX =
      Builder.cast(llvm::Instruction::BitCast, NanEntry, NanA, F64);
  builder::Handle NanY =
      Builder.cast(llvm::Instruction::BitCast, NanEntry, NanB, F64);
  builder::Handle NanCmp =
      Builder.fcmp(llvm::CmpInst::FCMP_UNO, NanEntry, NanX, NanY);
  builder::Handle NanOut =
      Builder.cast(llvm::Instruction::ZExt, NanEntry, NanCmp, I64);
  EXPECT_EQ(Builder.ret(NanEntry, NanOut), builder::InvalidHandle);
  Entries.push_back({"fcmp_nan", 0x3ff0000000000000ll, 0x7ff8000000000000ll,
                     *NanInterpreted});

  // fneg is a unary floating operation.
  setSource("meta define i64 @fneg(i64 %a) {\nentry:\n"
            "  %x = bitcast i64 %a to double\n"
            "  %r = fneg double %x\n"
            "  %o = bitcast double %r to i64\n  ret i64 %o\n}\n");
  auto NegInterpreted = evaluateInterpreter("fneg", {0x3ff0000000000000ll});
  ASSERT_TRUE(NegInterpreted.has_value());
  builder::Handle NegType = Builder.functionType(I64, {I64});
  builder::Handle NegFunction = Builder.function(NegType, "fneg");
  builder::Handle NegEntry = Builder.block(NegFunction, "entry");
  builder::Handle NegArg = Builder.parameter(NegEntry, I64, "a");
  builder::Handle NegValue =
      Builder.cast(llvm::Instruction::BitCast, NegEntry, NegArg, F64);
  builder::Handle Negated = Builder.fneg(NegEntry, NegValue);
  builder::Handle NegOut =
      Builder.cast(llvm::Instruction::BitCast, NegEntry, Negated, I64);
  EXPECT_EQ(Builder.ret(NegEntry, NegOut), builder::InvalidHandle);
  Entries.push_back({"fneg", 0x3ff0000000000000ll, 0, *NegInterpreted});
  (void)CompareCases;

  std::string Error;
  ASSERT_TRUE(Builder.verify(Error)) << Error;
  ASSERT_FALSE(Jit.JIT->addModule(Builder.takeModule()));
  for (const Built &Entry : Entries) {
    auto Result = Jit.JIT->callInt(Entry.Name, {Entry.A, Entry.B});
    ASSERT_TRUE(static_cast<bool>(Result)) << Entry.Name;
    EXPECT_EQ(*Result, Entry.Expected) << Entry.Name;
  }
}

TEST_F(ParityTest, CompleteCastsMatchJIT) {
  struct CastCase {
    const char *Name;
    const char *Body;
    int64_t Input;
    int64_t Expected;
  };
  const CastCase Cases[] = {
      {"trunc_zext", "  %t = trunc i64 %x to i32\n  %r = zext i32 %t to i64\n",
       0x100000001ll, 1},
      {"sext", "  %t = trunc i64 %x to i32\n  %r = sext i32 %t to i64\n",
       0xffffffffll, -1},
      {"fptrunc_fpext",
       "  %d = bitcast i64 %x to double\n"
       "  %f = fptrunc double %d to float\n"
       "  %e = fpext float %f to double\n"
       "  %r = bitcast double %e to i64\n",
       0x3ff8000000000000ll, 0x3ff8000000000000ll},
      {"fptoui",
       "  %d = bitcast i64 %x to double\n  %r = fptoui double %d to i64\n",
       0x4045700000000000ll, 42},
      {"fptosi",
       "  %d = bitcast i64 %x to double\n  %r = fptosi double %d to i64\n",
       static_cast<int64_t>(0xc045700000000000ull), -42},
      {"uitofp",
       "  %d = uitofp i64 %x to double\n  %r = bitcast double %d to i64\n", 42,
       0x4045000000000000ll},
      {"sitofp",
       "  %d = sitofp i64 %x to double\n  %r = bitcast double %d to i64\n", -42,
       static_cast<int64_t>(0xc045000000000000ull)},
      {"ptrtoint_inttoptr",
       "  %p = inttoptr i64 %x to ptr\n  %r = ptrtoint ptr %p to i64\n", 0x1234,
       0x1234},
      {"ptrtoaddr",
       "  %p = inttoptr i64 %x to ptr\n  %r = ptrtoaddr ptr %p to i64\n",
       0x5678, 0x5678},
      {"addrspacecast",
       "  %p = inttoptr i64 %x to ptr\n"
       "  %a = addrspacecast ptr %p to ptr addrspace(1)\n"
       "  %b = addrspacecast ptr addrspace(1) %a to ptr\n"
       "  %r = ptrtoint ptr %b to i64\n",
       0x9abc, 0x9abc},
      {"bitcast_roundtrip",
       "  %d = bitcast i64 %x to double\n  %r = bitcast double %d to i64\n",
       0x0123456789abcdefll, 0x0123456789abcdefll},
  };

  JITState Jit;
  ASSERT_TRUE(Jit.Valid);
  builder::Builder &Builder = *Jit.Builder;
  builder::Handle I32 = Builder.integerType(32);
  builder::Handle I64 = Builder.integerType(64);
  builder::Handle F32 = Builder.floatType(2);
  builder::Handle F64 = Builder.floatType(3);
  builder::Handle Ptr = Builder.pointerType(0);
  builder::Handle Ptr1 = Builder.pointerType(1);
  builder::Handle FnType = Builder.functionType(I64, {I64});

  struct Built {
    std::string Name;
    int64_t Input;
    int64_t Expected;
  };
  llvm::SmallVector<Built, 0> Entries;

  auto AddFunction = [&](llvm::StringRef Name,
                         llvm::function_ref<builder::Handle(
                             builder::Handle Block, builder::Handle Argument)>
                             Body) {
    builder::Handle Function = Builder.function(FnType, Name);
    builder::Handle Entry = Builder.block(Function, "entry");
    builder::Handle Argument = Builder.parameter(Entry, I64, "x");
    builder::Handle Result = Body(Entry, Argument);
    EXPECT_EQ(Builder.ret(Entry, Result), builder::InvalidHandle);
    return Function;
  };

  AddFunction(
      "trunc_zext", [&](builder::Handle Block, builder::Handle Argument) {
        builder::Handle Truncated =
            Builder.cast(llvm::Instruction::Trunc, Block, Argument, I32);
        return Builder.cast(llvm::Instruction::ZExt, Block, Truncated, I64);
      });
  AddFunction("sext", [&](builder::Handle Block, builder::Handle Argument) {
    builder::Handle Truncated =
        Builder.cast(llvm::Instruction::Trunc, Block, Argument, I32);
    return Builder.cast(llvm::Instruction::SExt, Block, Truncated, I64);
  });
  AddFunction(
      "fptrunc_fpext", [&](builder::Handle Block, builder::Handle Argument) {
        builder::Handle Value =
            Builder.cast(llvm::Instruction::BitCast, Block, Argument, F64);
        builder::Handle Truncated =
            Builder.cast(llvm::Instruction::FPTrunc, Block, Value, F32);
        builder::Handle Extended =
            Builder.cast(llvm::Instruction::FPExt, Block, Truncated, F64);
        return Builder.cast(llvm::Instruction::BitCast, Block, Extended, I64);
      });
  AddFunction("fptoui", [&](builder::Handle Block, builder::Handle Argument) {
    builder::Handle Value =
        Builder.cast(llvm::Instruction::BitCast, Block, Argument, F64);
    return Builder.cast(llvm::Instruction::FPToUI, Block, Value, I64);
  });
  AddFunction("fptosi", [&](builder::Handle Block, builder::Handle Argument) {
    builder::Handle Value =
        Builder.cast(llvm::Instruction::BitCast, Block, Argument, F64);
    return Builder.cast(llvm::Instruction::FPToSI, Block, Value, I64);
  });
  AddFunction("uitofp", [&](builder::Handle Block, builder::Handle Argument) {
    builder::Handle Value =
        Builder.cast(llvm::Instruction::UIToFP, Block, Argument, F64);
    return Builder.cast(llvm::Instruction::BitCast, Block, Value, I64);
  });
  AddFunction("sitofp", [&](builder::Handle Block, builder::Handle Argument) {
    builder::Handle Value =
        Builder.cast(llvm::Instruction::SIToFP, Block, Argument, F64);
    return Builder.cast(llvm::Instruction::BitCast, Block, Value, I64);
  });
  AddFunction("ptrtoint_inttoptr", [&](builder::Handle Block,
                                       builder::Handle Argument) {
    builder::Handle Value =
        Builder.cast(llvm::Instruction::IntToPtr, Block, Argument, Ptr);
    return Builder.cast(llvm::Instruction::PtrToInt, Block, Value, I64);
  });
  AddFunction(
      "ptrtoaddr", [&](builder::Handle Block, builder::Handle Argument) {
        builder::Handle Value =
            Builder.cast(llvm::Instruction::IntToPtr, Block, Argument, Ptr);
        return Builder.cast(llvm::Instruction::PtrToAddr, Block, Value, I64);
      });
  AddFunction(
      "addrspacecast", [&](builder::Handle Block, builder::Handle Argument) {
        builder::Handle Value =
            Builder.cast(llvm::Instruction::IntToPtr, Block, Argument, Ptr);
        builder::Handle Casted =
            Builder.cast(llvm::Instruction::AddrSpaceCast, Block, Value, Ptr1);
        builder::Handle Back =
            Builder.cast(llvm::Instruction::AddrSpaceCast, Block, Casted, Ptr);
        return Builder.cast(llvm::Instruction::PtrToInt, Block, Back, I64);
      });
  AddFunction("bitcast_roundtrip", [&](builder::Handle Block,
                                       builder::Handle Argument) {
    builder::Handle Value =
        Builder.cast(llvm::Instruction::BitCast, Block, Argument, F64);
    return Builder.cast(llvm::Instruction::BitCast, Block, Value, I64);
  });

  for (const CastCase &TestCase : Cases) {
    setSource(std::string("meta define i64 @") + TestCase.Name +
              "(i64 %x) {\nentry:\n" + TestCase.Body + "  ret i64 %r\n}\n");
    auto Interpreted = evaluateInterpreter(TestCase.Name, {TestCase.Input});
    ASSERT_TRUE(Interpreted.has_value()) << TestCase.Name;
    EXPECT_EQ(*Interpreted, TestCase.Expected) << TestCase.Name;
    Entries.push_back({TestCase.Name, TestCase.Input, *Interpreted});
  }

  std::string Error;
  ASSERT_TRUE(Builder.verify(Error)) << Error;
  ASSERT_FALSE(Jit.JIT->addModule(Builder.takeModule()));
  for (const Built &Entry : Entries) {
    auto Result = Jit.JIT->callInt(Entry.Name, {Entry.Input});
    ASSERT_TRUE(static_cast<bool>(Result)) << Entry.Name;
    EXPECT_EQ(*Result, Entry.Expected) << Entry.Name;
  }
}

TEST_F(ParityTest, SwitchAndIndirectBranchMatchJIT) {
  setSource("meta define i64 @switch_value(i64 %x) {\nentry:\n"
            "  switch i64 %x, label %d [ i64 1, label %a, i64 2, label %b ]\n"
            "a:\n  ret i64 10\nb:\n  ret i64 20\nd:\n  ret i64 30\n}\n"
            "meta define i64 @indirect(i64 %c) {\nentry:\n"
            "  %p = select i1 %c, ptr blockaddress(@indirect, %a), "
            "ptr blockaddress(@indirect, %b)\n"
            "  indirectbr ptr %p, [label %a, label %b]\n"
            "a:\n  ret i64 11\nb:\n  ret i64 22\n}\n");
  auto SwitchOne = evaluateInterpreter("switch_value", {1});
  auto SwitchTwo = evaluateInterpreter("switch_value", {2});
  auto SwitchDefault = evaluateInterpreter("switch_value", {3});
  auto IndirectA = evaluateInterpreter("indirect", {1});
  auto IndirectB = evaluateInterpreter("indirect", {0});
  ASSERT_TRUE(SwitchOne && SwitchTwo && SwitchDefault && IndirectA &&
              IndirectB);
  EXPECT_EQ(*SwitchOne, 10);
  EXPECT_EQ(*SwitchTwo, 20);
  EXPECT_EQ(*SwitchDefault, 30);
  EXPECT_EQ(*IndirectA, 11);
  EXPECT_EQ(*IndirectB, 22);

  JITState Jit;
  ASSERT_TRUE(Jit.Valid);
  builder::Builder &Builder = *Jit.Builder;
  builder::Handle I64 = Builder.integerType(64);
  builder::Handle FnType = Builder.functionType(I64, {I64});

  builder::Handle SwitchFunction = Builder.function(FnType, "switch_value");
  builder::Handle SwitchEntry = Builder.block(SwitchFunction, "entry");
  builder::Handle SwitchArg = Builder.parameter(SwitchEntry, I64, "x");
  builder::Handle CaseOne = Builder.block(SwitchFunction, "a");
  builder::Handle CaseTwo = Builder.block(SwitchFunction, "b");
  builder::Handle CaseDefault = Builder.block(SwitchFunction, "d");
  builder::Handle One = Builder.constantInteger(I64, 1);
  builder::Handle Two = Builder.constantInteger(I64, 2);
  builder::Handle Values[] = {One, Two};
  builder::Handle Blocks[] = {CaseOne, CaseTwo};
  ASSERT_NE(
      Builder.switchInst(SwitchEntry, SwitchArg, CaseDefault, Values, Blocks),
      builder::InvalidHandle);
  builder::Handle Ten = Builder.constantInteger(I64, 10);
  builder::Handle Twenty = Builder.constantInteger(I64, 20);
  builder::Handle Thirty = Builder.constantInteger(I64, 30);
  EXPECT_EQ(Builder.ret(CaseOne, Ten), builder::InvalidHandle);
  EXPECT_EQ(Builder.ret(CaseTwo, Twenty), builder::InvalidHandle);
  EXPECT_EQ(Builder.ret(CaseDefault, Thirty), builder::InvalidHandle);

  builder::Handle IndirectFunction = Builder.function(FnType, "indirect");
  builder::Handle IndirectEntry = Builder.block(IndirectFunction, "entry");
  builder::Handle IndirectBlockA = Builder.block(IndirectFunction, "a");
  builder::Handle IndirectBlockB = Builder.block(IndirectFunction, "b");
  builder::Handle IndirectArg = Builder.parameter(IndirectEntry, I64, "c");
  builder::Handle Zero = Builder.constantInteger(I64, 0);
  builder::Handle Condition =
      Builder.icmp(llvm::CmpInst::ICMP_NE, IndirectEntry, IndirectArg, Zero);
  builder::Handle AddressA =
      Builder.constantBlockAddress(IndirectFunction, IndirectBlockA);
  builder::Handle AddressB =
      Builder.constantBlockAddress(IndirectFunction, IndirectBlockB);
  builder::Handle Address =
      Builder.select(IndirectEntry, Condition, AddressA, AddressB);
  builder::Handle Destinations[] = {IndirectBlockA, IndirectBlockB};
  ASSERT_NE(Builder.indirectBr(IndirectEntry, Address, Destinations),
            builder::InvalidHandle);
  builder::Handle Eleven = Builder.constantInteger(I64, 11);
  builder::Handle TwentyTwo = Builder.constantInteger(I64, 22);
  EXPECT_EQ(Builder.ret(IndirectBlockA, Eleven), builder::InvalidHandle);
  EXPECT_EQ(Builder.ret(IndirectBlockB, TwentyTwo), builder::InvalidHandle);

  std::string Error;
  ASSERT_TRUE(Builder.verify(Error)) << Error;
  ASSERT_FALSE(Jit.JIT->addModule(Builder.takeModule()));
  auto JitSwitchOne = Jit.JIT->callInt("switch_value", {1});
  auto JitSwitchTwo = Jit.JIT->callInt("switch_value", {2});
  auto JitSwitchDefault = Jit.JIT->callInt("switch_value", {3});
  auto JitIndirectA = Jit.JIT->callInt("indirect", {1});
  auto JitIndirectB = Jit.JIT->callInt("indirect", {0});
  ASSERT_TRUE(static_cast<bool>(JitSwitchOne));
  ASSERT_TRUE(static_cast<bool>(JitSwitchTwo));
  ASSERT_TRUE(static_cast<bool>(JitSwitchDefault));
  ASSERT_TRUE(static_cast<bool>(JitIndirectA));
  ASSERT_TRUE(static_cast<bool>(JitIndirectB));
  EXPECT_EQ(*JitSwitchOne, *SwitchOne);
  EXPECT_EQ(*JitSwitchTwo, *SwitchTwo);
  EXPECT_EQ(*JitSwitchDefault, *SwitchDefault);
  EXPECT_EQ(*JitIndirectA, *IndirectA);
  EXPECT_EQ(*JitIndirectB, *IndirectB);
}

TEST_F(ParityTest, IntegerComparisonsSelectGepAndShuffleMatchJIT) {
  const char *Predicates[] = {"eq",  "ne",  "ugt", "uge", "ult",
                              "ule", "sgt", "sge", "slt", "sle"};
  const unsigned PredicateValues[] = {
      llvm::CmpInst::ICMP_EQ,  llvm::CmpInst::ICMP_NE,  llvm::CmpInst::ICMP_UGT,
      llvm::CmpInst::ICMP_UGE, llvm::CmpInst::ICMP_ULT, llvm::CmpInst::ICMP_ULE,
      llvm::CmpInst::ICMP_SGT, llvm::CmpInst::ICMP_SGE, llvm::CmpInst::ICMP_SLT,
      llvm::CmpInst::ICMP_SLE};

  setSource("meta define i64 @helper(i64 %a, i64 %b) {\nentry:\n"
            "  %r = add i64 %a, %b\n  ret i64 %r\n}\n"
            "meta define i64 @select_value(i64 %a, i64 %b) {\nentry:\n"
            "  %c = icmp slt i64 %a, %b\n"
            "  %r = select i1 %c, i64 10, i64 20\n  ret i64 %r\n}\n"
            "meta define i64 @gep_value(i64 %x) {\nentry:\n"
            "  %slot = alloca [4 x i8]\n"
            "  %p = getelementptr [4 x i8], ptr %slot, i64 0, i64 %x\n"
            "  store i8 42, ptr %p\n  %v = load i8, ptr %p\n"
            "  %r = zext i8 %v to i64\n  ret i64 %r\n}\n"
            "meta define i64 @multi_call(i64 %a, i64 %b) {\nentry:\n"
            "  %r = call i64 @helper(i64 %a, i64 %b)\n  ret i64 %r\n}\n"
            "meta define i64 @shuffle(i64 %x) {\nentry:\n"
            "  %v = shufflevector <2 x i64> <i64 10, i64 20>, "
            "<2 x i64> <i64 30, i64 40>, <2 x i64> <i64 3, i64 0>\n"
            "  %e = extractelement <2 x i64> %v, i32 0\n  ret i64 %e\n}\n");

  Host.Functions["helper"] = define("helper");
  auto SelectSmall = evaluateInterpreter("select_value", {1, 2});
  auto SelectLarge = evaluateInterpreter("select_value", {2, 1});
  auto Gep = evaluateInterpreter("gep_value", {2});
  auto Multi = evaluateInterpreter("multi_call", {20, 22});
  auto Shuffle = evaluateInterpreter("shuffle", {0});
  ASSERT_TRUE(SelectSmall && SelectLarge && Gep && Multi && Shuffle);
  EXPECT_EQ(*SelectSmall, 10);
  EXPECT_EQ(*SelectLarge, 20);
  EXPECT_EQ(*Gep, 42);
  EXPECT_EQ(*Multi, 42);
  EXPECT_EQ(*Shuffle, 40);

  JITState Jit;
  ASSERT_TRUE(Jit.Valid);
  builder::Builder &Builder = *Jit.Builder;
  builder::Handle I64 = Builder.integerType(64);
  builder::Handle I8 = Builder.integerType(8);
  builder::Handle I32 = Builder.integerType(32);
  builder::Handle FnType = Builder.functionType(I64, {I64, I64});
  builder::Handle UnaryType = Builder.functionType(I64, {I64});

  struct CompareCase {
    std::string Name;
    unsigned Predicate;
    int64_t A;
    int64_t B;
    int64_t Expected;
  };
  llvm::SmallVector<CompareCase, 0> Compares;
  for (unsigned I = 0; I != 10; ++I) {
    std::string Name = std::string("icmp_") + Predicates[I];
    setSource(std::string("meta define i64 @") + Name +
              "(i64 %a, i64 %b) {\nentry:\n  %c = icmp " + Predicates[I] +
              " i64 %a, %b\n  %r = zext i1 %c to i64\n  ret i64 %r\n}\n");
    auto Interpreted = evaluateInterpreter(Name, {1, 2});
    ASSERT_TRUE(Interpreted.has_value()) << Name;
    builder::Handle Function = Builder.function(FnType, Name);
    builder::Handle Entry = Builder.block(Function, "entry");
    builder::Handle A = Builder.parameter(Entry, I64, "a");
    builder::Handle B = Builder.parameter(Entry, I64, "b");
    builder::Handle Compare = Builder.icmp(PredicateValues[I], Entry, A, B);
    builder::Handle Out =
        Builder.cast(llvm::Instruction::ZExt, Entry, Compare, I64);
    EXPECT_EQ(Builder.ret(Entry, Out), builder::InvalidHandle);
    Compares.push_back({Name, PredicateValues[I], 1, 2, *Interpreted});
  }

  builder::Handle Helper = Builder.function(FnType, "helper");
  builder::Handle HelperEntry = Builder.block(Helper, "entry");
  builder::Handle HelperA = Builder.parameter(HelperEntry, I64, "a");
  builder::Handle HelperB = Builder.parameter(HelperEntry, I64, "b");
  builder::Handle HelperOperands[] = {HelperA, HelperB};
  builder::Handle HelperSum = Builder.instruction(
      llvm::Instruction::Add, HelperEntry, HelperOperands, I64, "r");
  EXPECT_EQ(Builder.ret(HelperEntry, HelperSum), builder::InvalidHandle);

  builder::Handle SelectFunction = Builder.function(FnType, "select_value");
  builder::Handle SelectEntry = Builder.block(SelectFunction, "entry");
  builder::Handle SelectA = Builder.parameter(SelectEntry, I64, "a");
  builder::Handle SelectB = Builder.parameter(SelectEntry, I64, "b");
  builder::Handle SelectCondition =
      Builder.icmp(llvm::CmpInst::ICMP_SLT, SelectEntry, SelectA, SelectB);
  builder::Handle SelectTen = Builder.constantInteger(I64, 10);
  builder::Handle SelectTwenty = Builder.constantInteger(I64, 20);
  builder::Handle Selected =
      Builder.select(SelectEntry, SelectCondition, SelectTen, SelectTwenty);
  EXPECT_EQ(Builder.ret(SelectEntry, Selected), builder::InvalidHandle);

  builder::Handle GepFunction = Builder.function(UnaryType, "gep_value");
  builder::Handle GepEntry = Builder.block(GepFunction, "entry");
  builder::Handle GepArg = Builder.parameter(GepEntry, I64, "x");
  builder::Handle ArrayType = Builder.arrayType(I8, 4);
  builder::Handle Slot = Builder.createAlloca(GepEntry, ArrayType);
  builder::Handle Indices[] = {Builder.constantInteger(I64, 0), GepArg};
  builder::Handle Element = Builder.gep(GepEntry, ArrayType, Slot, Indices);
  builder::Handle FortyTwo = Builder.constantInteger(I8, 42);
  builder::Handle StoreOperands[] = {FortyTwo, Element};
  EXPECT_EQ(Builder.instruction(llvm::Instruction::Store, GepEntry,
                                StoreOperands, builder::InvalidHandle),
            builder::InvalidHandle);
  builder::Handle Loaded = Builder.load(GepEntry, I8, Element);
  builder::Handle Extended =
      Builder.cast(llvm::Instruction::ZExt, GepEntry, Loaded, I64);
  EXPECT_EQ(Builder.ret(GepEntry, Extended), builder::InvalidHandle);

  builder::Handle MultiFunction = Builder.function(FnType, "multi_call");
  builder::Handle MultiEntry = Builder.block(MultiFunction, "entry");
  builder::Handle MultiA = Builder.parameter(MultiEntry, I64, "a");
  builder::Handle MultiB = Builder.parameter(MultiEntry, I64, "b");
  builder::Handle CallArgs[] = {MultiA, MultiB};
  builder::Handle Called = Builder.call(MultiEntry, Helper, CallArgs);
  EXPECT_EQ(Builder.ret(MultiEntry, Called), builder::InvalidHandle);

  builder::Handle ShuffleType = Builder.vectorType(I64, 2);
  builder::Handle ShuffleFunction = Builder.function(UnaryType, "shuffle");
  builder::Handle ShuffleEntry = Builder.block(ShuffleFunction, "entry");
  builder::Handle ShuffleArg = Builder.parameter(ShuffleEntry, I64, "x");
  (void)ShuffleArg;
  builder::Handle VectorA =
      Builder.constantVector(ShuffleType, {Builder.constantInteger(I64, 10),
                                           Builder.constantInteger(I64, 20)});
  builder::Handle VectorB =
      Builder.constantVector(ShuffleType, {Builder.constantInteger(I64, 30),
                                           Builder.constantInteger(I64, 40)});
  builder::Handle Mask =
      Builder.constantVector(ShuffleType, {Builder.constantInteger(I64, 3),
                                           Builder.constantInteger(I64, 0)});
  builder::Handle Shuffled =
      Builder.shuffleVector(ShuffleEntry, VectorA, VectorB, Mask);
  builder::Handle ZeroIndex = Builder.constantInteger(I32, 0);
  builder::Handle Extracted =
      Builder.extractElement(ShuffleEntry, Shuffled, ZeroIndex);
  EXPECT_EQ(Builder.ret(ShuffleEntry, Extracted), builder::InvalidHandle);

  std::string Error;
  ASSERT_TRUE(Builder.verify(Error)) << Error;
  ASSERT_FALSE(Jit.JIT->addModule(Builder.takeModule()));

  // Re-evaluate every icmp predicate through both execution engines.
  for (const CompareCase &Entry : Compares) {
    auto Result = Jit.JIT->callInt(Entry.Name, {Entry.A, Entry.B});
    ASSERT_TRUE(static_cast<bool>(Result)) << Entry.Name;
    EXPECT_EQ(*Result, Entry.Expected) << Entry.Name;
  }
  auto JitSelectSmall = Jit.JIT->callInt("select_value", {1, 2});
  auto JitSelectLarge = Jit.JIT->callInt("select_value", {2, 1});
  auto JitGep = Jit.JIT->callInt("gep_value", {2});
  auto JitMulti = Jit.JIT->callInt("multi_call", {20, 22});
  auto JitShuffle = Jit.JIT->callInt("shuffle", {0});
  ASSERT_TRUE(static_cast<bool>(JitSelectSmall));
  ASSERT_TRUE(static_cast<bool>(JitSelectLarge));
  ASSERT_TRUE(static_cast<bool>(JitGep));
  ASSERT_TRUE(static_cast<bool>(JitMulti));
  ASSERT_TRUE(static_cast<bool>(JitShuffle));
  EXPECT_EQ(*JitSelectSmall, *SelectSmall);
  EXPECT_EQ(*JitSelectLarge, *SelectLarge);
  EXPECT_EQ(*JitGep, *Gep);
  EXPECT_EQ(*JitMulti, *Multi);
  EXPECT_EQ(*JitShuffle, *Shuffle);
}

} // namespace
