// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Driver/Library.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"

#include "gtest/gtest.h"

#include <string>

using namespace llvm;

using namespace pllvm;

static void writeFile(StringRef Path, StringRef Contents) {
  SmallString<128> Parent(Path);
  sys::path::remove_filename(Parent);
  ASSERT_FALSE(sys::fs::create_directories(Parent));
  std::error_code Error;
  raw_fd_ostream Stream(Path, Error);
  ASSERT_FALSE(Error);
  Stream << Contents;
}

static std::string lookup(StringRef ModulePath) {
  StringRef Source;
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

TEST(Library, RequiresLibraryDirectory) {
  StringRef Source;
  std::string DisplayPath;
  library::setLibraryDirectory("");
  EXPECT_FALSE(
      library::lookupLibrarySource("pllvm.libc.string", Source, DisplayPath));
  EXPECT_FALSE(
      library::lookupLibrarySource("pllvm.meta.size_le", Source, DisplayPath));
}

TEST(Library, RejectsUnknownModule) {
  SmallString<128> Directory;
  ASSERT_FALSE(sys::fs::createUniqueDirectory("pllvm-library-test", Directory));
  library::setLibraryDirectory(Directory);
  StringRef Source;
  std::string DisplayPath;
  EXPECT_FALSE(
      library::lookupLibrarySource("pllvm.libc.unknown", Source, DisplayPath));
  EXPECT_FALSE(
      library::lookupLibrarySource("pllvm.meta.size_le", Source, DisplayPath));
  library::setLibraryDirectory("");
  sys::fs::remove_directories(Directory);
}

TEST(Library, LoadsInstalledSources) {
  SmallString<128> Directory;
  ASSERT_FALSE(sys::fs::createUniqueDirectory("pllvm-library-test", Directory));

  SmallString<128> File(Directory);
  sys::path::append(File, "libc", "string.pll");
  writeFile(File, "installed string");
  File = Directory;
  sys::path::append(File, "alloc.pll");
  writeFile(File, "installed alloc");
  File = Directory;
  sys::path::append(File, "collections", "vector.pll");
  writeFile(File, "installed vector");
  File = Directory;
  sys::path::append(File, "lib.pll");
  writeFile(File, "installed root");

  library::setLibraryDirectory(Directory);
  EXPECT_EQ(lookup("pllvm.libc.string"), "installed string");
  EXPECT_EQ(lookup("pllvm.alloc"), "installed alloc");
  EXPECT_EQ(lookup("pllvm.collections.vector"), "installed vector");
  EXPECT_EQ(lookup("pllvm"), "installed root");

  StringRef Source;
  std::string DisplayPath;
  EXPECT_FALSE(
      library::lookupLibrarySource("pllvm.libc.stdlib", Source, DisplayPath));

  library::setLibraryDirectory("");
  EXPECT_FALSE(
      library::lookupLibrarySource("pllvm.libc.string", Source, DisplayPath));

  sys::fs::remove_directories(Directory);
}
