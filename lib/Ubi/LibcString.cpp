// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"
#include "LibcUB.h"

#include "llvm/ADT/APInt.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Error.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

static bool isDelimiterByte(const std::string &Delimiters, uint8_t Byte) {
  return Delimiters.find(static_cast<char>(Byte)) != std::string::npos;
}

static unsigned char asciiToLower(unsigned char C) {
  if (C >= 'A' && C <= 'Z')
    return static_cast<unsigned char>(C + ('a' - 'A'));
  return C;
}

/// Reads the guest pointer stored in the pointer-sized slot \p Slot. Returns
/// std::nullopt after reporting UB if the slot cannot be read or does not hold
/// a fully initialized pointer.
static std::optional<AnyValue>
loadPointerSlot(const AnyValue &Slot, Context &Ctx, ExecutorBase &Exec) {
  const auto &Ptr = Slot.asPointer();
  auto Access = Exec.verifyMemAccess(
      Ptr, Ctx.getDataLayout().getPointerSize(0),
      Ctx.getDataLayout().getPointerABIAlignment(0), /*IsStore=*/false);
  if (!Access.first)
    return std::nullopt;

  bool ContainsUndefinedBits = false;
  AnyValue Value =
      Ctx.load(*Access.first, Access.second,
               PointerType::get(Ctx.getContext(), 0), &ContainsUndefinedBits);
  if (ContainsUndefinedBits) {
    Exec.reportImmediateUB() << "read of uninitialized pointer.";
    return std::nullopt;
  }
  if (!Value.isPointer())
    return std::nullopt;
  return Value;
}

/// Stores \p Value into the pointer-sized slot \p Slot. Returns false after
/// reporting UB if the slot is not writable.
static bool storePointerSlot(const AnyValue &Slot, const AnyValue &Value,
                             Context &Ctx, ExecutorBase &Exec) {
  const auto &Ptr = Slot.asPointer();
  auto Access = Exec.verifyMemAccess(
      Ptr, Ctx.getDataLayout().getPointerSize(0),
      Ctx.getDataLayout().getPointerABIAlignment(0), /*IsStore=*/true);
  if (!Access.first)
    return false;

  Ctx.store(*Access.first, Access.second, Value,
            PointerType::get(Ctx.getContext(), 0));
  return true;
}

std::optional<AnyValue> Libc::strlen(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "strlen", "string", Exec, Ctx))
    return AnyValue::poison();
  auto Str = Exec.readCString(Args[0].asPointer());
  if (!Str)
    return AnyValue::poison();
  return AnyValue(APInt(getSizeTBits(), Str->size()));
}

std::optional<AnyValue> Libc::strnlen(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "strnlen", "string", Exec, Ctx))
    return AnyValue::poison();
  bool Terminated = false;
  auto Bytes = readStringUpTo(Args[0], Args[1].asInteger().getZExtValue(),
                              Terminated, Exec);
  if (!Bytes)
    return AnyValue::poison();
  return AnyValue(APInt(getSizeTBits(), Bytes->size()));
}

std::optional<AnyValue> Libc::strcmp(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "strcmp", "first string", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "strcmp", "second string", Exec, Ctx))
    return AnyValue::poison();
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
  if (!checkNonNullPointer(Args[0], "strncmp", "first string", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "strncmp", "second string", Exec, Ctx))
    return AnyValue::poison();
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
  if (!checkNonNullPointer(Args[0], "strcpy", "destination", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "strcpy", "source", Exec, Ctx))
    return AnyValue::poison();

  auto Src = Exec.readCString(Args[1].asPointer());
  if (!Src)
    return AnyValue::poison();

  uint64_t Size = Src->size() + 1;
  if (!checkNoOverlap(Args[0].asPointer(), Size, Args[1].asPointer(), Size,
                      "strcpy", "source", "destination", Exec))
    return AnyValue::poison();

  std::vector<uint8_t> Bytes(Src->begin(), Src->end());
  Bytes.push_back(0);
  if (!storeBytes(Args[0], Bytes, Exec))
    return AnyValue::poison();
  return Args[0];
}

std::optional<AnyValue> Libc::strncpy(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "strncpy", "destination", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "strncpy", "source", Exec, Ctx))
    return AnyValue::poison();

  uint64_t Max = Args[2].asInteger().getZExtValue();
  bool Terminated = false;
  auto Src = readStringUpTo(Args[1], Max, Terminated, Exec);
  if (!Src)
    return AnyValue::poison();

  uint64_t SrcSize = Terminated ? Src->size() + 1 : Max;
  if (!checkNoOverlap(Args[0].asPointer(), Max, Args[1].asPointer(), SrcSize,
                      "strncpy", "source", "destination", Exec))
    return AnyValue::poison();

  std::vector<uint8_t> Bytes = *Src;
  Bytes.resize(Max, 0);
  if (!storeBytes(Args[0], Bytes, Exec))
    return AnyValue::poison();
  return Args[0];
}

std::optional<AnyValue> Libc::stpcpy(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "stpcpy", "destination", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "stpcpy", "source", Exec, Ctx))
    return AnyValue::poison();

  auto Src = Exec.readCString(Args[1].asPointer());
  if (!Src)
    return AnyValue::poison();

  uint64_t Size = Src->size() + 1;
  if (!checkNoOverlap(Args[0].asPointer(), Size, Args[1].asPointer(), Size,
                      "stpcpy", "source", "destination", Exec))
    return AnyValue::poison();

  std::vector<uint8_t> Bytes(Src->begin(), Src->end());
  Bytes.push_back(0);
  if (!storeBytes(Args[0], Bytes, Exec))
    return AnyValue::poison();
  return addToPointer(Args[0].asPointer(), Src->size());
}

std::optional<AnyValue> Libc::stpncpy(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "stpncpy", "destination", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "stpncpy", "source", Exec, Ctx))
    return AnyValue::poison();

  uint64_t Max = Args[2].asInteger().getZExtValue();
  bool Terminated = false;
  auto Src = readStringUpTo(Args[1], Max, Terminated, Exec);
  if (!Src)
    return AnyValue::poison();

  uint64_t SrcSize = Terminated ? Src->size() + 1 : Max;
  if (!checkNoOverlap(Args[0].asPointer(), Max, Args[1].asPointer(), SrcSize,
                      "stpncpy", "source", "destination", Exec))
    return AnyValue::poison();

  std::vector<uint8_t> Bytes = *Src;
  Bytes.resize(Max, 0);
  if (!storeBytes(Args[0], Bytes, Exec))
    return AnyValue::poison();
  uint64_t Offset = Terminated ? Src->size() : Max;
  return addToPointer(Args[0].asPointer(), Offset);
}

std::optional<AnyValue> Libc::strcat(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "strcat", "destination", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "strcat", "source", Exec, Ctx))
    return AnyValue::poison();

  auto Dest = Exec.readCString(Args[0].asPointer());
  auto Src = Exec.readCString(Args[1].asPointer());
  if (!Dest || !Src)
    return AnyValue::poison();

  uint64_t SrcSize = Src->size() + 1;
  if (!checkNoOverlap(Args[0].asPointer(), Dest->size() + SrcSize,
                      Args[1].asPointer(), SrcSize, "strcat", "source",
                      "destination", Exec))
    return AnyValue::poison();

  std::vector<uint8_t> Bytes(Src->begin(), Src->end());
  Bytes.push_back(0);
  if (!storeBytes(addToPointer(Args[0].asPointer(), Dest->size()), Bytes, Exec))
    return AnyValue::poison();
  return Args[0];
}

std::optional<AnyValue> Libc::strncat(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "strncat", "destination", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "strncat", "source", Exec, Ctx))
    return AnyValue::poison();

  auto Dest = Exec.readCString(Args[0].asPointer());
  if (!Dest)
    return AnyValue::poison();

  uint64_t Max = Args[2].asInteger().getZExtValue();
  bool Terminated = false;
  auto Src = readStringUpTo(Args[1], Max, Terminated, Exec);
  if (!Src)
    return AnyValue::poison();

  uint64_t WrittenSize = Src->size() + 1;
  uint64_t SrcSize = Terminated ? WrittenSize : Max;
  if (!checkNoOverlap(Args[0].asPointer(), Dest->size() + WrittenSize,
                      Args[1].asPointer(), SrcSize, "strncat", "source",
                      "destination", Exec))
    return AnyValue::poison();

  std::vector<uint8_t> Bytes = *Src;
  Bytes.push_back(0);
  if (!storeBytes(addToPointer(Args[0].asPointer(), Dest->size()), Bytes, Exec))
    return AnyValue::poison();
  return Args[0];
}

std::optional<AnyValue> Libc::strlcpy(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[1], "strlcpy", "source", Exec, Ctx))
    return AnyValue::poison();
  uint64_t Size = Args[2].asInteger().getZExtValue();
  if (Size != 0 &&
      !checkNonNullPointer(Args[0], "strlcpy", "destination", Exec, Ctx))
    return AnyValue::poison();

  auto Src = Exec.readCString(Args[1].asPointer());
  if (!Src)
    return AnyValue::poison();

  if (Size != 0) {
    uint64_t CopySize = Src->size() < Size - 1 ? Src->size() : Size - 1;
    uint64_t WriteSize = CopySize + 1;
    if (!checkNoOverlap(Args[0].asPointer(), WriteSize, Args[1].asPointer(),
                        Src->size() + 1, "strlcpy", "source", "destination",
                        Exec))
      return AnyValue::poison();
    std::vector<uint8_t> Bytes(Src->begin(), Src->begin() + CopySize);
    Bytes.push_back(0);
    if (!storeBytes(Args[0], Bytes, Exec))
      return AnyValue::poison();
  }
  return AnyValue(APInt(getSizeTBits(), Src->size()));
}

std::optional<AnyValue> Libc::strlcat(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[1], "strlcat", "source", Exec, Ctx))
    return AnyValue::poison();
  uint64_t Size = Args[2].asInteger().getZExtValue();
  if (Size != 0 &&
      !checkNonNullPointer(Args[0], "strlcat", "destination", Exec, Ctx))
    return AnyValue::poison();

  bool Terminated = false;
  auto Dest = readStringUpTo(Args[0], Size, Terminated, Exec);
  if (!Dest)
    return AnyValue::poison();
  auto Src = Exec.readCString(Args[1].asPointer());
  if (!Src)
    return AnyValue::poison();

  uint64_t DestLen = Dest->size();
  uint64_t SrcLen = Src->size();
  if (!Terminated)
    return AnyValue(APInt(getSizeTBits(), DestLen + SrcLen));

  uint64_t Space = Size - DestLen;
  uint64_t CopySize = std::min<uint64_t>(SrcLen, Space - 1);
  if (!checkNoOverlap(addToPointer(Args[0].asPointer(), DestLen).asPointer(),
                      CopySize + 1, Args[1].asPointer(), SrcLen + 1, "strlcat",
                      "source", "destination", Exec))
    return AnyValue::poison();
  std::vector<uint8_t> Bytes(Src->begin(), Src->begin() + CopySize);
  Bytes.push_back(0);
  if (!storeBytes(addToPointer(Args[0].asPointer(), DestLen), Bytes, Exec))
    return AnyValue::poison();
  return AnyValue(APInt(getSizeTBits(), DestLen + SrcLen));
}

std::optional<AnyValue> Libc::strchr(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "strchr", "string", Exec, Ctx))
    return AnyValue::poison();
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
  if (!checkNonNullPointer(Args[0], "strrchr", "string", Exec, Ctx))
    return AnyValue::poison();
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
  if (!checkNonNullPointer(Args[0], "strstr", "haystack", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "strstr", "needle", Exec, Ctx))
    return AnyValue::poison();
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
  if (!checkNonNullPointer(Args[0], "memcmp", "first buffer", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "memcmp", "second buffer", Exec, Ctx))
    return AnyValue::poison();
  uint64_t Size = Args[2].asInteger().getZExtValue();
  auto A = loadBytes(Args[0], Size, Exec, /*AllowUndefined=*/true);
  auto B = loadBytes(Args[1], Size, Exec, /*AllowUndefined=*/true);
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
  if (!checkNonNullPointer(Args[0], "memchr", "buffer", Exec, Ctx))
    return AnyValue::poison();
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
  if (!checkNonNullPointer(Args[0], "strdup", "string", Exec, Ctx))
    return AnyValue::poison();
  auto Str = Exec.readCString(Args[0].asPointer());
  if (!Str)
    return AnyValue::poison();

  auto Obj = allocateString("strdup", *Str);
  if (!Obj) {
    consumeError(Obj.takeError());
    setErrno(ErrnoNoMem);
    return nullPointer();
  }
  return AnyValue(Ctx.deriveFromMemoryObject(*Obj));
}

std::optional<AnyValue> Libc::strspn(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "strspn", "string", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "strspn", "accept", Exec, Ctx))
    return AnyValue::poison();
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
  if (!checkNonNullPointer(Args[0], "strcspn", "string", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "strcspn", "reject", Exec, Ctx))
    return AnyValue::poison();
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
  if (!checkNonNullPointer(Args[0], "strpbrk", "string", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "strpbrk", "accept", Exec, Ctx))
    return AnyValue::poison();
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
  if (!checkNonNullPointer(Args[0], "strndup", "string", Exec, Ctx))
    return AnyValue::poison();
  uint64_t Max = Args[1].asInteger().getZExtValue();
  bool Terminated = false;
  auto Bytes = readStringUpTo(Args[0], Max, Terminated, Exec);
  if (!Bytes)
    return AnyValue::poison();

  std::string Value(Bytes->begin(), Bytes->end());
  auto Obj = allocateString("strndup", Value);
  if (!Obj) {
    consumeError(Obj.takeError());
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
  if (!checkNonNullPointer(Args[1], "strtok", "delimiters", Exec, Ctx))
    return AnyValue::poison();

  Pointer Start = Args[0].asPointer();
  if (Start.isNullPtr(0, Ctx.getDataLayout())) {
    if (!StrtokNext) {
      Exec.reportImmediateUB()
          << "strtok: null string pointer without a saved context.";
      return AnyValue::poison();
    }
    Start = *StrtokNext;
  }

  auto Delimiters = Exec.readCString(Args[1].asPointer());
  if (!Delimiters)
    return AnyValue::poison();

  uint64_t Offset = 0;
  for (;;) {
    auto Byte = loadByte(addToPointer(Start, Offset), Exec);
    if (!Byte)
      return AnyValue::poison();
    if (*Byte == 0) {
      StrtokNext = addToPointer(Start, Offset).asPointer();
      return nullPointer();
    }
    if (!isDelimiterByte(*Delimiters, *Byte))
      break;
    ++Offset;
  }

  uint64_t TokenStart = Offset;
  for (;;) {
    auto Byte = loadByte(addToPointer(Start, Offset), Exec);
    if (!Byte)
      return AnyValue::poison();
    if (*Byte == 0) {
      StrtokNext = addToPointer(Start, Offset).asPointer();
      return addToPointer(Start, TokenStart);
    }
    if (isDelimiterByte(*Delimiters, *Byte)) {
      const uint8_t Nul = 0;
      if (!storeBytes(addToPointer(Start, Offset), ArrayRef<uint8_t>(Nul),
                      Exec))
        return AnyValue::poison();
      StrtokNext = addToPointer(Start, Offset + 1).asPointer();
      return addToPointer(Start, TokenStart);
    }
    ++Offset;
  }
}

std::optional<AnyValue> Libc::strtokR(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[1], "strtok_r", "delimiters", Exec, Ctx) ||
      !checkNonNullPointer(Args[2], "strtok_r", "saveptr", Exec, Ctx))
    return AnyValue::poison();

  Pointer Start = Args[0].asPointer();
  if (Start.isNullPtr(0, Ctx.getDataLayout())) {
    auto Saved = loadPointerSlot(Args[2], Ctx, Exec);
    if (!Saved)
      return AnyValue::poison();
    Start = Saved->asPointer();
    if (Start.isNullPtr(0, Ctx.getDataLayout())) {
      Exec.reportImmediateUB()
          << "strtok_r: null *saveptr without a saved context.";
      return AnyValue::poison();
    }
  }

  auto Delimiters = Exec.readCString(Args[1].asPointer());
  if (!Delimiters)
    return AnyValue::poison();

  uint64_t Offset = 0;
  for (;;) {
    auto Byte = loadByte(addToPointer(Start, Offset), Exec);
    if (!Byte)
      return AnyValue::poison();
    if (*Byte == 0) {
      if (!storePointerSlot(Args[2], addToPointer(Start, Offset), Ctx, Exec))
        return AnyValue::poison();
      return nullPointer();
    }
    if (!isDelimiterByte(*Delimiters, *Byte))
      break;
    ++Offset;
  }

  uint64_t TokenStart = Offset;
  for (;;) {
    auto Byte = loadByte(addToPointer(Start, Offset), Exec);
    if (!Byte)
      return AnyValue::poison();
    if (*Byte == 0) {
      if (!storePointerSlot(Args[2], addToPointer(Start, Offset), Ctx, Exec))
        return AnyValue::poison();
      return addToPointer(Start, TokenStart);
    }
    if (isDelimiterByte(*Delimiters, *Byte)) {
      const uint8_t Nul = 0;
      if (!storeBytes(addToPointer(Start, Offset), ArrayRef<uint8_t>(Nul),
                      Exec))
        return AnyValue::poison();
      if (!storePointerSlot(Args[2], addToPointer(Start, Offset + 1), Ctx,
                            Exec))
        return AnyValue::poison();
      return addToPointer(Start, TokenStart);
    }
    ++Offset;
  }
}

std::optional<AnyValue> Libc::strcasecmp(ArrayRef<AnyValue> Args,
                                         ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "strcasecmp", "first string", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "strcasecmp", "second string", Exec, Ctx))
    return AnyValue::poison();
  auto A = Exec.readCString(Args[0].asPointer());
  auto B = Exec.readCString(Args[1].asPointer());
  if (!A || !B)
    return AnyValue::poison();

  size_t Common = std::min(A->size(), B->size());
  for (size_t I = 0; I != Common; ++I) {
    unsigned char CA = asciiToLower(static_cast<unsigned char>((*A)[I]));
    unsigned char CB = asciiToLower(static_cast<unsigned char>((*B)[I]));
    if (CA != CB)
      return AnyValue(APInt(Exec.getIntSize(), CA - CB, true));
  }

  int Result = 0;
  if (A->size() != B->size())
    Result = A->size() < B->size() ? -1 : 1;
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::strncasecmp(ArrayRef<AnyValue> Args,
                                          ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "strncasecmp", "first string", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "strncasecmp", "second string", Exec, Ctx))
    return AnyValue::poison();
  uint64_t Max = Args[2].asInteger().getZExtValue();
  bool ATerminated = false;
  bool BTerminated = false;
  auto A = readStringUpTo(Args[0], Max, ATerminated, Exec);
  auto B = readStringUpTo(Args[1], Max, BTerminated, Exec);
  if (!A || !B)
    return AnyValue::poison();

  for (uint64_t I = 0; I != Max; ++I) {
    unsigned char CA =
        asciiToLower(I < A->size() ? static_cast<unsigned char>((*A)[I]) : 0);
    unsigned char CB =
        asciiToLower(I < B->size() ? static_cast<unsigned char>((*B)[I]) : 0);
    if (CA != CB)
      return AnyValue(APInt(Exec.getIntSize(), CA - CB, true));
    if (CA == 0)
      break;
  }
  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::memmem(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "memmem", "haystack", Exec, Ctx) ||
      !checkNonNullPointer(Args[2], "memmem", "needle", Exec, Ctx))
    return AnyValue::poison();
  uint64_t HaystackLength = Args[1].asInteger().getZExtValue();
  uint64_t NeedleLength = Args[3].asInteger().getZExtValue();
  auto Haystack = loadBytes(Args[0], HaystackLength, Exec);
  auto Needle = loadBytes(Args[2], NeedleLength, Exec);
  if (!Haystack || !Needle)
    return AnyValue::poison();
  if (NeedleLength == 0)
    return Args[0];

  auto It = std::search(Haystack->begin(), Haystack->end(), Needle->begin(),
                        Needle->end());
  if (It == Haystack->end())
    return nullPointer();
  return addToPointer(Args[0].asPointer(),
                      static_cast<uint64_t>(It - Haystack->begin()));
}

std::optional<AnyValue> Libc::memrchr(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "memrchr", "buffer", Exec, Ctx))
    return AnyValue::poison();
  uint64_t Size = Args[2].asInteger().getZExtValue();
  auto Bytes = loadBytes(Args[0], Size, Exec);
  if (!Bytes)
    return AnyValue::poison();

  unsigned char Target =
      static_cast<unsigned char>(Args[1].asInteger().getZExtValue());
  for (uint64_t I = Size; I != 0; --I)
    if ((*Bytes)[I - 1] == Target)
      return addToPointer(Args[0].asPointer(), I - 1);
  return nullPointer();
}

std::optional<AnyValue> Libc::strsep(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "strsep", "stringp", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "strsep", "delimiters", Exec, Ctx))
    return AnyValue::poison();
  auto Slot = loadPointerSlot(Args[0], Ctx, Exec);
  if (!Slot)
    return AnyValue::poison();

  const Pointer &Start = Slot->asPointer();
  if (Start.isNullPtr(0, Ctx.getDataLayout()))
    return nullPointer();

  auto Delimiters = Exec.readCString(Args[1].asPointer());
  if (!Delimiters)
    return AnyValue::poison();

  uint64_t Offset = 0;
  for (;;) {
    auto Byte = loadByte(addToPointer(Start, Offset), Exec);
    if (!Byte)
      return AnyValue::poison();
    if (*Byte == 0) {
      if (!storePointerSlot(Args[0], nullPointer(), Ctx, Exec))
        return AnyValue::poison();
      return addToPointer(Start, 0);
    }
    if (isDelimiterByte(*Delimiters, *Byte)) {
      const uint8_t Nul = 0;
      if (!storeBytes(addToPointer(Start, Offset), ArrayRef<uint8_t>(Nul),
                      Exec))
        return AnyValue::poison();
      if (!storePointerSlot(Args[0], addToPointer(Start, Offset + 1), Ctx,
                            Exec))
        return AnyValue::poison();
      return addToPointer(Start, 0);
    }
    ++Offset;
  }
}

} // namespace pllvm::ubi
