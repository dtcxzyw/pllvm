// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/Reflection.h"

#include "llvm/ADT/StringMap.h"

#include "gtest/gtest.h"

using namespace llvm;

using namespace pllvm;

TEST(MetaReflection, ExposesHelpers) {
  const meta::MetaFunction *SizeIs =
      meta::findMetaFunction("pllvm.meta.size_is");
  ASSERT_NE(SizeIs, nullptr);
  EXPECT_EQ(SizeIs->Return, meta::MetaReturnKind::Bool);
  ASSERT_EQ(SizeIs->Params.size(), 2u);
  EXPECT_EQ(SizeIs->Params[0], meta::MetaParamKind::Type);
  EXPECT_EQ(SizeIs->Params[1], meta::MetaParamKind::Integer);

  const meta::MetaFunction *TypeSize =
      meta::findMetaFunction("pllvm.meta.type_size");
  ASSERT_NE(TypeSize, nullptr);
  EXPECT_EQ(TypeSize->Return, meta::MetaReturnKind::Integer);

  EXPECT_EQ(meta::findMetaFunction("pllvm.meta.missing"), nullptr);
}

TEST(MetaReflection, AllHelpersAreUnique) {
  StringMap<unsigned> Names;
  for (const meta::MetaFunction &Function : meta::getMetaFunctions()) {
    EXPECT_FALSE(Names.contains(Function.Name)) << Function.Name.str();
    Names[Function.Name] = 1;
  }
}
