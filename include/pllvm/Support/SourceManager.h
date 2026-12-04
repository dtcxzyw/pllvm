// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SUPPORT_SOURCEMANAGER_H
#define PLLVM_SUPPORT_SOURCEMANAGER_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/MemoryBuffer.h"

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
  explicit constexpr FileID(uint32_t Id) : Id(Id) {}

  uint32_t getRawEncoding() const { return Id; }
  bool isValid() const { return Id != Invalid; }

  friend bool operator==(FileID Lhs, FileID Rhs) { return Lhs.Id == Rhs.Id; }
  friend bool operator!=(FileID Lhs, FileID Rhs) { return Lhs.Id != Rhs.Id; }
  friend bool operator<(FileID Lhs, FileID Rhs) { return Lhs.Id < Rhs.Id; }

private:
  uint32_t Id = Invalid;
};

/// A byte offset in one source buffer.
class SourceLocation {
public:
  constexpr SourceLocation() = default;
  constexpr SourceLocation(FileID File, uint32_t Offset)
      : File(File), Offset(Offset) {}

  FileID getFile() const { return File; }
  uint32_t getOffset() const { return Offset; }
  bool isValid() const { return File.isValid(); }

  friend bool operator==(SourceLocation Lhs, SourceLocation Rhs) {
    return Lhs.File == Rhs.File && Lhs.Offset == Rhs.Offset;
  }
  friend bool operator!=(SourceLocation Lhs, SourceLocation Rhs) {
    return !(Lhs == Rhs);
  }
  friend bool operator<(SourceLocation Lhs, SourceLocation Rhs) {
    if (Lhs.File != Rhs.File)
      return Lhs.File < Rhs.File;
    return Lhs.Offset < Rhs.Offset;
  }

private:
  FileID File;
  uint32_t Offset = 0;
};

/// A half-open source range.
class SourceRange {
public:
  constexpr SourceRange() = default;
  constexpr SourceRange(SourceLocation Begin, SourceLocation End)
      : Begin(Begin), End(End) {}

  SourceLocation getBegin() const { return Begin; }
  SourceLocation getEnd() const { return End; }
  bool isValid() const { return Begin.isValid() && End.isValid(); }
  bool empty() const { return Begin == End; }

private:
  SourceLocation Begin;
  SourceLocation End;
};

struct LineCol {
  uint32_t Line = 1;
  uint32_t Column = 1;
};

/// Owns source buffers, maps offsets to line/column pairs, and applies path
/// remapping for reproducible diagnostics and debug info.
class SourceManager {
public:
  SourceManager();
  SourceManager(const SourceManager &) = delete;
  SourceManager &operator=(const SourceManager &) = delete;

  /// Adds an in-memory buffer. The name is used for diagnostics.
  FileID addBuffer(llvm::StringRef Name, llvm::StringRef Contents);

  /// Reads a file and adds it as a buffer.
  llvm::Expected<FileID> addFile(llvm::StringRef Path);

  bool hasBuffer(FileID File) const;
  llvm::StringRef getBuffer(FileID File) const;
  llvm::StringRef getBufferName(FileID File) const;
  std::string getDisplayName(FileID File) const;

  SourceLocation getLocation(FileID File, uint32_t Offset) const;
  SourceRange getRange(FileID File, uint32_t Begin, uint32_t End) const;
  LineCol getLineCol(SourceLocation Location) const;
  SourceLocation getLineStart(SourceLocation Location) const;
  /// Returns the text of the line containing the location, without the line
  /// terminator.
  llvm::StringRef getLine(SourceLocation Location) const;

  void addSearchPath(llvm::StringRef Path);
  llvm::ArrayRef<std::string> getSearchPaths() const { return SearchPaths; }

  /// Resolves a file name against the absolute path, the current directory,
  /// and the registered search paths.
  llvm::Expected<FileID> findFile(llvm::StringRef Name);

  /// Remaps path prefix \p from to \p to for display and debug info. The
  /// longest matching prefix wins.
  void addPathRemap(llvm::StringRef From, llvm::StringRef To);

private:
  struct Buffer {
    std::unique_ptr<llvm::MemoryBuffer> Contents;
    llvm::SmallVector<uint32_t, 0> LineStarts;
    /// Line index of the most recent lookup into this buffer. Callers usually
    /// walk locations in source order, so remembering the previous line lets
    /// most queries avoid the binary search.
    mutable uint32_t LastLineIndex = 0;
  };

  FileID addBuffer(std::unique_ptr<llvm::MemoryBuffer> Contents);
  std::string remapPath(llvm::StringRef Path) const;
  uint32_t getLineIndex(const Buffer &Buffer, uint32_t Offset) const;

  llvm::SmallVector<std::unique_ptr<Buffer>, 4> Buffers;
  llvm::SmallVector<std::string, 4> SearchPaths;
  llvm::SmallVector<std::pair<std::string, std::string>, 2> PathRemaps;
};

} // namespace pllvm

#endif // PLLVM_SUPPORT_SOURCEMANAGER_H
