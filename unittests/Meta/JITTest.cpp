// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/JIT.h"
#include "pllvm/IR/Builder.h"
#include "pllvm/IR/BuilderABI.h"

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
