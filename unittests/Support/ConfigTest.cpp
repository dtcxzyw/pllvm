// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/Config.h"

#include "gtest/gtest.h"

using namespace llvm;

using namespace pllvm;

TEST(Config, EvaluatesBuiltinPredicates) {
  Config Config;
  Config.setTarget("x86_64-pc-linux-gnu");
  Config.setTargetFeatures("+sse2,+avx");
  Config.setTargetCPU("generic");
  Config.define("fast");
  EXPECT_TRUE(Config.evaluate("cfg(fast)"));
  EXPECT_TRUE(Config.evaluate("@pllvm.cfg(\"fast\")"));
  EXPECT_FALSE(Config.evaluate("@pllvm.cfg(\"slow\")"));
  EXPECT_TRUE(Config.evaluate("target_os == \"linux\""));
  EXPECT_TRUE(Config.evaluate("@pllvm.target_arch() == \"x86_64\""));
  EXPECT_TRUE(Config.evaluate("@pllvm.target_pointer_width() == 64"));
  EXPECT_TRUE(Config.evaluate("@pllvm.target_feature(\"avx\")"));
  EXPECT_TRUE(Config.evaluate("target_feature = \"avx\""));
  EXPECT_FALSE(Config.evaluate("target_feature = \"sve\""));
  EXPECT_TRUE(Config.evaluate("@pllvm.llvm_version_at_least(23)"));
  EXPECT_TRUE(Config.evaluate("@pllvm.str_eq(\"a\", \"a\")"));
  EXPECT_TRUE(Config.evaluate("fast && target_os == \"linux\""));
  EXPECT_TRUE(Config.evaluate("(slow || fast) && target_arch = \"x86_64\""));
  EXPECT_FALSE(Config.evaluate("(fast && slow) || target_os == \"darwin\""));
}

TEST(Config, TargetOSUsesRustNameAndExcludesVersion) {
  Config Config;
  Config.setTarget("arm64-apple-darwin24.6.0");
  EXPECT_TRUE(Config.getArch() == "aarch64");
  EXPECT_TRUE(Config.getOS() == "macos");
  EXPECT_TRUE(Config.evaluate("target_os == \"macos\""));
  EXPECT_TRUE(Config.evaluate("target_arch == \"aarch64\""));
  EXPECT_FALSE(Config.evaluate("target_os == \"darwin\""));
  EXPECT_FALSE(Config.evaluate("target_os == \"darwin24.6.0\""));

  Config.setTarget("aarch64-apple-darwin");
  EXPECT_TRUE(Config.getArch() == "aarch64");
  EXPECT_TRUE(Config.getOS() == "macos");

  Config.setTarget("x86_64-apple-macosx13.0.0");
  EXPECT_TRUE(Config.getArch() == "x86_64");
  EXPECT_TRUE(Config.getOS() == "macos");

  Config.setTarget("i686-pc-linux-gnu");
  EXPECT_TRUE(Config.getArch() == "x86");
  EXPECT_TRUE(Config.getOS() == "linux");
}
