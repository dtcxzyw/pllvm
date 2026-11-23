// SPDX-License-Identifier: Apache-2.0
#include "pllvm/IR/Builder.h"
#include "pllvm/IR/BuilderABI.h"

#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Instruction.h"
#include "llvm/IR/Instructions.h"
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

TEST(Builder, CoversInstructionFamiliesAndReflection) {
  llvm::LLVMContext context;
  Builder builder(context, "families");
  Handle i1 = builder.integerType(1);
  Handle i32 = builder.integerType(32);
  Handle i64 = builder.integerType(64);
  Handle doubleType = builder.floatType(3);
  Handle voidType = builder.functionType(i32, {});
  (void)voidType;

  // Memory, GEP, casts, and select.
  Handle functionType = builder.functionType(i32, {});
  Handle memory = builder.function(functionType, "memory");
  Handle block = builder.block(memory, "entry");
  Handle slot = builder.createAlloca(block, i32);
  Handle one = builder.constantInteger(i32, 1);
  builder.store(block, one, slot);
  Handle loaded = builder.load(block, i32, slot);
  Handle wide = builder.cast(llvm::Instruction::SExt, block, loaded, i64);
  Handle truncated = builder.cast(llvm::Instruction::Trunc, block, wide, i32);
  Handle ptr = builder.gep(block, i32, slot, {one});
  Handle condition =
      builder.icmp(llvm::CmpInst::ICMP_EQ, block, truncated, one);
  Handle selected = builder.select(block, condition, truncated, one);
  builder.ret(block, selected);
  EXPECT_TRUE(builder.isValidHandle(slot));
  EXPECT_TRUE(builder.isValidHandle(ptr));
  std::string error;
  EXPECT_TRUE(builder.verify(error)) << error;

  // Control flow, phi, switch, and floating-point operations.
  Handle phiType = builder.functionType(i32, {i1, i32, i32});
  Handle phiFunction = builder.function(phiType, "phi_fn");
  Handle entry = builder.block(phiFunction, "entry");
  Handle left = builder.block(phiFunction, "left");
  Handle right = builder.block(phiFunction, "right");
  Handle join = builder.block(phiFunction, "join");
  Handle arg0 = builder.parameter(entry, i1, "c");
  Handle arg1 = builder.parameter(entry, i32, "a");
  Handle arg2 = builder.parameter(entry, i32, "b");
  builder.condBr(entry, arg0, left, right);
  builder.br(left, join);
  builder.br(right, join);
  Handle phi = builder.phi(join, i32, {arg1, arg2}, {left, right});
  builder.ret(join, phi);
  EXPECT_TRUE(builder.verify(error)) << error;

  Handle switchType = builder.functionType(i32, {i32});
  Handle switchFunction = builder.function(switchType, "switch_fn");
  Handle switchEntry = builder.block(switchFunction, "entry");
  Handle case0 = builder.block(switchFunction, "case0");
  Handle case1 = builder.block(switchFunction, "case1");
  Handle fallback = builder.block(switchFunction, "default");
  Handle switchArg = builder.parameter(switchEntry, i32, "x");
  Handle c0 = builder.constantInteger(i32, 0);
  Handle c1 = builder.constantInteger(i32, 1);
  Handle r0 = builder.constantInteger(i32, 10);
  Handle r1 = builder.constantInteger(i32, 20);
  Handle rd = builder.constantInteger(i32, 30);
  builder.switchInst(switchEntry, switchArg, fallback, {c0, c1},
                     {case0, case1});
  builder.ret(case0, r0);
  builder.ret(case1, r1);
  builder.ret(fallback, rd);
  EXPECT_TRUE(builder.verify(error)) << error;

  Handle floatFunctionType =
      builder.functionType(doubleType, {doubleType, doubleType});
  Handle floatFunction = builder.function(floatFunctionType, "float_fn");
  Handle floatBlock = builder.block(floatFunction, "entry");
  Handle fa = builder.parameter(floatBlock, doubleType, "a");
  Handle fb = builder.parameter(floatBlock, doubleType, "b");
  Handle neg = builder.fneg(floatBlock, fa);
  Handle cmp = builder.fcmp(llvm::CmpInst::FCMP_OEQ, floatBlock, neg, fb);
  (void)cmp;
  Handle zero = builder.constantZero(doubleType);
  builder.ret(floatBlock, zero);
  EXPECT_TRUE(builder.verify(error)) << error;

  // Attributes, metadata, and reflection.
  Handle nounwind = builder.attributeEnum("nounwind");
  Handle stringAttr = builder.attributeString("target-cpu", "generic");
  Handle integerAttr = builder.attributeInteger("align", 8);
  Handle byvalAttr = builder.attributeType("byval", i32);
  ASSERT_TRUE(builder.addFunctionAttribute(memory, nounwind));
  EXPECT_FALSE(builder.lastError().empty() == false);
  Handle mdString = builder.metadataString("pllvm.test");
  Handle mdInt = builder.metadataInteger(1);
  ASSERT_NE(mdString, InvalidHandle);
  ASSERT_NE(mdInt, InvalidHandle);
  Handle mdNode = builder.metadataNode({mdString, mdInt});
  ASSERT_NE(mdNode, InvalidHandle);
  EXPECT_TRUE(builder.attachMetadata(loaded, "pllvm.test", mdNode));
  EXPECT_EQ(builder.namedMetadata("llvm.test", {mdNode}), InvalidHandle);
  EXPECT_EQ(builder.functionName(memory), "memory");
  (void)stringAttr;
  (void)integerAttr;
  (void)byvalAttr;

  EXPECT_EQ(builder.gep(0, i32, 0, {}), InvalidHandle);
  EXPECT_FALSE(builder.lastError().empty());
  ASSERT_EQ(builder.phi(0, i32, {one}, {}), InvalidHandle);
  EXPECT_FALSE(builder.lastError().empty());
}

TEST(Builder, MetadataAndAttributeConstructors) {
  llvm::LLVMContext context;
  Builder builder(context, "attrs");
  Handle i32 = builder.integerType(32);
  Handle fnType = builder.functionType(i32, {});
  Handle fn = builder.function(fnType, "f");
  Handle block = builder.block(fn, "entry");
  Handle value = builder.constantInteger(i32, 0);
  Handle load = builder.load(block, i32, builder.createAlloca(block, i32));
  builder.ret(block, value);
  Handle str = builder.metadataString("kind");
  Handle integer = builder.metadataInteger(7);
  Handle node = builder.metadataNode({str, integer});
  ASSERT_TRUE(builder.attachMetadata(load, "pllvm.test", node));
  EXPECT_EQ(builder.attributeEnum("noundef") != InvalidHandle, true);
  EXPECT_EQ(builder.attributeAlignment(16) != InvalidHandle, true);
  EXPECT_TRUE(
      builder.addFunctionAttribute(fn, builder.attributeString("test", "x")));
  std::string error;
  EXPECT_TRUE(builder.verify(error)) << error;
}

TEST(Builder, DebugInfoConstructorsAndAttachments) {
  llvm::LLVMContext context;
  Builder builder(context, "debug_info");
  Handle i32 = builder.integerType(32);
  Handle fnType = builder.functionType(i32, {i32});
  Handle function = builder.function(fnType, "add");
  Handle block = builder.block(function, "entry");
  Handle argument = builder.parameter(block, i32, "x");
  Handle sum = builder.add(block, argument, argument, "sum");
  builder.ret(block, sum);

  Handle file = builder.diFile("debug.pll", "/src");
  ASSERT_NE(file, InvalidHandle);
  Handle compileUnit =
      builder.diCompileUnit(file, "pllvm-test", 0, false, "", 0, 1);
  ASSERT_NE(compileUnit, InvalidHandle);
  Handle intType = builder.diBasicType("i32", 32, DIBasicTypeEncoding::Signed);
  ASSERT_NE(intType, InvalidHandle);
  Handle subroutineType = builder.diSubroutineType({intType, intType});
  ASSERT_NE(subroutineType, InvalidHandle);
  Handle subprogram = builder.diSubprogram(
      file, "add", "add", file, 1, subroutineType, 1, 0,
      static_cast<unsigned>(llvm::DISubprogram::SPFlagDefinition));
  ASSERT_NE(subprogram, InvalidHandle);
  ASSERT_TRUE(builder.attachSubprogram(function, subprogram));

  Handle location = builder.diLocation(2, 3, subprogram);
  ASSERT_NE(location, InvalidHandle);
  ASSERT_TRUE(builder.attachDebugLocation(sum, location));
  EXPECT_EQ(builder.metadataKind(location), "di_location");
  EXPECT_EQ(builder.instructionMetadata(sum, "dbg"), location);

  Handle member =
      builder.diMemberType(file, "a", file, 1, 32, 32, 0, 0, intType);
  ASSERT_NE(member, InvalidHandle);
  Handle pair = builder.diCompositeType(DICompositeTypeKind::Struct, file,
                                        "Pair", file, 1, 64, 32, 0, {member});
  ASSERT_NE(pair, InvalidHandle);
  EXPECT_EQ(builder.metadataKind(pair), "di_composite_type");
  EXPECT_EQ(builder.metadataOperandCount(pair) > 0, true);

  Handle pointer = builder.diDerivedType(DIDerivedTypeKind::Pointer, intType,
                                         "ptr", file, 1, 64, 64, 0, file);
  ASSERT_NE(pointer, InvalidHandle);
  EXPECT_EQ(builder.metadataKind(pointer), "di_derived_type");

  Handle lexical = builder.diLexicalBlock(subprogram, file, 3, 1);
  ASSERT_NE(lexical, InvalidHandle);
  Handle local = builder.diLocalVariable(lexical, "tmp", file, 3, intType);
  ASSERT_NE(local, InvalidHandle);
  EXPECT_EQ(builder.metadataKind(local), "di_local_variable");

  EXPECT_EQ(builder.metadataKind(file), "di_file");
  EXPECT_EQ(builder.metadataKind(compileUnit), "di_compile_unit");
  EXPECT_EQ(builder.metadataKind(intType), "di_basic_type");
  EXPECT_EQ(builder.metadataKind(subroutineType), "di_subroutine_type");
  EXPECT_EQ(builder.metadataKind(subprogram), "di_subprogram");

  EXPECT_EQ(builder.diCompileUnit(InvalidHandle, "bad", 0, false, ""),
            InvalidHandle);
  EXPECT_FALSE(builder.lastError().empty());
  EXPECT_EQ(builder.diLocation(1, 1, file), InvalidHandle);
  EXPECT_FALSE(builder.lastError().empty());
  EXPECT_FALSE(builder.attachDebugLocation(sum, file));
  EXPECT_FALSE(builder.lastError().empty());

  std::string error;
  EXPECT_TRUE(builder.verify(error)) << error;
  std::string text = builder.print();
  EXPECT_NE(text.find("!llvm.dbg.cu"), std::string::npos);
  EXPECT_NE(text.find("!DISubprogram"), std::string::npos);
}

TEST(Builder, CAbiReflectionAndControlFlow) {
  void *raw = pllvm_builder_create("reflection", 10, nullptr, 0);
  ASSERT_NE(raw, nullptr);
  Handle i32 = pllvm_builder_integer_type(raw, 32);
  Handle i64 = pllvm_builder_integer_type(raw, 64);
  ASSERT_EQ(pllvm_builder_type_kind(raw, i32), 1u);
  EXPECT_EQ(pllvm_builder_type_size(raw, i32), 4u);
  EXPECT_EQ(pllvm_builder_type_align(raw, i32), 4u);

  uint64_t fields[] = {i32, i64};
  Handle record = pllvm_builder_struct_type(raw, fields, 2, 0);
  ASSERT_NE(record, InvalidHandle);
  EXPECT_EQ(pllvm_builder_type_kind(raw, record), 6u);
  EXPECT_EQ(pllvm_builder_struct_field_count(raw, record), 2u);
  Handle field = pllvm_builder_struct_field(raw, record, 1);
  ASSERT_NE(field, InvalidHandle);
  EXPECT_EQ(pllvm_builder_type_size(raw, field), 8u);

  Handle array = pllvm_builder_array_type(raw, i32, 4);
  EXPECT_EQ(pllvm_builder_array_length(raw, array), 4u);
  Handle element = pllvm_builder_array_element(raw, array);
  ASSERT_NE(element, InvalidHandle);
  EXPECT_EQ(pllvm_builder_type_kind(raw, element), 1u);

  Handle functionType = pllvm_builder_function_type(raw, i32, nullptr, 0, 0);
  EXPECT_EQ(pllvm_builder_function_param_count(raw, functionType), 0u);
  EXPECT_EQ(pllvm_builder_function_vararg(raw, functionType), 0);
  Handle returnType = pllvm_builder_function_return(raw, functionType);
  ASSERT_NE(returnType, InvalidHandle);
  EXPECT_EQ(pllvm_builder_type_size(raw, returnType), 4u);

  Handle function = pllvm_builder_function(raw, functionType, "flow", 4, 0);
  Handle entry = pllvm_builder_block(raw, function, "entry", 5);
  Handle yes = pllvm_builder_block(raw, function, "yes", 3);
  Handle no = pllvm_builder_block(raw, function, "no", 2);
  Handle one = pllvm_builder_constant_int(raw, i32, 1);
  Handle two = pllvm_builder_constant_int(raw, i32, 2);
  Handle zero = pllvm_builder_constant_zero(raw, i32);
  ASSERT_NE(zero, InvalidHandle);
  Handle condition = pllvm_builder_icmp(raw, 0 /* eq */, entry, one, one);
  ASSERT_NE(condition, InvalidHandle);
  (void)pllvm_builder_cond_br(raw, entry, condition, yes, no);
  (void)pllvm_builder_ret(raw, yes, one);
  (void)pllvm_builder_ret(raw, no, two);
  EXPECT_EQ(pllvm_builder_is_valid(raw, i32), 1);
  EXPECT_EQ(pllvm_builder_verify(raw), 1);
  char text[64] = {};
  EXPECT_GT(pllvm_builder_print(raw, text, sizeof(text)), 0u);
  char error[8] = {};
  EXPECT_EQ(pllvm_builder_last_error(raw, error, sizeof(error)), 0u);
  EXPECT_EQ(pllvm_builder_erase_function(raw, function), 1);
  pllvm_builder_destroy(raw);
}
