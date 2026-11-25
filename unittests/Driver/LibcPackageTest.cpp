// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Driver/LibcPackage.h"

#include "gtest/gtest.h"

#include <string>

using namespace pllvm;

TEST(LibcPackage, RecognizesPackagePaths) {
  EXPECT_TRUE(libc::isLibcPackage("pllvm.libc.stdlib"));
  EXPECT_TRUE(libc::isLibcPackage("pllvm.libc.posix"));
  EXPECT_FALSE(libc::isLibcPackage("pllvm.meta"));
  EXPECT_FALSE(libc::isLibcPackage("libc.posix"));
}

TEST(LibcPackage, ProvidesEveryArea) {
  for (llvm::StringRef Area :
       {"string", "stdlib", "stdio", "math", "time", "errno", "posix"}) {
    llvm::StringRef Source =
        libc::getLibcPackageSource("pllvm.libc." + Area.str());
    EXPECT_FALSE(Source.empty()) << Area.str();
    EXPECT_TRUE(Source.contains("SPDX-License-Identifier")) << Area.str();
    EXPECT_FALSE(Source.contains('\0')) << Area.str();
  }
}

TEST(LibcPackage, RejectsUnknownArea) {
  EXPECT_TRUE(libc::getLibcPackageSource("pllvm.libc.unknown").empty());
}
