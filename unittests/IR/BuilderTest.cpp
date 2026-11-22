// SPDX-License-Identifier: Apache-2.0
#include "pllvm/IR/Builder.h"
#include "pllvm/IR/BuilderABI.h"

#include "llvm/IR/Instruction.h"
#include "llvm/IR/LLVMContext.h"
#include "gtest/gtest.h"

using namespace pllvm::builder;

TEST(Builder, BuildsAndVerifiesAFunction) {
  llvm::LLVMContext context;
  Builder builder(context, "builder-test");
  Handle i64 = builder.integerType(64);
  ASSERT_NE(i64, InvalidHandle);
  Handle params[] = {i64, i64};
  Handle functionType = builder.functionType(i64, params);
  ASSERT_NE(functionType, InvalidHandle);
  Handle function = builder.function(functionType, "add");
  ASSERT_NE(function, InvalidHandle);
  Handle block = builder.block(function, "entry");
  ASSERT_NE(block, InvalidHandle);
  Handle lhs = builder.parameter(block, i64, "lhs");
  Handle rhs = builder.parameter(block, i64, "rhs");
  ASSERT_NE(lhs, InvalidHandle);
  ASSERT_NE(rhs, InvalidHandle);
  Handle sum = builder.add(block, lhs, rhs, "sum");
  ASSERT_NE(sum, InvalidHandle);
  ASSERT_EQ(builder.ret(block, sum), InvalidHandle);
  std::string error;
  EXPECT_TRUE(builder.verify(error)) << error;
  EXPECT_NE(builder.print().find("add i64"), std::string::npos);
  Handle nounwind = builder.attributeEnum("nounwind");
  ASSERT_NE(nounwind, InvalidHandle);
  EXPECT_TRUE(builder.addFunctionAttribute(function, nounwind));
  Handle flag = builder.metadataInteger(7);
  ASSERT_NE(flag, InvalidHandle);
  EXPECT_TRUE(builder.addModuleFlag(flag, "pllvm.test", 7 /* Max */));
  EXPECT_EQ(builder.functionName(function), "add");
  std::string error2;
  EXPECT_TRUE(builder.verify(error2)) << error2;
  EXPECT_TRUE(builder.eraseFunction(function));
}

TEST(Builder, InvalidHandlesProduceErrors) {
  llvm::LLVMContext context;
  Builder builder(context, "builder-error");
  EXPECT_EQ(builder.add(0, 0, 0), InvalidHandle);
  EXPECT_FALSE(builder.lastError().empty());
  builder.clearError();
  EXPECT_TRUE(builder.lastError().empty());
}

TEST(Builder, CAbiUsesStringsAndHandleLists) {
  void *raw = pllvm_builder_create("c-api", 5, nullptr, 0);
  ASSERT_NE(raw, nullptr);
  Handle module = pllvm_builder_module(raw);
  EXPECT_NE(module, InvalidHandle);
  Handle i64 = pllvm_builder_integer_type(raw, 64);
  ASSERT_NE(i64, InvalidHandle);
  uint64_t params[] = {i64, i64};
  Handle functionType = pllvm_builder_function_type(raw, i64, params, 2, 0);
  ASSERT_NE(functionType, InvalidHandle);
  Handle function = pllvm_builder_function(raw, functionType, "add", 3, 0);
  ASSERT_NE(function, InvalidHandle);
  Handle block = pllvm_builder_block(raw, function, "entry", 5);
  ASSERT_NE(block, InvalidHandle);
  Handle lhs = pllvm_builder_param(raw, block, i64, "lhs", 3);
  Handle rhs = pllvm_builder_param(raw, block, i64, "rhs", 3);
  ASSERT_NE(lhs, InvalidHandle);
  ASSERT_NE(rhs, InvalidHandle);
  uint64_t operands[] = {lhs, rhs};
  Handle sum = pllvm_builder_instruction(raw, llvm::Instruction::Add, block,
                                         operands, 2, i64);
  ASSERT_NE(sum, InvalidHandle);
  (void)pllvm_builder_ret(raw, block, sum);
  EXPECT_EQ(pllvm_builder_verify(raw), 1);
  pllvm_builder_destroy(raw);
}
