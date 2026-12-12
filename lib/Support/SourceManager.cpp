// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/SourceManager.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"

#include <algorithm>

using namespace llvm;

namespace pllvm {

SourceManager::SourceManager() = default;

FileID SourceManager::addBuffer(std::unique_ptr<MemoryBuffer> Contents) {
  auto NewBuffer = std::make_unique<Buffer>();
  NewBuffer->Contents = std::move(Contents);
  StringRef Data = NewBuffer->Contents->getBuffer();
  NewBuffer->LineStarts.push_back(0);
  for (uint32_t I = 0, E = Data.size(); I != E; ++I) {
    if (Data[I] == '\n')
      NewBuffer->LineStarts.push_back(I + 1);
  }
  Buffers.push_back(std::move(NewBuffer));
  return FileID(static_cast<uint32_t>(Buffers.size() - 1));
}

FileID SourceManager::addBuffer(StringRef Name, StringRef Contents) {
  return addBuffer(MemoryBuffer::getMemBufferCopy(Contents, Name));
}

Expected<FileID> SourceManager::addFile(StringRef Path) {
  auto BufferOrErr = MemoryBuffer::getFile(Path);
  if (!BufferOrErr) {
    return createStringError(BufferOrErr.getError(),
                             "cannot read source file '%s'",
                             Path.str().c_str());
  }
  return addBuffer(std::move(*BufferOrErr));
}

bool SourceManager::hasBuffer(FileID File) const {
  return File.isValid() && File.getRawEncoding() < Buffers.size();
}

StringRef SourceManager::getBuffer(FileID File) const {
  if (!hasBuffer(File))
    return {};
  return Buffers[File.getRawEncoding()]->Contents->getBuffer();
}

StringRef SourceManager::getBufferName(FileID File) const {
  if (!hasBuffer(File))
    return {};
  return Buffers[File.getRawEncoding()]->Contents->getBufferIdentifier();
}

std::string SourceManager::remapPath(StringRef Path) const {
  const std::pair<std::string, std::string> *Best = nullptr;
  for (const auto &Remap : PathRemaps) {
    if (Path.starts_with(Remap.first) &&
        (!Best || Remap.first.size() > Best->first.size()))
      Best = &Remap;
  }
  if (!Best)
    return Path.str();
  SmallString<128> Result(Best->second);
  // Keep the separator style of the replacement prefix so a virtual POSIX
  // display path stays POSIX on Windows.
  sys::path::Style Style = sys::path::Style::native;
  if (Best->second.find('/') != std::string::npos)
    Style = sys::path::Style::posix;
  // The prefix match ends before a separator; drop it so append can insert
  // the replacement prefix's separator instead of preserving a backslash.
  StringRef Suffix = Path.drop_front(Best->first.size()).ltrim("/\\");
  sys::path::append(Result, Style, Suffix);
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
  const auto *It = upper_bound(Buffer.LineStarts, Offset);
  uint32_t LineIndex =
      static_cast<uint32_t>(It - Buffer.LineStarts.begin()) - 1;
  Buffer.LastLineIndex = LineIndex;
  return LineIndex;
}

LineCol SourceManager::getLineCol(SourceLocation Location) const {
  if (!hasBuffer(Location.getFile()))
    return {};
  const Buffer &Buffer = *Buffers[Location.getFile().getRawEncoding()];
  StringRef Data = Buffer.Contents->getBuffer();
  uint32_t Offset = std::min<uint32_t>(Location.getOffset(), Data.size());
  uint32_t LineIndex = getLineIndex(Buffer, Offset);
  return {LineIndex + 1, Offset - Buffer.LineStarts[LineIndex] + 1};
}

SourceLocation SourceManager::getLineStart(SourceLocation Location) const {
  if (!hasBuffer(Location.getFile()))
    return {};
  const Buffer &Buffer = *Buffers[Location.getFile().getRawEncoding()];
  StringRef Data = Buffer.Contents->getBuffer();
  uint32_t Offset = std::min<uint32_t>(Location.getOffset(), Data.size());
  uint32_t LineIndex = getLineIndex(Buffer, Offset);
  return SourceLocation(Location.getFile(), Buffer.LineStarts[LineIndex]);
}

StringRef SourceManager::getLine(SourceLocation Location) const {
  if (!hasBuffer(Location.getFile()))
    return {};
  const Buffer &Buffer = *Buffers[Location.getFile().getRawEncoding()];
  StringRef Data = Buffer.Contents->getBuffer();
  uint32_t Offset = std::min<uint32_t>(Location.getOffset(), Data.size());
  uint32_t LineIndex = getLineIndex(Buffer, Offset);
  uint32_t Begin = Buffer.LineStarts[LineIndex];
  uint32_t End = LineIndex + 1 < Buffer.LineStarts.size()
                     ? Buffer.LineStarts[LineIndex + 1]
                     : Data.size();
  return Data.slice(Begin, End).rtrim("\r\n");
}

void SourceManager::addSearchPath(StringRef Path) {
  if (!Path.empty())
    SearchPaths.push_back(Path.str());
}

Expected<FileID> SourceManager::findFile(StringRef Name) {
  if (sys::path::is_absolute(Name)) {
    if (sys::fs::exists(Name))
      return addFile(Name);
    return createStringError(inconvertibleErrorCode(), "file not found: '%s'",
                             Name.str().c_str());
  }

  SmallString<128> Candidate;
  if (sys::fs::exists(Name))
    return addFile(Name);

  for (const std::string &Dir : SearchPaths) {
    Candidate = Dir;
    sys::path::append(Candidate, Name);
    if (sys::fs::exists(Candidate))
      return addFile(Candidate);
  }
  return createStringError(inconvertibleErrorCode(), "file not found: '%s'",
                           Name.str().c_str());
}

void SourceManager::addPathRemap(StringRef From, StringRef To) {
  PathRemaps.emplace_back(From.str(), To.str());
}

} // namespace pllvm
