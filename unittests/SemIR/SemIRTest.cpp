// SPDX-License-Identifier: Apache-2.0
#include "pllvm/SemIR/SemIR.h"
#include "pllvm/SemIR/Interface.h"

#include "gtest/gtest.h"

using namespace pllvm::semir;
using pllvm::NodeId;

TEST(SemIR, StableIdsAndStores) {
  Module Original;
  TypeId I32 = Original.Types.addInteger(32);
  TypeId Ptr = Original.Types.addPointer(0);
  EXPECT_EQ(I32.getRawEncoding(), 0u);
  EXPECT_EQ(Ptr.getRawEncoding(), 1u);
  // Scalar types are interned.
  EXPECT_EQ(Original.Types.addInteger(32), I32);
  EXPECT_EQ(Original.Types.addPointer(0), Ptr);
  EXPECT_EQ(Original.Types.size(), 2u);
  EXPECT_EQ(Original.Types.get(I32).Kind, TypeKind::Integer);
  EXPECT_EQ(Original.Types.get(I32).Data0, 32u);
  EXPECT_EQ(Original.Types.get(Ptr).Kind, TypeKind::Pointer);
  EXPECT_EQ(Original.Types.get(Ptr).Data1, 0u);
  TypeId Ptr1 = Original.Types.addPointer(1);
  EXPECT_EQ(Original.Types.get(Ptr1).Data1, 1u);

  NameId Name = Original.Names.add("entry");
  EXPECT_EQ(Original.Names.get(Name), "entry");
  EXPECT_EQ(Original.Names.add("entry"), Name);
  EXPECT_EQ(Original.Names.add("other").getRawEncoding(), 1u);

  ConstantId Zero = Original.Constants.addSimple(ConstantKind::Zero, I32);
  EXPECT_EQ(Original.Constants.get(Zero).Kind, ConstantKind::Zero);
  ValueId Value =
      Original.Values.add(ValueKind::Constant, I32, Zero.getRawEncoding());
  EXPECT_EQ(Original.Values.get(Value).Kind, ValueKind::Constant);
  EXPECT_EQ(Original.Values.get(Value).Data, Zero.getRawEncoding());
}

TEST(SemIR, InstructionHeaderAndSideTables) {
  EXPECT_EQ(sizeof(Inst), 16u);
  Module Original;
  TypeId I32 = Original.Types.addInteger(32);
  ValueId Lhs = Original.Values.add(ValueKind::Argument, I32, 0);
  ValueId Rhs = Original.Values.add(ValueKind::Argument, I32, 1);
  InstId Add = Original.Insts.add(Opcode::Add, I32, {Lhs, Rhs}, NodeId(42));
  EXPECT_EQ(Original.Insts.get(Add).Kind, Opcode::Add);
  EXPECT_EQ(Original.Insts.get(Add).Type, I32);
  EXPECT_EQ(Original.Insts.getParseNode(Add), NodeId(42));
  ASSERT_EQ(Original.Insts.getOperandCount(Add), 2u);
  EXPECT_EQ(Original.Insts.getOperands(Add)[0], Lhs);
  EXPECT_EQ(Original.Insts.getOperands(Add)[1], Rhs);

  InstId Ret =
      Original.Insts.add(Opcode::Ret, Original.Types.addVoid(), {}, NodeId(43));
  EXPECT_EQ(Original.Insts.getOperandCount(Ret), 0u);
  EXPECT_TRUE(isTerminator(Opcode::Ret));
  EXPECT_FALSE(isTerminator(Opcode::Add));
}

TEST(SemIR, InterleavedInstructionAttachmentsStayWithTheirInstruction) {
  Module M;
  TypeId VoidType = M.Types.addVoid();
  InstId A = M.Insts.add(Opcode::Add, VoidType, {}, NodeId(1));
  InstId B = M.Insts.add(Opcode::Add, VoidType, {}, NodeId(2));

  NameId Kind1 = M.Names.add("kind1");
  NameId Kind2 = M.Names.add("kind2");
  MetadataId Metadata(0);
  M.Insts.addMetadataAttachment(A, {Metadata, Kind1});
  M.Insts.addMetadataAttachment(B, {Metadata, Kind2});
  M.Insts.addMetadataAttachment(A, {Metadata, Kind2});

  llvm::ArrayRef<MetadataAttachment> Attachments =
      M.Insts.getMetadataAttachments(A);
  ASSERT_EQ(Attachments.size(), 2u);
  EXPECT_EQ(Attachments[0].Kind, Kind1);
  EXPECT_EQ(Attachments[1].Kind, Kind2);
  Attachments = M.Insts.getMetadataAttachments(B);
  ASSERT_EQ(Attachments.size(), 1u);
  EXPECT_EQ(Attachments[0].Kind, Kind2);

  NameId Tag1 = M.Names.add("tag1");
  NameId Tag2 = M.Names.add("tag2");
  NameId Tag3 = M.Names.add("tag3");
  M.Insts.addOperandBundle(A, Tag1, {});
  M.Insts.addOperandBundle(B, Tag2, {});
  M.Insts.addOperandBundle(A, Tag3, {});
  llvm::ArrayRef<OperandBundle> Bundles = M.Insts.getOperandBundles(A);
  ASSERT_EQ(Bundles.size(), 2u);
  EXPECT_EQ(Bundles[0].Tag, Tag1);
  EXPECT_EQ(Bundles[1].Tag, Tag3);
  Bundles = M.Insts.getOperandBundles(B);
  ASSERT_EQ(Bundles.size(), 1u);
  EXPECT_EQ(Bundles[0].Tag, Tag2);

  AttributeId Attribute1(1);
  AttributeId Attribute2(2);
  AttributeId Attribute3(3);
  M.Insts.addAttribute(A, Attribute1);
  M.Insts.addAttribute(B, Attribute2);
  M.Insts.addAttribute(A, Attribute3);
  llvm::ArrayRef<AttributeId> Attributes = M.Insts.getAttributes(A);
  ASSERT_EQ(Attributes.size(), 2u);
  EXPECT_EQ(Attributes[0], Attribute1);
  EXPECT_EQ(Attributes[1], Attribute3);
  Attributes = M.Insts.getAttributes(B);
  ASSERT_EQ(Attributes.size(), 1u);
  EXPECT_EQ(Attributes[0], Attribute2);
}

TEST(SemIR, TypesAndConstants) {
  Module Original;
  TypeId I32 = Original.Types.addInteger(32);
  TypeId Array = Original.Types.addArray(I32, 4);
  EXPECT_EQ(Original.Types.get(Array).Kind, TypeKind::Array);
  EXPECT_EQ(Original.Types.get(Array).Data1, 4u);

  llvm::APInt IntValue(32, 1234);
  ConstantId C = Original.Constants.addInteger(I32, IntValue);
  EXPECT_EQ(Original.Constants.getInteger(C), IntValue);

  ConstantId Elements[] = {C, C};
  ConstantId Aggregate =
      Original.Constants.addAggregate(ConstantKind::Array, Array, Elements);
  EXPECT_EQ(Original.Constants.getElements(Aggregate).size(), 2u);
}

TEST(SemIR, BlocksAndFunctions) {
  Module Original;
  TypeId VoidType = Original.Types.addVoid();
  TypeId FnType = Original.Types.addFunction(VoidType, {}, false);
  NameId FnName = Original.Names.add("f");
  Function Function;
  Function.Name = FnName;
  Function.Type = FnType;
  Original.Functions.push_back(Function);
  FunctionId FnId(0);

  NameId Entry = Original.Names.add("entry");
  BlockId Block = Original.Blocks.add(Entry, FnId);
  InstId Ret = Original.Insts.add(Opcode::Ret, VoidType, {}, NodeId(0));
  Original.Blocks.addInstruction(Block, Ret);
  ASSERT_EQ(Original.Blocks.get(Block).Insts.size(), 1u);
  EXPECT_EQ(Original.Blocks.get(Block).Insts[0], Ret);
}

TEST(SemIR, InterfaceVersionCompatibility) {
  std::string Header =
      "pllvm-interface 14\npackage foo\nmodule foo\ntarget x86_64\n"
      "datalayout dl\nconfig fast\nmangling 3\n";
  EXPECT_TRUE(interfaceIsCompatible(Header, "foo", "x86_64", "dl", "fast"));
  EXPECT_FALSE(interfaceIsCompatible(Header, "foo", "aarch64", "dl", "fast"));
  EXPECT_FALSE(interfaceIsCompatible(Header, "foo", "x86_64", "other", "fast"));
  EXPECT_FALSE(interfaceIsCompatible(Header, "foo", "x86_64", "dl", "slow"));
  EXPECT_FALSE(interfaceIsCompatible("pllvm-interface 14", "foo", "x86_64",
                                     "dl", "fast"));
  EXPECT_FALSE(interfaceIsCompatible(
      "pllvm-interface 14\npackage foo\nmodule foo\ntarget x86_64\n"
      "datalayout dl\nconfig fast\n",
      "foo", "x86_64", "dl", "fast"));
  EXPECT_FALSE(interfaceIsCompatible(
      "pllvm-interface 14\npackage foo\nmodule foo\ntarget x86_64\n"
      "datalayout dl\nconfig fast\nmangling 1\n",
      "foo", "x86_64", "dl", "fast"));
  EXPECT_FALSE(interfaceIsCompatible(Header, "bar", "x86_64", "dl", "fast"));
  EXPECT_TRUE(interfaceIsCompatible(Header, "foo", "x86_64", "dl", "slow",
                                    /*RequireConfiguration=*/false));
  EXPECT_FALSE(interfaceIsCompatible(Header, "foo", "aarch64", "dl", "slow",
                                     /*RequireConfiguration=*/false));
}

TEST(SemIR, InterfaceRoundTripsVisibleFacts) {
  Module Original;
  TypeId I32 = Original.Types.addInteger(32);
  TypeId I64 = Original.Types.addInteger(64);
  NameId PairName = Original.Names.add("Pair");
  TypeId Pair = Original.Types.addNamedStruct(PairName);
  Original.Types.setStructModule(Pair, Original.Names.add("facts"));
  Original.Types.setStructBody(Pair, {I32, I64}, false);
  Original.ExportedTypes.push_back({PairName, Pair});

  ConstantId Seven = Original.Constants.addInteger(I64, llvm::APInt(64, 7));
  Original.ExportedConstants.push_back({Original.Names.add("N"), I64, Seven});

  TypeId FunctionType = Original.Types.addFunction(I32, {I32}, false);
  NameId VisibleName = Original.Names.add("visible");
  Function Visible;
  Visible.Name = VisibleName;
  Visible.Type = FunctionType;
  Attribute Nounwind;
  Nounwind.Kind = AttributeKind::Enum;
  Nounwind.Name = Original.Names.add("nounwind");
  Visible.Attributes.push_back(Original.Attributes.add(Nounwind));
  Visible.CC = CallingConv::Fast;
  Visible.DLLStorage = DLLStorageClass::Export;
  Visible.DsoLocal = true;
  Visible.UnnamedAddr = 1;
  Visible.Section = Original.Names.add("sec");
  Visible.Comdat = Original.Names.add("com");
  Visible.GC = Original.Names.add("gc");
  Visible.Personality = Original.Names.add("pers");
  Original.Functions.push_back(Visible);

  NameId ExternalName = Original.Names.add("external");
  Function External;
  External.Name = ExternalName;
  External.Type = FunctionType;
  External.IsDeclaration = true;
  External.IsExternal = true;
  External.IsExported = true;
  Original.Functions.push_back(External);

  NameId DataName = Original.Names.add("data");
  Global Data;
  Data.Name = DataName;
  Data.Type = I32;
  Data.Init = Original.Constants.addSimple(ConstantKind::Zero, I32);
  Original.Globals.push_back(Data);

  MetaItem Item;
  Item.Name = Original.Names.add("id");
  Item.Kind = MetaItemKind::Template;
  Original.MetaItems.push_back(std::move(Item));
  Original.DataLayout = "dl";
  Original.ModulePath = "facts";
  Original.TargetTriple = "x86_64";
  Original.Configuration = "cfg";

  std::string Text;
  llvm::raw_string_ostream Os(Text);
  writeInterface(Original, "facts", "x86_64", "dl", "cfg", Os);
  Os.flush();
  EXPECT_NE(Text.find("type Pair {i32,i64,}"), std::string::npos);
  EXPECT_NE(Text.find("constant N i64 i64:7"), std::string::npos);
  EXPECT_NE(Text.find("declare function external"), std::string::npos);
  EXPECT_NE(Text.find("attr function visible function e nounwind"),
            std::string::npos);
  EXPECT_NE(Text.find("mangling 3"), std::string::npos);

  auto ParsedOrErr = readInterface(Text);
  if (!ParsedOrErr) {
    ADD_FAILURE() << llvm::toString(ParsedOrErr.takeError());
    return;
  }
  const Module &Parsed = **ParsedOrErr;
  EXPECT_EQ(Parsed.ModulePath, "facts");
  EXPECT_EQ(Parsed.TargetTriple, "x86_64");
  EXPECT_EQ(Parsed.DataLayout, "dl");
  EXPECT_EQ(Parsed.Configuration, "cfg");
  ASSERT_EQ(Parsed.ExportedTypes.size(), 1u);
  EXPECT_EQ(Parsed.Names.get(Parsed.ExportedTypes[0].Name), "Pair");
  EXPECT_EQ(Parsed.Types.get(Parsed.ExportedTypes[0].Type).Kind,
            TypeKind::Struct);
  EXPECT_EQ(Parsed.Names.get(
                Parsed.Types.getStructModule(Parsed.ExportedTypes[0].Type)),
            "facts");
  ASSERT_EQ(Parsed.ExportedConstants.size(), 1u);
  EXPECT_EQ(Parsed.Names.get(Parsed.ExportedConstants[0].Name), "N");
  EXPECT_EQ(Parsed.Constants.getInteger(Parsed.ExportedConstants[0].Value),
            llvm::APInt(64, 7));
  ASSERT_EQ(Parsed.Functions.size(), 2u);
  EXPECT_TRUE(Parsed.Functions[1].IsDeclaration);
  ASSERT_EQ(Parsed.Functions[0].Attributes.size(), 1u);
  EXPECT_EQ(Parsed.Names.get(
                Parsed.Attributes.get(Parsed.Functions[0].Attributes[0]).Name),
            "nounwind");
  EXPECT_EQ(Parsed.Functions[0].CC, CallingConv::Fast);
  EXPECT_EQ(Parsed.Functions[0].DLLStorage, DLLStorageClass::Export);
  EXPECT_TRUE(Parsed.Functions[0].DsoLocal);
  EXPECT_EQ(Parsed.Functions[0].UnnamedAddr, 1u);
  EXPECT_EQ(Parsed.Names.get(Parsed.Functions[0].Section), "sec");
  EXPECT_EQ(Parsed.Names.get(Parsed.Functions[0].Comdat), "com");
  EXPECT_EQ(Parsed.Names.get(Parsed.Functions[0].GC), "gc");
  EXPECT_EQ(Parsed.Names.get(Parsed.Functions[0].Personality), "pers");
  ASSERT_EQ(Parsed.Globals.size(), 1u);
  EXPECT_EQ(Parsed.Names.get(Parsed.Globals[0].Name), "data");
  ASSERT_EQ(Parsed.MetaItems.size(), 1u);
  EXPECT_EQ(Parsed.MetaItems[0].Kind, MetaItemKind::Template);
}

TEST(SemIR, AttributesAreInterned) {
  Module M;
  Attribute Attribute;
  Attribute.Kind = AttributeKind::Enum;
  Attribute.Name = M.Names.add("nounwind");
  AttributeId First = M.Attributes.add(Attribute);
  EXPECT_EQ(M.Attributes.add(Attribute), First);
  EXPECT_EQ(M.Attributes.size(), 1u);

  Attribute.Value = 4;
  AttributeId Second = M.Attributes.add(Attribute);
  EXPECT_NE(Second, First);
  EXPECT_EQ(M.Attributes.size(), 2u);

  Attribute.Values.push_back(7);
  EXPECT_EQ(M.Attributes.add(Attribute).getRawEncoding(), 2u);
  EXPECT_EQ(M.Attributes.size(), 3u);
}

TEST(SemIR, LayoutQueriesTrackTypeUpdates) {
  Module M;
  TypeId I8 = M.Types.addInteger(8);
  TypeId I32 = M.Types.addInteger(32);
  TypeId Array = M.Types.addArray(I8, 4);
  TypeId Struct = M.Types.addNamedStruct(M.Names.add("S"));
  M.Types.setStructBody(Struct, {I32, Array}, false);
  EXPECT_EQ(getTypeSize(M, Struct, 64), 8u);
  EXPECT_EQ(getTypeAlign(M, Struct, 64), 4u);

  // Adding unrelated types must not invalidate the cached layout types.
  M.Types.addInteger(64);
  EXPECT_EQ(getTypeSize(M, Struct, 64), 8u);

  // Rewriting an existing body must.
  TypeId I64 = M.Types.addInteger(64);
  M.Types.setStructBody(Struct, {I32, I64}, false);
  EXPECT_EQ(getTypeSize(M, Struct, 64), 16u);
  EXPECT_EQ(getTypeAlign(M, Struct, 64), 8u);
}
