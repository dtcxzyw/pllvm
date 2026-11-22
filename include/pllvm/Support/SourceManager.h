// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SUPPORT_SOURCEMANAGER_H
#define PLLVM_SUPPORT_SOURCEMANAGER_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"

#include <cstdint>
#include <memory>
#include <string>
#include <utility>

namespace pllvm {

/// Identifies one source buffer owned by a SourceManager.
class FileID {
public:
  static constexpr uint32_t Invalid = ~0u;

  constexpr FileID() = default;
  explicit constexpr FileID(uint32_t id) : Id(id) {}

  uint32_t getRawEncoding() const { return Id; }
  bool isValid() const { return Id != Invalid; }

  friend bool operator==(FileID lhs, FileID rhs) { return lhs.Id == rhs.Id; }
  friend bool operator!=(FileID lhs, FileID rhs) { return lhs.Id != rhs.Id; }
  friend bool operator<(FileID lhs, FileID rhs) { return lhs.Id < rhs.Id; }

private:
  uint32_t Id = Invalid;
};

/// A byte offset in one source buffer.
class SourceLocation {
public:
  constexpr SourceLocation() = default;
  constexpr SourceLocation(FileID file, uint32_t offset)
      : File(file), Offset(offset) {}

  FileID getFile() const { return File; }
  uint32_t getOffset() const { return Offset; }
  bool isValid() const { return File.isValid(); }

  friend bool operator==(SourceLocation lhs, SourceLocation rhs) {
    return lhs.File == rhs.File && lhs.Offset == rhs.Offset;
  }
  friend bool operator!=(SourceLocation lhs, SourceLocation rhs) {
    return !(lhs == rhs);
  }
  friend bool operator<(SourceLocation lhs, SourceLocation rhs) {
    if (lhs.File != rhs.File)
      return lhs.File < rhs.File;
    return lhs.Offset < rhs.Offset;
  }

private:
  FileID File;
  uint32_t Offset = 0;
};

/// A half-open source range.
class SourceRange {
public:
  constexpr SourceRange() = default;
  constexpr SourceRange(SourceLocation begin, SourceLocation end)
      : Begin(begin), End(end) {}

  SourceLocation getBegin() const { return Begin; }
  SourceLocation getEnd() const { return End; }
  bool isValid() const { return Begin.isValid() && End.isValid(); }
  bool empty() const { return Begin == End; }

private:
  SourceLocation Begin;
  SourceLocation End;
};

struct LineCol {
  uint32_t line = 1;
  uint32_t column = 1;
};

/// Owns source buffers, maps offsets to line/column pairs, and applies path
/// remapping for reproducible diagnostics and debug info.
class SourceManager {
public:
  SourceManager();
  SourceManager(const SourceManager &) = delete;
  SourceManager &operator=(const SourceManager &) = delete;

  /// Adds an in-memory buffer. The name is used for diagnostics.
  FileID addBuffer(llvm::StringRef name, llvm::StringRef contents);

  /// Reads a file and adds it as a buffer.
  llvm::Expected<FileID> addFile(llvm::StringRef path);

  bool hasBuffer(FileID file) const;
  llvm::StringRef getBuffer(FileID file) const;
  llvm::StringRef getBufferName(FileID file) const;
  std::string getDisplayName(FileID file) const;

  SourceLocation getLocation(FileID file, uint32_t offset) const;
  SourceRange getRange(FileID file, uint32_t begin, uint32_t end) const;
  LineCol getLineCol(SourceLocation location) const;
  SourceLocation getLineStart(SourceLocation location) const;
  /// Returns the text of the line containing the location, without the line
  /// terminator.
  llvm::StringRef getLine(SourceLocation location) const;

  void addSearchPath(llvm::StringRef path);
  llvm::ArrayRef<std::string> getSearchPaths() const { return SearchPaths; }

  /// Resolves a file name against the absolute path, the current directory,
  /// and the registered search paths.
  llvm::Expected<FileID> findFile(llvm::StringRef name);

  /// Remaps path prefix \p from to \p to for display and debug info. The
  /// longest matching prefix wins.
  void addPathRemap(llvm::StringRef from, llvm::StringRef to);

private:
  struct Buffer {
    std::string Name;
    llvm::SmallVector<char, 0> Data;
    llvm::SmallVector<uint32_t, 0> LineStarts;
  };

  std::string remapPath(llvm::StringRef path) const;

  llvm::SmallVector<std::unique_ptr<Buffer>, 4> Buffers;
  llvm::SmallVector<std::string, 4> SearchPaths;
  llvm::SmallVector<std::pair<std::string, std::string>, 2> PathRemaps;
};

} // namespace pllvm

#endif // PLLVM_SUPPORT_SOURCEMANAGER_H
