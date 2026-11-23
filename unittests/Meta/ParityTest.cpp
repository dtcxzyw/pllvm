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

  JITState jit;
  ASSERT_TRUE(jit.valid);
  auto missing = jit.JIT->lookup("missing_symbol");
  ASSERT_FALSE(static_cast<bool>(missing));
  std::string jitError = llvm::toString(missing.takeError());
  EXPECT_FALSE(jitError.empty());
}

} // namespace
