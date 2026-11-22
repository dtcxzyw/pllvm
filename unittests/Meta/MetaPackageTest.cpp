// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/MetaPackage.h"

#include "llvm/ADT/StringMap.h"

#include "gtest/gtest.h"

using namespace pllvm;

TEST(MetaPackage, ExportsHelpersAndCachesInterface) {
  const meta::MetaFunction *sizeIs =
      meta::findMetaFunction("pllvm.meta.size_is");
  ASSERT_NE(sizeIs, nullptr);
  EXPECT_EQ(sizeIs->Return, meta::MetaReturnKind::Bool);
  ASSERT_EQ(sizeIs->Params.size(), 2u);
  EXPECT_EQ(sizeIs->Params[0], meta::MetaParamKind::Type);
  EXPECT_EQ(sizeIs->Params[1], meta::MetaParamKind::Integer);

  const meta::MetaFunction *typeSize =
      meta::findMetaFunction("pllvm.meta.type_size");
  ASSERT_NE(typeSize, nullptr);
  EXPECT_EQ(typeSize->Return, meta::MetaReturnKind::Integer);

  EXPECT_EQ(meta::findMetaFunction("pllvm.meta.missing"), nullptr);

  llvm::StringRef source = meta::getMetaPackageSource();
  EXPECT_FALSE(source.empty());
  EXPECT_TRUE(source.contains("meta define i64 @max_hfa_members"));
  EXPECT_TRUE(source.contains("proc_macro define void @gen_add"));

  std::string text =
      meta::generateMetaInterface("24.0.0", "x86_64-linux", "fast");
  EXPECT_TRUE(llvm::StringRef(text).starts_with("pllvm-meta 1\n"));
  std::string error;
  EXPECT_TRUE(meta::validateMetaInterface(text, "24.0.0", "x86_64-linux",
                                          "fast", error))
      << error;
  EXPECT_FALSE(meta::validateMetaInterface(text, "24.0.1", "x86_64-linux",
                                           "fast", error));
  EXPECT_FALSE(meta::validateMetaInterface(text, "24.0.0", "aarch64-linux",
                                           "fast", error));
  EXPECT_FALSE(meta::validateMetaInterface(text, "24.0.0", "x86_64-linux",
                                           "slow", error));

  std::string corrupted = text;
  const std::string original = "helper pllvm.meta.size_is bool type integer";
  size_t position = corrupted.find(original);
  ASSERT_NE(position, std::string::npos);
  corrupted.replace(position, original.size(),
                    "helper pllvm.meta.size_is bool integer type");
  EXPECT_FALSE(meta::validateMetaInterface(corrupted, "24.0.0", "x86_64-linux",
                                           "fast", error));
}

TEST(MetaPackage, AllHelpersAreUnique) {
  llvm::StringMap<unsigned> names;
  for (const meta::MetaFunction &function : meta::getMetaFunctions()) {
    EXPECT_FALSE(names.contains(function.Name)) << function.Name.str();
    names[function.Name] = 1;
  }
}
