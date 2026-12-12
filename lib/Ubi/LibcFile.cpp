// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "llvm/ADT/APInt.h"
#include "llvm/Support/Error.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <optional>
#include <vector>

namespace pllvm::ubi {

using llvm::APInt;
using llvm::ArrayRef;
using llvm::ubi::AnyValue;
using llvm::ubi::ExecutorBase;
using llvm::ubi::MemAllocKind;
using llvm::ubi::MemoryObject;

std::optional<AnyValue> Libc::fopen(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  auto Path = Exec.readCString(Args[0].asPointer());
  auto Mode = Exec.readCString(Args[1].asPointer());
  if (!Path || !Mode)
    return AnyValue::poison();

  errno = 0;
  std::FILE *File = std::fopen(Path->c_str(), Mode->c_str());
  if (!File) {
    setErrno(errno);
    return nullPointer();
  }

  auto Token = allocateFile("fopen", File);
  if (!Token) {
    llvm::consumeError(Token.takeError());
    std::fclose(File);
    setErrno(ErrnoNoMem);
    return nullPointer();
  }
  return AnyValue(Ctx.deriveFromMemoryObject(*Token));
}

std::optional<AnyValue> Libc::fclose(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  std::FILE *File = getFile(Args[0], Exec);
  MemoryObject *Token = getFileObject(Args[0], Exec);
  if (!File || !Token)
    return AnyValue::poison();

  int Result = std::fclose(File);
  Files.erase(Token->getAddress());
  if (Token->getAllocKind() == MemAllocKind::Malloc && !Ctx.free(*Token)) {
    Exec.reportImmediateUB() << "fclose: failed to release FILE handle.";
    return AnyValue::poison();
  }
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::fflush(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  std::FILE *File = nullptr;
  if (!Args[0].asPointer().isNullPtr(0, Ctx.getDataLayout())) {
    File = getFile(Args[0], Exec);
    if (!File)
      return AnyValue::poison();
  }

  int Result = std::fflush(File);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::fileno(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  std::FILE *File = getFile(Args[0], Exec);
  if (!File)
    return AnyValue::poison();
  int Result = ::fileno(File);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::fread(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  std::FILE *File = getFile(Args[3], Exec);
  if (!File)
    return AnyValue::poison();

  uint64_t Size = Args[1].asInteger().getZExtValue();
  uint64_t Count = Args[2].asInteger().getZExtValue();
  if (Size == 0 || Count == 0)
    return AnyValue(APInt(getSizeTBits(), 0));
  if (Count > UINT64_MAX / Size) {
    Exec.reportImmediateUB() << "fread: element count overflow.";
    return AnyValue::poison();
  }

  std::vector<uint8_t> Buffer(Size * Count);
  size_t Read = std::fread(Buffer.data(), static_cast<size_t>(Size),
                           static_cast<size_t>(Count), File);
  uint64_t Bytes = static_cast<uint64_t>(Read) * Size;
  if (Bytes != 0) {
    Buffer.resize(Bytes);
    if (!storeBytes(Args[0], Buffer, Exec))
      return AnyValue::poison();
  }
  return AnyValue(APInt(getSizeTBits(), Read));
}

std::optional<AnyValue> Libc::fgets(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  std::FILE *File = getFile(Args[2], Exec);
  if (!File)
    return AnyValue::poison();

  int Size = static_cast<int>(Args[1].asInteger().getSExtValue());
  if (Size <= 0)
    return nullPointer();

  std::vector<char> Buffer(static_cast<size_t>(Size));
  if (!std::fgets(Buffer.data(), Size, File))
    return nullPointer();

  size_t Length = std::strlen(Buffer.data());
  std::vector<uint8_t> Bytes(Buffer.begin(), Buffer.begin() + Length + 1);
  if (!storeBytes(Args[0], Bytes, Exec))
    return AnyValue::poison();
  return Args[0];
}

std::optional<AnyValue> Libc::fgetc(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  std::FILE *File = getFile(Args[0], Exec);
  if (!File)
    return AnyValue::poison();
  int Result = std::fgetc(File);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::feof(ArrayRef<AnyValue> Args,
                                   ExecutorBase &Exec) {
  std::FILE *File = getFile(Args[0], Exec);
  if (!File)
    return AnyValue::poison();
  return AnyValue(APInt(Exec.getIntSize(), std::feof(File) != 0));
}

std::optional<AnyValue> Libc::ferror(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  std::FILE *File = getFile(Args[0], Exec);
  if (!File)
    return AnyValue::poison();
  return AnyValue(APInt(Exec.getIntSize(), std::ferror(File) != 0));
}

std::optional<AnyValue> Libc::ungetc(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  std::FILE *File = getFile(Args[1], Exec);
  if (!File)
    return AnyValue::poison();
  int C = static_cast<int>(Args[0].asInteger().getSExtValue());
  int Result = std::ungetc(C, File);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::fseek(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::ftell(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::rewind(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::setvbuf(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::freopen(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::getline(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::getdelim(ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

} // namespace pllvm::ubi
