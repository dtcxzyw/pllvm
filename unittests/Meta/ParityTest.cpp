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
  findMetaFunction(llvm::StringRef name) const override {
    auto found = Functions.find(name);
    return found == Functions.end() ? nullptr : &found->second;
  }
  std::optional<llvm::APInt>
  findMetaConstant(llvm::StringRef name) const override {
    (void)name;
    return std::nullopt;
  }
};

class ParityTest : public ::testing::Test {
protected:
  MetaFunctionDefinition define(llvm::StringRef name) {
    MetaFunctionDefinition definition;
    definition.Name = name.str();
    definition.Tokens = new TokenizedBuffer(
        Lexer::tokenize(SourceManagerRef, File, Diagnostics));
    Owned.push_back(definition.Tokens);
    const TokenizedBuffer &buffer = *definition.Tokens;
    std::string sigil = "@" + name.str();
    uint32_t nameIndex = 0;
    for (uint32_t i = 0; i < buffer.size(); ++i)
      if (buffer.getToken(TokenIndex(i)).Kind == TokenKind::GlobalName &&
          buffer.getSpelling(TokenIndex(i)) == sigil) {
        nameIndex = i;
        break;
      }
    uint32_t paramsOpen = nameIndex;
    for (uint32_t i = nameIndex; i < buffer.size(); ++i)
      if (buffer.getToken(TokenIndex(i)).Kind == TokenKind::LParen) {
        paramsOpen = i;
        break;
      }
    unsigned depth = 0;
    uint32_t paramsClose = paramsOpen;
    for (uint32_t i = paramsOpen; i < buffer.size(); ++i) {
      TokenKind kind = buffer.getToken(TokenIndex(i)).Kind;
      if (kind == TokenKind::LParen)
        ++depth;
      else if (kind == TokenKind::RParen) {
        if (--depth == 0) {
          paramsClose = i;
          break;
        }
      }
    }
    definition.ParamsBegin = TokenIndex(paramsOpen + 1);
    definition.ParamsEnd = TokenIndex(paramsClose - 1);
    uint32_t open = nameIndex;
    for (uint32_t i = nameIndex; i < buffer.size(); ++i)
      if (buffer.getToken(TokenIndex(i)).Kind == TokenKind::LBrace) {
        open = i;
        break;
      }
    depth = 0;
    uint32_t close = open;
    for (uint32_t i = open; i < buffer.size(); ++i) {
      TokenKind kind = buffer.getToken(TokenIndex(i)).Kind;
      if (kind == TokenKind::LBrace)
        ++depth;
      else if (kind == TokenKind::RBrace) {
        if (--depth == 0) {
          close = i;
          break;
        }
      }
    }
    definition.BodyOpen = TokenIndex(open);
    definition.BodyClose = TokenIndex(close);
    return definition;
  }

  void SetSource(llvm::StringRef text) {
    Source = text.str();
    File = SourceManagerRef.addBuffer("parity.pll", Source);
  }

  std::optional<int64_t>
  evaluateInterpreter(llvm::StringRef name, llvm::ArrayRef<int64_t> args = {}) {
    host.Functions[name] = define(name);
    llvm::SmallVector<llvm::APInt, 4> arguments;
    for (int64_t argument : args)
      arguments.push_back(llvm::APInt(64, static_cast<uint64_t>(argument)));
    meta::Interpreter interpreter(host, Diagnostics);
    auto result = interpreter.evaluate(name, arguments);
    if (!result) {
      llvm::consumeError(result.takeError());
      return std::nullopt;
    }
    return static_cast<int64_t>(result->getZExtValue());
  }

  struct JITState {
    std::unique_ptr<meta::JIT> JIT;
    std::unique_ptr<builder::Builder> Builder;
    bool valid = false;

    JITState() {
      auto jitOrErr = meta::JIT::create();
      if (!jitOrErr)
        return;
      JIT = std::move(*jitOrErr);
      Builder = std::make_unique<builder::Builder>(JIT->getContext(), "parity");
      valid = true;
    }
  };

  ParityHost host;
  std::string Source;
  SourceManager SourceManagerRef;
  DiagnosticEngine Diagnostics{SourceManagerRef};
  FileID File = SourceManagerRef.addBuffer(
      "parity.pll", "meta define void @x() {\nentry:\n  ret void\n}\n");
  llvm::SmallVector<const TokenizedBuffer *, 0> Owned;

  void TearDown() override {
    for (const TokenizedBuffer *tokens : Owned)
      delete tokens;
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
  const Case cases[] = {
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

  JITState jit;
  ASSERT_TRUE(jit.valid);
  builder::Builder &builder = *jit.Builder;
  builder::Handle i64 = builder.integerType(64);
  builder::Handle fnType = builder.functionType(i64, {i64, i64});
  struct Built {
    std::string Name;
    builder::Handle Function;
    int64_t A;
    int64_t B;
    int64_t Expected;
  };
  llvm::SmallVector<Built, 0> built;

  for (const Case &testCase : cases) {
    SetSource(std::string("meta define i64 @f(i64 %a, i64 %b) {\nentry:\n  "
                          "%r = ") +
              testCase.Name + " i64 %a, %b\n  ret i64 %r\n}\n");
    auto interpreted = evaluateInterpreter("f", {testCase.A, testCase.B});
    ASSERT_TRUE(interpreted.has_value()) << testCase.Name;
    EXPECT_EQ(*interpreted, testCase.Expected) << testCase.Name;

    builder::Handle function = builder.function(fnType, testCase.Name);
    builder::Handle block = builder.block(function, "entry");
    builder::Handle a = builder.parameter(block, i64, "a");
    builder::Handle b = builder.parameter(block, i64, "b");
    builder::Handle operands[] = {a, b};
    builder::Handle result =
        builder.instruction(testCase.Opcode, block, operands, i64, "r");
    ASSERT_NE(result, builder::InvalidHandle) << testCase.Name;
    EXPECT_EQ(builder.ret(block, result), builder::InvalidHandle)
        << testCase.Name;
    built.push_back(
        {testCase.Name, function, testCase.A, testCase.B, testCase.Expected});
  }

  std::string error;
  ASSERT_TRUE(builder.verify(error)) << error;
  ASSERT_FALSE(jit.JIT->addModule(builder.takeModule()));
  for (const Built &entry : built) {
    auto result = jit.JIT->callInt(entry.Name, {entry.A, entry.B});
    ASSERT_TRUE(static_cast<bool>(result)) << entry.Name;
    EXPECT_EQ(*result, entry.Expected) << entry.Name;
  }
}

TEST_F(ParityTest, ControlFlowCallsMemoryAndAggregatesMatchJIT) {
  SetSource("meta define i64 @helper(i64 %x) {\nentry:\n  ret i64 %x\n}\n"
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

  host.Functions["helper"] = define("helper");
  std::optional<int64_t> controlYes = evaluateInterpreter("control", {7});
  std::optional<int64_t> controlNo = evaluateInterpreter("control", {8});
  std::optional<int64_t> memory = evaluateInterpreter("memory", {42});
  std::optional<int64_t> aggregate = evaluateInterpreter("aggregate", {40});
  ASSERT_TRUE(controlYes && controlNo && memory && aggregate);
  EXPECT_EQ(*controlYes, 11);
  EXPECT_EQ(*controlNo, 22);
  EXPECT_EQ(*memory, 42);
  EXPECT_EQ(*aggregate, 2);

  JITState jit;
  ASSERT_TRUE(jit.valid);
  builder::Builder &builder = *jit.Builder;
  builder::Handle i64 = builder.integerType(64);
  builder::Handle fnType = builder.functionType(i64, {i64});
  builder::Handle helper = builder.function(fnType, "helper");
  builder::Handle helperBlock = builder.block(helper, "entry");
  builder::Handle helperArg = builder.parameter(helperBlock, i64, "x");
  EXPECT_EQ(builder.ret(helperBlock, helperArg), builder::InvalidHandle);

  builder::Handle control = builder.function(fnType, "control");
  builder::Handle entry = builder.block(control, "entry");
  builder::Handle yes = builder.block(control, "yes");
  builder::Handle no = builder.block(control, "no");
  builder::Handle argument = builder.parameter(entry, i64, "x");
  builder::Handle called = builder.call(entry, helper, {argument});
  builder::Handle seven = builder.constantInteger(i64, 7);
  builder::Handle condition =
      builder.icmp(llvm::CmpInst::ICMP_EQ, entry, called, seven);
  builder::Handle branches[] = {condition, yes, no};
  EXPECT_EQ(builder.instruction(llvm::Instruction::CondBr, entry, branches,
                                builder::InvalidHandle),
            builder::InvalidHandle);
  builder::Handle eleven = builder.constantInteger(i64, 11);
  builder::Handle twentyTwo = builder.constantInteger(i64, 22);
  EXPECT_EQ(builder.ret(yes, eleven), builder::InvalidHandle);
  EXPECT_EQ(builder.ret(no, twentyTwo), builder::InvalidHandle);

  builder::Handle jitMemory = builder.function(fnType, "memory");
  builder::Handle memoryBlock = builder.block(jitMemory, "entry");
  builder::Handle memoryArg = builder.parameter(memoryBlock, i64, "x");
  builder::Handle slot = builder.createAlloca(memoryBlock, i64);
  builder::Handle storeOperands[] = {memoryArg, slot};
  EXPECT_EQ(builder.instruction(llvm::Instruction::Store, memoryBlock,
                                storeOperands, builder::InvalidHandle),
            builder::InvalidHandle);
  builder::Handle loaded = builder.load(memoryBlock, i64, slot);
  EXPECT_EQ(builder.ret(memoryBlock, loaded), builder::InvalidHandle);

  builder::Handle jitAggregate = builder.function(fnType, "aggregate");
  builder::Handle aggregateBlock = builder.block(jitAggregate, "entry");
  builder::Handle aggregateArg = builder.parameter(aggregateBlock, i64, "x");
  builder::Handle structType = builder.structType({i64, i64}, false);
  builder::Handle zero = builder.constantZero(structType);
  builder::Handle first =
      builder.insertValue(aggregateBlock, zero, aggregateArg, 0);
  builder::Handle two = builder.constantInteger(i64, 2);
  builder::Handle second = builder.insertValue(aggregateBlock, first, two, 1);
  builder::Handle extracted = builder.extractValue(aggregateBlock, second, 1);
  EXPECT_EQ(builder.ret(aggregateBlock, extracted), builder::InvalidHandle);

  std::string error;
  ASSERT_TRUE(builder.verify(error)) << error;
  ASSERT_FALSE(jit.JIT->addModule(builder.takeModule()));
  auto jitControlYes = jit.JIT->callInt("control", {7});
  auto jitControlNo = jit.JIT->callInt("control", {8});
  auto jitMemoryResult = jit.JIT->callInt("memory", {42});
  auto jitAggregateResult = jit.JIT->callInt("aggregate", {40});
  ASSERT_TRUE(static_cast<bool>(jitControlYes));
  ASSERT_TRUE(static_cast<bool>(jitControlNo));
  ASSERT_TRUE(static_cast<bool>(jitMemoryResult));
  ASSERT_TRUE(static_cast<bool>(jitAggregateResult));
  EXPECT_EQ(*jitControlYes, *controlYes);
  EXPECT_EQ(*jitControlNo, *controlNo);
  EXPECT_EQ(*jitMemoryResult, *memory);
  EXPECT_EQ(*jitAggregateResult, *aggregate);
}

TEST_F(ParityTest, CastsVectorsAndFreezeMatchJIT) {
  SetSource("meta define i64 @casts(i64 %x) {\nentry:\n"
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
  auto casts = evaluateInterpreter("casts", {300});
  auto vector = evaluateInterpreter("vector", {40});
  auto frozen = evaluateInterpreter("freeze_value", {42});
  ASSERT_TRUE(casts && vector && frozen);
  EXPECT_EQ(*casts, 300);
  EXPECT_EQ(*vector, 42);
  EXPECT_EQ(*frozen, 42);

  JITState jit;
  ASSERT_TRUE(jit.valid);
  builder::Builder &builder = *jit.Builder;
  builder::Handle i32 = builder.integerType(32);
  builder::Handle i64 = builder.integerType(64);
  builder::Handle f64 = builder.floatType(3);
  builder::Handle fnType = builder.functionType(i64, {i64});

  builder::Handle jitCastsFn = builder.function(fnType, "casts");
  builder::Handle castBlock = builder.block(jitCastsFn, "entry");
  builder::Handle castArg = builder.parameter(castBlock, i64, "x");
  builder::Handle truncated =
      builder.cast(llvm::Instruction::Trunc, castBlock, castArg, i32);
  builder::Handle extended =
      builder.cast(llvm::Instruction::ZExt, castBlock, truncated, i64);
  builder::Handle floating =
      builder.cast(llvm::Instruction::SIToFP, castBlock, extended, f64);
  builder::Handle integer =
      builder.cast(llvm::Instruction::FPToSI, castBlock, floating, i64);
  EXPECT_EQ(builder.ret(castBlock, integer), builder::InvalidHandle);

  builder::Handle jitVectorFn = builder.function(fnType, "vector");
  builder::Handle vectorBlock = builder.block(jitVectorFn, "entry");
  builder::Handle vectorArg = builder.parameter(vectorBlock, i64, "x");
  builder::Handle vectorType = builder.vectorType(i64, 2);
  builder::Handle vectorZero = builder.constantZero(vectorType);
  builder::Handle indexZero = builder.constantInteger(i32, 0);
  builder::Handle inserted =
      builder.insertElement(vectorBlock, vectorZero, vectorArg, indexZero);
  builder::Handle two = builder.constantInteger(i64, 2);
  builder::Handle indexOne = builder.constantInteger(i32, 1);
  builder::Handle insertedTwo =
      builder.insertElement(vectorBlock, inserted, two, indexOne);
  builder::Handle first =
      builder.extractElement(vectorBlock, insertedTwo, indexZero);
  builder::Handle second =
      builder.extractElement(vectorBlock, insertedTwo, indexOne);
  builder::Handle sumOperands[] = {first, second};
  builder::Handle sum = builder.instruction(llvm::Instruction::Add, vectorBlock,
                                            sumOperands, i64);
  EXPECT_EQ(builder.ret(vectorBlock, sum), builder::InvalidHandle);

  builder::Handle freeze = builder.function(fnType, "freeze_value");
  builder::Handle freezeBlock = builder.block(freeze, "entry");
  builder::Handle freezeArg = builder.parameter(freezeBlock, i64, "x");
  builder::Handle frozenValue = builder.freeze(freezeBlock, freezeArg);
  EXPECT_EQ(builder.ret(freezeBlock, frozenValue), builder::InvalidHandle);

  std::string error;
  ASSERT_TRUE(builder.verify(error)) << error;
  ASSERT_FALSE(jit.JIT->addModule(builder.takeModule()));
  auto jitCastsResult = jit.JIT->callInt("casts", {300});
  auto jitVectorResult = jit.JIT->callInt("vector", {40});
  auto jitFrozen = jit.JIT->callInt("freeze_value", {42});
  ASSERT_TRUE(static_cast<bool>(jitCastsResult));
  ASSERT_TRUE(static_cast<bool>(jitVectorResult));
  ASSERT_TRUE(static_cast<bool>(jitFrozen));
  EXPECT_EQ(*jitCastsResult, *casts);
  EXPECT_EQ(*jitVectorResult, *vector);
  EXPECT_EQ(*jitFrozen, *frozen);
}

TEST_F(ParityTest, ErrorPathsAreReported) {
  SetSource("meta define i64 @bad() {\nentry:\n"
            "  %a = udiv i64 1, 0\n  ret i64 %a\n}\n");
  host.Functions["bad"] = define("bad");
  meta::Interpreter interpreter(host, Diagnostics);
  auto result = interpreter.evaluate("bad");
  ASSERT_FALSE(static_cast<bool>(result));
  std::string interpreterError = llvm::toString(result.takeError());
  EXPECT_NE(interpreterError.find("line 3:"), std::string::npos)
      << interpreterError;

  SetSource("meta define i64 @dead() {\nentry:\n  unreachable\n}\n");
  host.Functions["dead"] = define("dead");
  auto dead = interpreter.evaluate("dead");
  ASSERT_FALSE(static_cast<bool>(dead));
  std::string deadError = llvm::toString(dead.takeError());
  EXPECT_NE(deadError.find("unreachable"), std::string::npos) << deadError;

  SetSource("meta define i64 @badblock() {\nentry:\n  br label %missing\n}\n");
  host.Functions["badblock"] = define("badblock");
  auto badBlock = interpreter.evaluate("badblock");
  ASSERT_FALSE(static_cast<bool>(badBlock));
  std::string badBlockError = llvm::toString(badBlock.takeError());
  EXPECT_NE(badBlockError.find("unknown block"), std::string::npos)
      << badBlockError;

  JITState jit;
  ASSERT_TRUE(jit.valid);
  auto missing = jit.JIT->lookup("missing_symbol");
  ASSERT_FALSE(static_cast<bool>(missing));
  std::string jitError = llvm::toString(missing.takeError());
  EXPECT_FALSE(jitError.empty());
}

TEST_F(ParityTest, FloatingArithmeticAndComparisonMatchJIT) {
  struct BinaryCase {
    const char *Name;
    unsigned Opcode;
    int64_t A;
    int64_t B;
  };
  const BinaryCase binaryCases[] = {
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
  const char *predicates[] = {"false", "oeq", "ogt", "oge", "olt", "ole",
                              "one",   "ord", "ueq", "ugt", "uge", "ult",
                              "ule",   "une", "uno", "true"};
  const unsigned predicatesValues[] = {
      llvm::CmpInst::FCMP_FALSE, llvm::CmpInst::FCMP_OEQ,
      llvm::CmpInst::FCMP_OGT,   llvm::CmpInst::FCMP_OGE,
      llvm::CmpInst::FCMP_OLT,   llvm::CmpInst::FCMP_OLE,
      llvm::CmpInst::FCMP_ONE,   llvm::CmpInst::FCMP_ORD,
      llvm::CmpInst::FCMP_UEQ,   llvm::CmpInst::FCMP_UGT,
      llvm::CmpInst::FCMP_UGE,   llvm::CmpInst::FCMP_ULT,
      llvm::CmpInst::FCMP_ULE,   llvm::CmpInst::FCMP_UNE,
      llvm::CmpInst::FCMP_UNO,   llvm::CmpInst::FCMP_TRUE};

  JITState jit;
  ASSERT_TRUE(jit.valid);
  builder::Builder &builder = *jit.Builder;
  builder::Handle i64 = builder.integerType(64);
  builder::Handle f64 = builder.floatType(3);
  builder::Handle fnType = builder.functionType(i64, {i64, i64});

  struct Built {
    std::string Name;
    int64_t A;
    int64_t B;
    int64_t Expected;
  };
  llvm::SmallVector<Built, 0> built;

  for (const BinaryCase &testCase : binaryCases) {
    SetSource(std::string("meta define i64 @") + testCase.Name +
              "(i64 %a, i64 %b) {\nentry:\n"
              "  %x = bitcast i64 %a to double\n"
              "  %y = bitcast i64 %b to double\n" +
              "  %r = " + testCase.Name + " double %x, %y\n" +
              "  %o = bitcast double %r to i64\n  ret i64 %o\n}\n");
    auto interpreted =
        evaluateInterpreter(testCase.Name, {testCase.A, testCase.B});
    ASSERT_TRUE(interpreted.has_value()) << testCase.Name;

    builder::Handle function = builder.function(fnType, testCase.Name);
    builder::Handle entry = builder.block(function, "entry");
    builder::Handle a = builder.parameter(entry, i64, "a");
    builder::Handle b = builder.parameter(entry, i64, "b");
    builder::Handle x = builder.cast(llvm::Instruction::BitCast, entry, a, f64);
    builder::Handle y = builder.cast(llvm::Instruction::BitCast, entry, b, f64);
    builder::Handle operands[] = {x, y};
    builder::Handle result =
        builder.instruction(testCase.Opcode, entry, operands, f64, "r");
    ASSERT_NE(result, builder::InvalidHandle) << testCase.Name;
    builder::Handle out =
        builder.cast(llvm::Instruction::BitCast, entry, result, i64);
    EXPECT_EQ(builder.ret(entry, out), builder::InvalidHandle);
    built.push_back({testCase.Name, testCase.A, testCase.B, *interpreted});
  }

  struct CompareCase {
    std::string Name;
    unsigned Predicate;
    int64_t A;
    int64_t B;
  };
  llvm::SmallVector<CompareCase, 0> compareCases;
  for (unsigned i = 0; i != 16; ++i) {
    SetSource(std::string("meta define i64 @fcmp_") + predicates[i] +
              "(i64 %a, i64 %b) {\nentry:\n"
              "  %x = bitcast i64 %a to double\n"
              "  %y = bitcast i64 %b to double\n"
              "  %c = fcmp " +
              predicates[i] +
              " double %x, %y\n"
              "  %r = zext i1 %c to i64\n  ret i64 %r\n}\n");
    std::string name = std::string("fcmp_") + predicates[i];
    auto interpreted =
        evaluateInterpreter(name, {0x3ff0000000000000ll, 0x4000000000000000ll});
    ASSERT_TRUE(interpreted.has_value()) << name;

    builder::Handle function = builder.function(fnType, name);
    builder::Handle entry = builder.block(function, "entry");
    builder::Handle a = builder.parameter(entry, i64, "a");
    builder::Handle b = builder.parameter(entry, i64, "b");
    builder::Handle x = builder.cast(llvm::Instruction::BitCast, entry, a, f64);
    builder::Handle y = builder.cast(llvm::Instruction::BitCast, entry, b, f64);
    builder::Handle compare = builder.fcmp(predicatesValues[i], entry, x, y);
    builder::Handle out =
        builder.cast(llvm::Instruction::ZExt, entry, compare, i64);
    EXPECT_EQ(builder.ret(entry, out), builder::InvalidHandle);
    built.push_back(
        {name, 0x3ff0000000000000ll, 0x4000000000000000ll, *interpreted});
    compareCases.push_back(
        {name, i, 0x3ff0000000000000ll, 0x4000000000000000ll});
  }

  // NaN exercises the unordered predicates.
  SetSource("meta define i64 @fcmp_nan(i64 %a, i64 %b) {\nentry:\n"
            "  %x = bitcast i64 %a to double\n"
            "  %y = bitcast i64 %b to double\n"
            "  %c = fcmp uno double %x, %y\n"
            "  %r = zext i1 %c to i64\n  ret i64 %r\n}\n");
  auto nanInterpreted = evaluateInterpreter(
      "fcmp_nan", {0x3ff0000000000000ll, 0x7ff8000000000000ll});
  ASSERT_TRUE(nanInterpreted.has_value());
  builder::Handle nanFunction = builder.function(fnType, "fcmp_nan");
  builder::Handle nanEntry = builder.block(nanFunction, "entry");
  builder::Handle nanA = builder.parameter(nanEntry, i64, "a");
  builder::Handle nanB = builder.parameter(nanEntry, i64, "b");
  builder::Handle nanX =
      builder.cast(llvm::Instruction::BitCast, nanEntry, nanA, f64);
  builder::Handle nanY =
      builder.cast(llvm::Instruction::BitCast, nanEntry, nanB, f64);
  builder::Handle nanCmp =
      builder.fcmp(llvm::CmpInst::FCMP_UNO, nanEntry, nanX, nanY);
  builder::Handle nanOut =
      builder.cast(llvm::Instruction::ZExt, nanEntry, nanCmp, i64);
  EXPECT_EQ(builder.ret(nanEntry, nanOut), builder::InvalidHandle);
  built.push_back({"fcmp_nan", 0x3ff0000000000000ll, 0x7ff8000000000000ll,
                   *nanInterpreted});

  // fneg is a unary floating operation.
  SetSource("meta define i64 @fneg(i64 %a) {\nentry:\n"
            "  %x = bitcast i64 %a to double\n"
            "  %r = fneg double %x\n"
            "  %o = bitcast double %r to i64\n  ret i64 %o\n}\n");
  auto negInterpreted = evaluateInterpreter("fneg", {0x3ff0000000000000ll});
  ASSERT_TRUE(negInterpreted.has_value());
  builder::Handle negType = builder.functionType(i64, {i64});
  builder::Handle negFunction = builder.function(negType, "fneg");
  builder::Handle negEntry = builder.block(negFunction, "entry");
  builder::Handle negArg = builder.parameter(negEntry, i64, "a");
  builder::Handle negValue =
      builder.cast(llvm::Instruction::BitCast, negEntry, negArg, f64);
  builder::Handle negated = builder.fneg(negEntry, negValue);
  builder::Handle negOut =
      builder.cast(llvm::Instruction::BitCast, negEntry, negated, i64);
  EXPECT_EQ(builder.ret(negEntry, negOut), builder::InvalidHandle);
  built.push_back({"fneg", 0x3ff0000000000000ll, 0, *negInterpreted});
  (void)compareCases;

  std::string error;
  ASSERT_TRUE(builder.verify(error)) << error;
  ASSERT_FALSE(jit.JIT->addModule(builder.takeModule()));
  for (const Built &entry : built) {
    auto result = jit.JIT->callInt(entry.Name, {entry.A, entry.B});
    ASSERT_TRUE(static_cast<bool>(result)) << entry.Name;
    EXPECT_EQ(*result, entry.Expected) << entry.Name;
  }
}

TEST_F(ParityTest, CompleteCastsMatchJIT) {
  struct CastCase {
    const char *Name;
    const char *Body;
    int64_t Input;
    int64_t Expected;
  };
  const CastCase cases[] = {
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

  JITState jit;
  ASSERT_TRUE(jit.valid);
  builder::Builder &builder = *jit.Builder;
  builder::Handle i32 = builder.integerType(32);
  builder::Handle i64 = builder.integerType(64);
  builder::Handle f32 = builder.floatType(2);
  builder::Handle f64 = builder.floatType(3);
  builder::Handle ptr = builder.pointerType(0);
  builder::Handle ptr1 = builder.pointerType(1);
  builder::Handle fnType = builder.functionType(i64, {i64});

  struct Built {
    std::string Name;
    int64_t Input;
    int64_t Expected;
  };
  llvm::SmallVector<Built, 0> built;

  auto addFunction = [&](llvm::StringRef name,
                         llvm::function_ref<builder::Handle(
                             builder::Handle block, builder::Handle argument)>
                             body) {
    builder::Handle function = builder.function(fnType, name);
    builder::Handle entry = builder.block(function, "entry");
    builder::Handle argument = builder.parameter(entry, i64, "x");
    builder::Handle result = body(entry, argument);
    EXPECT_EQ(builder.ret(entry, result), builder::InvalidHandle);
    return function;
  };

  addFunction(
      "trunc_zext", [&](builder::Handle block, builder::Handle argument) {
        builder::Handle truncated =
            builder.cast(llvm::Instruction::Trunc, block, argument, i32);
        return builder.cast(llvm::Instruction::ZExt, block, truncated, i64);
      });
  addFunction("sext", [&](builder::Handle block, builder::Handle argument) {
    builder::Handle truncated =
        builder.cast(llvm::Instruction::Trunc, block, argument, i32);
    return builder.cast(llvm::Instruction::SExt, block, truncated, i64);
  });
  addFunction(
      "fptrunc_fpext", [&](builder::Handle block, builder::Handle argument) {
        builder::Handle value =
            builder.cast(llvm::Instruction::BitCast, block, argument, f64);
        builder::Handle truncated =
            builder.cast(llvm::Instruction::FPTrunc, block, value, f32);
        builder::Handle extended =
            builder.cast(llvm::Instruction::FPExt, block, truncated, f64);
        return builder.cast(llvm::Instruction::BitCast, block, extended, i64);
      });
  addFunction("fptoui", [&](builder::Handle block, builder::Handle argument) {
    builder::Handle value =
        builder.cast(llvm::Instruction::BitCast, block, argument, f64);
    return builder.cast(llvm::Instruction::FPToUI, block, value, i64);
  });
  addFunction("fptosi", [&](builder::Handle block, builder::Handle argument) {
    builder::Handle value =
        builder.cast(llvm::Instruction::BitCast, block, argument, f64);
    return builder.cast(llvm::Instruction::FPToSI, block, value, i64);
  });
  addFunction("uitofp", [&](builder::Handle block, builder::Handle argument) {
    builder::Handle value =
        builder.cast(llvm::Instruction::UIToFP, block, argument, f64);
    return builder.cast(llvm::Instruction::BitCast, block, value, i64);
  });
  addFunction("sitofp", [&](builder::Handle block, builder::Handle argument) {
    builder::Handle value =
        builder.cast(llvm::Instruction::SIToFP, block, argument, f64);
    return builder.cast(llvm::Instruction::BitCast, block, value, i64);
  });
  addFunction("ptrtoint_inttoptr", [&](builder::Handle block,
                                       builder::Handle argument) {
    builder::Handle value =
        builder.cast(llvm::Instruction::IntToPtr, block, argument, ptr);
    return builder.cast(llvm::Instruction::PtrToInt, block, value, i64);
  });
  addFunction(
      "ptrtoaddr", [&](builder::Handle block, builder::Handle argument) {
        builder::Handle value =
            builder.cast(llvm::Instruction::IntToPtr, block, argument, ptr);
        return builder.cast(llvm::Instruction::PtrToAddr, block, value, i64);
      });
  addFunction(
      "addrspacecast", [&](builder::Handle block, builder::Handle argument) {
        builder::Handle value =
            builder.cast(llvm::Instruction::IntToPtr, block, argument, ptr);
        builder::Handle casted =
            builder.cast(llvm::Instruction::AddrSpaceCast, block, value, ptr1);
        builder::Handle back =
            builder.cast(llvm::Instruction::AddrSpaceCast, block, casted, ptr);
        return builder.cast(llvm::Instruction::PtrToInt, block, back, i64);
      });
  addFunction("bitcast_roundtrip", [&](builder::Handle block,
                                       builder::Handle argument) {
    builder::Handle value =
        builder.cast(llvm::Instruction::BitCast, block, argument, f64);
    return builder.cast(llvm::Instruction::BitCast, block, value, i64);
  });

  for (const CastCase &testCase : cases) {
    SetSource(std::string("meta define i64 @") + testCase.Name +
              "(i64 %x) {\nentry:\n" + testCase.Body + "  ret i64 %r\n}\n");
    auto interpreted = evaluateInterpreter(testCase.Name, {testCase.Input});
    ASSERT_TRUE(interpreted.has_value()) << testCase.Name;
    EXPECT_EQ(*interpreted, testCase.Expected) << testCase.Name;
    built.push_back({testCase.Name, testCase.Input, *interpreted});
  }

  std::string error;
  ASSERT_TRUE(builder.verify(error)) << error;
  ASSERT_FALSE(jit.JIT->addModule(builder.takeModule()));
  for (const Built &entry : built) {
    auto result = jit.JIT->callInt(entry.Name, {entry.Input});
    ASSERT_TRUE(static_cast<bool>(result)) << entry.Name;
    EXPECT_EQ(*result, entry.Expected) << entry.Name;
  }
}

TEST_F(ParityTest, SwitchAndIndirectBranchMatchJIT) {
  SetSource("meta define i64 @switch_value(i64 %x) {\nentry:\n"
            "  switch i64 %x, label %d [ i64 1, label %a, i64 2, label %b ]\n"
            "a:\n  ret i64 10\nb:\n  ret i64 20\nd:\n  ret i64 30\n}\n"
            "meta define i64 @indirect(i64 %c) {\nentry:\n"
            "  %p = select i1 %c, ptr blockaddress(@indirect, %a), "
            "ptr blockaddress(@indirect, %b)\n"
            "  indirectbr ptr %p, [label %a, label %b]\n"
            "a:\n  ret i64 11\nb:\n  ret i64 22\n}\n");
  auto switchOne = evaluateInterpreter("switch_value", {1});
  auto switchTwo = evaluateInterpreter("switch_value", {2});
  auto switchDefault = evaluateInterpreter("switch_value", {3});
  auto indirectA = evaluateInterpreter("indirect", {1});
  auto indirectB = evaluateInterpreter("indirect", {0});
  ASSERT_TRUE(switchOne && switchTwo && switchDefault && indirectA &&
              indirectB);
  EXPECT_EQ(*switchOne, 10);
  EXPECT_EQ(*switchTwo, 20);
  EXPECT_EQ(*switchDefault, 30);
  EXPECT_EQ(*indirectA, 11);
  EXPECT_EQ(*indirectB, 22);

  JITState jit;
  ASSERT_TRUE(jit.valid);
  builder::Builder &builder = *jit.Builder;
  builder::Handle i64 = builder.integerType(64);
  builder::Handle fnType = builder.functionType(i64, {i64});

  builder::Handle switchFunction = builder.function(fnType, "switch_value");
  builder::Handle switchEntry = builder.block(switchFunction, "entry");
  builder::Handle switchArg = builder.parameter(switchEntry, i64, "x");
  builder::Handle caseOne = builder.block(switchFunction, "a");
  builder::Handle caseTwo = builder.block(switchFunction, "b");
  builder::Handle caseDefault = builder.block(switchFunction, "d");
  builder::Handle one = builder.constantInteger(i64, 1);
  builder::Handle two = builder.constantInteger(i64, 2);
  builder::Handle values[] = {one, two};
  builder::Handle blocks[] = {caseOne, caseTwo};
  ASSERT_NE(
      builder.switchInst(switchEntry, switchArg, caseDefault, values, blocks),
      builder::InvalidHandle);
  builder::Handle ten = builder.constantInteger(i64, 10);
  builder::Handle twenty = builder.constantInteger(i64, 20);
  builder::Handle thirty = builder.constantInteger(i64, 30);
  EXPECT_EQ(builder.ret(caseOne, ten), builder::InvalidHandle);
  EXPECT_EQ(builder.ret(caseTwo, twenty), builder::InvalidHandle);
  EXPECT_EQ(builder.ret(caseDefault, thirty), builder::InvalidHandle);

  builder::Handle indirectFunction = builder.function(fnType, "indirect");
  builder::Handle indirectEntry = builder.block(indirectFunction, "entry");
  builder::Handle indirectBlockA = builder.block(indirectFunction, "a");
  builder::Handle indirectBlockB = builder.block(indirectFunction, "b");
  builder::Handle indirectArg = builder.parameter(indirectEntry, i64, "c");
  builder::Handle zero = builder.constantInteger(i64, 0);
  builder::Handle condition =
      builder.icmp(llvm::CmpInst::ICMP_NE, indirectEntry, indirectArg, zero);
  builder::Handle addressA =
      builder.constantBlockAddress(indirectFunction, indirectBlockA);
  builder::Handle addressB =
      builder.constantBlockAddress(indirectFunction, indirectBlockB);
  builder::Handle address =
      builder.select(indirectEntry, condition, addressA, addressB);
  builder::Handle destinations[] = {indirectBlockA, indirectBlockB};
  ASSERT_NE(builder.indirectBr(indirectEntry, address, destinations),
            builder::InvalidHandle);
  builder::Handle eleven = builder.constantInteger(i64, 11);
  builder::Handle twentyTwo = builder.constantInteger(i64, 22);
  EXPECT_EQ(builder.ret(indirectBlockA, eleven), builder::InvalidHandle);
  EXPECT_EQ(builder.ret(indirectBlockB, twentyTwo), builder::InvalidHandle);

  std::string error;
  ASSERT_TRUE(builder.verify(error)) << error;
  ASSERT_FALSE(jit.JIT->addModule(builder.takeModule()));
  auto jitSwitchOne = jit.JIT->callInt("switch_value", {1});
  auto jitSwitchTwo = jit.JIT->callInt("switch_value", {2});
  auto jitSwitchDefault = jit.JIT->callInt("switch_value", {3});
  auto jitIndirectA = jit.JIT->callInt("indirect", {1});
  auto jitIndirectB = jit.JIT->callInt("indirect", {0});
  ASSERT_TRUE(static_cast<bool>(jitSwitchOne));
  ASSERT_TRUE(static_cast<bool>(jitSwitchTwo));
  ASSERT_TRUE(static_cast<bool>(jitSwitchDefault));
  ASSERT_TRUE(static_cast<bool>(jitIndirectA));
  ASSERT_TRUE(static_cast<bool>(jitIndirectB));
  EXPECT_EQ(*jitSwitchOne, *switchOne);
  EXPECT_EQ(*jitSwitchTwo, *switchTwo);
  EXPECT_EQ(*jitSwitchDefault, *switchDefault);
  EXPECT_EQ(*jitIndirectA, *indirectA);
  EXPECT_EQ(*jitIndirectB, *indirectB);
}

TEST_F(ParityTest, IntegerComparisonsSelectGepAndShuffleMatchJIT) {
  const char *predicates[] = {"eq",  "ne",  "ugt", "uge", "ult",
                              "ule", "sgt", "sge", "slt", "sle"};
  const unsigned predicateValues[] = {
      llvm::CmpInst::ICMP_EQ,  llvm::CmpInst::ICMP_NE,  llvm::CmpInst::ICMP_UGT,
      llvm::CmpInst::ICMP_UGE, llvm::CmpInst::ICMP_ULT, llvm::CmpInst::ICMP_ULE,
      llvm::CmpInst::ICMP_SGT, llvm::CmpInst::ICMP_SGE, llvm::CmpInst::ICMP_SLT,
      llvm::CmpInst::ICMP_SLE};

  SetSource("meta define i64 @helper(i64 %a, i64 %b) {\nentry:\n"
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

  host.Functions["helper"] = define("helper");
  auto selectSmall = evaluateInterpreter("select_value", {1, 2});
  auto selectLarge = evaluateInterpreter("select_value", {2, 1});
  auto gep = evaluateInterpreter("gep_value", {2});
  auto multi = evaluateInterpreter("multi_call", {20, 22});
  auto shuffle = evaluateInterpreter("shuffle", {0});
  ASSERT_TRUE(selectSmall && selectLarge && gep && multi && shuffle);
  EXPECT_EQ(*selectSmall, 10);
  EXPECT_EQ(*selectLarge, 20);
  EXPECT_EQ(*gep, 42);
  EXPECT_EQ(*multi, 42);
  EXPECT_EQ(*shuffle, 40);

  JITState jit;
  ASSERT_TRUE(jit.valid);
  builder::Builder &builder = *jit.Builder;
  builder::Handle i64 = builder.integerType(64);
  builder::Handle i8 = builder.integerType(8);
  builder::Handle i32 = builder.integerType(32);
  builder::Handle fnType = builder.functionType(i64, {i64, i64});
  builder::Handle unaryType = builder.functionType(i64, {i64});

  struct CompareCase {
    std::string Name;
    unsigned Predicate;
    int64_t A;
    int64_t B;
    int64_t Expected;
  };
  llvm::SmallVector<CompareCase, 0> compares;
  for (unsigned i = 0; i != 10; ++i) {
    std::string name = std::string("icmp_") + predicates[i];
    SetSource(std::string("meta define i64 @") + name +
              "(i64 %a, i64 %b) {\nentry:\n  %c = icmp " + predicates[i] +
              " i64 %a, %b\n  %r = zext i1 %c to i64\n  ret i64 %r\n}\n");
    auto interpreted = evaluateInterpreter(name, {1, 2});
    ASSERT_TRUE(interpreted.has_value()) << name;
    builder::Handle function = builder.function(fnType, name);
    builder::Handle entry = builder.block(function, "entry");
    builder::Handle a = builder.parameter(entry, i64, "a");
    builder::Handle b = builder.parameter(entry, i64, "b");
    builder::Handle compare = builder.icmp(predicateValues[i], entry, a, b);
    builder::Handle out =
        builder.cast(llvm::Instruction::ZExt, entry, compare, i64);
    EXPECT_EQ(builder.ret(entry, out), builder::InvalidHandle);
    compares.push_back({name, predicateValues[i], 1, 2, *interpreted});
  }

  builder::Handle helper = builder.function(fnType, "helper");
  builder::Handle helperEntry = builder.block(helper, "entry");
  builder::Handle helperA = builder.parameter(helperEntry, i64, "a");
  builder::Handle helperB = builder.parameter(helperEntry, i64, "b");
  builder::Handle helperOperands[] = {helperA, helperB};
  builder::Handle helperSum = builder.instruction(
      llvm::Instruction::Add, helperEntry, helperOperands, i64, "r");
  EXPECT_EQ(builder.ret(helperEntry, helperSum), builder::InvalidHandle);

  builder::Handle selectFunction = builder.function(fnType, "select_value");
  builder::Handle selectEntry = builder.block(selectFunction, "entry");
  builder::Handle selectA = builder.parameter(selectEntry, i64, "a");
  builder::Handle selectB = builder.parameter(selectEntry, i64, "b");
  builder::Handle selectCondition =
      builder.icmp(llvm::CmpInst::ICMP_SLT, selectEntry, selectA, selectB);
  builder::Handle selectTen = builder.constantInteger(i64, 10);
  builder::Handle selectTwenty = builder.constantInteger(i64, 20);
  builder::Handle selected =
      builder.select(selectEntry, selectCondition, selectTen, selectTwenty);
  EXPECT_EQ(builder.ret(selectEntry, selected), builder::InvalidHandle);

  builder::Handle gepFunction = builder.function(unaryType, "gep_value");
  builder::Handle gepEntry = builder.block(gepFunction, "entry");
  builder::Handle gepArg = builder.parameter(gepEntry, i64, "x");
  builder::Handle arrayType = builder.arrayType(i8, 4);
  builder::Handle slot = builder.createAlloca(gepEntry, arrayType);
  builder::Handle indices[] = {builder.constantInteger(i64, 0), gepArg};
  builder::Handle element = builder.gep(gepEntry, arrayType, slot, indices);
  builder::Handle fortyTwo = builder.constantInteger(i8, 42);
  builder::Handle storeOperands[] = {fortyTwo, element};
  EXPECT_EQ(builder.instruction(llvm::Instruction::Store, gepEntry,
                                storeOperands, builder::InvalidHandle),
            builder::InvalidHandle);
  builder::Handle loaded = builder.load(gepEntry, i8, element);
  builder::Handle extended =
      builder.cast(llvm::Instruction::ZExt, gepEntry, loaded, i64);
  EXPECT_EQ(builder.ret(gepEntry, extended), builder::InvalidHandle);

  builder::Handle multiFunction = builder.function(fnType, "multi_call");
  builder::Handle multiEntry = builder.block(multiFunction, "entry");
  builder::Handle multiA = builder.parameter(multiEntry, i64, "a");
  builder::Handle multiB = builder.parameter(multiEntry, i64, "b");
  builder::Handle callArgs[] = {multiA, multiB};
  builder::Handle called = builder.call(multiEntry, helper, callArgs);
  EXPECT_EQ(builder.ret(multiEntry, called), builder::InvalidHandle);

  builder::Handle shuffleType = builder.vectorType(i64, 2);
  builder::Handle shuffleFunction = builder.function(unaryType, "shuffle");
  builder::Handle shuffleEntry = builder.block(shuffleFunction, "entry");
  builder::Handle shuffleArg = builder.parameter(shuffleEntry, i64, "x");
  (void)shuffleArg;
  builder::Handle vectorA =
      builder.constantVector(shuffleType, {builder.constantInteger(i64, 10),
                                           builder.constantInteger(i64, 20)});
  builder::Handle vectorB =
      builder.constantVector(shuffleType, {builder.constantInteger(i64, 30),
                                           builder.constantInteger(i64, 40)});
  builder::Handle mask =
      builder.constantVector(shuffleType, {builder.constantInteger(i64, 3),
                                           builder.constantInteger(i64, 0)});
  builder::Handle shuffled =
      builder.shuffleVector(shuffleEntry, vectorA, vectorB, mask);
  builder::Handle zeroIndex = builder.constantInteger(i32, 0);
  builder::Handle extracted =
      builder.extractElement(shuffleEntry, shuffled, zeroIndex);
  EXPECT_EQ(builder.ret(shuffleEntry, extracted), builder::InvalidHandle);

  std::string error;
  ASSERT_TRUE(builder.verify(error)) << error;
  ASSERT_FALSE(jit.JIT->addModule(builder.takeModule()));

  // Re-evaluate every icmp predicate through both execution engines.
  for (const CompareCase &entry : compares) {
    auto result = jit.JIT->callInt(entry.Name, {entry.A, entry.B});
    ASSERT_TRUE(static_cast<bool>(result)) << entry.Name;
    EXPECT_EQ(*result, entry.Expected) << entry.Name;
  }
  auto jitSelectSmall = jit.JIT->callInt("select_value", {1, 2});
  auto jitSelectLarge = jit.JIT->callInt("select_value", {2, 1});
  auto jitGep = jit.JIT->callInt("gep_value", {2});
  auto jitMulti = jit.JIT->callInt("multi_call", {20, 22});
  auto jitShuffle = jit.JIT->callInt("shuffle", {0});
  ASSERT_TRUE(static_cast<bool>(jitSelectSmall));
  ASSERT_TRUE(static_cast<bool>(jitSelectLarge));
  ASSERT_TRUE(static_cast<bool>(jitGep));
  ASSERT_TRUE(static_cast<bool>(jitMulti));
  ASSERT_TRUE(static_cast<bool>(jitShuffle));
  EXPECT_EQ(*jitSelectSmall, *selectSmall);
  EXPECT_EQ(*jitSelectLarge, *selectLarge);
  EXPECT_EQ(*jitGep, *gep);
  EXPECT_EQ(*jitMulti, *multi);
  EXPECT_EQ(*jitShuffle, *shuffle);
}

} // namespace
