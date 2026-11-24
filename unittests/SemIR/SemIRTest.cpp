// SPDX-License-Identifier: Apache-2.0
#include "pllvm/SemIR/SemIR.h"
#include "pllvm/SemIR/Interface.h"

#include "gtest/gtest.h"

using namespace pllvm::semir;
using pllvm::NodeId;

TEST(SemIR, StableIdsAndStores) {
  Module module;
  TypeId i32 = module.Types.addInteger(32);
  TypeId ptr = module.Types.addPointer(0);
  EXPECT_EQ(i32.getRawEncoding(), 0u);
  EXPECT_EQ(ptr.getRawEncoding(), 1u);
  EXPECT_EQ(module.Types.get(i32).Kind, TypeKind::Integer);
  EXPECT_EQ(module.Types.get(i32).Data0, 32u);
  EXPECT_EQ(module.Types.get(ptr).Kind, TypeKind::Pointer);
  EXPECT_EQ(module.Types.get(ptr).Data1, 0u);
  TypeId ptr1 = module.Types.addPointer(1);
  EXPECT_EQ(module.Types.get(ptr1).Data1, 1u);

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
      "pllvm-interface 11\npackage foo\nmodule foo\ntarget x86_64\n"
      "datalayout dl\nconfig fast\nmangling 3\n";
  EXPECT_TRUE(interfaceIsCompatible(header, "foo", "x86_64", "dl", "fast"));
  EXPECT_FALSE(interfaceIsCompatible(header, "foo", "aarch64", "dl", "fast"));
  EXPECT_FALSE(interfaceIsCompatible(header, "foo", "x86_64", "other", "fast"));
  EXPECT_FALSE(interfaceIsCompatible(header, "foo", "x86_64", "dl", "slow"));
  EXPECT_FALSE(interfaceIsCompatible("pllvm-interface 11", "foo", "x86_64",
                                     "dl", "fast"));
  EXPECT_FALSE(interfaceIsCompatible(
      "pllvm-interface 11\npackage foo\nmodule foo\ntarget x86_64\n"
      "datalayout dl\nconfig fast\n",
      "foo", "x86_64", "dl", "fast"));
  EXPECT_FALSE(interfaceIsCompatible(
      "pllvm-interface 11\npackage foo\nmodule foo\ntarget x86_64\n"
      "datalayout dl\nconfig fast\nmangling 1\n",
      "foo", "x86_64", "dl", "fast"));
  EXPECT_FALSE(interfaceIsCompatible(header, "bar", "x86_64", "dl", "fast"));
}

TEST(SemIR, InterfaceRoundTripsVisibleFacts) {
  Module module;
  TypeId i32 = module.Types.addInteger(32);
  TypeId i64 = module.Types.addInteger(64);
  NameId pairName = module.Names.add("Pair");
  TypeId pair = module.Types.addNamedStruct(pairName);
  module.Types.setStructModule(pair, module.Names.add("facts"));
  module.Types.setStructBody(pair, {i32, i64}, false);
  module.ExportedTypes.push_back({pairName, pair});

  ConstantId seven = module.Constants.addInteger(i64, llvm::APInt(64, 7));
  module.ExportedConstants.push_back({module.Names.add("N"), i64, seven});

  TypeId functionType = module.Types.addFunction(i32, {i32}, false);
  NameId visibleName = module.Names.add("visible");
  Function visible;
  visible.Name = visibleName;
  visible.Type = functionType;
  Attribute nounwind;
  nounwind.Kind = AttributeKind::Enum;
  nounwind.Name = module.Names.add("nounwind");
  visible.Attributes.push_back(module.Attributes.add(nounwind));
  visible.CC = CallingConv::Fast;
  visible.DLLStorage = DLLStorageClass::Export;
  visible.DsoLocal = true;
  visible.UnnamedAddr = 1;
  visible.Section = module.Names.add("sec");
  visible.Comdat = module.Names.add("com");
  visible.GC = module.Names.add("gc");
  visible.Personality = module.Names.add("pers");
  module.Functions.push_back(visible);

  NameId externalName = module.Names.add("external");
  Function external;
  external.Name = externalName;
  external.Type = functionType;
  external.IsDeclaration = true;
  external.IsExternal = true;
  module.Functions.push_back(external);

  NameId dataName = module.Names.add("data");
  Global data;
  data.Name = dataName;
  data.Type = i32;
  data.Init = module.Constants.addSimple(ConstantKind::Zero, i32);
  module.Globals.push_back(data);

  MetaItem item;
  item.Name = module.Names.add("id");
  item.Kind = MetaItemKind::Template;
  module.MetaItems.push_back(std::move(item));
  module.DataLayout = "dl";
  module.ModulePath = "facts";
  module.TargetTriple = "x86_64";
  module.Configuration = "cfg";

  std::string text;
  llvm::raw_string_ostream os(text);
  writeInterface(module, "facts", "x86_64", "dl", "cfg", os);
  os.flush();
  EXPECT_NE(text.find("type Pair {i32,i64,}"), std::string::npos);
  EXPECT_NE(text.find("constant N i64 i64:7"), std::string::npos);
  EXPECT_NE(text.find("declare function external"), std::string::npos);
  EXPECT_NE(text.find("attr function visible function e nounwind"),
            std::string::npos);
  EXPECT_NE(text.find("mangling 3"), std::string::npos);

  auto parsedOrErr = readInterface(text);
  if (!parsedOrErr) {
    ADD_FAILURE() << llvm::toString(parsedOrErr.takeError());
    return;
  }
  const Module &parsed = **parsedOrErr;
  EXPECT_EQ(parsed.ModulePath, "facts");
  EXPECT_EQ(parsed.TargetTriple, "x86_64");
  EXPECT_EQ(parsed.DataLayout, "dl");
  EXPECT_EQ(parsed.Configuration, "cfg");
  ASSERT_EQ(parsed.ExportedTypes.size(), 1u);
  EXPECT_EQ(parsed.Names.get(parsed.ExportedTypes[0].Name), "Pair");
  EXPECT_EQ(parsed.Types.get(parsed.ExportedTypes[0].Type).Kind,
            TypeKind::Struct);
  EXPECT_EQ(parsed.Names.get(
                parsed.Types.getStructModule(parsed.ExportedTypes[0].Type)),
            "facts");
  ASSERT_EQ(parsed.ExportedConstants.size(), 1u);
  EXPECT_EQ(parsed.Names.get(parsed.ExportedConstants[0].Name), "N");
  EXPECT_EQ(parsed.Constants.getInteger(parsed.ExportedConstants[0].Value),
            llvm::APInt(64, 7));
  ASSERT_EQ(parsed.Functions.size(), 2u);
  EXPECT_TRUE(parsed.Functions[1].IsDeclaration);
  ASSERT_EQ(parsed.Functions[0].Attributes.size(), 1u);
  EXPECT_EQ(parsed.Names.get(
                parsed.Attributes.get(parsed.Functions[0].Attributes[0]).Name),
            "nounwind");
  EXPECT_EQ(parsed.Functions[0].CC, CallingConv::Fast);
  EXPECT_EQ(parsed.Functions[0].DLLStorage, DLLStorageClass::Export);
  EXPECT_TRUE(parsed.Functions[0].DsoLocal);
  EXPECT_EQ(parsed.Functions[0].UnnamedAddr, 1u);
  EXPECT_EQ(parsed.Names.get(parsed.Functions[0].Section), "sec");
  EXPECT_EQ(parsed.Names.get(parsed.Functions[0].Comdat), "com");
  EXPECT_EQ(parsed.Names.get(parsed.Functions[0].GC), "gc");
  EXPECT_EQ(parsed.Names.get(parsed.Functions[0].Personality), "pers");
  ASSERT_EQ(parsed.Globals.size(), 1u);
  EXPECT_EQ(parsed.Names.get(parsed.Globals[0].Name), "data");
  ASSERT_EQ(parsed.MetaItems.size(), 1u);
  EXPECT_EQ(parsed.MetaItems[0].Kind, MetaItemKind::Template);
}
