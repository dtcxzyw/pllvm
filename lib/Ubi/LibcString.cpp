// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "llvm/ADT/APInt.h"
#include "llvm/Support/Error.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace pllvm::ubi {

using llvm::APInt;
using llvm::ArrayRef;
using llvm::ubi::AnyValue;
using llvm::ubi::ExecutorBase;

std::optional<AnyValue> Libc::strlen(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  auto Str = Exec.readCString(Args[0].asPointer());
  if (!Str)
    return AnyValue::poison();
  return AnyValue(APInt(getSizeTBits(), Str->size()));
}

std::optional<AnyValue> Libc::strnlen(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  bool Terminated = false;
  auto Bytes = readStringUpTo(Args[0], Args[1].asInteger().getZExtValue(),
                              Terminated, Exec);
  if (!Bytes)
    return AnyValue::poison();
  return AnyValue(APInt(getSizeTBits(), Bytes->size()));
}

std::optional<AnyValue> Libc::strcmp(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  auto A = Exec.readCString(Args[0].asPointer());
  auto B = Exec.readCString(Args[1].asPointer());
  if (!A || !B)
    return AnyValue::poison();

  size_t Common = std::min(A->size(), B->size());
  for (size_t I = 0; I != Common; ++I) {
    unsigned char CA = static_cast<unsigned char>((*A)[I]);
    unsigned char CB = static_cast<unsigned char>((*B)[I]);
    if (CA != CB)
      return AnyValue(APInt(Exec.getIntSize(), CA - CB, true));
  }

  int Result = 0;
  if (A->size() != B->size())
    Result = A->size() < B->size() ? -1 : 1;
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::strncmp(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  uint64_t Max = Args[2].asInteger().getZExtValue();
  bool ATerminated = false;
  bool BTerminated = false;
  auto A = readStringUpTo(Args[0], Max, ATerminated, Exec);
  auto B = readStringUpTo(Args[1], Max, BTerminated, Exec);
  if (!A || !B)
    return AnyValue::poison();

  for (uint64_t I = 0; I != Max; ++I) {
    unsigned char CA = I < A->size() ? (*A)[I] : 0;
    unsigned char CB = I < B->size() ? (*B)[I] : 0;
    if (CA != CB)
      return AnyValue(APInt(Exec.getIntSize(), CA - CB, true));
    if (CA == 0)
      break;
  }
  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::strcpy(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  auto Src = Exec.readCString(Args[1].asPointer());
  if (!Src)
    return AnyValue::poison();

  std::vector<uint8_t> Bytes(Src->begin(), Src->end());
  Bytes.push_back(0);
  if (!storeBytes(Args[0], Bytes, Exec))
    return AnyValue::poison();
  return Args[0];
}

std::optional<AnyValue> Libc::strncpy(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  uint64_t Max = Args[2].asInteger().getZExtValue();
  bool Terminated = false;
  auto Src = readStringUpTo(Args[1], Max, Terminated, Exec);
  if (!Src)
    return AnyValue::poison();

  std::vector<uint8_t> Bytes = *Src;
  Bytes.resize(Max, 0);
  if (!storeBytes(Args[0], Bytes, Exec))
    return AnyValue::poison();
  return Args[0];
}

std::optional<AnyValue> Libc::strcat(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  auto Dest = Exec.readCString(Args[0].asPointer());
  auto Src = Exec.readCString(Args[1].asPointer());
  if (!Dest || !Src)
    return AnyValue::poison();

  std::vector<uint8_t> Bytes(Src->begin(), Src->end());
  Bytes.push_back(0);
  if (!storeBytes(addToPointer(Args[0].asPointer(), Dest->size()), Bytes, Exec))
    return AnyValue::poison();
  return Args[0];
}

std::optional<AnyValue> Libc::strncat(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  auto Dest = Exec.readCString(Args[0].asPointer());
  if (!Dest)
    return AnyValue::poison();

  uint64_t Max = Args[2].asInteger().getZExtValue();
  bool Terminated = false;
  auto Src = readStringUpTo(Args[1], Max, Terminated, Exec);
  if (!Src)
    return AnyValue::poison();

  std::vector<uint8_t> Bytes = *Src;
  Bytes.push_back(0);
  if (!storeBytes(addToPointer(Args[0].asPointer(), Dest->size()), Bytes, Exec))
    return AnyValue::poison();
  return Args[0];
}

std::optional<AnyValue> Libc::strchr(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  unsigned char Target =
      static_cast<unsigned char>(Args[1].asInteger().getZExtValue());
  const auto &Ptr = Args[0].asPointer();
  for (uint64_t I = 0;; ++I) {
    auto Byte = loadByte(addToPointer(Ptr, I), Exec);
    if (!Byte)
      return AnyValue::poison();
    if (*Byte == Target)
      return addToPointer(Ptr, I);
    if (*Byte == 0)
      break;
  }
  return nullPointer();
}

std::optional<AnyValue> Libc::strrchr(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  unsigned char Target =
      static_cast<unsigned char>(Args[1].asInteger().getZExtValue());
  const auto &Ptr = Args[0].asPointer();
  std::optional<uint64_t> Found;
  for (uint64_t I = 0;; ++I) {
    auto Byte = loadByte(addToPointer(Ptr, I), Exec);
    if (!Byte)
      return AnyValue::poison();
    if (*Byte == Target)
      Found = I;
    if (*Byte == 0)
      break;
  }
  if (Found)
    return addToPointer(Ptr, *Found);
  return nullPointer();
}

std::optional<AnyValue> Libc::strstr(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  auto Haystack = Exec.readCString(Args[0].asPointer());
  auto Needle = Exec.readCString(Args[1].asPointer());
  if (!Haystack || !Needle)
    return AnyValue::poison();

  size_t Pos = Haystack->find(*Needle);
  if (Pos == std::string::npos)
    return nullPointer();
  return addToPointer(Args[0].asPointer(), Pos);
}

std::optional<AnyValue> Libc::memcmp(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  uint64_t Size = Args[2].asInteger().getZExtValue();
  auto A = loadBytes(Args[0], Size, Exec);
  auto B = loadBytes(Args[1], Size, Exec);
  if (!A || !B)
    return AnyValue::poison();

  int Result = 0;
  for (uint64_t I = 0; I != Size; ++I) {
    if ((*A)[I] != (*B)[I]) {
      Result = static_cast<int>((*A)[I]) - static_cast<int>((*B)[I]);
      break;
    }
  }
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::memchr(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  uint64_t Size = Args[2].asInteger().getZExtValue();
  auto Bytes = loadBytes(Args[0], Size, Exec);
  if (!Bytes)
    return AnyValue::poison();

  unsigned char Target =
      static_cast<unsigned char>(Args[1].asInteger().getZExtValue());
  for (uint64_t I = 0; I != Size; ++I)
    if ((*Bytes)[I] == Target)
      return addToPointer(Args[0].asPointer(), I);
  return nullPointer();
}

std::optional<AnyValue> Libc::strdup(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  auto Str = Exec.readCString(Args[0].asPointer());
  if (!Str)
    return AnyValue::poison();

  auto Obj = allocateString("strdup", *Str);
  if (!Obj) {
    llvm::consumeError(Obj.takeError());
    setErrno(ErrnoNoMem);
    return nullPointer();
  }
  return AnyValue(Ctx.deriveFromMemoryObject(*Obj));
}

std::optional<AnyValue> Libc::strspn(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  auto S = Exec.readCString(Args[0].asPointer());
  auto Accept = Exec.readCString(Args[1].asPointer());
  if (!S || !Accept)
    return AnyValue::poison();

  size_t Count = 0;
  while (Count < S->size() && Accept->find((*S)[Count]) != std::string::npos)
    ++Count;
  return AnyValue(APInt(getSizeTBits(), Count));
}

std::optional<AnyValue> Libc::strcspn(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  auto S = Exec.readCString(Args[0].asPointer());
  auto Reject = Exec.readCString(Args[1].asPointer());
  if (!S || !Reject)
    return AnyValue::poison();

  size_t Count = 0;
  while (Count < S->size() && Reject->find((*S)[Count]) == std::string::npos)
    ++Count;
  return AnyValue(APInt(getSizeTBits(), Count));
}

std::optional<AnyValue> Libc::strpbrk(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  auto S = Exec.readCString(Args[0].asPointer());
  auto Accept = Exec.readCString(Args[1].asPointer());
  if (!S || !Accept)
    return AnyValue::poison();

  for (size_t I = 0; I < S->size(); ++I)
    if (Accept->find((*S)[I]) != std::string::npos)
      return addToPointer(Args[0].asPointer(), I);
  return nullPointer();
}

std::optional<AnyValue> Libc::strndup(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  uint64_t Max = Args[1].asInteger().getZExtValue();
  bool Terminated = false;
  auto Bytes = readStringUpTo(Args[0], Max, Terminated, Exec);
  if (!Bytes)
    return AnyValue::poison();

  std::string Value(Bytes->begin(), Bytes->end());
  auto Obj = allocateString("strndup", Value);
  if (!Obj) {
    llvm::consumeError(Obj.takeError());
    setErrno(ErrnoNoMem);
    return nullPointer();
  }
  return AnyValue(Ctx.deriveFromMemoryObject(*Obj));
}

std::optional<AnyValue> Libc::strcoll(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  return strcmp(Args, Exec);
}

std::optional<AnyValue> Libc::strtok(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::strtokR(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::strcasecmp(ArrayRef<AnyValue> Args,
                                         ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::strncasecmp(ArrayRef<AnyValue> Args,
                                          ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::memmem(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::memrchr(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::strsep(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

} // namespace pllvm::ubi
