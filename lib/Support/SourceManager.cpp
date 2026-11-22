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

FileID SourceManager::addBuffer(llvm::StringRef name,
                                llvm::StringRef contents) {
  auto buffer = std::make_unique<Buffer>();
  buffer->Name = name.str();
  buffer->Data.append(contents.begin(), contents.end());
  buffer->LineStarts.push_back(0);
  for (uint32_t i = 0, e = buffer->Data.size(); i != e; ++i) {
    if (buffer->Data[i] == '\n')
      buffer->LineStarts.push_back(i + 1);
  }
  Buffers.push_back(std::move(buffer));
  return FileID(static_cast<uint32_t>(Buffers.size() - 1));
}

llvm::Expected<FileID> SourceManager::addFile(llvm::StringRef path) {
  auto bufferOrErr = llvm::MemoryBuffer::getFile(path);
  if (!bufferOrErr) {
    return llvm::createStringError(bufferOrErr.getError(),
                                   "cannot read source file '%s'",
                                   path.str().c_str());
  }
  const llvm::MemoryBuffer &buffer = **bufferOrErr;
  return addBuffer(path, buffer.getBuffer());
}

bool SourceManager::hasBuffer(FileID file) const {
  return file.isValid() && file.getRawEncoding() < Buffers.size();
}

llvm::StringRef SourceManager::getBuffer(FileID file) const {
  if (!hasBuffer(file))
    return {};
  const Buffer &buffer = *Buffers[file.getRawEncoding()];
  return llvm::StringRef(buffer.Data.data(), buffer.Data.size());
}

llvm::StringRef SourceManager::getBufferName(FileID file) const {
  if (!hasBuffer(file))
    return {};
  return Buffers[file.getRawEncoding()]->Name;
}

std::string SourceManager::remapPath(llvm::StringRef path) const {
  const std::pair<std::string, std::string> *best = nullptr;
  for (const auto &remap : PathRemaps) {
    if (path.starts_with(remap.first) &&
        (!best || remap.first.size() > best->first.size()))
      best = &remap;
  }
  if (!best)
    return path.str();
  llvm::SmallString<128> result(best->second);
  llvm::sys::path::append(result, path.drop_front(best->first.size()));
  return std::string(result.str());
}

std::string SourceManager::getDisplayName(FileID file) const {
  if (!hasBuffer(file))
    return {};
  return remapPath(getBufferName(file));
}

SourceLocation SourceManager::getLocation(FileID file, uint32_t offset) const {
  return SourceLocation(file, offset);
}

SourceRange SourceManager::getRange(FileID file, uint32_t begin,
                                    uint32_t end) const {
  return SourceRange(getLocation(file, begin), getLocation(file, end));
}

LineCol SourceManager::getLineCol(SourceLocation location) const {
  if (!hasBuffer(location.getFile()))
    return {};
  const Buffer &buffer = *Buffers[location.getFile().getRawEncoding()];
  uint32_t offset =
      std::min<uint32_t>(location.getOffset(), buffer.Data.size());
  auto it = std::upper_bound(buffer.LineStarts.begin(), buffer.LineStarts.end(),
                             offset);
  uint32_t lineIndex =
      static_cast<uint32_t>(it - buffer.LineStarts.begin()) - 1;
  return {lineIndex + 1, offset - buffer.LineStarts[lineIndex] + 1};
}

SourceLocation SourceManager::getLineStart(SourceLocation location) const {
  if (!hasBuffer(location.getFile()))
    return {};
  const Buffer &buffer = *Buffers[location.getFile().getRawEncoding()];
  uint32_t offset =
      std::min<uint32_t>(location.getOffset(), buffer.Data.size());
  auto it = std::upper_bound(buffer.LineStarts.begin(), buffer.LineStarts.end(),
                             offset);
  uint32_t lineIndex =
      static_cast<uint32_t>(it - buffer.LineStarts.begin()) - 1;
  return SourceLocation(location.getFile(), buffer.LineStarts[lineIndex]);
}

llvm::StringRef SourceManager::getLine(SourceLocation location) const {
  if (!hasBuffer(location.getFile()))
    return {};
  const Buffer &buffer = *Buffers[location.getFile().getRawEncoding()];
  uint32_t offset =
      std::min<uint32_t>(location.getOffset(), buffer.Data.size());
  auto it = std::upper_bound(buffer.LineStarts.begin(), buffer.LineStarts.end(),
                             offset);
  uint32_t lineIndex =
      static_cast<uint32_t>(it - buffer.LineStarts.begin()) - 1;
  uint32_t begin = buffer.LineStarts[lineIndex];
  uint32_t end = lineIndex + 1 < buffer.LineStarts.size()
                     ? buffer.LineStarts[lineIndex + 1]
                     : buffer.Data.size();
  while (end > begin &&
         (buffer.Data[end - 1] == '\n' || buffer.Data[end - 1] == '\r'))
    --end;
  return llvm::StringRef(buffer.Data.data() + begin, end - begin);
}

void SourceManager::addSearchPath(llvm::StringRef path) {
  if (!path.empty())
    SearchPaths.push_back(path.str());
}

llvm::Expected<FileID> SourceManager::findFile(llvm::StringRef name) {
  if (llvm::sys::path::is_absolute(name)) {
    if (llvm::sys::fs::exists(name))
      return addFile(name);
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "file not found: '%s'", name.str().c_str());
  }

  llvm::SmallString<128> candidate;
  if (llvm::sys::fs::exists(name))
    return addFile(name);

  for (const std::string &dir : SearchPaths) {
    candidate = dir;
    llvm::sys::path::append(candidate, name);
    if (llvm::sys::fs::exists(candidate))
      return addFile(candidate);
  }
  return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                 "file not found: '%s'", name.str().c_str());
}

void SourceManager::addPathRemap(llvm::StringRef from, llvm::StringRef to) {
  PathRemaps.emplace_back(from.str(), to.str());
}

} // namespace pllvm
