// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/SourceManager.h"

#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

using namespace pllvm;

TEST(SourceManager, BufferAndLocations) {
  SourceManager Manager;
  FileID File = Manager.addBuffer("test.pll", "abc\ndef\r\nghi");
  ASSERT_TRUE(File.isValid());

  EXPECT_EQ(Manager.getBuffer(File), "abc\ndef\r\nghi");
  EXPECT_EQ(Manager.getLineCol(Manager.getLocation(File, 0)).Line, 1u);
  EXPECT_EQ(Manager.getLineCol(Manager.getLocation(File, 0)).Column, 1u);
  EXPECT_EQ(Manager.getLineCol(Manager.getLocation(File, 4)).Line, 2u);
  EXPECT_EQ(Manager.getLineCol(Manager.getLocation(File, 4)).Column, 1u);
  EXPECT_EQ(Manager.getLineCol(Manager.getLocation(File, 8)).Line, 2u);
  EXPECT_EQ(Manager.getLineCol(Manager.getLocation(File, 8)).Column, 5u);
  EXPECT_EQ(Manager.getLineCol(Manager.getLocation(File, 9)).Line, 3u);
  EXPECT_EQ(Manager.getLine(Manager.getLocation(File, 5)), "def");
  EXPECT_EQ(Manager.getLine(Manager.getLocation(File, 9)), "ghi");
}

TEST(SourceManager, CrLfColumnsAreBytes) {
  SourceManager Manager;
  FileID File = Manager.addBuffer("crlf.pll", "a\r\nbc\r\n");
  EXPECT_EQ(Manager.getLineCol(Manager.getLocation(File, 0)).Line, 1u);
  EXPECT_EQ(Manager.getLineCol(Manager.getLocation(File, 3)).Line, 2u);
  EXPECT_EQ(Manager.getLineCol(Manager.getLocation(File, 4)).Column, 2u);
  EXPECT_EQ(Manager.getLine(Manager.getLocation(File, 0)), "a");
  EXPECT_EQ(Manager.getLine(Manager.getLocation(File, 3)), "bc");
}

TEST(SourceManager, SearchPathsAndRemapping) {
  SourceManager Manager;
  llvm::SmallString<128> Directory;
  ASSERT_FALSE(
      llvm::sys::fs::createUniqueDirectory("pllvm-sm-test", Directory));
  llvm::SmallString<128> Path(Directory);
  llvm::sys::path::append(Path, "input.pll");
  {
    std::error_code Ec;
    llvm::raw_fd_ostream Stream(Path, Ec, llvm::sys::fs::OF_Text);
    ASSERT_FALSE(Ec);
    Stream << "define void @f() { ret void }\n";
  }

  Manager.addSearchPath(Directory);
  auto FileOrErr = Manager.findFile("input.pll");
  ASSERT_TRUE(static_cast<bool>(FileOrErr))
      << llvm::toString(FileOrErr.takeError());
  FileID File = *FileOrErr;
  EXPECT_EQ(Manager.getBufferName(File), Path);

  Manager.addPathRemap(Directory, "/src");
  EXPECT_EQ(Manager.getDisplayName(File), "/src/input.pll");

  auto Missing = Manager.findFile("does-not-exist.pll");
  EXPECT_FALSE(static_cast<bool>(Missing));
  llvm::consumeError(Missing.takeError());
  llvm::sys::fs::remove(Path);
  llvm::sys::fs::remove(Directory);
}

TEST(SourceManager, RemapWindowsPathToPosixDisplay) {
  SourceManager Manager;
  FileID File = Manager.addBuffer("C:\\src\\input.pll", "contents");
  Manager.addPathRemap("C:\\src", "/src");
  EXPECT_EQ(Manager.getDisplayName(File), "/src/input.pll");
}

TEST(SourceManager, InvalidFile) {
  SourceManager Manager;
  FileID Invalid;
  EXPECT_FALSE(Manager.hasBuffer(Invalid));
  EXPECT_EQ(Manager.getBuffer(Invalid), "");
  auto Result = Manager.addFile("/definitely/not/a/pllvm/source.pll");
  EXPECT_FALSE(static_cast<bool>(Result));
  llvm::consumeError(Result.takeError());
}
