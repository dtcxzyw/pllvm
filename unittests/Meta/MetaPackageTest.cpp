// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/MetaPackage.h"

#include "llvm/ADT/StringMap.h"

#include "gtest/gtest.h"

using namespace pllvm;

TEST(MetaPackage, ExportsHelpersAndCachesInterface) {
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

  llvm::StringRef Source = meta::getMetaPackageSource();
  EXPECT_FALSE(Source.empty());
  EXPECT_TRUE(Source.contains("meta define i64 @max_hfa_members"));
  EXPECT_TRUE(Source.contains("proc_macro define void @require_size"));

  std::string Text =
      meta::generateMetaInterface("24.0.0", "x86_64-linux", "fast");
  EXPECT_TRUE(llvm::StringRef(Text).starts_with("pllvm-meta 1\n"));
  std::string Error;
  EXPECT_TRUE(meta::validateMetaInterface(Text, "24.0.0", "x86_64-linux",
                                          "fast", Error))
      << Error;
  EXPECT_FALSE(meta::validateMetaInterface(Text, "24.0.1", "x86_64-linux",
                                           "fast", Error));
  EXPECT_FALSE(meta::validateMetaInterface(Text, "24.0.0", "aarch64-linux",
                                           "fast", Error));
  EXPECT_FALSE(meta::validateMetaInterface(Text, "24.0.0", "x86_64-linux",
                                           "slow", Error));

  std::string Corrupted = Text;
  const std::string Original = "helper pllvm.meta.size_is bool type integer";
  size_t Position = Corrupted.find(Original);
  ASSERT_NE(Position, std::string::npos);
  Corrupted.replace(Position, Original.size(),
                    "helper pllvm.meta.size_is bool integer type");
  EXPECT_FALSE(meta::validateMetaInterface(Corrupted, "24.0.0", "x86_64-linux",
                                           "fast", Error));
}

TEST(MetaPackage, AllHelpersAreUnique) {
  llvm::StringMap<unsigned> Names;
  for (const meta::MetaFunction &Function : meta::getMetaFunctions()) {
    EXPECT_FALSE(Names.contains(Function.Name)) << Function.Name.str();
    Names[Function.Name] = 1;
  }
}
