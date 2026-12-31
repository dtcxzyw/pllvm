// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"
#include "LibcInt.h"
#include "LibcUB.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

std::optional<AnyValue> Libc::errnoLocation(ArrayRef<AnyValue> Args,
                                            ExecutorBase &Exec) {
  (void)Args;
  if (!ErrnoObj) {
    Exec.reportError() << "__errno_location: errno is not initialized.";
    return AnyValue::poison();
  }
  return AnyValue(Ctx.deriveFromMemoryObject(ErrnoObj));
}

std::optional<AnyValue> Libc::strerror(ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  (void)Exec;
  int Errnum = static_cast<int>(Args[0].asInteger().getSExtValue());
  auto It = StrErrorCache.find(Errnum);
  if (It != StrErrorCache.end())
    return AnyValue(Ctx.deriveFromMemoryObject(It->second));

  std::string Message = std::strerror(Errnum);
  auto Obj = allocateString("strerror", Message);
  if (!Obj) {
    consumeError(Obj.takeError());
    setErrno(ErrnoNoMem);
    return nullPointer();
  }
  StrErrorCache.try_emplace(Errnum, *Obj);
  return AnyValue(Ctx.deriveFromMemoryObject(*Obj));
}

std::optional<AnyValue> Libc::perror(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  std::optional<std::string> Prefix;
  const auto &PrefixPtr = Args[0].asPointer();
  if (!PrefixPtr.isNullPtr(0, Ctx.getDataLayout())) {
    Prefix = Exec.readCString(PrefixPtr);
    if (!Prefix)
      return AnyValue::poison();
  }

  std::string Message = std::strerror(getErrno());
  if (Prefix)
    std::fprintf(stderr, "%s: %s\n", Prefix->c_str(), Message.c_str());
  else
    std::fprintf(stderr, "%s\n", Message.c_str());
  std::fflush(stderr);
  return AnyValue();
}

std::optional<AnyValue> Libc::realloc(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  const auto &Ptr = Args[0].asPointer();
  uint64_t NewSize = Args[1].asInteger().getZExtValue();
  const auto &DL = Ctx.getDataLayout();

  auto Allocate = [&](uint64_t Size) {
    return Ctx.allocate(Size, getMaxAlign(), "realloc", 0,
                        MemInitKind::Uninitialized, MemAllocKind::Malloc);
  };

  if (Ptr.isNullPtr(0, DL)) {
    auto Obj = Allocate(NewSize);
    if (!Obj) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return AnyValue(Ctx.deriveFromMemoryObject(Obj));
  }

  MemoryObject *Old =
      Ctx.checkProvenance(Ptr, [](const Provenance &) { return true; });
  if (!Old) {
    Exec.reportImmediateUB() << "realloc: pointer with nullary provenance.";
    return AnyValue::poison();
  }
  if (Ptr.address() != Old->getAddress()) {
    Exec.reportImmediateUB()
        << "realloc: pointer does not point to the start of an allocation.";
    return AnyValue::poison();
  }
  if (!Old->isHeapAllocated()) {
    Exec.reportImmediateUB() << "realloc: non-heap allocation.";
    return AnyValue::poison();
  }
  if (Old->getState() == MemoryObjectState::Freed) {
    Exec.reportImmediateUB() << "realloc: freed allocation.";
    return AnyValue::poison();
  }

  if (NewSize == 0) {
    if (!Ctx.free(*Old)) {
      Exec.reportImmediateUB() << "realloc: failed to free allocation.";
      return AnyValue::poison();
    }
    return nullPointer();
  }

  auto NewObj = Allocate(NewSize);
  if (!NewObj) {
    setErrno(ErrnoNoMem);
    return nullPointer();
  }

  uint64_t CopySize = std::min(Old->getSize(), NewSize);
  std::copy_n(Old->getBytes().begin(), CopySize, NewObj->getBytes().begin());
  if (!Ctx.free(*Old)) {
    Exec.reportImmediateUB() << "realloc: failed to free old allocation.";
    return AnyValue::poison();
  }
  return AnyValue(Ctx.deriveFromMemoryObject(NewObj));
}

std::optional<AnyValue> Libc::strto(ArrayRef<AnyValue> Args, ExecutorBase &Exec,
                                    bool Signed, bool LongLong, bool C23) {
  StringRef Name = Signed ? (LongLong ? "strtoll" : "strtol")
                          : (LongLong ? "strtoull" : "strtoul");
  if (!checkNonNullPointer(Args[0], Name, "nptr", Exec, Ctx))
    return AnyValue::poison();

  int Base = static_cast<int>(Args[2].asInteger().getSExtValue());
  if (Base != 0 && (Base < 2 || Base > 36)) {
    Exec.reportImmediateUB() << Name << ": invalid base.";
    return AnyValue::poison();
  }

  auto Text = Exec.readCString(Args[0].asPointer());
  if (!Text)
    return AnyValue::poison();

  const char *Begin = Text->c_str();
  ParsedInteger Parsed = parseInteger(*Text, Base, Signed, C23);
  uint64_t Raw = Parsed.Value;
  char *End = const_cast<char *>(Parsed.End);
  bool Overflow = Parsed.Overflow;

  const auto &EndPtr = Args[1].asPointer();
  if (!EndPtr.isNullPtr(0, Ctx.getDataLayout())) {
    uint64_t Offset = End ? static_cast<uint64_t>(End - Begin) : 0;
    AnyValue Ptr = addToPointer(Args[0].asPointer(), Offset);
    Exec.store(Args[1], Align(Ctx.getDataLayout().getPointerABIAlignment(0)),
               Ptr, PointerType::get(Ctx.getContext(), 0));
  }

  CType Type = LongLong ? CType::LongLong : CType::Long;
  std::optional<CTypeInfo> Info = ABI->getCType(Type);
  if (!Info) {
    Exec.reportError() << "strto: unsupported target ABI.";
    return AnyValue::poison();
  }
  unsigned Bits = static_cast<unsigned>(Info->Size * 8);

  if (Signed) {
    int64_t Value = static_cast<int64_t>(Raw);
    if (!isIntN(Bits, Value)) {
      Overflow = true;
      if (Bits == 64) {
        Value = Value < 0 ? INT64_MIN : INT64_MAX;
      } else {
        int64_t Min = -(int64_t(1) << (Bits - 1));
        int64_t Max = (int64_t(1) << (Bits - 1)) - 1;
        Value = Value < 0 ? Min : Max;
      }
    }
    Raw = static_cast<uint64_t>(Value);
  } else {
    uint64_t Max = Bits == 64 ? UINT64_MAX : (uint64_t(1) << Bits) - 1;
    if (Raw > Max) {
      Overflow = true;
      Raw = Max;
    }
  }

  if (Overflow)
    setErrno(ErrnoRange);
  return AnyValue(APInt(Bits, Raw, Signed));
}

std::optional<AnyValue> Libc::strtol(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  return strto(Args, Exec, /*Signed=*/true, /*LongLong=*/false);
}

std::optional<AnyValue> Libc::strtoul(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  return strto(Args, Exec, /*Signed=*/false, /*LongLong=*/false);
}

std::optional<AnyValue> Libc::strtoll(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  return strto(Args, Exec, /*Signed=*/true, /*LongLong=*/true);
}

std::optional<AnyValue> Libc::strtoull(ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  return strto(Args, Exec, /*Signed=*/false, /*LongLong=*/true);
}

std::optional<AnyValue> Libc::strtod(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "strtod", "nptr", Exec, Ctx))
    return AnyValue::poison();

  auto Text = Exec.readCString(Args[0].asPointer());
  if (!Text)
    return AnyValue::poison();

  const char *Begin = Text->c_str();
  char *End = nullptr;
  errno = 0;
  double Value = std::strtod(Begin, &End);
  bool Overflow = errno == ERANGE;

  const auto &EndPtr = Args[1].asPointer();
  if (!EndPtr.isNullPtr(0, Ctx.getDataLayout())) {
    uint64_t Offset = End ? static_cast<uint64_t>(End - Begin) : 0;
    AnyValue Ptr = addToPointer(Args[0].asPointer(), Offset);
    Exec.store(Args[1], Align(Ctx.getDataLayout().getPointerABIAlignment(0)),
               Ptr, PointerType::get(Ctx.getContext(), 0));
  }

  if (Overflow)
    setErrno(ErrnoRange);
  return AnyValue(APFloat(Value));
}

std::optional<AnyValue> Libc::strtof(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "strtof", "nptr", Exec, Ctx))
    return AnyValue::poison();

  auto Text = Exec.readCString(Args[0].asPointer());
  if (!Text)
    return AnyValue::poison();

  const char *Begin = Text->c_str();
  char *End = nullptr;
  errno = 0;
  float Value = std::strtof(Begin, &End);
  bool Overflow = errno == ERANGE;

  const auto &EndPtr = Args[1].asPointer();
  if (!EndPtr.isNullPtr(0, Ctx.getDataLayout())) {
    uint64_t Offset = End ? static_cast<uint64_t>(End - Begin) : 0;
    AnyValue Ptr = addToPointer(Args[0].asPointer(), Offset);
    Exec.store(Args[1], Align(Ctx.getDataLayout().getPointerABIAlignment(0)),
               Ptr, PointerType::get(Ctx.getContext(), 0));
  }

  if (Overflow)
    setErrno(ErrnoRange);
  return AnyValue(APFloat(Value));
}

std::optional<AnyValue> Libc::atoi(ArrayRef<AnyValue> Args,
                                   ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "atoi", "nptr", Exec, Ctx))
    return AnyValue::poison();
  auto Text = Exec.readCString(Args[0].asPointer());
  if (!Text)
    return AnyValue::poison();

  std::optional<CTypeInfo> Info = ABI->getCType(CType::Int);
  if (!Info) {
    Exec.reportError() << "atoi: unsupported target ABI.";
    return AnyValue::poison();
  }
  unsigned Bits = static_cast<unsigned>(Info->Size * 8);

  errno = 0;
  long long Value = std::strtoll(Text->c_str(), nullptr, 10);
  if (errno == ERANGE || !isIntN(Bits, Value)) {
    Exec.reportImmediateUB() << "atoi: result is not representable in int.";
    return AnyValue::poison();
  }
  return AnyValue(APInt(Bits, static_cast<uint64_t>(Value), true));
}

std::optional<AnyValue> Libc::atol(ArrayRef<AnyValue> Args,
                                   ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "atol", "nptr", Exec, Ctx))
    return AnyValue::poison();
  auto Text = Exec.readCString(Args[0].asPointer());
  if (!Text)
    return AnyValue::poison();

  std::optional<CTypeInfo> Info = ABI->getCType(CType::Long);
  if (!Info) {
    Exec.reportError() << "atol: unsupported target ABI.";
    return AnyValue::poison();
  }
  unsigned Bits = static_cast<unsigned>(Info->Size * 8);

  errno = 0;
  long long Value = std::strtoll(Text->c_str(), nullptr, 10);
  if (errno == ERANGE || !isIntN(Bits, Value)) {
    Exec.reportImmediateUB() << "atol: result is not representable in long.";
    return AnyValue::poison();
  }
  return AnyValue(APInt(Bits, static_cast<uint64_t>(Value), true));
}

Error Libc::rebuildEnvironment() {
  Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
  uint64_t PtrSize = Ctx.getDataLayout().getPointerSize(0);
  uint64_t PtrAlign = Ctx.getDataLayout().getPointerABIAlignment(0).value();

  auto Array = Ctx.allocate((Environment.size() + 1) * PtrSize, PtrAlign,
                            "environ", 0, MemInitKind::Zeroed,
                            MemAllocKind::Global, /*IsIRGlobalValue=*/true);
  if (!Array)
    return createStringError(inconvertibleErrorCode(),
                             "failed to allocate guest environ");

  std::vector<IntrusiveRefCntPtr<MemoryObject>> Objects;
  Objects.reserve(Environment.size());
  for (size_t I = 0; I != Environment.size(); ++I) {
    auto Obj = allocateString("environ", Environment[I]);
    if (!Obj)
      return Obj.takeError();
    Objects.push_back(*Obj);
    Ctx.store(*Array, I * PtrSize, AnyValue(Ctx.deriveFromMemoryObject(*Obj)),
              PtrTy);
  }
  Ctx.store(*Array, Environment.size() * PtrSize,
            AnyValue::getNullValue(Ctx, PtrTy), PtrTy);

  EnvironObj = std::move(Array);
  EnvironmentObjects = std::move(Objects);
  for (StringRef Name : {"environ", "__environ", "_environ"})
    if (Error E = seedGlobal(Name, EnvironObj))
      return E;
  return Error::success();
}

AnyValue Libc::findEnvironmentPointer(StringRef Name, ExecutorBase &Exec) {
  const DataLayout &DL = Ctx.getDataLayout();
  Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
  uint64_t PtrSize = DL.getPointerSize(0);
  uint64_t PtrAlign = DL.getPointerABIAlignment(0).value();

  // Read the live guest `environ` array. Programs such as Tcl maintain the
  // environment by replacing or editing the array directly, so the cached
  // host-side Environment vector can be stale.
  const Pointer *ArrayPtr = nullptr;
  AnyValue ArrayValue;
  for (StringRef GlobalName : {"environ", "__environ", "_environ"}) {
    GlobalVariable *GV = Ctx.getModule().getGlobalVariable(GlobalName);
    if (!GV)
      continue;
    const MaterializedConstant *Global = Ctx.getConstantValue(GV);
    if (!Global || !Global->isPointer())
      continue;
    MemoryObject *Slot = Global->asPointer().provenance().getMemoryObject();
    if (!Slot)
      continue;
    ArrayValue = Ctx.load(*Slot, 0, PtrTy);
    if (ArrayValue.isPoison() || !ArrayValue.isPointer())
      return nullPointer();
    if (!ArrayValue.asPointer().isNullPtr(0, DL)) {
      ArrayPtr = &ArrayValue.asPointer();
      break;
    }
  }

  if (ArrayPtr) {
    for (size_t I = 0; I != 65536; ++I) {
      uint64_t Offset = I * PtrSize;
      auto [Obj, BaseOffset] = Exec.verifyMemAccess(
          *ArrayPtr, Offset + PtrSize, Align(PtrAlign), /*IsStore=*/false);
      if (!Obj)
        return nullPointer();
      AnyValue EntryValue = Ctx.load(*Obj, BaseOffset + Offset, PtrTy);
      if (EntryValue.isPoison() || !EntryValue.isPointer())
        return nullPointer();
      const Pointer &Entry = EntryValue.asPointer();
      if (Entry.isNullPtr(0, DL))
        break;
      std::optional<std::string> Text = Exec.readCString(Entry);
      if (!Text)
        return nullPointer();
      if (Text->size() > Name.size() &&
          Text->compare(0, Name.size(), Name) == 0 &&
          (*Text)[Name.size()] == '=')
        return addToPointer(Entry, Name.size() + 1);
    }
    return nullPointer();
  }

  for (size_t I = 0; I != Environment.size(); ++I) {
    const std::string &Entry = Environment[I];
    if (Entry.size() <= Name.size() ||
        Entry.compare(0, Name.size(), Name) != 0 || Entry[Name.size()] != '=')
      continue;
    AnyValue Base = AnyValue(Ctx.deriveFromMemoryObject(EnvironmentObjects[I]));
    return addToPointer(Base.asPointer(), Name.size() + 1);
  }
  return nullPointer();
}

std::optional<AnyValue> Libc::getenv(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "getenv", "name", Exec, Ctx))
    return AnyValue::poison();
  auto Name = Exec.readCString(Args[0].asPointer());
  if (!Name)
    return AnyValue::poison();
  if (Name->empty() || Name->find('=') != std::string::npos)
    return nullPointer();
  return findEnvironmentPointer(*Name, Exec);
}

std::optional<AnyValue> Libc::setenv(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "setenv", "name", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "setenv", "value", Exec, Ctx))
    return AnyValue::poison();
  auto Name = Exec.readCString(Args[0].asPointer());
  auto Value = Exec.readCString(Args[1].asPointer());
  if (!Name || !Value)
    return AnyValue::poison();
  if (Name->empty() || Name->find('=') != std::string::npos) {
    setErrno(ErrnoInvalid);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }

  bool Overwrite = Args[2].asInteger().getSExtValue() != 0;
  bool Found = false;
  for (std::string &Entry : Environment) {
    if (Entry.size() <= Name->size() ||
        Entry.compare(0, Name->size(), *Name) != 0 ||
        Entry[Name->size()] != '=')
      continue;
    Found = true;
    if (Overwrite)
      Entry = *Name + "=" + *Value;
    break;
  }
  if (!Found)
    Environment.push_back(*Name + "=" + *Value);

  if (Error E = rebuildEnvironment()) {
    consumeError(std::move(E));
    setErrno(ErrnoNoMem);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }
  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::unsetenv(ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "unsetenv", "name", Exec, Ctx))
    return AnyValue::poison();
  auto Name = Exec.readCString(Args[0].asPointer());
  if (!Name)
    return AnyValue::poison();
  if (Name->empty() || Name->find('=') != std::string::npos) {
    setErrno(ErrnoInvalid);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }

  Environment.erase(remove_if(Environment,
                              [&](const std::string &Entry) {
                                return Entry.size() > Name->size() &&
                                       Entry.compare(0, Name->size(), *Name) ==
                                           0 &&
                                       Entry[Name->size()] == '=';
                              }),
                    Environment.end());
  if (Error E = rebuildEnvironment()) {
    consumeError(std::move(E));
    setErrno(ErrnoNoMem);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }
  return AnyValue(APInt(Exec.getIntSize(), 0));
}

namespace {

constexpr uint32_t RandomMultiplier = 1103515245;
constexpr uint32_t RandomIncrement = 12345;

} // namespace

/// Advances the shared rand/random state and returns the new 32-bit state.
static uint32_t nextRandom(uint32_t &State) {
  State = State * RandomMultiplier + RandomIncrement;
  return State;
}

/// Returns the absolute value of \p Arg in the target width of \p Type.
static std::optional<AnyValue> absoluteValue(const TargetABI &ABI, CType Type,
                                             const AnyValue &Arg,
                                             ExecutorBase &Exec,
                                             StringRef Name) {
  std::optional<CTypeInfo> Info = ABI.getCType(Type);
  if (!Info) {
    Exec.reportError() << Name << ": unsupported target ABI.";
    return AnyValue::poison();
  }
  unsigned Bits = static_cast<unsigned>(Info->Size * 8);
  if (!checkAbsoluteValue(Arg, Bits, Name, Exec))
    return AnyValue::poison();
  APInt Value = Arg.asInteger().sextOrTrunc(Bits);
  if (Value.isNegative())
    Value.negate();
  return AnyValue(Value);
}

std::optional<AnyValue> Libc::rand(ArrayRef<AnyValue> Args,
                                   ExecutorBase &Exec) {
  (void)Args;
  uint32_t State = nextRandom(RandState);
  return AnyValue(APInt(Exec.getIntSize(), State >> 1));
}

std::optional<AnyValue> Libc::srand(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  (void)Exec;
  RandState = static_cast<uint32_t>(Args[0].asInteger().getZExtValue());
  return AnyValue();
}

std::optional<AnyValue> Libc::random(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  (void)Args;
  std::optional<CTypeInfo> Info = ABI->getCType(CType::Long);
  if (!Info) {
    Exec.reportError() << "random: unsupported target ABI.";
    return AnyValue::poison();
  }
  unsigned Bits = static_cast<unsigned>(Info->Size * 8);

  uint64_t Value = nextRandom(RandState);
  if (Bits > 32)
    Value |= static_cast<uint64_t>(nextRandom(RandState)) << 32;
  APInt Result(Bits, Value);
  Result.clearSignBit();
  return AnyValue(Result);
}

std::optional<AnyValue> Libc::srandom(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  (void)Exec;
  RandState = static_cast<uint32_t>(Args[0].asInteger().getZExtValue());
  return AnyValue();
}

std::optional<AnyValue> Libc::abs(ArrayRef<AnyValue> Args, ExecutorBase &Exec) {
  return absoluteValue(*ABI, CType::Int, Args[0], Exec, "abs");
}

std::optional<AnyValue> Libc::labs(ArrayRef<AnyValue> Args,
                                   ExecutorBase &Exec) {
  return absoluteValue(*ABI, CType::Long, Args[0], Exec, "labs");
}

std::optional<AnyValue> Libc::llabs(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  return absoluteValue(*ABI, CType::LongLong, Args[0], Exec, "llabs");
}

std::optional<AnyValue> Libc::lldiv(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;
  APInt Dividend = Args[0].asInteger();
  APInt Divisor = Args[1].asInteger();
  if (Dividend.getBitWidth() != Divisor.getBitWidth()) {
    Exec.reportError() << "lldiv: mismatched operand widths.";
    return AnyValue::poison();
  }
  if (Divisor.isZero()) {
    Exec.reportImmediateUB() << "lldiv: division by zero.";
    return AnyValue::poison();
  }
  if (Dividend.isMinSignedValue() && Divisor.isAllOnes()) {
    Exec.reportImmediateUB() << "lldiv: signed division overflow.";
    return AnyValue::poison();
  }
  APInt Quotient = Dividend.sdiv(Divisor);
  APInt Remainder = Dividend.srem(Divisor);
  std::vector<AnyValue> Result;
  Result.push_back(AnyValue(std::move(Quotient)));
  Result.push_back(AnyValue(std::move(Remainder)));
  return AnyValue(std::move(Result));
}

std::optional<AnyValue> Libc::alignedAlloc(ArrayRef<AnyValue> Args,
                                           ExecutorBase &Exec) {
  uint64_t Alignment = Args[0].asInteger().getZExtValue();
  uint64_t Size = Args[1].asInteger().getZExtValue();

  if (!isPowerOf2_64(Alignment)) {
    Exec.reportImmediateUB() << "aligned_alloc: invalid alignment.";
    return AnyValue::poison();
  }
  if (Size % Alignment != 0) {
    Exec.reportImmediateUB()
        << "aligned_alloc: size is not a multiple of alignment.";
    return AnyValue::poison();
  }

  auto Obj = Ctx.allocate(Size, Alignment, "aligned_alloc", 0,
                          MemInitKind::Uninitialized, MemAllocKind::Malloc);
  if (!Obj) {
    setErrno(ErrnoNoMem);
    return nullPointer();
  }
  return AnyValue(Ctx.deriveFromMemoryObject(Obj));
}

std::optional<AnyValue> Libc::mallocUsableSize(ArrayRef<AnyValue> Args,
                                               ExecutorBase &Exec) {
  unsigned Bits = getSizeTBits();
  if (Bits == 0) {
    Exec.reportError() << "malloc_usable_size: unsupported target ABI.";
    return AnyValue::poison();
  }

  const auto &Ptr = Args[0].asPointer();
  if (Ptr.isNullPtr(0, Ctx.getDataLayout()))
    return AnyValue(APInt(Bits, 0));

  MemoryObject *Obj =
      Ctx.checkProvenance(Ptr, [](const Provenance &) { return true; });
  if (!Obj) {
    Exec.reportImmediateUB()
        << "malloc_usable_size: pointer with nullary provenance.";
    return AnyValue::poison();
  }
  if (Ptr.address() != Obj->getAddress()) {
    Exec.reportImmediateUB()
        << "malloc_usable_size: pointer does not point to the start of an "
           "allocation.";
    return AnyValue::poison();
  }
  if (!Obj->isHeapAllocated()) {
    Exec.reportImmediateUB() << "malloc_usable_size: non-heap allocation.";
    return AnyValue::poison();
  }
  if (Obj->getState() == MemoryObjectState::Freed) {
    Exec.reportImmediateUB() << "malloc_usable_size: freed allocation.";
    return AnyValue::poison();
  }
  return AnyValue(APInt(Bits, Obj->getSize()));
}

std::optional<AnyValue> Libc::posixMemalign(ArrayRef<AnyValue> Args,
                                            ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "posix_memalign", "memptr", Exec, Ctx))
    return AnyValue::poison();

  const auto &DL = Ctx.getDataLayout();
  uint64_t PtrSize = DL.getPointerSize(0);
  Align PtrAlign(DL.getPointerABIAlignment(0));

  uint64_t Alignment = Args[1].asInteger().getZExtValue();
  uint64_t Size = Args[2].asInteger().getZExtValue();
  if (!isPowerOf2_64(Alignment) || Alignment % PtrSize != 0)
    return AnyValue(APInt(Exec.getIntSize(), ErrnoInvalid));

  auto [Slot, Offset] = Exec.verifyMemAccess(Args[0].asPointer(), PtrSize,
                                             PtrAlign, /*IsStore=*/true);
  if (!Slot)
    return AnyValue::poison();
  (void)Offset;

  auto Obj = Ctx.allocate(Size, Alignment, "posix_memalign", 0,
                          MemInitKind::Uninitialized, MemAllocKind::Malloc);
  if (!Obj)
    return AnyValue(APInt(Exec.getIntSize(), ErrnoNoMem));

  Exec.store(Args[0], PtrAlign, AnyValue(Ctx.deriveFromMemoryObject(Obj)),
             PointerType::get(Ctx.getContext(), 0));
  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::reallocarray(ArrayRef<AnyValue> Args,
                                           ExecutorBase &Exec) {
  unsigned Bits = getSizeTBits();
  if (Bits == 0) {
    Exec.reportError() << "reallocarray: unsupported target ABI.";
    return AnyValue::poison();
  }

  APInt Nmemb = Args[1].asInteger().zextOrTrunc(Bits);
  APInt Size = Args[2].asInteger().zextOrTrunc(Bits);
  bool Overflow = false;
  APInt Product = Nmemb.umul_ov(Size, Overflow);
  if (Overflow) {
    setErrno(ErrnoNoMem);
    return nullPointer();
  }

  AnyValue ReallocArgs[] = {Args[0], AnyValue(Product)};
  return realloc(ArrayRef<AnyValue>(ReallocArgs, 2), Exec);
}

} // namespace pllvm::ubi
