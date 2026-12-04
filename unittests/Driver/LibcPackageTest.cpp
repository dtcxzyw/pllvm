// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Driver/LibcPackage.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"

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

TEST(LibcPackage, PrefersInstalledSources) {
  llvm::SmallString<128> Directory;
  ASSERT_FALSE(
      llvm::sys::fs::createUniqueDirectory("pllvm-libc-test", Directory));
  llvm::SmallString<128> File(Directory);
  llvm::sys::path::append(File, "stdlib.pll");
  {
    std::error_code Error;
    llvm::raw_fd_ostream Stream(File, Error);
    ASSERT_FALSE(Error);
    Stream << "installed stdlib source";
  }

  libc::setSourceDirectory(Directory);
  EXPECT_EQ(libc::getLibcPackageSource("pllvm.libc.stdlib"),
            "installed stdlib source");
  libc::setSourceDirectory("");
  EXPECT_TRUE(libc::getLibcPackageSource("pllvm.libc.stdlib")
                  .contains("SPDX-License-Identifier"));

  llvm::sys::fs::remove_directories(Directory);
}
