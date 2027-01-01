// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"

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

using namespace llvm;
using namespace llvm::ubi;

namespace {

// Linux nl_item values. The guest ABI uses these values on every libc that
// pllvm currently models.
constexpr int NlCodeset = 14;
constexpr int NlRadixChar = 65536;
constexpr int NlThouSep = 65537;
constexpr int NlCrncyStr = 262159;

// Linux LC_* category values, including the GNU categories after LC_ALL. The
// guest ABI uses these values on every libc that pllvm currently models.
constexpr int64_t LcCtype = 0;
constexpr int64_t LcAll = 6;
constexpr int64_t LcIdentification = 12;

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
  // Zero denotes LC_GLOBAL_LOCALE; otherwise this is the address of the
  // active locale_t token in State::Locales.
  uint64_t ThreadLocaleKey = 0;
};

struct IconvHandle {
  IntrusiveRefCntPtr<MemoryObject> Token;
  iconv_t Host = nullptr;

  IconvHandle() = default;
  IconvHandle(const IconvHandle &) = delete;
  IconvHandle &operator=(const IconvHandle &) = delete;

  IconvHandle(IconvHandle &&Other) noexcept { takeFrom(std::move(Other)); }
  ~IconvHandle() { reset(); }

  int close() {
    if (Host == nullptr)
      return 0;
    int Result = ::iconv_close(Host);
    Host = nullptr;
    return Result;
  }

  void reset() {
    close();
    Token.reset();
  }

private:
  void takeFrom(IconvHandle &&Other) {
    Token = std::move(Other.Token);
    Host = Other.Host;
    Other.Host = nullptr;
  }
};

struct LocaleHandle {
  IntrusiveRefCntPtr<MemoryObject> Token;
};

struct State {
  LocaleState Locale;
  DenseMap<uint64_t, IconvHandle> Iconvs;
  DenseMap<uint64_t, LocaleHandle> Locales;
};

} // namespace

static State &getState(Context &Ctx) {
  static DenseMap<const Context *, State> States;
  return States[&Ctx];
}

/// Returns the live conversion handle named by \p Arg. Reports undefined
/// behavior for an invalid, stale, or wrong-kind descriptor.
static IconvHandle *getIconvHandle(Context &Ctx, State &S, const AnyValue &Arg,
                                   StringRef Function, ExecutorBase &Exec) {
  const auto &Ptr = Arg.asPointer();
  auto It = S.Iconvs.find(Ptr.address().getZExtValue());
  if (It == S.Iconvs.end()) {
    Exec.reportImmediateUB() << Function << ": invalid conversion descriptor.";
    return nullptr;
  }

  MemoryObject *Obj =
      Ctx.checkProvenance(Ptr, [](const Provenance &) { return true; });
  if (!Obj || Ptr.address() != Obj->getAddress() ||
      Obj != It->second.Token.get() || Obj->getName() != "iconv_open" ||
      !Obj->isHeapAllocated() || Obj->getState() != MemoryObjectState::Alive) {
    Exec.reportImmediateUB() << Function << ": invalid conversion descriptor.";
    return nullptr;
  }
  return &It->second;
}

/// Returns true when \p Arg is the special LC_GLOBAL_LOCALE handle.
static bool isGlobalLocale(const Context &Ctx, const AnyValue &Arg) {
  (void)Ctx;
  const auto &Ptr = Arg.asPointer();
  return Ptr.address() == APInt::getAllOnes(Ptr.address().getBitWidth());
}

/// Returns the live locale_t handle named by \p Arg. Reports undefined
/// behavior for an invalid, stale, or wrong-kind handle.
static LocaleHandle *getLocaleHandle(Context &Ctx, State &S,
                                     const AnyValue &Arg, StringRef Function,
                                     ExecutorBase &Exec) {
  const auto &Ptr = Arg.asPointer();
  auto It = S.Locales.find(Ptr.address().getZExtValue());
  if (It == S.Locales.end()) {
    Exec.reportImmediateUB() << Function << ": invalid locale object.";
    return nullptr;
  }

  MemoryObject *Obj =
      Ctx.checkProvenance(Ptr, [](const Provenance &) { return true; });
  if (!Obj || Ptr.address() != Obj->getAddress() ||
      Obj != It->second.Token.get() || Obj->getName() != "locale_t" ||
      !Obj->isHeapAllocated() || Obj->getState() != MemoryObjectState::Alive) {
    Exec.reportImmediateUB() << Function << ": invalid locale object.";
    return nullptr;
  }
  return &It->second;
}

/// Allocates a new live locale_t token. Returns null when allocation fails.
static IntrusiveRefCntPtr<MemoryObject> allocateLocaleObject(Context &Ctx) {
  return Ctx.allocate(1, 1, "locale_t", 0, MemInitKind::Zeroed,
                      MemAllocKind::Malloc);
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
  for (auto [I, Param] : enumerate(Params))
    if (!ABI.matches(Param, FT->getParamType(I)))
      return false;
  return true;
}

static std::optional<AnyValue> checkPoisonArgs(ArrayRef<AnyValue> Args,
                                               ExecutorBase &Exec) {
  for (auto [I, Arg] : enumerate(Args)) {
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
  return AnyValue(Pointer(APInt::getAllOnes(Bits)));
}

static bool isInvalidIconv(iconv_t Cd) {
  return Cd == reinterpret_cast<iconv_t>(static_cast<intptr_t>(-1));
}

std::optional<AnyValue> Libc::callLocale(Function &Callee, CallBase &CB,
                                         ArrayRef<AnyValue> Args,
                                         ExecutorBase &Exec) {
  StringRef Name = Callee.getName();
  FunctionType *FT = CB.getFunctionType();

  auto HandleSetlocale = [&]() -> std::optional<AnyValue> {
    int64_t Category = Args[0].asInteger().getSExtValue();
    if (Category < LcCtype || Category > LcIdentification) {
      Exec.reportImmediateUB() << "setlocale: invalid category.";
      return AnyValue::poison();
    }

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

    auto GetEnv = [&](StringRef Key) -> std::optional<std::string> {
      AnyValue Ptr = findEnvironmentPointer(Key, Exec);
      if (Ptr.isPoison() || !Ptr.isPointer() ||
          Ptr.asPointer().isNullPtr(0, Ctx.getDataLayout()))
        return std::nullopt;
      return Exec.readCString(Ptr.asPointer());
    };
    auto IsCLocale = [](StringRef Locale) {
      return Locale == "C" || Locale == "POSIX";
    };

    if (Requested->empty()) {
      std::optional<std::string> Selected = GetEnv("LC_ALL");
      if (!Selected || Selected->empty()) {
        if (Category != LcAll) {
          const char *CategoryEnv = nullptr;
          switch (Category) {
          case LcCtype:
            CategoryEnv = "LC_CTYPE";
            break;
          case 1:
            CategoryEnv = "LC_NUMERIC";
            break;
          case 2:
            CategoryEnv = "LC_TIME";
            break;
          case 3:
            CategoryEnv = "LC_COLLATE";
            break;
          case 4:
            CategoryEnv = "LC_MONETARY";
            break;
          case 5:
            CategoryEnv = "LC_MESSAGES";
            break;
          case 7:
            CategoryEnv = "LC_PAPER";
            break;
          case 8:
            CategoryEnv = "LC_NAME";
            break;
          case 9:
            CategoryEnv = "LC_ADDRESS";
            break;
          case 10:
            CategoryEnv = "LC_TELEPHONE";
            break;
          case 11:
            CategoryEnv = "LC_MEASUREMENT";
            break;
          case LcIdentification:
            CategoryEnv = "LC_IDENTIFICATION";
            break;
          default:
            llvm_unreachable("unexpected locale category");
          }
          Selected = GetEnv(CategoryEnv);
        }
        if (!Selected || Selected->empty())
          Selected = GetEnv("LANG");
      }
      if (Selected && !Selected->empty() && !IsCLocale(*Selected))
        return nullPointer();
    } else if (!IsCLocale(*Requested)) {
      return nullPointer();
    }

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
      uint64_t Size = alignTo(CharsOffset + 8 + 6, PtrAlign);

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
      for (auto [I, Field] : enumerate(Pointers))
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
      // THOUSEP and CRNCYSTR are empty in the C locale. POSIX defines an
      // empty string for any invalid item, so unknown items are not UB.
      Result = ensureGuestString(Ctx, S.Locale.Empty, "nl_langinfo", "");
      break;
    }
    if (!Result) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return AnyValue(Ctx.deriveFromMemoryObject(Result));
  };

  auto HandleNewLocale = [&]() -> std::optional<AnyValue> {
    int64_t Mask = Args[0].asInteger().getSExtValue();
    // glibc's LC_ALL_MASK covers categories 0 through 12.
    constexpr uint64_t AllMask = (1u << 13) - 1;
    if (Mask < 0 || (static_cast<uint64_t>(Mask) & ~AllMask) != 0) {
      setErrno(ErrnoInvalid);
      return nullPointer();
    }

    State &S = getState(Ctx);
    if (!Args[2].asPointer().isNullPtr(0, Ctx.getDataLayout())) {
      if (isGlobalLocale(Ctx, Args[2])) {
        Exec.reportImmediateUB() << "newlocale: invalid base locale.";
        return AnyValue::poison();
      }
      if (!getLocaleHandle(Ctx, S, Args[2], "newlocale", Exec))
        return AnyValue::poison();
    }

    if (Args[1].asPointer().isNullPtr(0, Ctx.getDataLayout())) {
      setErrno(ErrnoInvalid);
      return nullPointer();
    }
    auto Requested = Exec.readCString(Args[1].asPointer());
    if (!Requested)
      return AnyValue::poison();
    if (*Requested != "C" && *Requested != "POSIX" && !Requested->empty()) {
      setErrno(ErrnoNoEnt);
      return nullPointer();
    }

    auto Token = allocateLocaleObject(Ctx);
    if (!Token) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    uint64_t Key = Token->getAddress();
    LocaleHandle &Handle = S.Locales[Key];
    Handle.Token = Token;
    return AnyValue(Ctx.deriveFromMemoryObject(Token));
  };

  auto HandleDupLocale = [&]() -> std::optional<AnyValue> {
    State &S = getState(Ctx);
    if (Args[0].asPointer().isNullPtr(0, Ctx.getDataLayout()) ||
        isGlobalLocale(Ctx, Args[0])) {
      Exec.reportImmediateUB() << "duplocale: invalid locale object.";
      return AnyValue::poison();
    }
    if (!getLocaleHandle(Ctx, S, Args[0], "duplocale", Exec))
      return AnyValue::poison();

    auto Token = allocateLocaleObject(Ctx);
    if (!Token) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    uint64_t Key = Token->getAddress();
    LocaleHandle &Handle = S.Locales[Key];
    Handle.Token = Token;
    return AnyValue(Ctx.deriveFromMemoryObject(Token));
  };

  auto HandleUseLocale = [&]() -> std::optional<AnyValue> {
    State &S = getState(Ctx);
    uint64_t OldKey = S.Locale.ThreadLocaleKey;

    auto PreviousLocale = [&]() -> AnyValue {
      if (OldKey == 0)
        return AnyValue(allOnesPointer(Ctx));
      auto It = S.Locales.find(OldKey);
      if (It == S.Locales.end()) {
        Exec.reportImmediateUB() << "uselocale: invalid current locale.";
        return AnyValue::poison();
      }
      return AnyValue(Ctx.deriveFromMemoryObject(It->second.Token));
    };

    if (Args[0].asPointer().isNullPtr(0, Ctx.getDataLayout()))
      return PreviousLocale();

    if (isGlobalLocale(Ctx, Args[0])) {
      S.Locale.ThreadLocaleKey = 0;
      return PreviousLocale();
    }

    if (!getLocaleHandle(Ctx, S, Args[0], "uselocale", Exec))
      return AnyValue::poison();
    S.Locale.ThreadLocaleKey = Args[0].asPointer().address().getZExtValue();
    return PreviousLocale();
  };

  auto HandleFreeLocale = [&]() -> std::optional<AnyValue> {
    State &S = getState(Ctx);
    if (Args[0].asPointer().isNullPtr(0, Ctx.getDataLayout()) ||
        isGlobalLocale(Ctx, Args[0])) {
      Exec.reportImmediateUB() << "freelocale: invalid locale object.";
      return AnyValue::poison();
    }
    uint64_t Key = Args[0].asPointer().address().getZExtValue();
    LocaleHandle *Handle = getLocaleHandle(Ctx, S, Args[0], "freelocale", Exec);
    if (!Handle)
      return AnyValue::poison();
    if (S.Locale.ThreadLocaleKey == Key) {
      Exec.reportImmediateUB() << "freelocale: locale object is in use.";
      return AnyValue::poison();
    }
    IntrusiveRefCntPtr<MemoryObject> Token = std::move(Handle->Token);
    S.Locales.erase(Key);
    if (!Ctx.free(*Token)) {
      Exec.reportImmediateUB() << "freelocale: failed to release token.";
      return AnyValue::poison();
    }
    return AnyValue();
  };

  auto HandleIconvOpen = [&]() -> std::optional<AnyValue> {
    if (!checkNonNullPointer(Args[0], "iconv_open", "tocode", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "iconv_open", "fromcode", Exec, Ctx))
      return AnyValue::poison();

    auto ToCode = Exec.readCString(Args[0].asPointer());
    auto FromCode = Exec.readCString(Args[1].asPointer());
    if (!ToCode || !FromCode)
      return AnyValue::poison();
    if (ToCode->empty() || FromCode->empty()) {
      setErrno(ErrnoInvalid);
      return allOnesPointer(Ctx);
    }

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
    IconvHandle *Handle = getIconvHandle(Ctx, S, Args[0], "iconv", Exec);
    if (!Handle)
      return AnyValue::poison();
    iconv_t Host = Handle->Host;

    unsigned SizeBits = getSizeTBits();
    auto SizeAlign = Align(SizeInfo->Align);
    Type *SizeTy = Type::getIntNTy(Ctx.getContext(), SizeBits);
    Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
    auto PtrAlign = Ctx.getDataLayout().getPointerABIAlignment(0);

    auto AllOnes = [&]() { return AnyValue(APInt::getAllOnes(SizeBits)); };

    // A null inbuf pointer resets the conversion state. The other pointer
    // arguments are ignored for that call, so all-null reset is valid too.
    if (Args[1].isPointer() &&
        Args[1].asPointer().isNullPtr(0, Ctx.getDataLayout())) {
      errno = 0;
      size_t Result = ::iconv(Host, nullptr, nullptr, nullptr, nullptr);
      if (Result == static_cast<size_t>(-1)) {
        setErrno(errno != 0 ? errno : ErrnoInvalid);
        return AllOnes();
      }
      return AnyValue(APInt(SizeBits, Result));
    }

    // The pointer and count arguments are all required. The pointer slots are
    // written back with the converted range.
    if (!checkNonNullPointer(Args[1], "iconv", "input", Exec, Ctx) ||
        !checkNonNullPointer(Args[2], "iconv", "input size", Exec, Ctx) ||
        !checkNonNullPointer(Args[3], "iconv", "output", Exec, Ctx) ||
        !checkNonNullPointer(Args[4], "iconv", "output size", Exec, Ctx))
      return AnyValue::poison();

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
      if (*InLeft != 0) {
        Exec.reportImmediateUB() << "iconv: null input buffer.";
        return AnyValue::poison();
      }
      // A null *inbuf resets the conversion state.
      errno = 0;
      size_t Result = ::iconv(Host, nullptr, nullptr, nullptr, nullptr);
      if (Result == static_cast<size_t>(-1)) {
        setErrno(errno != 0 ? errno : ErrnoInvalid);
        return AllOnes();
      }
      return AnyValue(APInt(SizeBits, Result));
    }

    if ((*OutPtrSlot).asPointer().isNullPtr(0, Ctx.getDataLayout())) {
      if (*OutLeft != 0) {
        Exec.reportImmediateUB() << "iconv: null output buffer.";
        return AnyValue::poison();
      }
      // The host may dereference the output pointer even when no output space
      // is available, so report the defined EINVAL failure instead.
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
    const auto &Ptr = Args[0].asPointer();
    // A null descriptor has the defined EBADF failure.
    if (Ptr.isNullPtr(0, Ctx.getDataLayout())) {
      setErrno(ErrnoBadFd);
      return AnyValue(
          APInt(Exec.getIntSize(), static_cast<uint64_t>(-1), true));
    }

    uint64_t Key = Ptr.address().getZExtValue();
    IconvHandle *Handle = getIconvHandle(Ctx, S, Args[0], "iconv_close", Exec);
    if (!Handle)
      return AnyValue::poison();

    int Result = Handle->close();
    int HostError = errno;
    IntrusiveRefCntPtr<MemoryObject> Token = std::move(Handle->Token);
    S.Iconvs.erase(Key);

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
  if (Name == "newlocale") {
    static constexpr CType Params[] = {CType::Int, CType::Ptr, CType::Ptr};
    if (!ABI || !matchesSignature(*ABI, FT, CType::Ptr, Params))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;
    return HandleNewLocale();
  }
  if (Name == "duplocale") {
    static constexpr CType Params[] = {CType::Ptr};
    if (!ABI || !matchesSignature(*ABI, FT, CType::Ptr, Params))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;
    return HandleDupLocale();
  }
  if (Name == "uselocale") {
    static constexpr CType Params[] = {CType::Ptr};
    if (!ABI || !matchesSignature(*ABI, FT, CType::Ptr, Params))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;
    return HandleUseLocale();
  }
  if (Name == "freelocale") {
    static constexpr CType Params[] = {CType::Ptr};
    if (!ABI || !matchesSignature(*ABI, FT, CType::Void, Params))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;
    return HandleFreeLocale();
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
  if (Name == "gettext") {
    static constexpr CType Params[] = {CType::Ptr};
    if (!ABI || !matchesSignature(*ABI, FT, CType::Ptr, Params))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;
    return Args[0];
  }
  if (Name == "dgettext" || Name == "dcgettext") {
    static constexpr CType DgettextParams[] = {CType::Ptr, CType::Ptr};
    static constexpr CType DcgettextParams[] = {CType::Ptr, CType::Ptr,
                                                CType::Int};
    bool HasCategory = Name == "dcgettext";
    if (!ABI ||
        (HasCategory &&
         !matchesSignature(*ABI, FT, CType::Ptr, DcgettextParams)) ||
        (!HasCategory &&
         !matchesSignature(*ABI, FT, CType::Ptr, DgettextParams)))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;
    // The C locale has no message catalog, so the msgid is returned as-is.
    return Args[1];
  }
  if (Name == "ngettext" || Name == "dngettext" || Name == "dcngettext") {
    static constexpr CType NgettextParams[] = {CType::Ptr, CType::Ptr,
                                               CType::Long};
    static constexpr CType DngettextParams[] = {CType::Ptr, CType::Ptr,
                                                CType::Ptr, CType::Long};
    static constexpr CType DcngettextParams[] = {
        CType::Ptr, CType::Ptr, CType::Ptr, CType::Long, CType::Int};
    unsigned Msg1 = 0, Msg2 = 1, N = 2;
    if (Name == "dngettext") {
      Msg1 = 1;
      Msg2 = 2;
      N = 3;
      if (!ABI || !matchesSignature(*ABI, FT, CType::Ptr, DngettextParams))
        return std::nullopt;
    } else if (Name == "dcngettext") {
      Msg1 = 1;
      Msg2 = 2;
      N = 3;
      if (!ABI || !matchesSignature(*ABI, FT, CType::Ptr, DcngettextParams))
        return std::nullopt;
    } else if (!ABI ||
               !matchesSignature(*ABI, FT, CType::Ptr, NgettextParams)) {
      return std::nullopt;
    }
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;
    return Args[N].asInteger().getZExtValue() == 1 ? Args[Msg1] : Args[Msg2];
  }
  return std::nullopt;
}

} // namespace pllvm::ubi
