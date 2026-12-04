// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Driver/Library.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"

#include "gtest/gtest.h"

#include <string>

using namespace pllvm;

static void writeFile(llvm::StringRef Path, llvm::StringRef Contents) {
  llvm::SmallString<128> Parent(Path);
  llvm::sys::path::remove_filename(Parent);
  ASSERT_FALSE(llvm::sys::fs::create_directories(Parent));
  std::error_code Error;
  llvm::raw_fd_ostream Stream(Path, Error);
  ASSERT_FALSE(Error);
  Stream << Contents;
}

static std::string lookup(llvm::StringRef ModulePath) {
  llvm::StringRef Source;
  std::string DisplayPath;
  EXPECT_TRUE(library::lookupLibrarySource(ModulePath, Source, DisplayPath))
      << ModulePath.str();
  return Source.str();
}

TEST(Library, RecognizesBundledModulePaths) {
  EXPECT_TRUE(library::isLibraryModule("pllvm"));
  EXPECT_TRUE(library::isLibraryModule("pllvm.libc.string"));
  EXPECT_TRUE(library::isLibraryModule("pllvm.alloc"));
  EXPECT_TRUE(library::isLibraryModule("pllvm.collections.vector"));
  EXPECT_FALSE(library::isLibraryModule("pllvm.meta"));
  EXPECT_FALSE(library::isLibraryModule("pllvm.meta.size_le"));
  EXPECT_FALSE(library::isLibraryModule("libc.posix"));
  EXPECT_FALSE(library::isLibraryModule("pllvmx.foo"));
}

TEST(Library, ProvidesEmbeddedModules) {
  for (llvm::StringRef Area : {"ctype", "limits", "string", "stdlib", "stdio",
                               "math", "time", "errno", "posix"}) {
    std::string ModulePath = "pllvm.libc." + Area.str();
    llvm::StringRef Source;
    std::string DisplayPath;
    ASSERT_TRUE(library::lookupLibrarySource(ModulePath, Source, DisplayPath))
        << ModulePath;
    EXPECT_FALSE(Source.empty()) << ModulePath;
    EXPECT_TRUE(Source.contains("SPDX-License-Identifier")) << ModulePath;
    EXPECT_FALSE(Source.contains('\0')) << ModulePath;
    EXPECT_TRUE(llvm::StringRef(DisplayPath).starts_with("library/"))
        << DisplayPath;
  }
}

TEST(Library, RejectsUnknownModule) {
  llvm::StringRef Source;
  std::string DisplayPath;
  EXPECT_FALSE(
      library::lookupLibrarySource("pllvm.libc.unknown", Source, DisplayPath));
  EXPECT_FALSE(
      library::lookupLibrarySource("pllvm.meta.size_le", Source, DisplayPath));
}

TEST(Library, PrefersInstalledSources) {
  llvm::SmallString<128> Directory;
  ASSERT_FALSE(
      llvm::sys::fs::createUniqueDirectory("pllvm-library-test", Directory));

  llvm::SmallString<128> File(Directory);
  llvm::sys::path::append(File, "libc", "string.pll");
  writeFile(File, "installed string");
  File = Directory;
  llvm::sys::path::append(File, "alloc.pll");
  writeFile(File, "installed alloc");
  File = Directory;
  llvm::sys::path::append(File, "collections", "vector.pll");
  writeFile(File, "installed vector");
  File = Directory;
  llvm::sys::path::append(File, "lib.pll");
  writeFile(File, "installed root");

  library::setLibraryDirectory(Directory);
  EXPECT_EQ(lookup("pllvm.libc.string"), "installed string");
  EXPECT_EQ(lookup("pllvm.alloc"), "installed alloc");
  EXPECT_EQ(lookup("pllvm.collections.vector"), "installed vector");
  EXPECT_EQ(lookup("pllvm"), "installed root");
  // A module missing from the installed tree still has its embedded copy.
  EXPECT_TRUE(llvm::StringRef(lookup("pllvm.libc.stdlib"))
                  .contains("SPDX-License-Identifier"));

  library::setLibraryDirectory("");
  EXPECT_TRUE(llvm::StringRef(lookup("pllvm.libc.string"))
                  .contains("SPDX-License-Identifier"));

  llvm::sys::fs::remove_directories(Directory);
}
