// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/JIT.h"
#include "pllvm/IR/Builder.h"
#include "pllvm/IR/BuilderABI.h"

#include "pllvm/Syntax/TokenKinds.h"

#include "llvm/IR/InstrTypes.h"

#include "gtest/gtest.h"

using namespace pllvm;

namespace {

struct JITContext {
  std::unique_ptr<meta::JIT> JIT;
  std::unique_ptr<builder::Builder> Builder;

  JITContext() {
    auto jitOrErr = meta::JIT::create();
    if (!jitOrErr)
      return;
    JIT = std::move(*jitOrErr);
    Builder = std::make_unique<builder::Builder>(JIT->getContext(), "jit-test");
    Builder->setCurrent();
  }
};

} // namespace

TEST(JIT, BuildsAndRunsAFunction) {
  JITContext state;
  ASSERT_NE(state.JIT, nullptr);
  ASSERT_NE(state.Builder, nullptr);
  builder::Builder &builder = *state.Builder;
  builder::Handle i64 = builder.integerType(64);
  builder::Handle params[] = {i64, i64};
  builder::Handle type = builder.functionType(i64, params);
  builder::Handle function = builder.function(type, "add");
  builder::Handle block = builder.block(function, "entry");
  builder::Handle lhs = builder.parameter(block, i64, "lhs");
  builder::Handle rhs = builder.parameter(block, i64, "rhs");
  builder::Handle sum = builder.add(block, lhs, rhs);
  builder.ret(block, sum);
  std::string error;
  ASSERT_TRUE(builder.verify(error)) << error;
  ASSERT_FALSE(state.JIT->addModule(builder.takeModule()));
  auto result = state.JIT->callInt("add", {40, 2});
  if (!result) {
    ADD_FAILURE() << llvm::toString(result.takeError());
    return;
  }
  EXPECT_EQ(*result, 42);
}

TEST(JIT, BuilderAbiSymbolsAreCallable) {
  JITContext state;
  ASSERT_NE(state.JIT, nullptr);
  builder::Builder &builder = *state.Builder;
  builder::Handle i64 = builder.integerType(64);
  builder::Handle type =
      builder.functionType(i64, llvm::ArrayRef<builder::Handle>());
  builder::Handle declaration = builder.function(type, "pllvm.current_module");
  builder::Handle function = builder.function(type, "has_module");
  builder::Handle block = builder.block(function, "entry");
  builder::Handle value = builder.call(block, declaration, {});
  builder.ret(block, value);
  std::string error;
  ASSERT_TRUE(builder.verify(error)) << error;
  ASSERT_FALSE(state.JIT->addModule(builder.takeModule()));
  auto result = state.JIT->callInt("has_module", {});
  if (!result) {
    ADD_FAILURE() << llvm::toString(result.takeError());
    return;
  }
  EXPECT_NE(*result, 0);
}

TEST(JIT, ErrorIntrinsicAbortsAJITCall) {
  JITContext state;
  ASSERT_NE(state.JIT, nullptr);
  builder::Builder &builder = *state.Builder;
  builder::Handle i8 = builder.integerType(8);
  builder::Handle i64 = builder.integerType(64);
  builder::Handle pointer = builder.pointerType();
  builder::Handle arrayType = builder.arrayType(i8, 4);
  builder::Handle message = builder.global(arrayType, "message");
  ASSERT_NE(message, builder::InvalidHandle);
  builder::Handle initializer = builder.constantString(arrayType, "boom");
  ASSERT_TRUE(builder.setGlobalInitializer(message, initializer));

  builder::Handle errorType = builder.functionType(i64, {pointer, i64});
  builder::Handle errorFunction = builder.function(errorType, "pllvm_error", 0);
  builder::Handle functionType =
      builder.functionType(i64, llvm::ArrayRef<builder::Handle>());
  builder::Handle function = builder.function(functionType, "fail");
  builder::Handle block = builder.block(function, "entry");
  builder::Handle length = builder.constantInteger(i64, 4);
  builder::Handle call = builder.call(block, errorFunction, {message, length});
  builder.ret(block, call);

  std::string error;
  ASSERT_TRUE(builder.verify(error)) << error;
  ASSERT_FALSE(state.JIT->addModule(builder.takeModule()));
  auto result = state.JIT->callInt("fail", {});
  EXPECT_FALSE(static_cast<bool>(result));
  if (!result) {
    std::string text = llvm::toString(result.takeError());
    EXPECT_NE(text.find("boom"), std::string::npos) << text;
  }
}

TEST(JIT, ReportsMissingSymbols) {
  JITContext state;
  ASSERT_NE(state.JIT, nullptr);
  auto result = state.JIT->lookup("does_not_exist");
  EXPECT_FALSE(static_cast<bool>(result));
  if (!result)
    llvm::consumeError(result.takeError());
}

TEST(JIT, DebugMetadataReflectionSymbolsAreCallable) {
  JITContext state;
  ASSERT_NE(state.JIT, nullptr);
  builder::Builder &builder = *state.Builder;
  builder::Handle first = builder.metadataString("first");
  builder::Handle second = builder.metadataString("second");
  builder::Handle node = builder.metadataNode({first, second});
  ASSERT_NE(node, builder::InvalidHandle);

  builder::Handle i64 = builder.integerType(64);
  builder::Handle type = builder.functionType(i64, {i64});
  builder::Handle declaration =
      builder.function(type, "pllvm.metadata_operand_count");
  builder::Handle function = builder.function(type, "count_metadata");
  builder::Handle block = builder.block(function, "entry");
  builder::Handle argument = builder.parameter(block, i64, "handle");
  builder::Handle call = builder.call(block, declaration, {argument});
  builder.ret(block, call);

  std::string error;
  ASSERT_TRUE(builder.verify(error)) << error;
  ASSERT_FALSE(state.JIT->addModule(builder.takeModule()));
  auto result =
      state.JIT->callInt("count_metadata", {static_cast<int64_t>(node)});
  if (!result) {
    ADD_FAILURE() << llvm::toString(result.takeError());
    return;
  }
  EXPECT_EQ(*result, 2);
}

TEST(JIT, MetaBuilderAliasesAreCallable) {
  JITContext state;
  ASSERT_NE(state.JIT, nullptr);
  builder::Builder &builder = *state.Builder;
  builder::Handle i32 = builder.integerType(32);
  builder::Handle i64 = builder.integerType(64);
  EXPECT_EQ(pllvm_type_kind(i32), 1u);
  builder::Handle type = builder.functionType(i64, {i64});
  builder::Handle declaration = builder.function(type, "pllvm.meta.type_kind");
  builder::Handle function = builder.function(type, "meta_kind");
  builder::Handle block = builder.block(function, "entry");
  builder::Handle argument = builder.parameter(block, i64, "type");
  builder::Handle call = builder.call(block, declaration, {argument});
  builder.ret(block, call);

  std::string error;
  ASSERT_TRUE(builder.verify(error)) << error;
  auto symbol = state.JIT->lookup("pllvm.meta.type_kind");
  EXPECT_TRUE(static_cast<bool>(symbol));
  if (!symbol)
    llvm::consumeError(symbol.takeError());
  ASSERT_FALSE(state.JIT->addModule(builder.takeModule()));
  auto result = state.JIT->callInt("meta_kind", {static_cast<int64_t>(i32)});
  if (!result) {
    ADD_FAILURE() << llvm::toString(result.takeError());
    return;
  }
  EXPECT_EQ(*result, 1);
}

TEST(JIT, ExecutesSSAAndPhiNodes) {
  JITContext state;
  ASSERT_NE(state.JIT, nullptr);
  builder::Builder &builder = *state.Builder;
  builder::Handle i64 = builder.integerType(64);
  builder::Handle type = builder.functionType(i64, {i64});
  builder::Handle function = builder.function(type, "ssa_phi");
  builder::Handle entry = builder.block(function, "entry");
  builder::Handle loop = builder.block(function, "loop");
  builder::Handle done = builder.block(function, "done");
  builder::Handle argument = builder.parameter(entry, i64, "x");
  builder::Handle zero = builder.constantInteger(i64, 0);
  builder::Handle condition =
      builder.icmp(llvm::CmpInst::ICMP_SGT, entry, argument, zero);
  builder.condBr(entry, condition, loop, done);
  builder::Handle one = builder.constantInteger(i64, 1);
  builder::Handle initial = builder.constantInteger(i64, 0);
  builder::Handle phi = builder.phi(loop, i64, {argument, zero}, {entry, loop});
  builder::Handle sum = builder.add(loop, phi, one);
  builder::Handle more =
      builder.icmp(llvm::CmpInst::ICMP_SLT, loop, sum, argument);
  builder.condBr(loop, more, loop, done);
  builder::Handle result =
      builder.phi(done, i64, {initial, sum}, {entry, loop});
  builder.ret(done, result);
  std::string error;
  ASSERT_TRUE(builder.verify(error)) << error;
  ASSERT_FALSE(state.JIT->addModule(builder.takeModule()));
  auto value = state.JIT->callInt("ssa_phi", {5});
  if (!value) {
    ADD_FAILURE() << llvm::toString(value.takeError());
    return;
  }
  EXPECT_EQ(*value, 6);
}

TEST(JIT, ExecutesAggregateInsertExtract) {
  JITContext state;
  ASSERT_NE(state.JIT, nullptr);
  builder::Builder &builder = *state.Builder;
  builder::Handle i32 = builder.integerType(32);
  builder::Handle pair = builder.structType({i32, i32}, false);
  builder::Handle type = builder.functionType(i32, {i32, i32});
  builder::Handle function = builder.function(type, "aggregate");
  builder::Handle block = builder.block(function, "entry");
  builder::Handle first = builder.parameter(block, i32, "a");
  builder::Handle second = builder.parameter(block, i32, "b");
  builder::Handle zero = builder.constantZero(pair);
  builder::Handle withFirst = builder.insertValue(block, zero, first, 0);
  builder::Handle withBoth = builder.insertValue(block, withFirst, second, 1);
  builder::Handle loadedFirst = builder.extractValue(block, withBoth, 0);
  builder::Handle loadedSecond = builder.extractValue(block, withBoth, 1);
  builder::Handle result = builder.add(block, loadedFirst, loadedSecond);
  builder.ret(block, result);
  std::string error;
  ASSERT_TRUE(builder.verify(error)) << error;
  ASSERT_FALSE(state.JIT->addModule(builder.takeModule()));
  auto value = state.JIT->callInt("aggregate", {19, 23});
  if (!value) {
    ADD_FAILURE() << llvm::toString(value.takeError());
    return;
  }
  EXPECT_EQ(*value, 42);
}

TEST(JIT, CallsHelperFunctions) {
  JITContext state;
  ASSERT_NE(state.JIT, nullptr);
  builder::Builder &builder = *state.Builder;
  builder::Handle i64 = builder.integerType(64);
  builder::Handle type = builder.functionType(i64, {i64, i64});
  builder::Handle helper = builder.function(type, "helper");
  builder::Handle helperBlock = builder.block(helper, "entry");
  builder::Handle a = builder.parameter(helperBlock, i64, "a");
  builder::Handle b = builder.parameter(helperBlock, i64, "b");
  builder::Handle sum = builder.add(helperBlock, a, b);
  builder.ret(helperBlock, sum);
  builder::Handle caller = builder.function(type, "caller");
  builder::Handle callerBlock = builder.block(caller, "entry");
  builder::Handle x = builder.parameter(callerBlock, i64, "x");
  builder::Handle y = builder.parameter(callerBlock, i64, "y");
  builder::Handle call = builder.call(callerBlock, helper, {x, y});
  builder.ret(callerBlock, call);
  std::string error;
  ASSERT_TRUE(builder.verify(error)) << error;
  ASSERT_FALSE(state.JIT->addModule(builder.takeModule()));
  auto value = state.JIT->callInt("caller", {20, 22});
  if (!value) {
    ADD_FAILURE() << llvm::toString(value.takeError());
    return;
  }
  EXPECT_EQ(*value, 42);
}

TEST(JIT, ExecutesRecursion) {
  JITContext state;
  ASSERT_NE(state.JIT, nullptr);
  builder::Builder &builder = *state.Builder;
  builder::Handle i64 = builder.integerType(64);
  builder::Handle type = builder.functionType(i64, {i64});
  builder::Handle function = builder.function(type, "factorial");
  builder::Handle entry = builder.block(function, "entry");
  builder::Handle recurse = builder.block(function, "recurse");
  builder::Handle done = builder.block(function, "done");
  builder::Handle n = builder.parameter(entry, i64, "n");
  builder::Handle one = builder.constantInteger(i64, 1);
  builder::Handle base = builder.icmp(llvm::CmpInst::ICMP_SLE, entry, n, one);
  builder.condBr(entry, base, done, recurse);
  builder.ret(done, one);
  builder::Handle next = builder.sub(recurse, n, one);
  builder::Handle call = builder.call(recurse, function, {next});
  builder::Handle result = builder.mul(recurse, n, call);
  builder.ret(recurse, result);
  std::string error;
  ASSERT_TRUE(builder.verify(error)) << error;
  ASSERT_FALSE(state.JIT->addModule(builder.takeModule()));
  auto value = state.JIT->callInt("factorial", {5});
  if (!value) {
    ADD_FAILURE() << llvm::toString(value.takeError());
    return;
  }
  EXPECT_EQ(*value, 120);
}

TEST(JIT, CallsBuilderFromJITCode) {
  JITContext state;
  ASSERT_NE(state.JIT, nullptr);
  builder::Builder &builder = *state.Builder;
  builder::Handle i64 = builder.integerType(64);
  builder::Handle type = builder.functionType(i64, {i64});
  builder::Handle declaration = builder.function(type, "pllvm.meta.type_kind");
  builder::Handle function = builder.function(type, "type_kind_of");
  builder::Handle block = builder.block(function, "entry");
  builder::Handle argument = builder.parameter(block, i64, "type");
  builder::Handle call = builder.call(block, declaration, {argument});
  builder.ret(block, call);
  builder::Handle i32 = builder.integerType(32);
  std::string error;
  ASSERT_TRUE(builder.verify(error)) << error;
  ASSERT_FALSE(state.JIT->addModule(builder.takeModule()));
  auto value = state.JIT->callInt("type_kind_of", {static_cast<int64_t>(i32)});
  if (!value) {
    ADD_FAILURE() << llvm::toString(value.takeError());
    return;
  }
  EXPECT_EQ(*value, 1);
}

TEST(JIT, ExecutesMetaValueAbi) {
  JITContext state;
  ASSERT_NE(state.JIT, nullptr);
  builder::Builder &builder = *state.Builder;
  builder::Handle i64 = builder.integerType(64);
  builder::Handle boxType = builder.functionType(i64, {i64});
  builder::Handle noArgType = builder.functionType(i64, {});
  builder::Handle box = builder.function(boxType, "pllvm.meta.value_integer");
  builder::Handle query =
      builder.function(boxType, "pllvm.meta.value_integer_data");
  builder::Handle function = builder.function(noArgType, "boxed");
  builder::Handle block = builder.block(function, "entry");
  builder::Handle fortyTwo = builder.constantInteger(i64, 42);
  builder::Handle handle = builder.call(block, box, {fortyTwo});
  builder::Handle result = builder.call(block, query, {handle});
  builder.ret(block, result);
  std::string error;
  ASSERT_TRUE(builder.verify(error)) << error;
  ASSERT_FALSE(state.JIT->addModule(builder.takeModule()));
  auto value = state.JIT->callInt("boxed", {});
  if (!value) {
    ADD_FAILURE() << llvm::toString(value.takeError());
    return;
  }
  EXPECT_EQ(*value, 42);
}

TEST(JIT, ExecutesMetaStringAndQuoteAbi) {
  JITContext state;
  ASSERT_NE(state.JIT, nullptr);
  builder::Builder &builder = *state.Builder;
  builder::Handle i8 = builder.integerType(8);
  builder::Handle i64 = builder.integerType(64);
  builder::Handle arrayType = builder.arrayType(i8, 4);
  builder::Handle text = builder.global(arrayType, "text");
  ASSERT_NE(text, builder::InvalidHandle);
  builder::Handle initializer = builder.constantString(arrayType, "test");
  ASSERT_TRUE(builder.setGlobalInitializer(text, initializer));

  builder::Handle stringType =
      builder.functionType(i64, {builder.pointerType(), i64});
  builder::Handle makeString =
      builder.function(stringType, "pllvm.meta.value_string");
  builder::Handle lengthType = builder.functionType(i64, {i64});
  builder::Handle textLength =
      builder.function(lengthType, "pllvm.meta.value_text_length");
  builder::Handle function = builder.function(lengthType, "string_length");
  builder::Handle block = builder.block(function, "entry");
  builder::Handle four = builder.constantInteger(i64, 4);
  builder::Handle value = builder.call(block, makeString, {text, four});
  builder::Handle length = builder.call(block, textLength, {value});
  builder.ret(block, length);

  builder::Handle quoteBegin = builder.function(
      builder.functionType(i64, {i64}), "pllvm.meta.quote_begin");
  builder::Handle appendType =
      builder.functionType(i64, {i64, i64, builder.pointerType(), i64, i64});
  builder::Handle quoteAppend =
      builder.function(appendType, "pllvm.meta.quote_append");
  builder::Handle quoteSize =
      builder.function(lengthType, "pllvm.meta.quote_size");
  builder::Handle appendFunction = builder.function(lengthType, "append_quote");
  builder::Handle appendBlock = builder.block(appendFunction, "entry");
  builder::Handle zero = builder.constantInteger(i64, 0);
  builder::Handle quote = builder.call(appendBlock, quoteBegin, {zero});
  builder::Handle kind = builder.constantInteger(
      i64, static_cast<uint64_t>(TokenKind::Identifier));
  builder::Handle three = builder.constantInteger(i64, 3);
  builder.call(appendBlock, quoteAppend, {quote, kind, text, three, zero});
  builder::Handle size = builder.call(appendBlock, quoteSize, {quote});
  builder.ret(appendBlock, size);

  std::string error;
  ASSERT_TRUE(builder.verify(error)) << error;
  ASSERT_FALSE(state.JIT->addModule(builder.takeModule()));
  auto stringLength = state.JIT->callInt("string_length", {});
  ASSERT_TRUE(static_cast<bool>(stringLength));
  EXPECT_EQ(*stringLength, 4);
  auto quoteLength = state.JIT->callInt("append_quote", {});
  ASSERT_TRUE(static_cast<bool>(quoteLength));
  EXPECT_EQ(*quoteLength, 1);
}
