// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/SourceManager.h"

#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

using namespace pllvm;

TEST(SourceManager, BufferAndLocations) {
  SourceManager manager;
  FileID file = manager.addBuffer("test.pll", "abc\ndef\r\nghi");
  ASSERT_TRUE(file.isValid());

  EXPECT_EQ(manager.getBuffer(file), "abc\ndef\r\nghi");
  EXPECT_EQ(manager.getLineCol(manager.getLocation(file, 0)).line, 1u);
  EXPECT_EQ(manager.getLineCol(manager.getLocation(file, 0)).column, 1u);
  EXPECT_EQ(manager.getLineCol(manager.getLocation(file, 4)).line, 2u);
  EXPECT_EQ(manager.getLineCol(manager.getLocation(file, 4)).column, 1u);
  EXPECT_EQ(manager.getLineCol(manager.getLocation(file, 8)).line, 2u);
  EXPECT_EQ(manager.getLineCol(manager.getLocation(file, 8)).column, 5u);
  EXPECT_EQ(manager.getLineCol(manager.getLocation(file, 9)).line, 3u);
  EXPECT_EQ(manager.getLine(manager.getLocation(file, 5)), "def");
  EXPECT_EQ(manager.getLine(manager.getLocation(file, 9)), "ghi");
}

TEST(SourceManager, CrLfColumnsAreBytes) {
  SourceManager manager;
  FileID file = manager.addBuffer("crlf.pll", "a\r\nbc\r\n");
  EXPECT_EQ(manager.getLineCol(manager.getLocation(file, 0)).line, 1u);
  EXPECT_EQ(manager.getLineCol(manager.getLocation(file, 3)).line, 2u);
  EXPECT_EQ(manager.getLineCol(manager.getLocation(file, 4)).column, 2u);
  EXPECT_EQ(manager.getLine(manager.getLocation(file, 0)), "a");
  EXPECT_EQ(manager.getLine(manager.getLocation(file, 3)), "bc");
}

TEST(SourceManager, SearchPathsAndRemapping) {
  SourceManager manager;
  llvm::SmallString<128> directory;
  ASSERT_FALSE(
      llvm::sys::fs::createUniqueDirectory("pllvm-sm-test", directory));
  llvm::SmallString<128> path(directory);
  llvm::sys::path::append(path, "input.pll");
  {
    std::error_code ec;
    llvm::raw_fd_ostream stream(path, ec, llvm::sys::fs::OF_Text);
    ASSERT_FALSE(ec);
    stream << "define void @f() { ret void }\n";
  }

  manager.addSearchPath(directory);
  auto fileOrErr = manager.findFile("input.pll");
  ASSERT_TRUE(static_cast<bool>(fileOrErr))
      << llvm::toString(fileOrErr.takeError());
  FileID file = *fileOrErr;
  EXPECT_EQ(manager.getBufferName(file), path);

  manager.addPathRemap(directory, "/src");
  EXPECT_EQ(manager.getDisplayName(file), "/src/input.pll");

  auto missing = manager.findFile("does-not-exist.pll");
  EXPECT_FALSE(static_cast<bool>(missing));
  llvm::consumeError(missing.takeError());
  llvm::sys::fs::remove(path);
  llvm::sys::fs::remove(directory);
}

TEST(SourceManager, InvalidFile) {
  SourceManager manager;
  FileID invalid;
  EXPECT_FALSE(manager.hasBuffer(invalid));
  EXPECT_EQ(manager.getBuffer(invalid), "");
  auto result = manager.addFile("/definitely/not/a/pllvm/source.pll");
  EXPECT_FALSE(static_cast<bool>(result));
  llvm::consumeError(result.takeError());
}
