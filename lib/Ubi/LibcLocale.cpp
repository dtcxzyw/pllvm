// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/MathExtras.h"

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <iconv.h>
#include <optional>
#include <string>
#include <vector>

namespace pllvm::ubi {

using llvm::Align;
using llvm::APInt;
using llvm::ArrayRef;
using llvm::CallBase;
using llvm::Function;
using llvm::FunctionType;
using llvm::IntrusiveRefCntPtr;
using llvm::PointerType;
using llvm::StringRef;
using llvm::Type;
using llvm::ubi::AnyValue;
using llvm::ubi::Context;
using llvm::ubi::ExecutorBase;
using llvm::ubi::MemAllocKind;
using llvm::ubi::MemInitKind;
using llvm::ubi::MemoryObject;
using llvm::ubi::MemoryObjectState;

namespace {

// Linux nl_item values. The guest ABI uses these values on every libc that
// pllvm currently models.
constexpr int NlCodeset = 14;
constexpr int NlRadixChar = 65536;
constexpr int NlThouSep = 65537;
constexpr int NlCrncyStr = 262159;

// The C locale name and the nl_langinfo(CODESET) spelling are kept in one
// place so that the two interfaces stay consistent.
constexpr char CLocaleName[] = "C";
constexpr char CCodeset[] = "ANSI_X3.4-1968";

struct LocaleState {
  std::string CurrentLocale = CLocaleName;
  IntrusiveRefCntPtr<MemoryObject> LocaleName;
  IntrusiveRefCntPtr<MemoryObject> Lconv;
  IntrusiveRefCntPtr<MemoryObject> CodeSet;
  IntrusiveRefCntPtr<MemoryObject> DecimalPoint;
  IntrusiveRefCntPtr<MemoryObject> Empty;
};

struct IconvHandle {
  IntrusiveRefCntPtr<MemoryObject> Token;
  iconv_t Host = nullptr;
};

struct State {
  LocaleState Locale;
  llvm::DenseMap<uint64_t, IconvHandle> Iconvs;
};

} // namespace

static State &getState(Context &Ctx) {
  static llvm::DenseMap<const Context *, State> States;
  return States[&Ctx];
}

/// Allocates a guest string with global lifetime. Returns null when the
/// allocation fails.
static IntrusiveRefCntPtr<MemoryObject>
allocateGuestString(Context &Ctx, StringRef Name, StringRef Value) {
  auto Obj = Ctx.allocate(Value.size() + 1, 1, Name, 0,
                          MemInitKind::Uninitialized, MemAllocKind::Global);
  if (!Obj)
    return nullptr;
  if (!Value.empty())
    Ctx.storeRawBytes(*Obj, 0, Value.data(), Value.size());
  Ctx.storeRawBytes(*Obj, Value.size(), "", 1);
  return Obj;
}

/// Returns the cached guest string in \p Slot, allocating it on first use.
static MemoryObject *ensureGuestString(Context &Ctx,
                                       IntrusiveRefCntPtr<MemoryObject> &Slot,
                                       StringRef Name, StringRef Value) {
  if (!Slot)
    Slot = allocateGuestString(Ctx, Name, Value);
  return Slot.get();
}

static bool matchesSignature(const TargetABI &ABI, FunctionType *FT,
                             CType Return, ArrayRef<CType> Params) {
  if (!ABI.matches(Return, FT->getReturnType()))
    return false;
  if (FT->isVarArg() || FT->getNumParams() != Params.size())
    return false;
  for (auto [I, Param] : llvm::enumerate(Params))
    if (!ABI.matches(Param, FT->getParamType(I)))
      return false;
  return true;
}

static std::optional<AnyValue> checkPoisonArgs(ArrayRef<AnyValue> Args,
                                               ExecutorBase &Exec) {
  for (auto [I, Arg] : llvm::enumerate(Args)) {
    if (!Arg.isPoison())
      continue;
    Exec.reportImmediateUB()
        << "Poison argument passed to a locale library call at argument index "
        << I << ".";
    return AnyValue::poison();
  }
  return std::nullopt;
}

static AnyValue allOnesPointer(const Context &Ctx) {
  unsigned Bits = Ctx.getDataLayout().getPointerSizeInBits(0);
  return AnyValue(llvm::ubi::Pointer(APInt::getAllOnes(Bits)));
}

static bool isInvalidIconv(iconv_t Cd) {
  return Cd == reinterpret_cast<iconv_t>(static_cast<intptr_t>(-1));
}

std::optional<llvm::ubi::AnyValue>
Libc::callLocale(llvm::Function &Callee, llvm::CallBase &CB,
                 llvm::ArrayRef<llvm::ubi::AnyValue> Args,
                 llvm::ubi::ExecutorBase &Exec) {
  StringRef Name = Callee.getName();
  FunctionType *FT = CB.getFunctionType();

  auto HandleSetlocale = [&]() -> std::optional<AnyValue> {
    int64_t Category = Args[0].asInteger().getSExtValue();
    if (Category < 0 || Category > 6)
      return nullPointer();

    State &S = getState(Ctx);
    if (Args[1].asPointer().isNullPtr(0, Ctx.getDataLayout())) {
      MemoryObject *NameObj = ensureGuestString(
          Ctx, S.Locale.LocaleName, "setlocale", S.Locale.CurrentLocale);
      if (!NameObj) {
        setErrno(ErrnoNoMem);
        return nullPointer();
      }
      return AnyValue(Ctx.deriveFromMemoryObject(S.Locale.LocaleName));
    }

    auto Requested = Exec.readCString(Args[1].asPointer());
    if (!Requested)
      return AnyValue::poison();
    if (*Requested != "C" && *Requested != "POSIX")
      return nullPointer();

    S.Locale.CurrentLocale = CLocaleName;
    MemoryObject *NameObj =
        ensureGuestString(Ctx, S.Locale.LocaleName, "setlocale", CLocaleName);
    if (!NameObj) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return AnyValue(Ctx.deriveFromMemoryObject(S.Locale.LocaleName));
  };

  auto HandleLocaleconv = [&]() -> std::optional<AnyValue> {
    if (!ABI)
      return nullPointer();

    State &S = getState(Ctx);
    if (!S.Locale.Lconv) {
      MemoryObject *DecimalPoint =
          ensureGuestString(Ctx, S.Locale.DecimalPoint, "localeconv", ".");
      MemoryObject *Empty =
          ensureGuestString(Ctx, S.Locale.Empty, "localeconv", "");
      if (!DecimalPoint || !Empty) {
        setErrno(ErrnoNoMem);
        return nullPointer();
      }

      std::optional<CTypeInfo> PtrInfo = ABI->getCType(CType::Ptr);
      if (!PtrInfo)
        return nullPointer();

      // C99 struct lconv: ten char pointers, eight char fields, and six more
      // char fields added by C99. The record is padded to pointer alignment.
      uint64_t PtrSize = PtrInfo->Size;
      uint64_t PtrAlign = PtrInfo->Align;
      uint64_t CharsOffset = 10 * PtrSize;
      uint64_t Size = llvm::alignTo(CharsOffset + 8 + 6, PtrAlign);

      auto Obj = Ctx.allocate(Size, PtrAlign, "localeconv", 0,
                              MemInitKind::Zeroed, MemAllocKind::Global);
      if (!Obj) {
        setErrno(ErrnoNoMem);
        return nullPointer();
      }

      Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
      Type *I8Ty = Type::getInt8Ty(Ctx.getContext());
      MemoryObject *Pointers[] = {DecimalPoint, Empty, Empty, Empty, Empty,
                                  Empty,        Empty, Empty, Empty, Empty};
      for (auto [I, Field] : llvm::enumerate(Pointers))
        Ctx.store(*Obj, I * PtrSize,
                  AnyValue(Ctx.deriveFromMemoryObject(
                      IntrusiveRefCntPtr<MemoryObject>(Field))),
                  PtrTy);

      // In the C locale every char member is CHAR_MAX, including the C99
      // extension fields.
      for (uint64_t I = 0; I != 8 + 6; ++I)
        Ctx.store(*Obj, CharsOffset + I, AnyValue(APInt(8, 127)), I8Ty);

      S.Locale.Lconv = Obj;
    }
    return AnyValue(Ctx.deriveFromMemoryObject(S.Locale.Lconv));
  };

  auto HandleNlLanginfo = [&]() -> std::optional<AnyValue> {
    int64_t Item = Args[0].asInteger().getSExtValue();
    State &S = getState(Ctx);

    MemoryObject *Result = nullptr;
    switch (Item) {
    case NlCodeset:
      Result =
          ensureGuestString(Ctx, S.Locale.CodeSet, "nl_langinfo", CCodeset);
      break;
    case NlRadixChar:
      Result =
          ensureGuestString(Ctx, S.Locale.DecimalPoint, "nl_langinfo", ".");
      break;
    case NlThouSep:
    case NlCrncyStr:
    default:
      // THOUSEP and CRNCYSTR are empty in the C locale. Unknown items also
      // return an empty string.
      Result = ensureGuestString(Ctx, S.Locale.Empty, "nl_langinfo", "");
      break;
    }
    if (!Result) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return AnyValue(Ctx.deriveFromMemoryObject(Result));
  };

  auto HandleIconvOpen = [&]() -> std::optional<AnyValue> {
    auto ToCode = Exec.readCString(Args[0].asPointer());
    auto FromCode = Exec.readCString(Args[1].asPointer());
    if (!ToCode || !FromCode)
      return AnyValue::poison();

    errno = 0;
    iconv_t Host = ::iconv_open(ToCode->c_str(), FromCode->c_str());
    if (isInvalidIconv(Host)) {
      setErrno(errno != 0 ? errno : ErrnoInvalid);
      return allOnesPointer(Ctx);
    }

    auto Token = Ctx.allocate(1, 1, "iconv_open", 0, MemInitKind::Zeroed,
                              MemAllocKind::Malloc);
    if (!Token) {
      ::iconv_close(Host);
      setErrno(ErrnoNoMem);
      return allOnesPointer(Ctx);
    }

    State &S = getState(Ctx);
    uint64_t Key = Token->getAddress();
    IconvHandle &Handle = S.Iconvs[Key];
    Handle.Token = Token;
    Handle.Host = Host;
    return AnyValue(Ctx.deriveFromMemoryObject(Token));
  };

  auto HandleIconv = [&]() -> std::optional<AnyValue> {
    if (!ABI)
      return AnyValue::poison();

    std::optional<CTypeInfo> SizeInfo = ABI->getCType(CType::SizeT);
    if (!SizeInfo) {
      Exec.reportError() << "iconv: unsupported target ABI.";
      return AnyValue::poison();
    }

    State &S = getState(Ctx);
    auto It = S.Iconvs.find(Args[0].asPointer().address().getZExtValue());
    if (It == S.Iconvs.end() ||
        It->second.Token->getState() != MemoryObjectState::Alive) {
      setErrno(ErrnoBadFd);
      return AnyValue(APInt::getAllOnes(getSizeTBits()));
    }
    iconv_t Host = It->second.Host;

    unsigned SizeBits = getSizeTBits();
    auto SizeAlign = Align(SizeInfo->Align);
    Type *SizeTy = Type::getIntNTy(Ctx.getContext(), SizeBits);
    Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
    auto PtrAlign = Ctx.getDataLayout().getPointerABIAlignment(0);

    auto AllOnes = [&]() { return AnyValue(APInt::getAllOnes(SizeBits)); };

    // A null input buffer resets the conversion state.
    if (Args[1].asPointer().isNullPtr(0, Ctx.getDataLayout())) {
      errno = 0;
      size_t Result = ::iconv(Host, nullptr, nullptr, nullptr, nullptr);
      if (Result == static_cast<size_t>(-1)) {
        setErrno(errno != 0 ? errno : ErrnoInvalid);
        return AllOnes();
      }
      return AnyValue(APInt(SizeBits, Result));
    }

    auto LoadSize = [&](unsigned Index) -> std::optional<uint64_t> {
      AnyValue Value = Exec.load(Args[Index], SizeAlign, SizeTy, true);
      if (Value.isPoison() || !Value.isInteger())
        return std::nullopt;
      return Value.asInteger().getZExtValue();
    };
    auto LoadPointer = [&](unsigned Index) -> std::optional<AnyValue> {
      AnyValue Value = Exec.load(Args[Index], PtrAlign, PtrTy, true);
      if (Value.isPoison() || !Value.isPointer())
        return std::nullopt;
      return Value;
    };

    std::optional<uint64_t> InLeft = LoadSize(2);
    std::optional<uint64_t> OutLeft = LoadSize(4);
    std::optional<AnyValue> InPtrSlot = LoadPointer(1);
    std::optional<AnyValue> OutPtrSlot = LoadPointer(3);
    if (!InLeft || !OutLeft || !InPtrSlot || !OutPtrSlot)
      return AnyValue::poison();

    if ((*InPtrSlot).asPointer().isNullPtr(0, Ctx.getDataLayout())) {
      errno = 0;
      size_t Result = ::iconv(Host, nullptr, nullptr, nullptr, nullptr);
      if (Result == static_cast<size_t>(-1)) {
        setErrno(errno != 0 ? errno : ErrnoInvalid);
        return AllOnes();
      }
      return AnyValue(APInt(SizeBits, Result));
    }

    if ((*OutPtrSlot).asPointer().isNullPtr(0, Ctx.getDataLayout())) {
      setErrno(ErrnoInvalid);
      return AllOnes();
    }

    // The in/out pointer and count slots are written back after conversion.
    // Validate them up front so that a bad slot cannot fail halfway through.
    auto IsWritable = [&](const AnyValue &Ptr, uint64_t Size, Align Alignment) {
      auto [Obj, Offset] =
          Exec.verifyMemAccess(Ptr.asPointer(), Size, Alignment, true);
      return Obj != nullptr;
    };
    uint64_t PtrSize = Ctx.getDataLayout().getPointerSize(0);
    if (!IsWritable(Args[1], PtrSize, PtrAlign) ||
        !IsWritable(Args[2], SizeInfo->Size, SizeAlign) ||
        !IsWritable(Args[3], PtrSize, PtrAlign) ||
        !IsWritable(Args[4], SizeInfo->Size, SizeAlign))
      return AnyValue::poison();

    auto InputBytes = loadBytes(*InPtrSlot, *InLeft, Exec);
    if (!InputBytes)
      return AnyValue::poison();
    if (*OutLeft != 0) {
      auto [Obj, Offset] = Exec.verifyMemAccess(
          (*OutPtrSlot).asPointer(), *OutLeft, Align(1), /*IsStore=*/true);
      if (!Obj)
        return AnyValue::poison();
    }

    std::vector<char> Output(*OutLeft);
    char EmptyInput = 0;
    char EmptyOutput = 0;
    char *HostIn = *InLeft != 0 ? reinterpret_cast<char *>(InputBytes->data())
                                : &EmptyInput;
    char *HostOut = *OutLeft != 0 ? Output.data() : &EmptyOutput;
    size_t HostInLeft = static_cast<size_t>(*InLeft);
    size_t HostOutLeft = static_cast<size_t>(*OutLeft);

    errno = 0;
    size_t Result = ::iconv(Host, &HostIn, &HostInLeft, &HostOut, &HostOutLeft);
    int HostError = errno;

    uint64_t Consumed = *InLeft - HostInLeft;
    uint64_t Produced = *OutLeft - HostOutLeft;
    if (Produced != 0 &&
        !storeBytes(*OutPtrSlot,
                    ArrayRef<uint8_t>(
                        reinterpret_cast<uint8_t *>(Output.data()), Produced),
                    Exec))
      return AnyValue::poison();

    Exec.store(Args[1], PtrAlign,
               addToPointer((*InPtrSlot).asPointer(), Consumed), PtrTy);
    Exec.store(Args[2], SizeAlign, AnyValue(APInt(SizeBits, HostInLeft)),
               SizeTy);
    Exec.store(Args[3], PtrAlign,
               addToPointer((*OutPtrSlot).asPointer(), Produced), PtrTy);
    Exec.store(Args[4], SizeAlign, AnyValue(APInt(SizeBits, HostOutLeft)),
               SizeTy);

    if (Result == static_cast<size_t>(-1)) {
      setErrno(HostError != 0 ? HostError : ErrnoInvalid);
      return AllOnes();
    }
    return AnyValue(APInt(SizeBits, Result));
  };

  auto HandleIconvClose = [&]() -> std::optional<AnyValue> {
    State &S = getState(Ctx);
    auto It = S.Iconvs.find(Args[0].asPointer().address().getZExtValue());
    if (It == S.Iconvs.end() ||
        It->second.Token->getState() != MemoryObjectState::Alive) {
      setErrno(ErrnoBadFd);
      return AnyValue(
          APInt(Exec.getIntSize(), static_cast<uint64_t>(-1), true));
    }

    int Result = ::iconv_close(It->second.Host);
    int HostError = errno;
    IntrusiveRefCntPtr<MemoryObject> Token = std::move(It->second.Token);
    S.Iconvs.erase(It);

    if (!Ctx.free(*Token)) {
      Exec.reportImmediateUB() << "iconv_close: failed to release token.";
      return AnyValue::poison();
    }
    if (Result != 0)
      setErrno(HostError != 0 ? HostError : ErrnoInvalid);
    return AnyValue(
        APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
  };

  if (Name == "setlocale") {
    static constexpr CType Params[] = {CType::Int, CType::Ptr};
    if (!ABI || !matchesSignature(*ABI, FT, CType::Ptr, Params))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;
    return HandleSetlocale();
  }
  if (Name == "localeconv") {
    if (!ABI || !matchesSignature(*ABI, FT, CType::Ptr, ArrayRef<CType>()))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;
    return HandleLocaleconv();
  }
  if (Name == "nl_langinfo") {
    static constexpr CType Params[] = {CType::Int};
    if (!ABI || !matchesSignature(*ABI, FT, CType::Ptr, Params))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;
    return HandleNlLanginfo();
  }
  if (Name == "iconv_open") {
    static constexpr CType Params[] = {CType::Ptr, CType::Ptr};
    if (!ABI || !matchesSignature(*ABI, FT, CType::Ptr, Params))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;
    return HandleIconvOpen();
  }
  if (Name == "iconv") {
    static constexpr CType Params[] = {CType::Ptr, CType::Ptr, CType::Ptr,
                                       CType::Ptr, CType::Ptr};
    if (!ABI || !matchesSignature(*ABI, FT, CType::SizeT, Params))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;
    return HandleIconv();
  }
  if (Name == "iconv_close") {
    static constexpr CType Params[] = {CType::Ptr};
    if (!ABI || !matchesSignature(*ABI, FT, CType::Int, Params))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;
    return HandleIconvClose();
  }
  return std::nullopt;
}

} // namespace pllvm::ubi
