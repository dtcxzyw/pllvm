// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/Version.h"

#include "llvm/Config/llvm-config.h"

#include "gtest/gtest.h"

using namespace llvm;

using namespace pllvm;

TEST(Version, ReportsChannelAndReleaseLine) {
  EXPECT_FALSE(version().empty());
  EXPECT_TRUE(channelName() == "nightly" || channelName() == "release");
  EXPECT_EQ(releaseLine(), LLVM_VERSION_MAJOR);
}

TEST(Version, GatesDialectFeatures) {
  ASSERT_NE(findDialectFeature("dead_on_return"), nullptr);
  EXPECT_FALSE(dialectFeatureAvailable("dead_on_return", 22, Channel::Release));
  EXPECT_TRUE(dialectFeatureAvailable("dead_on_return", 23, Channel::Release));
  EXPECT_TRUE(
      dialectFeatureAvailable("not_a_gated_feature", 22, Channel::Release));
  EXPECT_EQ(findDialectFeature("not_a_gated_feature"), nullptr);
}
