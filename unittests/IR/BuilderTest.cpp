// SPDX-License-Identifier: Apache-2.0
#include "pllvm/IR/Builder.h"
#include "pllvm/IR/BuilderABI.h"

#include "llvm/Config/llvm-config.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Instruction.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "gtest/gtest.h"

using namespace pllvm::builder;

TEST(Builder, BuildsAndVerifiesAFunction) {
  llvm::LLVMContext Context;
  Builder Builder(Context, "builder-test");
  Handle I64 = Builder.integerType(64);
  ASSERT_NE(I64, InvalidHandle);
  Handle Params[] = {I64, I64};
  Handle FunctionType = Builder.functionType(I64, Params);
  ASSERT_NE(FunctionType, InvalidHandle);
  Handle Function = Builder.function(FunctionType, "add");
  ASSERT_NE(Function, InvalidHandle);
  Handle Block = Builder.block(Function, "entry");
  ASSERT_NE(Block, InvalidHandle);
  Handle Lhs = Builder.parameter(Block, I64, "lhs");
  Handle Rhs = Builder.parameter(Block, I64, "rhs");
  ASSERT_NE(Lhs, InvalidHandle);
  ASSERT_NE(Rhs, InvalidHandle);
  Handle Sum = Builder.add(Block, Lhs, Rhs, "sum");
  ASSERT_NE(Sum, InvalidHandle);
  ASSERT_EQ(Builder.ret(Block, Sum), InvalidHandle);
  std::string Error;
  EXPECT_TRUE(Builder.verify(Error)) << Error;
  EXPECT_NE(Builder.print().find("add i64"), std::string::npos);
  Handle Nounwind = Builder.attributeEnum("nounwind");
  ASSERT_NE(Nounwind, InvalidHandle);
  EXPECT_TRUE(Builder.addFunctionAttribute(Function, Nounwind));
  Handle Flag = Builder.metadataInteger(7);
  ASSERT_NE(Flag, InvalidHandle);
  EXPECT_TRUE(Builder.addModuleFlag(Flag, "pllvm.test", 7 /* Max */));
  EXPECT_EQ(Builder.functionName(Function), "add");
  std::string Error2;
  EXPECT_TRUE(Builder.verify(Error2)) << Error2;
  EXPECT_TRUE(Builder.eraseFunction(Function));
}

TEST(Builder, ConstantIntegerAcceptsUnsignedBitPatterns) {
  llvm::LLVMContext Context;
  Builder Builder(Context, "unsigned-constants");
  Handle I1 = Builder.integerType(1);
  Handle I8 = Builder.integerType(8);
  ASSERT_NE(I1, InvalidHandle);
  ASSERT_NE(I8, InvalidHandle);
  EXPECT_NE(Builder.constantInteger(I1, 1), InvalidHandle);
  EXPECT_NE(Builder.constantInteger(I8, 255), InvalidHandle);
}

TEST(Builder, ErasedHandlesBecomeInvalid) {
  llvm::LLVMContext Context;
  Builder Builder(Context, "erased-handles");
  Handle I32 = Builder.integerType(32);
  Handle Global = Builder.global(I32, "g", false);
  ASSERT_NE(Global, InvalidHandle);
  EXPECT_TRUE(Builder.isValidHandle(Global));
  EXPECT_TRUE(Builder.eraseGlobal(Global));
  EXPECT_FALSE(Builder.isValidHandle(Global));

  Handle Params[] = {I32, I32};
  Handle FunctionType = Builder.functionType(I32, Params);
  ASSERT_NE(FunctionType, InvalidHandle) << Builder.lastError().str();
  Handle Function = Builder.function(FunctionType, "f");
  ASSERT_NE(Function, InvalidHandle) << Builder.lastError().str();
  Handle Block = Builder.block(Function, "entry");
  ASSERT_NE(Block, InvalidHandle) << Builder.lastError().str();
  Handle One = Builder.parameter(Block, I32, "one");
  ASSERT_NE(One, InvalidHandle) << Builder.lastError().str();
  Handle Two = Builder.parameter(Block, I32, "two");
  ASSERT_NE(Two, InvalidHandle) << Builder.lastError().str();
  Handle Sum = Builder.add(Block, One, Two);
  ASSERT_NE(Sum, InvalidHandle);
  EXPECT_TRUE(Builder.eraseInstruction(Sum));
  EXPECT_FALSE(Builder.isValidHandle(Sum));

  Handle Function2 = Builder.function(FunctionType, "g");
  Handle Block2 = Builder.block(Function2, "entry");
  ASSERT_NE(Block2, InvalidHandle);
  EXPECT_TRUE(Builder.eraseBlock(Block2));
  EXPECT_FALSE(Builder.isValidHandle(Block2));
}

TEST(Builder, RejectsInvalidOperandTypes) {
  llvm::LLVMContext Context;
  Builder Builder(Context, "operand-validation");
  Handle I32 = Builder.integerType(32);
  Handle I64 = Builder.integerType(64);
  Handle Params[] = {I32};
  Handle FunctionType = Builder.functionType(I32, Params);
  Handle Function = Builder.function(FunctionType, "f");
  Handle Block = Builder.block(Function, "entry");
  Handle Argument = Builder.parameter(Block, I32, "x");
  ASSERT_NE(Argument, InvalidHandle);

  Handle SixtyFour = Builder.constantInteger(I64, 1);
  EXPECT_EQ(Builder.add(Block, Argument, SixtyFour), InvalidHandle);
  EXPECT_NE(Builder.lastError().find("same type"), llvm::StringRef::npos);

  EXPECT_EQ(Builder.store(Block, Argument, Argument), InvalidHandle);
  EXPECT_NE(Builder.lastError().find("pointer"), llvm::StringRef::npos);

  EXPECT_EQ(Builder.condBr(Block, Argument, Block, Block), InvalidHandle);
  EXPECT_NE(Builder.lastError().find("i1"), llvm::StringRef::npos);

  EXPECT_EQ(Builder.ret(Block, SixtyFour), InvalidHandle);
  EXPECT_NE(Builder.lastError().find("return type"), llvm::StringRef::npos);

  EXPECT_EQ(Builder.cast(llvm::Instruction::FPToSI, Block, Argument, I64),
            InvalidHandle);
  EXPECT_NE(Builder.lastError().find("cast"), llvm::StringRef::npos);

  EXPECT_EQ(Builder.call(Block, Function, {SixtyFour}), InvalidHandle);
  EXPECT_NE(Builder.lastError().find("argument"), llvm::StringRef::npos);
}

TEST(Builder, CoversConstantExpressionsAddressSpacesAndFloats) {
  llvm::LLVMContext Context;
  Builder Builder(Context, "constant-expr");
  Handle I64 = Builder.integerType(64);
  Handle FloatType = Builder.floatType(3);
  Handle Two = Builder.constantInteger(I64, 2);
  Handle Three = Builder.constantInteger(I64, 3);
  Handle Sum =
      Builder.constantExpr(llvm::Instruction::Add, I64, {Two, Three}, 0);
  ASSERT_NE(Sum, InvalidHandle);
  Handle I1 = Builder.integerType(1);
  Handle Less = Builder.constantExpr(llvm::Instruction::ICmp, I1, {Two, Three},
                                     llvm::CmpInst::ICMP_SLT);
  ASSERT_NE(Less, InvalidHandle);
  Handle Flag = Builder.global(I1, "less", false);
  ASSERT_NE(Flag, InvalidHandle);
  ASSERT_TRUE(Builder.setGlobalInitializer(Flag, Less));
  Handle Greater = Builder.constantExpr(llvm::Instruction::ICmp, I1,
                                        {Two, Three}, llvm::CmpInst::ICMP_SGT);
  ASSERT_NE(Greater, InvalidHandle);
  Handle Flag2 = Builder.global(I1, "greater", false);
  ASSERT_NE(Flag2, InvalidHandle);
  ASSERT_TRUE(Builder.setGlobalInitializer(Flag2, Greater));
  Handle Eq = Builder.constantExpr(llvm::Instruction::ICmp, I1, {Two, Three},
                                   llvm::CmpInst::ICMP_EQ);
  ASSERT_NE(Eq, InvalidHandle);
  Handle Flag3 = Builder.global(I1, "equal", false);
  ASSERT_NE(Flag3, InvalidHandle);
  ASSERT_TRUE(Builder.setGlobalInitializer(Flag3, Eq));
  Handle BadPredicate = Builder.constantExpr(
      llvm::Instruction::ICmp, I1, {Two, Three}, llvm::CmpInst::FCMP_OEQ);
  EXPECT_EQ(BadPredicate, InvalidHandle);
  Builder.clearError();
  Handle Floating = Builder.constantFloat(FloatType, 1.5);
  ASSERT_NE(Floating, InvalidHandle);
  Handle AddressSpace = Builder.globalInAddressSpace(I64, "gs", false, 256);
  ASSERT_NE(AddressSpace, InvalidHandle);
  ASSERT_TRUE(Builder.setGlobalInitializer(AddressSpace, Sum));
  std::string Error;
  EXPECT_TRUE(Builder.verify(Error)) << Error;
  EXPECT_NE(Builder.print().find("addrspace(256)"), std::string::npos);
  std::string Text = Builder.print();
  EXPECT_NE(Text.find("@less = global i1 true"), std::string::npos);
  EXPECT_NE(Text.find("@greater = global i1 false"), std::string::npos);
  EXPECT_NE(Text.find("@equal = global i1 false"), std::string::npos);
}

#if LLVM_VERSION_MAJOR >= 24
TEST(Builder, BitExtractAndInsert) {
  llvm::LLVMContext Context;
  Builder Builder(Context, "bit-access");
  Handle Byte = Builder.byteType(8);
  Handle I32 = Builder.integerType(32);
  Handle VoidType = Builder.voidType();
  Handle Params[] = {Byte};
  Handle FunctionType = Builder.functionType(VoidType, Params);
  Handle Function = Builder.function(FunctionType, "bits");
  Handle Block = Builder.block(Function, "entry");
  Handle Value = Builder.parameter(Block, Byte, "v");
  Handle Offset = Builder.constantInteger(I32, 0);
  Handle Extracted = Builder.bitExtract(Block, Byte, Value, Offset);
  ASSERT_NE(Extracted, InvalidHandle);
  Handle Inserted = Builder.bitInsert(Block, Value, Extracted, Offset);
  ASSERT_NE(Inserted, InvalidHandle);
  Builder.ret(Block);
  EXPECT_TRUE(Builder.lastError().empty());
  std::string Error;
  EXPECT_TRUE(Builder.verify(Error)) << Error;
  std::string Text = Builder.print();
  EXPECT_NE(Text.find("bitextract"), std::string::npos) << Text;
  EXPECT_NE(Text.find("bitinsert"), std::string::npos) << Text;
}
#endif

TEST(Builder, InvalidHandlesProduceErrors) {
  llvm::LLVMContext Context;
  Builder Builder(Context, "builder-error");
  EXPECT_EQ(Builder.add(0, 0, 0), InvalidHandle);
  EXPECT_FALSE(Builder.lastError().empty());
  Builder.clearError();
  EXPECT_TRUE(Builder.lastError().empty());
}

TEST(Builder, CAbiUsesStringsAndHandleLists) {
  void *Raw = pllvmBuilderCreate("c-api", 5, nullptr, 0);
  ASSERT_NE(Raw, nullptr);
  Handle Module = pllvmBuilderModule(Raw);
  EXPECT_NE(Module, InvalidHandle);
  Handle I64 = pllvmBuilderIntegerType(Raw, 64);
  ASSERT_NE(I64, InvalidHandle);
  uint64_t Params[] = {I64, I64};
  Handle FunctionType = pllvmBuilderFunctionType(Raw, I64, Params, 2, 0);
  ASSERT_NE(FunctionType, InvalidHandle);
  Handle Function = pllvmBuilderFunction(Raw, FunctionType, "add", 3, 0);
  ASSERT_NE(Function, InvalidHandle);
  Handle Block = pllvmBuilderBlock(Raw, Function, "entry", 5);
  ASSERT_NE(Block, InvalidHandle);
  Handle Lhs = pllvmBuilderParam(Raw, Block, I64, "lhs", 3);
  Handle Rhs = pllvmBuilderParam(Raw, Block, I64, "rhs", 3);
  ASSERT_NE(Lhs, InvalidHandle);
  ASSERT_NE(Rhs, InvalidHandle);
  uint64_t Operands[] = {Lhs, Rhs};
  Handle Sum = pllvmBuilderInstruction(Raw, llvm::Instruction::Add, Block,
                                       Operands, 2, I64);
  ASSERT_NE(Sum, InvalidHandle);
  (void)pllvmBuilderRet(Raw, Block, Sum);
  char Error[512] = {};
  EXPECT_EQ(pllvmBuilderVerify(Raw), 1)
      << pllvmBuilderLastError(Raw, Error, sizeof(Error)) << Error;
  pllvmBuilderDestroy(Raw);
}

TEST(Builder, CoversInstructionFamiliesAndReflection) {
  llvm::LLVMContext Context;
  Builder Builder(Context, "families");
  Handle I1 = Builder.integerType(1);
  Handle I32 = Builder.integerType(32);
  Handle I64 = Builder.integerType(64);
  Handle DoubleType = Builder.floatType(3);

  // Memory, GEP, casts, and select.
  Handle FunctionType = Builder.functionType(I32, {});
  Handle Memory = Builder.function(FunctionType, "memory");
  Handle Block = Builder.block(Memory, "entry");
  Handle Slot = Builder.createAlloca(Block, I32);
  Handle One = Builder.constantInteger(I32, 1);
  Builder.store(Block, One, Slot);
  Handle Loaded = Builder.load(Block, I32, Slot);
  Handle Wide = Builder.cast(llvm::Instruction::SExt, Block, Loaded, I64);
  Handle Truncated = Builder.cast(llvm::Instruction::Trunc, Block, Wide, I32);
  Handle Ptr = Builder.gep(Block, I32, Slot, {One});
  Handle Condition =
      Builder.icmp(llvm::CmpInst::ICMP_EQ, Block, Truncated, One);
  Handle Selected = Builder.select(Block, Condition, Truncated, One);
  Builder.ret(Block, Selected);
  EXPECT_TRUE(Builder.isValidHandle(Slot));
  EXPECT_TRUE(Builder.isValidHandle(Ptr));
  std::string Error;
  EXPECT_TRUE(Builder.verify(Error)) << Error;

  // Control flow, phi, switch, and floating-point operations.
  Handle PhiType = Builder.functionType(I32, {I1, I32, I32});
  Handle PhiFunction = Builder.function(PhiType, "phi_fn");
  Handle Entry = Builder.block(PhiFunction, "entry");
  Handle Left = Builder.block(PhiFunction, "left");
  Handle Right = Builder.block(PhiFunction, "right");
  Handle Join = Builder.block(PhiFunction, "join");
  Handle Arg0 = Builder.parameter(Entry, I1, "c");
  Handle Arg1 = Builder.parameter(Entry, I32, "a");
  Handle Arg2 = Builder.parameter(Entry, I32, "b");
  Builder.condBr(Entry, Arg0, Left, Right);
  Builder.br(Left, Join);
  Builder.br(Right, Join);
  Handle Phi = Builder.phi(Join, I32, {Arg1, Arg2}, {Left, Right});
  Builder.ret(Join, Phi);
  EXPECT_TRUE(Builder.verify(Error)) << Error;

  Handle SwitchType = Builder.functionType(I32, {I32});
  Handle SwitchFunction = Builder.function(SwitchType, "switch_fn");
  Handle SwitchEntry = Builder.block(SwitchFunction, "entry");
  Handle Case0 = Builder.block(SwitchFunction, "case0");
  Handle Case1 = Builder.block(SwitchFunction, "case1");
  Handle Fallback = Builder.block(SwitchFunction, "default");
  Handle SwitchArg = Builder.parameter(SwitchEntry, I32, "x");
  Handle C0 = Builder.constantInteger(I32, 0);
  Handle C1 = Builder.constantInteger(I32, 1);
  Handle R0 = Builder.constantInteger(I32, 10);
  Handle R1 = Builder.constantInteger(I32, 20);
  Handle Rd = Builder.constantInteger(I32, 30);
  Builder.switchInst(SwitchEntry, SwitchArg, Fallback, {C0, C1},
                     {Case0, Case1});
  Builder.ret(Case0, R0);
  Builder.ret(Case1, R1);
  Builder.ret(Fallback, Rd);
  EXPECT_TRUE(Builder.verify(Error)) << Error;

  Handle FloatFunctionType =
      Builder.functionType(DoubleType, {DoubleType, DoubleType});
  Handle FloatFunction = Builder.function(FloatFunctionType, "float_fn");
  Handle FloatBlock = Builder.block(FloatFunction, "entry");
  Handle Fa = Builder.parameter(FloatBlock, DoubleType, "a");
  Handle Fb = Builder.parameter(FloatBlock, DoubleType, "b");
  Handle Neg = Builder.fneg(FloatBlock, Fa);
  Handle Cmp = Builder.fcmp(llvm::CmpInst::FCMP_OEQ, FloatBlock, Neg, Fb);
  (void)Cmp;
  Handle Zero = Builder.constantZero(DoubleType);
  Builder.ret(FloatBlock, Zero);
  EXPECT_TRUE(Builder.verify(Error)) << Error;

  // Attributes, metadata, and reflection.
  Handle Nounwind = Builder.attributeEnum("nounwind");
  Handle StringAttr = Builder.attributeString("target-cpu", "generic");
  Handle IntegerAttr = Builder.attributeInteger("align", 8);
  Handle ByvalAttr = Builder.attributeType("byval", I32);
  ASSERT_TRUE(Builder.addFunctionAttribute(Memory, Nounwind));
  EXPECT_FALSE(Builder.lastError().empty() == false);
  Handle MdString = Builder.metadataString("pllvm.test");
  Handle MdInt = Builder.metadataInteger(1);
  ASSERT_NE(MdString, InvalidHandle);
  ASSERT_NE(MdInt, InvalidHandle);
  Handle MdNode = Builder.metadataNode({MdString, MdInt});
  ASSERT_NE(MdNode, InvalidHandle);
  EXPECT_TRUE(Builder.attachMetadata(Loaded, "pllvm.test", MdNode));
  Handle Named = Builder.namedMetadata("llvm.test", {MdNode});
  ASSERT_NE(Named, InvalidHandle);
  EXPECT_TRUE(Builder.isValidHandle(Named));
  EXPECT_EQ(Builder.functionName(Memory), "memory");
  (void)StringAttr;
  (void)IntegerAttr;
  (void)ByvalAttr;

  EXPECT_EQ(Builder.gep(0, I32, 0, {}), InvalidHandle);
  EXPECT_FALSE(Builder.lastError().empty());
  ASSERT_EQ(Builder.phi(0, I32, {One}, {}), InvalidHandle);
  EXPECT_FALSE(Builder.lastError().empty());
}

TEST(Builder, MetadataAndAttributeConstructors) {
  llvm::LLVMContext Context;
  Builder Builder(Context, "attrs");
  Handle I32 = Builder.integerType(32);
  Handle FnType = Builder.functionType(I32, {});
  Handle Fn = Builder.function(FnType, "f");
  Handle Block = Builder.block(Fn, "entry");
  Handle Value = Builder.constantInteger(I32, 0);
  Handle Load = Builder.load(Block, I32, Builder.createAlloca(Block, I32));
  Builder.ret(Block, Value);
  Handle Str = Builder.metadataString("kind");
  Handle Integer = Builder.metadataInteger(7);
  Handle Node = Builder.metadataNode({Str, Integer});
  ASSERT_TRUE(Builder.attachMetadata(Load, "pllvm.test", Node));
  EXPECT_EQ(Builder.attributeEnum("noundef") != InvalidHandle, true);
  EXPECT_EQ(Builder.attributeAlignment(16) != InvalidHandle, true);
  EXPECT_TRUE(
      Builder.addFunctionAttribute(Fn, Builder.attributeString("test", "x")));
  std::string Error;
  EXPECT_TRUE(Builder.verify(Error)) << Error;
}

TEST(Builder, DebugInfoConstructorsAndAttachments) {
  llvm::LLVMContext Context;
  Builder Builder(Context, "debug_info");
  Handle I32 = Builder.integerType(32);
  Handle FnType = Builder.functionType(I32, {I32});
  Handle Function = Builder.function(FnType, "add");
  Handle Block = Builder.block(Function, "entry");
  Handle Argument = Builder.parameter(Block, I32, "x");
  Handle Sum = Builder.add(Block, Argument, Argument, "sum");
  Builder.ret(Block, Sum);

  Handle File = Builder.diFile("debug.pll", "/src");
  ASSERT_NE(File, InvalidHandle);
  Handle CompileUnit =
      Builder.diCompileUnit(File, "pllvm-test", 0, false, "", 0, 1);
  ASSERT_NE(CompileUnit, InvalidHandle);
  Handle IntType = Builder.diBasicType("i32", 32, DIBasicTypeEncoding::Signed);
  ASSERT_NE(IntType, InvalidHandle);
  Handle SubroutineType = Builder.diSubroutineType({IntType, IntType});
  ASSERT_NE(SubroutineType, InvalidHandle);
  Handle Subprogram = Builder.diSubprogram(
      File, "add", "add", File, 1, SubroutineType, 1, 0,
      static_cast<unsigned>(llvm::DISubprogram::SPFlagDefinition));
  ASSERT_NE(Subprogram, InvalidHandle);
  ASSERT_TRUE(Builder.attachSubprogram(Function, Subprogram));

  Handle Location = Builder.diLocation(2, 3, Subprogram);
  ASSERT_NE(Location, InvalidHandle);
  ASSERT_TRUE(Builder.attachDebugLocation(Sum, Location));
  EXPECT_EQ(Builder.metadataKind(Location), "di_location");
  EXPECT_EQ(Builder.instructionMetadata(Sum, "dbg"), Location);

  Handle Member =
      Builder.diMemberType(File, "a", File, 1, 32, 32, 0, 0, IntType);
  ASSERT_NE(Member, InvalidHandle);
  Handle Pair = Builder.diCompositeType(DICompositeTypeKind::Struct, File,
                                        "Pair", File, 1, 64, 32, 0, {Member});
  ASSERT_NE(Pair, InvalidHandle);
  EXPECT_EQ(Builder.metadataKind(Pair), "di_composite_type");
  EXPECT_EQ(Builder.metadataOperandCount(Pair) > 0, true);

  Handle Pointer = Builder.diDerivedType(DIDerivedTypeKind::Pointer, IntType,
                                         "ptr", File, 1, 64, 64, 0, File);
  ASSERT_NE(Pointer, InvalidHandle);
  EXPECT_EQ(Builder.metadataKind(Pointer), "di_derived_type");

  Handle Lexical = Builder.diLexicalBlock(Subprogram, File, 3, 1);
  ASSERT_NE(Lexical, InvalidHandle);
  Handle Local = Builder.diLocalVariable(Lexical, "tmp", File, 3, IntType);
  ASSERT_NE(Local, InvalidHandle);
  EXPECT_EQ(Builder.metadataKind(Local), "di_local_variable");

  EXPECT_EQ(Builder.metadataKind(File), "di_file");
  EXPECT_EQ(Builder.metadataKind(CompileUnit), "di_compile_unit");
  EXPECT_EQ(Builder.metadataKind(IntType), "di_basic_type");
  EXPECT_EQ(Builder.metadataKind(SubroutineType), "di_subroutine_type");
  EXPECT_EQ(Builder.metadataKind(Subprogram), "di_subprogram");

  EXPECT_EQ(Builder.diCompileUnit(InvalidHandle, "bad", 0, false, ""),
            InvalidHandle);
  EXPECT_FALSE(Builder.lastError().empty());
  EXPECT_EQ(Builder.diLocation(1, 1, File), InvalidHandle);
  EXPECT_FALSE(Builder.lastError().empty());
  EXPECT_FALSE(Builder.attachDebugLocation(Sum, File));
  EXPECT_FALSE(Builder.lastError().empty());

  std::string Error;
  EXPECT_TRUE(Builder.verify(Error)) << Error;
  std::string Text = Builder.print();
  EXPECT_NE(Text.find("!llvm.dbg.cu"), std::string::npos);
  EXPECT_NE(Text.find("!DISubprogram"), std::string::npos);
}

TEST(Builder, CAbiReflectionAndControlFlow) {
  void *Raw = pllvmBuilderCreate("reflection", 10, nullptr, 0);
  ASSERT_NE(Raw, nullptr);
  Handle I32 = pllvmBuilderIntegerType(Raw, 32);
  Handle I64 = pllvmBuilderIntegerType(Raw, 64);
  ASSERT_EQ(pllvmBuilderTypeKind(Raw, I32), 1u);
  EXPECT_EQ(pllvmBuilderTypeSize(Raw, I32), 4u);
  EXPECT_EQ(pllvmBuilderTypeAlign(Raw, I32), 4u);

  uint64_t Fields[] = {I32, I64};
  Handle Record = pllvmBuilderStructType(Raw, Fields, 2, 0);
  ASSERT_NE(Record, InvalidHandle);
  EXPECT_EQ(pllvmBuilderTypeKind(Raw, Record), 6u);
  EXPECT_EQ(pllvmBuilderStructFieldCount(Raw, Record), 2u);
  Handle Field = pllvmBuilderStructField(Raw, Record, 1);
  ASSERT_NE(Field, InvalidHandle);
  EXPECT_EQ(pllvmBuilderTypeSize(Raw, Field), 8u);

  Handle Array = pllvmBuilderArrayType(Raw, I32, 4);
  EXPECT_EQ(pllvmBuilderArrayLength(Raw, Array), 4u);
  Handle Element = pllvmBuilderArrayElement(Raw, Array);
  ASSERT_NE(Element, InvalidHandle);
  EXPECT_EQ(pllvmBuilderTypeKind(Raw, Element), 1u);

  Handle FunctionType = pllvmBuilderFunctionType(Raw, I32, nullptr, 0, 0);
  EXPECT_EQ(pllvmBuilderFunctionParamCount(Raw, FunctionType), 0u);
  EXPECT_EQ(pllvmBuilderFunctionVararg(Raw, FunctionType), 0);
  Handle ReturnType = pllvmBuilderFunctionReturn(Raw, FunctionType);
  ASSERT_NE(ReturnType, InvalidHandle);
  EXPECT_EQ(pllvmBuilderTypeSize(Raw, ReturnType), 4u);

  Handle Function = pllvmBuilderFunction(Raw, FunctionType, "flow", 4, 0);
  Handle Entry = pllvmBuilderBlock(Raw, Function, "entry", 5);
  Handle Yes = pllvmBuilderBlock(Raw, Function, "yes", 3);
  Handle No = pllvmBuilderBlock(Raw, Function, "no", 2);
  Handle One = pllvmBuilderConstantInt(Raw, I32, 1);
  Handle Two = pllvmBuilderConstantInt(Raw, I32, 2);
  Handle Zero = pllvmBuilderConstantZero(Raw, I32);
  ASSERT_NE(Zero, InvalidHandle);
  Handle Condition = pllvmBuilderIcmp(Raw, 0 /* eq */, Entry, One, One);
  ASSERT_NE(Condition, InvalidHandle);
  (void)pllvmBuilderCondBr(Raw, Entry, Condition, Yes, No);
  (void)pllvmBuilderRet(Raw, Yes, One);
  (void)pllvmBuilderRet(Raw, No, Two);
  EXPECT_EQ(pllvmBuilderIsValid(Raw, I32), 1);
  EXPECT_EQ(pllvmBuilderVerify(Raw), 1);
  char Text[64] = {};
  EXPECT_GT(pllvmBuilderPrint(Raw, Text, sizeof(Text)), 0u);
  char Error[8] = {};
  EXPECT_EQ(pllvmBuilderLastError(Raw, Error, sizeof(Error)), 0u);
  EXPECT_EQ(pllvmBuilderEraseFunction(Raw, Function), 1);
  pllvmBuilderDestroy(Raw);
}

TEST(Builder, AddsOperandBundlesToCalls) {
  llvm::LLVMContext Context;
  Builder Builder(Context, "operand-bundles");
  Handle I32 = Builder.integerType(32);
  Handle Type = Builder.functionType(I32, {I32});
  Handle Callee = Builder.function(Type, "callee");
  Handle Caller = Builder.function(Type, "caller");
  Handle Block = Builder.block(Caller, "entry");
  Handle Argument = Builder.parameter(Block, I32, "x");
  Handle Call = Builder.call(Block, Callee, {Argument});
  ASSERT_NE(Call, InvalidHandle) << Builder.lastError().str();
  EXPECT_TRUE(Builder.addOperandBundle(Call, "deopt", {Argument}))
      << Builder.lastError().str();
  EXPECT_TRUE(Builder.isValidHandle(Call));
  Builder.ret(Block, Call);
  std::string Error;
  EXPECT_TRUE(Builder.verify(Error)) << Error;
  std::string Text = Builder.print();
  EXPECT_NE(Text.find("\"deopt\"(i32 %x)"), std::string::npos) << Text;
}

TEST(Builder, ErasedMetadataHandlesBecomeInvalid) {
  llvm::LLVMContext Context;
  Builder Builder(Context, "metadata-erasure");
  Handle Text = Builder.metadataString("tag");
  ASSERT_NE(Text, InvalidHandle);
  EXPECT_TRUE(Builder.eraseMetadata(Text));
  EXPECT_FALSE(Builder.isValidHandle(Text));

  Handle Value = Builder.metadataInteger(1);
  Handle Node = Builder.metadataNode({Value});
  ASSERT_NE(Node, InvalidHandle);
  Handle Named = Builder.namedMetadata("pllvm.test", {Node});
  ASSERT_NE(Named, InvalidHandle);
  EXPECT_TRUE(Builder.eraseNamedMetadata(Named));
  EXPECT_FALSE(Builder.isValidHandle(Named));
}

TEST(Builder, CAbiErasureModuleAndCallAttributes) {
  void *Raw = pllvmBuilderCreate("cabi-erasure", 12, nullptr, 0);
  ASSERT_NE(Raw, nullptr);
  Handle I32 = pllvmBuilderIntegerType(Raw, 32);
  uint64_t Params[] = {I32, I32};
  Handle FnType = pllvmBuilderFunctionType(Raw, I32, Params, 2, 0);
  Handle Function = pllvmBuilderFunction(Raw, FnType, "f", 1, 0);
  Handle Block = pllvmBuilderBlock(Raw, Function, "entry", 5);
  Handle Lhs = pllvmBuilderParam(Raw, Block, I32, "lhs", 3);
  Handle Rhs = pllvmBuilderParam(Raw, Block, I32, "rhs", 3);
  uint64_t AddOperands[] = {Lhs, Rhs};
  Handle Sum = pllvmBuilderInstruction(Raw, llvm::Instruction::Add, Block,
                                       AddOperands, 2, I32);
  ASSERT_NE(Sum, InvalidHandle);
  EXPECT_EQ(pllvmBuilderReplaceAllUses(Raw, Sum, Lhs), 1);
  EXPECT_EQ(pllvmBuilderEraseInstruction(Raw, Sum), 1);
  EXPECT_EQ(pllvmBuilderIsValid(Raw, Sum), 0);
  (void)pllvmBuilderRet(Raw, Block, Lhs);
  ASSERT_EQ(pllvmBuilderVerify(Raw), 1);

  const char *Layout = "e-p:64:64";
  pllvmBuilderSetModuleDataLayout(Raw, Layout, std::strlen(Layout));
  char Buffer[128] = {};
  EXPECT_EQ(pllvmBuilderModuleDataLayout(Raw, Buffer, sizeof(Buffer)),
            std::strlen(Layout));
  EXPECT_STREQ(Buffer, Layout);

  Handle VoidFnType = pllvmBuilderFunctionType(Raw, I32, nullptr, 0, 0);
  Handle Callee = pllvmBuilderFunction(Raw, VoidFnType, "callee", 6, 0);
  Handle Caller = pllvmBuilderFunction(Raw, VoidFnType, "caller", 6, 0);
  Handle CallerBlock = pllvmBuilderBlock(Raw, Caller, "entry", 5);
  Handle Call =
      pllvmBuilderCall(Raw, CallerBlock, Callee, nullptr, 0, nullptr, 0);
  ASSERT_NE(Call, InvalidHandle)
      << pllvmBuilderLastError(Raw, Buffer, 128) << Buffer;
  Handle Nounwind = pllvmBuilderAttributeEnum(Raw, "nounwind", 8);
  ASSERT_NE(Nounwind, InvalidHandle);
  EXPECT_EQ(pllvmBuilderAddCallFunctionAttr(Raw, Call, Nounwind), 1);
  (void)pllvmBuilderRet(Raw, CallerBlock, I32);
  EXPECT_EQ(pllvmBuilderEraseFunction(Raw, Caller), 1);
  EXPECT_EQ(pllvmBuilderIsValid(Raw, Caller), 0);
  Handle Global = pllvmBuilderGlobal(Raw, I32, "g", 1, 0);
  ASSERT_NE(Global, InvalidHandle);
  EXPECT_EQ(pllvmBuilderEraseGlobal(Raw, Global), 1);
  EXPECT_EQ(pllvmBuilderIsValid(Raw, Global), 0);
  pllvmBuilderDestroy(Raw);
}

TEST(Builder, CoversPropertiesConstantsAndMetadata) {
  llvm::LLVMContext Context;
  Builder Builder(Context, "properties");
  Handle I8 = Builder.integerType(8);
  Handle I32 = Builder.integerType(32);
  Handle I64 = Builder.integerType(64);
  Handle ArrayType = Builder.arrayType(I8, 4);
  Handle StructType = Builder.structType({I32, I64}, false, "Pair");
  Handle VectorType = Builder.vectorType(I32, 2);
  Handle FnType = Builder.functionType(I32, {I32});
  Handle Function = Builder.function(FnType, "entry", 0);
  ASSERT_NE(Function, InvalidHandle);
  ASSERT_TRUE(Builder.setFunctionVisibility(Function, 1));
  ASSERT_TRUE(Builder.setFunctionCallingConv(Function, 14));
  ASSERT_TRUE(Builder.setFunctionDSOLocal(Function, true));
  ASSERT_TRUE(Builder.setFunctionUnnamedAddr(Function, 1));
  ASSERT_TRUE(Builder.setFunctionSection(Function, ".text.entry"));
  ASSERT_TRUE(Builder.setFunctionComdat(Function, "entry_comdat"));
  ASSERT_TRUE(
      Builder.addReturnAttribute(Function, Builder.attributeEnum("noundef")));
  ASSERT_TRUE(Builder.addParameterAttribute(Function, 0,
                                            Builder.attributeEnum("signext")));

  Handle Global = Builder.global(StructType, "data", false);
  ASSERT_NE(Global, InvalidHandle);
  ASSERT_TRUE(Builder.setGlobalVisibility(Global, 1));
  ASSERT_TRUE(Builder.setGlobalThreadLocal(Global, true, 3));
  ASSERT_TRUE(Builder.setGlobalDSOLocal(Global, true));
  ASSERT_TRUE(Builder.setGlobalUnnamedAddr(Global, 2));
  ASSERT_TRUE(Builder.setGlobalSection(Global, ".data.entry"));
  ASSERT_TRUE(Builder.setGlobalComdat(Global, "entry_comdat"));
  ASSERT_TRUE(Builder.setGlobalAlignment(Global, 16));
  ASSERT_TRUE(Builder.setGlobalExternallyInitialized(Global, true));
  ASSERT_TRUE(Builder.addGlobalAttribute(
      Global, Builder.attributeString("pllvm.note", "value")));

  Handle String = Builder.constantString(ArrayType, "abc");
  ASSERT_NE(String, InvalidHandle);
  Handle I8Zero = Builder.constantZero(I8);
  Handle Array =
      Builder.constantArray(ArrayType, {I8Zero, I8Zero, I8Zero, I8Zero});
  ASSERT_NE(Array, InvalidHandle);

  Handle Zeros = Builder.constantZero(I32);
  Handle I64Zero = Builder.constantZero(I64);
  Handle Vector = Builder.constantVector(VectorType, {Zeros, Zeros});
  ASSERT_NE(Vector, InvalidHandle);
  Handle StructValue = Builder.constantStruct(StructType, {Zeros, I64Zero});
  ASSERT_NE(StructValue, InvalidHandle);
  ASSERT_TRUE(Builder.setGlobalInitializer(Global, StructValue));
  Handle InlineAsm = Builder.constantInlineAsm(Builder.functionType(I32, {}),
                                               "nop", "", false);
  ASSERT_NE(InlineAsm, InvalidHandle);

  Handle Block = Builder.block(Function, "entry");
  Handle Target = Builder.block(Function, "target");
  Handle Argument = Builder.parameter(Block, I32, "x");
  EXPECT_EQ(Builder.br(Block, Target), InvalidHandle);
  EXPECT_TRUE(Builder.lastError().empty()) << Builder.lastError().str();
  EXPECT_EQ(Builder.ret(Target, Argument), InvalidHandle);
  Handle BlockAddress = Builder.constantBlockAddress(Function, Target);
  ASSERT_NE(BlockAddress, InvalidHandle);
  Handle PointerType = Builder.pointerType();
  Handle AddressGlobal = Builder.global(PointerType, "address");
  ASSERT_TRUE(Builder.setGlobalInitializer(AddressGlobal, BlockAddress));

  Handle Distinct = Builder.metadataDistinctNode({Builder.metadataString("x")});
  Handle Floating = Builder.metadataFloat(1.5);
  Handle NullMetadata = Builder.metadataNull();
  Handle GlobalMetadata = Builder.metadataGlobal(Function);
  ASSERT_NE(Distinct, InvalidHandle);
  ASSERT_NE(Floating, InvalidHandle);
  ASSERT_NE(NullMetadata, InvalidHandle);
  ASSERT_NE(GlobalMetadata, InvalidHandle);
  ASSERT_TRUE(Builder.attachValueMetadata(Function, "pllvm.fn", Distinct));
  ASSERT_TRUE(Builder.attachValueMetadata(Global, "pllvm.global", Distinct));

  std::string Error;
  EXPECT_TRUE(Builder.verify(Error)) << Error;
  std::string Text = Builder.print();
  EXPECT_NE(Text.find("thread_local(localexec)"), std::string::npos);
  EXPECT_NE(Text.find("preserve_mostcc"), std::string::npos);
  EXPECT_NE(Text.find("section \".text.entry\""), std::string::npos);
  EXPECT_NE(Text.find("blockaddress(@entry"), std::string::npos);
}

TEST(Builder, CAbiPropertiesAndConstants) {
  void *Raw = pllvmBuilderCreate("c-properties", 12, nullptr, 0);
  ASSERT_NE(Raw, nullptr);
  Handle I8 = pllvmBuilderIntegerType(Raw, 8);
  Handle I32 = pllvmBuilderIntegerType(Raw, 32);
  Handle ArrayType = pllvmBuilderArrayType(Raw, I8, 4);
  Handle FnType = pllvmBuilderFunctionType(Raw, I32, &I32, 1, 0);
  Handle Function = pllvmBuilderFunction(Raw, FnType, "f", 1, 0);
  Handle Block = pllvmBuilderBlock(Raw, Function, "entry", 5);
  Handle Argument = pllvmBuilderParam(Raw, Block, I32, "x", 1);
  ASSERT_NE(Argument, InvalidHandle);
  EXPECT_EQ(pllvmBuilderSetFunctionCallingConv(Raw, Function, 14), 1);
  EXPECT_EQ(pllvmBuilderSetFunctionDsoLocal(Raw, Function, 1), 1);
  EXPECT_EQ(pllvmBuilderAddReturnAttr(
                Raw, Function, pllvmBuilderAttributeEnum(Raw, "noundef", 7)),
            1);
  EXPECT_EQ(pllvmBuilderAddParamAttr(
                Raw, Function, 0, pllvmBuilderAttributeEnum(Raw, "signext", 7)),
            1);
  Handle String = pllvmBuilderConstantString(Raw, ArrayType, "abc", 3);
  ASSERT_NE(String, InvalidHandle);
  Handle VectorType = pllvmBuilderVectorType(Raw, I32, 2, 0);
  Handle Zero = pllvmBuilderConstantZero(Raw, I32);
  uint64_t Constants[] = {Zero, Zero};
  EXPECT_NE(pllvmBuilderConstantVector(Raw, VectorType, Constants, 2),
            InvalidHandle);
  Handle I8Zero = pllvmBuilderConstantZero(Raw, I8);
  uint64_t Elements[] = {I8Zero, I8Zero, I8Zero, I8Zero};
  EXPECT_NE(pllvmBuilderConstantArray(Raw, ArrayType, Elements, 4),
            InvalidHandle);
  (void)pllvmBuilderRet(Raw, Block, Argument);
  Handle MetadataString = pllvmBuilderMetadataString(Raw, "kind", 4);
  ASSERT_NE(MetadataString, InvalidHandle);
  Handle Metadata = pllvmBuilderMetadataDistinctNode(Raw, &MetadataString, 1);
  ASSERT_NE(Metadata, InvalidHandle);
  EXPECT_EQ(
      pllvmBuilderAttachValueMetadata(Raw, Function, "pllvm.c", 7, Metadata),
      1);
  char Error[512] = {};
  EXPECT_EQ(pllvmBuilderVerify(Raw), 1)
      << pllvmBuilderLastError(Raw, Error, sizeof(Error)) << Error;
  pllvmBuilderDestroy(Raw);
}
