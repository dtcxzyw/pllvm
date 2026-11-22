// SPDX-License-Identifier: Apache-2.0
#include "pllvm/SemIR/SemIR.h"
#include "pllvm/SemIR/Interface.h"

#include "gtest/gtest.h"

using namespace pllvm::semir;
using pllvm::NodeId;

TEST(SemIR, StableIdsAndStores) {
  Module module;
  TypeId i32 = module.Types.addInteger(32);
  TypeId ptr = module.Types.addPointer(i32, 0);
  EXPECT_EQ(i32.getRawEncoding(), 0u);
  EXPECT_EQ(ptr.getRawEncoding(), 1u);
  EXPECT_EQ(module.Types.get(i32).Kind, TypeKind::Integer);
  EXPECT_EQ(module.Types.get(i32).Data0, 32u);
  EXPECT_EQ(module.Types.get(ptr).Data0, i32.getRawEncoding());

  NameId name = module.Names.add("entry");
  EXPECT_EQ(module.Names.get(name), "entry");
  EXPECT_EQ(module.Names.add("entry"), name);
  EXPECT_EQ(module.Names.add("other").getRawEncoding(), 1u);

  ConstantId zero = module.Constants.addSimple(ConstantKind::Zero, i32);
  EXPECT_EQ(module.Constants.get(zero).Kind, ConstantKind::Zero);
  ValueId value =
      module.Values.add(ValueKind::Constant, i32, zero.getRawEncoding());
  EXPECT_EQ(module.Values.get(value).Kind, ValueKind::Constant);
  EXPECT_EQ(module.Values.get(value).Data, zero.getRawEncoding());
}

TEST(SemIR, InstructionHeaderAndSideTables) {
  EXPECT_EQ(sizeof(Inst), 16u);
  Module module;
  TypeId i32 = module.Types.addInteger(32);
  ValueId lhs = module.Values.add(ValueKind::Argument, i32, 0);
  ValueId rhs = module.Values.add(ValueKind::Argument, i32, 1);
  InstId add = module.Insts.add(Opcode::Add, i32, {lhs, rhs}, NodeId(42));
  EXPECT_EQ(module.Insts.get(add).Kind, Opcode::Add);
  EXPECT_EQ(module.Insts.get(add).Type, i32);
  EXPECT_EQ(module.Insts.getParseNode(add), NodeId(42));
  ASSERT_EQ(module.Insts.getOperandCount(add), 2u);
  EXPECT_EQ(module.Insts.getOperands(add)[0], lhs);
  EXPECT_EQ(module.Insts.getOperands(add)[1], rhs);

  InstId ret =
      module.Insts.add(Opcode::Ret, module.Types.addVoid(), {}, NodeId(43));
  EXPECT_EQ(module.Insts.getOperandCount(ret), 0u);
  EXPECT_TRUE(isTerminator(Opcode::Ret));
  EXPECT_FALSE(isTerminator(Opcode::Add));
}

TEST(SemIR, TypesAndConstants) {
  Module module;
  TypeId i32 = module.Types.addInteger(32);
  TypeId array = module.Types.addArray(i32, 4);
  EXPECT_EQ(module.Types.get(array).Kind, TypeKind::Array);
  EXPECT_EQ(module.Types.get(array).Data1, 4u);

  llvm::APInt intValue(32, 1234);
  ConstantId c = module.Constants.addInteger(i32, intValue);
  EXPECT_EQ(module.Constants.getInteger(c), intValue);

  ConstantId elements[] = {c, c};
  ConstantId aggregate =
      module.Constants.addAggregate(ConstantKind::Array, array, elements);
  EXPECT_EQ(module.Constants.getElements(aggregate).size(), 2u);
}

TEST(SemIR, BlocksAndFunctions) {
  Module module;
  TypeId voidType = module.Types.addVoid();
  TypeId fnType = module.Types.addFunction(voidType, {}, false);
  NameId fnName = module.Names.add("f");
  Function function;
  function.Name = fnName;
  function.Type = fnType;
  module.Functions.push_back(function);
  FunctionId fnId(0);

  NameId entry = module.Names.add("entry");
  BlockId block = module.Blocks.add(entry, fnId);
  InstId ret = module.Insts.add(Opcode::Ret, voidType, {}, NodeId(0));
  module.Blocks.addInstruction(block, ret);
  ASSERT_EQ(module.Blocks.get(block).Insts.size(), 1u);
  EXPECT_EQ(module.Blocks.get(block).Insts[0], ret);
}

TEST(SemIR, InterfaceVersionCompatibility) {
  std::string header =
      "pllvm-interface 1\nmodule foo\ntarget x86_64\nconfig fast\nmangling 1\n";
  EXPECT_TRUE(interfaceIsCompatible(header, "x86_64", "fast"));
  EXPECT_FALSE(interfaceIsCompatible(header, "aarch64", "fast"));
  EXPECT_FALSE(interfaceIsCompatible(header, "x86_64", "slow"));
  EXPECT_FALSE(interfaceIsCompatible("pllvm-interface 2", "x86_64", "fast"));
  EXPECT_FALSE(interfaceIsCompatible(
      "pllvm-interface 1\nmodule foo\ntarget x86_64\nconfig fast\n", "x86_64",
      "fast"));
  EXPECT_FALSE(interfaceIsCompatible(
      "pllvm-interface 1\nmodule foo\ntarget x86_64\nconfig fast\n"
      "mangling 2\n",
      "x86_64", "fast"));
}
