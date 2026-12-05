// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/SourceManager.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"

#include <algorithm>

namespace pllvm {

SourceManager::SourceManager() = default;

FileID SourceManager::addBuffer(std::unique_ptr<llvm::MemoryBuffer> Contents) {
  auto NewBuffer = std::make_unique<Buffer>();
  NewBuffer->Contents = std::move(Contents);
  llvm::StringRef Data = NewBuffer->Contents->getBuffer();
  NewBuffer->LineStarts.push_back(0);
  for (uint32_t I = 0, E = Data.size(); I != E; ++I) {
    if (Data[I] == '\n')
      NewBuffer->LineStarts.push_back(I + 1);
  }
  Buffers.push_back(std::move(NewBuffer));
  return FileID(static_cast<uint32_t>(Buffers.size() - 1));
}

FileID SourceManager::addBuffer(llvm::StringRef Name,
                                llvm::StringRef Contents) {
  return addBuffer(llvm::MemoryBuffer::getMemBufferCopy(Contents, Name));
}

llvm::Expected<FileID> SourceManager::addFile(llvm::StringRef Path) {
  auto BufferOrErr = llvm::MemoryBuffer::getFile(Path);
  if (!BufferOrErr) {
    return llvm::createStringError(BufferOrErr.getError(),
                                   "cannot read source file '%s'",
                                   Path.str().c_str());
  }
  return addBuffer(std::move(*BufferOrErr));
}

bool SourceManager::hasBuffer(FileID File) const {
  return File.isValid() && File.getRawEncoding() < Buffers.size();
}

llvm::StringRef SourceManager::getBuffer(FileID File) const {
  if (!hasBuffer(File))
    return {};
  return Buffers[File.getRawEncoding()]->Contents->getBuffer();
}

llvm::StringRef SourceManager::getBufferName(FileID File) const {
  if (!hasBuffer(File))
    return {};
  return Buffers[File.getRawEncoding()]->Contents->getBufferIdentifier();
}

std::string SourceManager::remapPath(llvm::StringRef Path) const {
  const std::pair<std::string, std::string> *Best = nullptr;
  for (const auto &Remap : PathRemaps) {
    if (Path.starts_with(Remap.first) &&
        (!Best || Remap.first.size() > Best->first.size()))
      Best = &Remap;
  }
  if (!Best)
    return Path.str();
  llvm::SmallString<128> Result(Best->second);
  // Keep the separator style of the replacement prefix so a virtual POSIX
  // display path stays POSIX on Windows.
  llvm::sys::path::Style Style = llvm::sys::path::Style::native;
  if (Best->second.find('/') != std::string::npos)
    Style = llvm::sys::path::Style::posix;
  // The prefix match ends before a separator; drop it so append can insert
  // the replacement prefix's separator instead of preserving a backslash.
  llvm::StringRef Suffix = Path.drop_front(Best->first.size()).ltrim("/\\");
  llvm::sys::path::append(Result, Style, Suffix);
  return std::string(Result.str());
}

std::string SourceManager::getDisplayName(FileID File) const {
  if (!hasBuffer(File))
    return {};
  return remapPath(getBufferName(File));
}

SourceLocation SourceManager::getLocation(FileID File, uint32_t Offset) const {
  return SourceLocation(File, Offset);
}

SourceRange SourceManager::getRange(FileID File, uint32_t Begin,
                                    uint32_t End) const {
  return SourceRange(getLocation(File, Begin), getLocation(File, End));
}

uint32_t SourceManager::getLineIndex(const Buffer &Buffer,
                                     uint32_t Offset) const {
  uint32_t Last = Buffer.LastLineIndex;
  uint32_t LineCount = static_cast<uint32_t>(Buffer.LineStarts.size());
  if (Offset >= Buffer.LineStarts[Last] &&
      (Last + 1 >= LineCount || Offset < Buffer.LineStarts[Last + 1]))
    return Last;
  if (Last + 1 < LineCount && Offset >= Buffer.LineStarts[Last + 1] &&
      (Last + 2 >= LineCount || Offset < Buffer.LineStarts[Last + 2])) {
    Buffer.LastLineIndex = Last + 1;
    return Last + 1;
  }
  if (Last > 0 && Offset >= Buffer.LineStarts[Last - 1] &&
      Offset < Buffer.LineStarts[Last]) {
    Buffer.LastLineIndex = Last - 1;
    return Last - 1;
  }
  const auto *It = llvm::upper_bound(Buffer.LineStarts, Offset);
  uint32_t LineIndex =
      static_cast<uint32_t>(It - Buffer.LineStarts.begin()) - 1;
  Buffer.LastLineIndex = LineIndex;
  return LineIndex;
}

LineCol SourceManager::getLineCol(SourceLocation Location) const {
  if (!hasBuffer(Location.getFile()))
    return {};
  const Buffer &Buffer = *Buffers[Location.getFile().getRawEncoding()];
  llvm::StringRef Data = Buffer.Contents->getBuffer();
  uint32_t Offset = std::min<uint32_t>(Location.getOffset(), Data.size());
  uint32_t LineIndex = getLineIndex(Buffer, Offset);
  return {LineIndex + 1, Offset - Buffer.LineStarts[LineIndex] + 1};
}

SourceLocation SourceManager::getLineStart(SourceLocation Location) const {
  if (!hasBuffer(Location.getFile()))
    return {};
  const Buffer &Buffer = *Buffers[Location.getFile().getRawEncoding()];
  llvm::StringRef Data = Buffer.Contents->getBuffer();
  uint32_t Offset = std::min<uint32_t>(Location.getOffset(), Data.size());
  uint32_t LineIndex = getLineIndex(Buffer, Offset);
  return SourceLocation(Location.getFile(), Buffer.LineStarts[LineIndex]);
}

llvm::StringRef SourceManager::getLine(SourceLocation Location) const {
  if (!hasBuffer(Location.getFile()))
    return {};
  const Buffer &Buffer = *Buffers[Location.getFile().getRawEncoding()];
  llvm::StringRef Data = Buffer.Contents->getBuffer();
  uint32_t Offset = std::min<uint32_t>(Location.getOffset(), Data.size());
  uint32_t LineIndex = getLineIndex(Buffer, Offset);
  uint32_t Begin = Buffer.LineStarts[LineIndex];
  uint32_t End = LineIndex + 1 < Buffer.LineStarts.size()
                     ? Buffer.LineStarts[LineIndex + 1]
                     : Data.size();
  return Data.slice(Begin, End).rtrim("\r\n");
}

void SourceManager::addSearchPath(llvm::StringRef Path) {
  if (!Path.empty())
    SearchPaths.push_back(Path.str());
}

llvm::Expected<FileID> SourceManager::findFile(llvm::StringRef Name) {
  if (llvm::sys::path::is_absolute(Name)) {
    if (llvm::sys::fs::exists(Name))
      return addFile(Name);
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "file not found: '%s'", Name.str().c_str());
  }

  llvm::SmallString<128> Candidate;
  if (llvm::sys::fs::exists(Name))
    return addFile(Name);

  for (const std::string &Dir : SearchPaths) {
    Candidate = Dir;
    llvm::sys::path::append(Candidate, Name);
    if (llvm::sys::fs::exists(Candidate))
      return addFile(Candidate);
  }
  return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                 "file not found: '%s'", Name.str().c_str());
}

void SourceManager::addPathRemap(llvm::StringRef From, llvm::StringRef To) {
  PathRemaps.emplace_back(From.str(), To.str());
}

} // namespace pllvm
