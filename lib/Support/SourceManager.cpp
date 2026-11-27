// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/SourceManager.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>

namespace pllvm {

SourceManager::SourceManager() = default;

FileID SourceManager::addBuffer(llvm::StringRef Name,
                                llvm::StringRef Contents) {
  auto NewBuffer = std::make_unique<Buffer>();
  NewBuffer->Name = Name.str();
  NewBuffer->Data.append(Contents.begin(), Contents.end());
  NewBuffer->LineStarts.push_back(0);
  for (uint32_t I = 0, E = NewBuffer->Data.size(); I != E; ++I) {
    if (NewBuffer->Data[I] == '\n')
      NewBuffer->LineStarts.push_back(I + 1);
  }
  Buffers.push_back(std::move(NewBuffer));
  return FileID(static_cast<uint32_t>(Buffers.size() - 1));
}

llvm::Expected<FileID> SourceManager::addFile(llvm::StringRef Path) {
  auto BufferOrErr = llvm::MemoryBuffer::getFile(Path);
  if (!BufferOrErr) {
    return llvm::createStringError(BufferOrErr.getError(),
                                   "cannot read source file '%s'",
                                   Path.str().c_str());
  }
  const llvm::MemoryBuffer &Buffer = **BufferOrErr;
  return addBuffer(Path, Buffer.getBuffer());
}

bool SourceManager::hasBuffer(FileID File) const {
  return File.isValid() && File.getRawEncoding() < Buffers.size();
}

llvm::StringRef SourceManager::getBuffer(FileID File) const {
  if (!hasBuffer(File))
    return {};
  const Buffer &Buffer = *Buffers[File.getRawEncoding()];
  return llvm::StringRef(Buffer.Data.data(), Buffer.Data.size());
}

llvm::StringRef SourceManager::getBufferName(FileID File) const {
  if (!hasBuffer(File))
    return {};
  return Buffers[File.getRawEncoding()]->Name;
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
  llvm::sys::path::append(Result, Path.drop_front(Best->first.size()));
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
  uint32_t Offset =
      std::min<uint32_t>(Location.getOffset(), Buffer.Data.size());
  uint32_t LineIndex = getLineIndex(Buffer, Offset);
  return {LineIndex + 1, Offset - Buffer.LineStarts[LineIndex] + 1};
}

SourceLocation SourceManager::getLineStart(SourceLocation Location) const {
  if (!hasBuffer(Location.getFile()))
    return {};
  const Buffer &Buffer = *Buffers[Location.getFile().getRawEncoding()];
  uint32_t Offset =
      std::min<uint32_t>(Location.getOffset(), Buffer.Data.size());
  uint32_t LineIndex = getLineIndex(Buffer, Offset);
  return SourceLocation(Location.getFile(), Buffer.LineStarts[LineIndex]);
}

llvm::StringRef SourceManager::getLine(SourceLocation Location) const {
  if (!hasBuffer(Location.getFile()))
    return {};
  const Buffer &Buffer = *Buffers[Location.getFile().getRawEncoding()];
  uint32_t Offset =
      std::min<uint32_t>(Location.getOffset(), Buffer.Data.size());
  uint32_t LineIndex = getLineIndex(Buffer, Offset);
  uint32_t Begin = Buffer.LineStarts[LineIndex];
  uint32_t End = LineIndex + 1 < Buffer.LineStarts.size()
                     ? Buffer.LineStarts[LineIndex + 1]
                     : Buffer.Data.size();
  while (End > Begin &&
         (Buffer.Data[End - 1] == '\n' || Buffer.Data[End - 1] == '\r'))
    --End;
  return llvm::StringRef(Buffer.Data.data() + Begin, End - Begin);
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
