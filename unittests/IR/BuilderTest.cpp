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

TEST(Builder, ErasedHandlesBecomeInvalid) {
  llvm::LLVMContext context;
  Builder builder(context, "erased-handles");
  Handle i32 = builder.integerType(32);
  Handle global = builder.global(i32, "g", false);
  ASSERT_NE(global, InvalidHandle);
  EXPECT_TRUE(builder.isValidHandle(global));
  EXPECT_TRUE(builder.eraseGlobal(global));
  EXPECT_FALSE(builder.isValidHandle(global));

  Handle params[] = {i32, i32};
  Handle functionType = builder.functionType(i32, params);
  ASSERT_NE(functionType, InvalidHandle) << builder.lastError().str();
  Handle function = builder.function(functionType, "f");
  ASSERT_NE(function, InvalidHandle) << builder.lastError().str();
  Handle block = builder.block(function, "entry");
  ASSERT_NE(block, InvalidHandle) << builder.lastError().str();
  Handle one = builder.parameter(block, i32, "one");
  ASSERT_NE(one, InvalidHandle) << builder.lastError().str();
  Handle two = builder.parameter(block, i32, "two");
  ASSERT_NE(two, InvalidHandle) << builder.lastError().str();
  Handle sum = builder.add(block, one, two);
  ASSERT_NE(sum, InvalidHandle);
  EXPECT_TRUE(builder.eraseInstruction(sum));
  EXPECT_FALSE(builder.isValidHandle(sum));

  Handle function2 = builder.function(functionType, "g");
  Handle block2 = builder.block(function2, "entry");
  ASSERT_NE(block2, InvalidHandle);
  EXPECT_TRUE(builder.eraseBlock(block2));
  EXPECT_FALSE(builder.isValidHandle(block2));
}

TEST(Builder, RejectsInvalidOperandTypes) {
  llvm::LLVMContext context;
  Builder builder(context, "operand-validation");
  Handle i32 = builder.integerType(32);
  Handle i64 = builder.integerType(64);
  Handle params[] = {i32};
  Handle functionType = builder.functionType(i32, params);
  Handle function = builder.function(functionType, "f");
  Handle block = builder.block(function, "entry");
  Handle argument = builder.parameter(block, i32, "x");
  ASSERT_NE(argument, InvalidHandle);

  Handle sixtyFour = builder.constantInteger(i64, 1);
  EXPECT_EQ(builder.add(block, argument, sixtyFour), InvalidHandle);
  EXPECT_NE(builder.lastError().find("same type"), llvm::StringRef::npos);

  EXPECT_EQ(builder.store(block, argument, argument), InvalidHandle);
  EXPECT_NE(builder.lastError().find("pointer"), llvm::StringRef::npos);

  EXPECT_EQ(builder.condBr(block, argument, block, block), InvalidHandle);
  EXPECT_NE(builder.lastError().find("i1"), llvm::StringRef::npos);

  EXPECT_EQ(builder.ret(block, sixtyFour), InvalidHandle);
  EXPECT_NE(builder.lastError().find("return type"), llvm::StringRef::npos);

  EXPECT_EQ(builder.cast(llvm::Instruction::FPToSI, block, argument, i64),
            InvalidHandle);
  EXPECT_NE(builder.lastError().find("cast"), llvm::StringRef::npos);

  EXPECT_EQ(builder.call(block, function, {sixtyFour}), InvalidHandle);
  EXPECT_NE(builder.lastError().find("argument"), llvm::StringRef::npos);
}

TEST(Builder, CoversConstantExpressionsAddressSpacesAndFloats) {
  llvm::LLVMContext context;
  Builder builder(context, "constant-expr");
  Handle i64 = builder.integerType(64);
  Handle floatType = builder.floatType(3);
  Handle two = builder.constantInteger(i64, 2);
  Handle three = builder.constantInteger(i64, 3);
  Handle sum =
      builder.constantExpr(llvm::Instruction::Add, i64, {two, three}, 0);
  ASSERT_NE(sum, InvalidHandle);
  Handle i1 = builder.integerType(1);
  Handle less = builder.constantExpr(llvm::Instruction::ICmp, i1, {two, three},
                                     llvm::CmpInst::ICMP_SLT);
  ASSERT_NE(less, InvalidHandle);
  Handle flag = builder.global(i1, "less", false);
  ASSERT_NE(flag, InvalidHandle);
  ASSERT_TRUE(builder.setGlobalInitializer(flag, less));
  Handle greater = builder.constantExpr(llvm::Instruction::ICmp, i1,
                                        {two, three}, llvm::CmpInst::ICMP_SGT);
  ASSERT_NE(greater, InvalidHandle);
  Handle flag2 = builder.global(i1, "greater", false);
  ASSERT_NE(flag2, InvalidHandle);
  ASSERT_TRUE(builder.setGlobalInitializer(flag2, greater));
  Handle eq = builder.constantExpr(llvm::Instruction::ICmp, i1, {two, three},
                                   llvm::CmpInst::ICMP_EQ);
  ASSERT_NE(eq, InvalidHandle);
  Handle flag3 = builder.global(i1, "equal", false);
  ASSERT_NE(flag3, InvalidHandle);
  ASSERT_TRUE(builder.setGlobalInitializer(flag3, eq));
  Handle badPredicate = builder.constantExpr(
      llvm::Instruction::ICmp, i1, {two, three}, llvm::CmpInst::FCMP_OEQ);
  EXPECT_EQ(badPredicate, InvalidHandle);
  builder.clearError();
  Handle floating = builder.constantFloat(floatType, 1.5);
  ASSERT_NE(floating, InvalidHandle);
  Handle addressSpace = builder.globalInAddressSpace(i64, "gs", false, 256);
  ASSERT_NE(addressSpace, InvalidHandle);
  ASSERT_TRUE(builder.setGlobalInitializer(addressSpace, sum));
  std::string error;
  EXPECT_TRUE(builder.verify(error)) << error;
  EXPECT_NE(builder.print().find("addrspace(256)"), std::string::npos);
  std::string text = builder.print();
  EXPECT_NE(text.find("@less = global i1 true"), std::string::npos);
  EXPECT_NE(text.find("@greater = global i1 false"), std::string::npos);
  EXPECT_NE(text.find("@equal = global i1 false"), std::string::npos);
}

TEST(Builder, BitExtractAndInsert) {
  llvm::LLVMContext context;
  Builder builder(context, "bit-access");
  Handle byte = builder.byteType(8);
  Handle i32 = builder.integerType(32);
  Handle voidType = builder.voidType();
  Handle params[] = {byte};
  Handle functionType = builder.functionType(voidType, params);
  Handle function = builder.function(functionType, "bits");
  Handle block = builder.block(function, "entry");
  Handle value = builder.parameter(block, byte, "v");
  Handle offset = builder.constantInteger(i32, 0);
  Handle extracted = builder.bitExtract(block, byte, value, offset);
  ASSERT_NE(extracted, InvalidHandle);
  Handle inserted = builder.bitInsert(block, value, extracted, offset);
  ASSERT_NE(inserted, InvalidHandle);
  builder.ret(block);
  EXPECT_TRUE(builder.lastError().empty());
  std::string error;
  EXPECT_TRUE(builder.verify(error)) << error;
  std::string text = builder.print();
  EXPECT_NE(text.find("bitextract"), std::string::npos) << text;
  EXPECT_NE(text.find("bitinsert"), std::string::npos) << text;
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
  char error[512] = {};
  EXPECT_EQ(pllvm_builder_verify(raw), 1)
      << pllvm_builder_last_error(raw, error, sizeof(error)) << error;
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
  Handle named = builder.namedMetadata("llvm.test", {mdNode});
  ASSERT_NE(named, InvalidHandle);
  EXPECT_TRUE(builder.isValidHandle(named));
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

TEST(Builder, AddsOperandBundlesToCalls) {
  llvm::LLVMContext context;
  Builder builder(context, "operand-bundles");
  Handle i32 = builder.integerType(32);
  Handle type = builder.functionType(i32, {i32});
  Handle callee = builder.function(type, "callee");
  Handle caller = builder.function(type, "caller");
  Handle block = builder.block(caller, "entry");
  Handle argument = builder.parameter(block, i32, "x");
  Handle call = builder.call(block, callee, {argument});
  ASSERT_NE(call, InvalidHandle) << builder.lastError().str();
  EXPECT_TRUE(builder.addOperandBundle(call, "deopt", {argument}))
      << builder.lastError().str();
  EXPECT_TRUE(builder.isValidHandle(call));
  builder.ret(block, call);
  std::string error;
  EXPECT_TRUE(builder.verify(error)) << error;
  std::string text = builder.print();
  EXPECT_NE(text.find("\"deopt\"(i32 %x)"), std::string::npos) << text;
}

TEST(Builder, ErasedMetadataHandlesBecomeInvalid) {
  llvm::LLVMContext context;
  Builder builder(context, "metadata-erasure");
  Handle text = builder.metadataString("tag");
  ASSERT_NE(text, InvalidHandle);
  EXPECT_TRUE(builder.eraseMetadata(text));
  EXPECT_FALSE(builder.isValidHandle(text));

  Handle value = builder.metadataInteger(1);
  Handle node = builder.metadataNode({value});
  ASSERT_NE(node, InvalidHandle);
  Handle named = builder.namedMetadata("pllvm.test", {node});
  ASSERT_NE(named, InvalidHandle);
  EXPECT_TRUE(builder.eraseNamedMetadata(named));
  EXPECT_FALSE(builder.isValidHandle(named));
}

TEST(Builder, CAbiErasureModuleAndCallAttributes) {
  void *raw = pllvm_builder_create("cabi-erasure", 12, nullptr, 0);
  ASSERT_NE(raw, nullptr);
  Handle i32 = pllvm_builder_integer_type(raw, 32);
  uint64_t params[] = {i32, i32};
  Handle fnType = pllvm_builder_function_type(raw, i32, params, 2, 0);
  Handle function = pllvm_builder_function(raw, fnType, "f", 1, 0);
  Handle block = pllvm_builder_block(raw, function, "entry", 5);
  Handle lhs = pllvm_builder_param(raw, block, i32, "lhs", 3);
  Handle rhs = pllvm_builder_param(raw, block, i32, "rhs", 3);
  uint64_t addOperands[] = {lhs, rhs};
  Handle sum = pllvm_builder_instruction(raw, llvm::Instruction::Add, block,
                                         addOperands, 2, i32);
  ASSERT_NE(sum, InvalidHandle);
  EXPECT_EQ(pllvm_builder_replace_all_uses(raw, sum, lhs), 1);
  EXPECT_EQ(pllvm_builder_erase_instruction(raw, sum), 1);
  EXPECT_EQ(pllvm_builder_is_valid(raw, sum), 0);
  (void)pllvm_builder_ret(raw, block, lhs);
  ASSERT_EQ(pllvm_builder_verify(raw), 1);

  const char *layout = "e-p:64:64";
  pllvm_builder_set_module_data_layout(raw, layout, std::strlen(layout));
  char buffer[128] = {};
  EXPECT_EQ(pllvm_builder_module_data_layout(raw, buffer, sizeof(buffer)),
            std::strlen(layout));
  EXPECT_STREQ(buffer, layout);

  Handle voidFnType = pllvm_builder_function_type(raw, i32, nullptr, 0, 0);
  Handle callee = pllvm_builder_function(raw, voidFnType, "callee", 6, 0);
  Handle caller = pllvm_builder_function(raw, voidFnType, "caller", 6, 0);
  Handle callerBlock = pllvm_builder_block(raw, caller, "entry", 5);
  Handle call =
      pllvm_builder_call(raw, callerBlock, callee, nullptr, 0, nullptr, 0);
  ASSERT_NE(call, InvalidHandle)
      << pllvm_builder_last_error(raw, buffer, 128) << buffer;
  Handle nounwind = pllvm_builder_attribute_enum(raw, "nounwind", 8);
  ASSERT_NE(nounwind, InvalidHandle);
  EXPECT_EQ(pllvm_builder_add_call_function_attr(raw, call, nounwind), 1);
  (void)pllvm_builder_ret(raw, callerBlock, i32);
  EXPECT_EQ(pllvm_builder_erase_function(raw, caller), 1);
  EXPECT_EQ(pllvm_builder_is_valid(raw, caller), 0);
  Handle global = pllvm_builder_global(raw, i32, "g", 1, 0);
  ASSERT_NE(global, InvalidHandle);
  EXPECT_EQ(pllvm_builder_erase_global(raw, global), 1);
  EXPECT_EQ(pllvm_builder_is_valid(raw, global), 0);
  pllvm_builder_destroy(raw);
}

TEST(Builder, CoversPropertiesConstantsAndMetadata) {
  llvm::LLVMContext context;
  Builder builder(context, "properties");
  Handle i8 = builder.integerType(8);
  Handle i32 = builder.integerType(32);
  Handle i64 = builder.integerType(64);
  Handle arrayType = builder.arrayType(i8, 4);
  Handle structType = builder.structType({i32, i64}, false, "Pair");
  Handle vectorType = builder.vectorType(i32, 2);
  Handle fnType = builder.functionType(i32, {i32});
  Handle function = builder.function(fnType, "entry", 0);
  ASSERT_NE(function, InvalidHandle);
  ASSERT_TRUE(builder.setFunctionVisibility(function, 1));
  ASSERT_TRUE(builder.setFunctionCallingConv(function, 14));
  ASSERT_TRUE(builder.setFunctionDSOLocal(function, true));
  ASSERT_TRUE(builder.setFunctionUnnamedAddr(function, 1));
  ASSERT_TRUE(builder.setFunctionSection(function, ".text.entry"));
  ASSERT_TRUE(builder.setFunctionComdat(function, "entry_comdat"));
  ASSERT_TRUE(
      builder.addReturnAttribute(function, builder.attributeEnum("noundef")));
  ASSERT_TRUE(builder.addParameterAttribute(function, 0,
                                            builder.attributeEnum("signext")));

  Handle global = builder.global(structType, "data", false);
  ASSERT_NE(global, InvalidHandle);
  ASSERT_TRUE(builder.setGlobalVisibility(global, 1));
  ASSERT_TRUE(builder.setGlobalThreadLocal(global, true, 3));
  ASSERT_TRUE(builder.setGlobalDSOLocal(global, true));
  ASSERT_TRUE(builder.setGlobalUnnamedAddr(global, 2));
  ASSERT_TRUE(builder.setGlobalSection(global, ".data.entry"));
  ASSERT_TRUE(builder.setGlobalComdat(global, "entry_comdat"));
  ASSERT_TRUE(builder.setGlobalAlignment(global, 16));
  ASSERT_TRUE(builder.setGlobalExternallyInitialized(global, true));
  ASSERT_TRUE(builder.addGlobalAttribute(
      global, builder.attributeString("pllvm.note", "value")));

  Handle string = builder.constantString(arrayType, "abc");
  ASSERT_NE(string, InvalidHandle);
  Handle i8Zero = builder.constantZero(i8);
  Handle array =
      builder.constantArray(arrayType, {i8Zero, i8Zero, i8Zero, i8Zero});
  ASSERT_NE(array, InvalidHandle);

  Handle zeros = builder.constantZero(i32);
  Handle i64Zero = builder.constantZero(i64);
  Handle vector = builder.constantVector(vectorType, {zeros, zeros});
  ASSERT_NE(vector, InvalidHandle);
  Handle structValue = builder.constantStruct(structType, {zeros, i64Zero});
  ASSERT_NE(structValue, InvalidHandle);
  ASSERT_TRUE(builder.setGlobalInitializer(global, structValue));
  Handle inlineAsm = builder.constantInlineAsm(builder.functionType(i32, {}),
                                               "nop", "", false);
  ASSERT_NE(inlineAsm, InvalidHandle);

  Handle block = builder.block(function, "entry");
  Handle target = builder.block(function, "target");
  Handle argument = builder.parameter(block, i32, "x");
  EXPECT_EQ(builder.br(block, target), InvalidHandle);
  EXPECT_TRUE(builder.lastError().empty()) << builder.lastError().str();
  EXPECT_EQ(builder.ret(target, argument), InvalidHandle);
  Handle blockAddress = builder.constantBlockAddress(function, target);
  ASSERT_NE(blockAddress, InvalidHandle);
  Handle pointerType = builder.pointerType();
  Handle addressGlobal = builder.global(pointerType, "address");
  ASSERT_TRUE(builder.setGlobalInitializer(addressGlobal, blockAddress));

  Handle distinct = builder.metadataDistinctNode({builder.metadataString("x")});
  Handle floating = builder.metadataFloat(1.5);
  Handle nullMetadata = builder.metadataNull();
  Handle globalMetadata = builder.metadataGlobal(function);
  ASSERT_NE(distinct, InvalidHandle);
  ASSERT_NE(floating, InvalidHandle);
  ASSERT_NE(nullMetadata, InvalidHandle);
  ASSERT_NE(globalMetadata, InvalidHandle);
  ASSERT_TRUE(builder.attachValueMetadata(function, "pllvm.fn", distinct));
  ASSERT_TRUE(builder.attachValueMetadata(global, "pllvm.global", distinct));

  std::string error;
  EXPECT_TRUE(builder.verify(error)) << error;
  std::string text = builder.print();
  EXPECT_NE(text.find("thread_local(localexec)"), std::string::npos);
  EXPECT_NE(text.find("preserve_mostcc"), std::string::npos);
  EXPECT_NE(text.find("section \".text.entry\""), std::string::npos);
  EXPECT_NE(text.find("blockaddress(@entry"), std::string::npos);
}

TEST(Builder, CAbiPropertiesAndConstants) {
  void *raw = pllvm_builder_create("c-properties", 12, nullptr, 0);
  ASSERT_NE(raw, nullptr);
  Handle i8 = pllvm_builder_integer_type(raw, 8);
  Handle i32 = pllvm_builder_integer_type(raw, 32);
  Handle arrayType = pllvm_builder_array_type(raw, i8, 4);
  Handle fnType = pllvm_builder_function_type(raw, i32, &i32, 1, 0);
  Handle function = pllvm_builder_function(raw, fnType, "f", 1, 0);
  Handle block = pllvm_builder_block(raw, function, "entry", 5);
  Handle argument = pllvm_builder_param(raw, block, i32, "x", 1);
  ASSERT_NE(argument, InvalidHandle);
  EXPECT_EQ(pllvm_builder_set_function_calling_conv(raw, function, 14), 1);
  EXPECT_EQ(pllvm_builder_set_function_dso_local(raw, function, 1), 1);
  EXPECT_EQ(pllvm_builder_add_return_attr(
                raw, function, pllvm_builder_attribute_enum(raw, "noundef", 7)),
            1);
  EXPECT_EQ(
      pllvm_builder_add_param_attr(
          raw, function, 0, pllvm_builder_attribute_enum(raw, "signext", 7)),
      1);
  Handle string = pllvm_builder_constant_string(raw, arrayType, "abc", 3);
  ASSERT_NE(string, InvalidHandle);
  Handle vectorType = pllvm_builder_vector_type(raw, i32, 2, 0);
  Handle zero = pllvm_builder_constant_zero(raw, i32);
  uint64_t constants[] = {zero, zero};
  EXPECT_NE(pllvm_builder_constant_vector(raw, vectorType, constants, 2),
            InvalidHandle);
  Handle i8Zero = pllvm_builder_constant_zero(raw, i8);
  uint64_t elements[] = {i8Zero, i8Zero, i8Zero, i8Zero};
  EXPECT_NE(pllvm_builder_constant_array(raw, arrayType, elements, 4),
            InvalidHandle);
  (void)pllvm_builder_ret(raw, block, argument);
  Handle metadataString = pllvm_builder_metadata_string(raw, "kind", 4);
  ASSERT_NE(metadataString, InvalidHandle);
  Handle metadata =
      pllvm_builder_metadata_distinct_node(raw, &metadataString, 1);
  ASSERT_NE(metadata, InvalidHandle);
  EXPECT_EQ(pllvm_builder_attach_value_metadata(raw, function, "pllvm.c", 7,
                                                metadata),
            1);
  char error[512] = {};
  EXPECT_EQ(pllvm_builder_verify(raw), 1)
      << pllvm_builder_last_error(raw, error, sizeof(error)) << error;
  pllvm_builder_destroy(raw);
}
