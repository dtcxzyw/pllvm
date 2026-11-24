// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/Config.h"

#include "gtest/gtest.h"

using namespace pllvm;

TEST(Config, EvaluatesBuiltinPredicates) {
  Config config;
  config.setTarget("x86_64-pc-linux-gnu");
  config.setTargetFeatures("+sse2,+avx");
  config.setTargetCPU("generic");
  config.define("fast");
  EXPECT_TRUE(config.evaluate("cfg(fast)"));
  EXPECT_TRUE(config.evaluate("@pllvm.cfg(\"fast\")"));
  EXPECT_FALSE(config.evaluate("@pllvm.cfg(\"slow\")"));
  EXPECT_TRUE(config.evaluate("target_os == \"linux\""));
  EXPECT_TRUE(config.evaluate("@pllvm.target_arch() == \"x86_64\""));
  EXPECT_TRUE(config.evaluate("@pllvm.target_pointer_width() == 64"));
  EXPECT_TRUE(config.evaluate("@pllvm.target_feature(\"avx\")"));
  EXPECT_TRUE(config.evaluate("target_feature = \"avx\""));
  EXPECT_FALSE(config.evaluate("target_feature = \"sve\""));
  EXPECT_TRUE(config.evaluate("@pllvm.llvm_version_at_least(24)"));
  EXPECT_TRUE(config.evaluate("@pllvm.str_eq(\"a\", \"a\")"));
  EXPECT_TRUE(config.evaluate("fast && target_os == \"linux\""));
  EXPECT_TRUE(config.evaluate("(slow || fast) && target_arch = \"x86_64\""));
  EXPECT_FALSE(config.evaluate("(fast && slow) || target_os == \"darwin\""));
}
