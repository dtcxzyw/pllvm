// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcInt.h"
#include "LibcUB.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/TargetParser/Triple.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

namespace {

/// The guest ABI for this file is restricted to targets whose wchar_t is a
/// 32-bit value (Linux and other POSIX systems). The C locale mapping used
/// here is byte-oriented, so each wide character occupies one unit.
constexpr uint64_t WideUnitSize = 4;

/// The C locale conversion state is always the initial state. Use the glibc
/// mbstate_t size when resetting a state object supplied by the guest.
constexpr uint64_t MbStateSize = 8;

/// C-locale wide character classes. The token value is what wctype returns
/// and what iswctype accepts; zero is reserved for an unknown property.
enum class WideClass : uint32_t {
  Alnum = 1,
  Alpha,
  Blank,
  Cntrl,
  Digit,
  Graph,
  Lower,
  Print,
  Punct,
  Space,
  Upper,
  Xdigit,
};

struct WideClassName {
  StringLiteral Name;
  WideClass Class;
};

static const WideClassName WideClassNames[] = {
    {"alnum", WideClass::Alnum}, {"alpha", WideClass::Alpha},
    {"blank", WideClass::Blank}, {"cntrl", WideClass::Cntrl},
    {"digit", WideClass::Digit}, {"graph", WideClass::Graph},
    {"lower", WideClass::Lower}, {"print", WideClass::Print},
    {"punct", WideClass::Punct}, {"space", WideClass::Space},
    {"upper", WideClass::Upper}, {"xdigit", WideClass::Xdigit},
};

/// C-locale wide character mapping tokens returned by wctrans.
constexpr uint32_t WctransLower = 1;
constexpr uint32_t WctransUpper = 2;

/// Number of int fields at the start of the target struct tm.
constexpr unsigned WideTmIntFieldCount = 9;

/// Target layout information shared by the wcsftime struct tm accessors.
struct WideTmLayout {
  CStructLayout Record;
  unsigned IntBits = 0;
  unsigned LongBits = 0;
};

/// A host struct tm plus the guest tm_zone string it points at.
struct WideGuestTm {
  std::tm Host{};
  std::string Zone;
  bool HasZone = false;
};

enum class WideOp {
  Mbtowc,
  Wctomb,
  Mbrtowc,
  Wcrtomb,
  Mbsrtowcs,
  Wcsrtombs,
  Mbstowcs,
  Wcstombs,
  Btowc,
  Wctob,
  Mbsinit,
  Wcslen,
  Wcscpy,
  Wcsncpy,
  Wcscat,
  Wcsncat,
  Wcscmp,
  Wcsncmp,
  Wcschr,
  Wcsrchr,
  Wcsstr,
  Wmemchr,
  Wmemcmp,
  Wmemcpy,
  Wmemmove,
  Wmemset,
  Wcstol,
  Wcstoul,
  Wcstoll,
  Wcstoull,
  Iswalpha,
  Iswdigit,
  Iswspace,
  Iswupper,
  Iswlower,
  Iswalnum,
  Iswxdigit,
  Iswpunct,
  Iswprint,
  Iswgraph,
  Iswcntrl,
  Iswblank,
  Iswctype,
  Wctype,
  Towlower,
  Towupper,
  Towctrans,
  Wctrans,
  Wcsftime,
  Wcwidth,
};

struct WideProto {
  StringLiteral Name;
  WideOp Op;
  CType Return;
  ArrayRef<CType> Params;
};

static const CType PtrParam[] = {CType::Ptr};
static const CType PtrPtrParams[] = {CType::Ptr, CType::Ptr};
static const CType PtrPtrSizeParams[] = {CType::Ptr, CType::Ptr, CType::SizeT};
static const CType PtrIntParams[] = {CType::Ptr, CType::Int};
static const CType PtrIntSizeParams[] = {CType::Ptr, CType::Int, CType::SizeT};
static const CType IntParam[] = {CType::Int};
static const CType IntIntParams[] = {CType::Int, CType::Int};
static const CType MbrtowcParams[] = {CType::Ptr, CType::Ptr, CType::SizeT,
                                      CType::Ptr};
static const CType WcrtombParams[] = {CType::Ptr, CType::Int, CType::Ptr};
static const CType MbstowcsParams[] = {CType::Ptr, CType::Ptr, CType::SizeT};
static const CType WcstolParams[] = {CType::Ptr, CType::Ptr, CType::Int};
static const CType WcsftimeParams[] = {CType::Ptr, CType::SizeT, CType::Ptr,
                                       CType::Ptr};

static const WideProto WideProtos[] = {
    {"mbtowc", WideOp::Mbtowc, CType::Int, PtrPtrSizeParams},
    {"wctomb", WideOp::Wctomb, CType::Int, PtrIntParams},
    {"mbrtowc", WideOp::Mbrtowc, CType::SizeT, MbrtowcParams},
    {"wcrtomb", WideOp::Wcrtomb, CType::SizeT, WcrtombParams},
    {"mbsrtowcs", WideOp::Mbsrtowcs, CType::SizeT, MbrtowcParams},
    {"wcsrtombs", WideOp::Wcsrtombs, CType::SizeT, MbrtowcParams},
    {"mbstowcs", WideOp::Mbstowcs, CType::SizeT, MbstowcsParams},
    {"wcstombs", WideOp::Wcstombs, CType::SizeT, MbstowcsParams},
    {"btowc", WideOp::Btowc, CType::Int, IntParam},
    {"wctob", WideOp::Wctob, CType::Int, IntParam},
    {"mbsinit", WideOp::Mbsinit, CType::Int, PtrParam},
    {"wcslen", WideOp::Wcslen, CType::SizeT, PtrParam},
    {"wcscpy", WideOp::Wcscpy, CType::Ptr, PtrPtrParams},
    {"wcsncpy", WideOp::Wcsncpy, CType::Ptr, PtrPtrSizeParams},
    {"wcscat", WideOp::Wcscat, CType::Ptr, PtrPtrParams},
    {"wcsncat", WideOp::Wcsncat, CType::Ptr, PtrPtrSizeParams},
    {"wcscmp", WideOp::Wcscmp, CType::Int, PtrPtrParams},
    {"wcsncmp", WideOp::Wcsncmp, CType::Int, PtrPtrSizeParams},
    {"wcschr", WideOp::Wcschr, CType::Ptr, PtrIntParams},
    {"wcsrchr", WideOp::Wcsrchr, CType::Ptr, PtrIntParams},
    {"wcsstr", WideOp::Wcsstr, CType::Ptr, PtrPtrParams},
    {"wmemchr", WideOp::Wmemchr, CType::Ptr, PtrIntSizeParams},
    {"wmemcmp", WideOp::Wmemcmp, CType::Int, PtrPtrSizeParams},
    {"wmemcpy", WideOp::Wmemcpy, CType::Ptr, PtrPtrSizeParams},
    {"wmemmove", WideOp::Wmemmove, CType::Ptr, PtrPtrSizeParams},
    {"wmemset", WideOp::Wmemset, CType::Ptr, PtrIntSizeParams},
    {"wcstol", WideOp::Wcstol, CType::Long, WcstolParams},
    {"wcstoul", WideOp::Wcstoul, CType::Long, WcstolParams},
    {"wcstoll", WideOp::Wcstoll, CType::LongLong, WcstolParams},
    {"wcstoull", WideOp::Wcstoull, CType::LongLong, WcstolParams},
    {"iswalpha", WideOp::Iswalpha, CType::Int, IntParam},
    {"iswdigit", WideOp::Iswdigit, CType::Int, IntParam},
    {"iswspace", WideOp::Iswspace, CType::Int, IntParam},
    {"iswupper", WideOp::Iswupper, CType::Int, IntParam},
    {"iswlower", WideOp::Iswlower, CType::Int, IntParam},
    {"iswalnum", WideOp::Iswalnum, CType::Int, IntParam},
    {"iswxdigit", WideOp::Iswxdigit, CType::Int, IntParam},
    {"iswpunct", WideOp::Iswpunct, CType::Int, IntParam},
    {"iswprint", WideOp::Iswprint, CType::Int, IntParam},
    {"iswgraph", WideOp::Iswgraph, CType::Int, IntParam},
    {"iswcntrl", WideOp::Iswcntrl, CType::Int, IntParam},
    {"iswblank", WideOp::Iswblank, CType::Int, IntParam},
    {"iswctype", WideOp::Iswctype, CType::Int, IntIntParams},
    {"wctype", WideOp::Wctype, CType::Int, PtrParam},
    {"towlower", WideOp::Towlower, CType::Int, IntParam},
    {"towupper", WideOp::Towupper, CType::Int, IntParam},
    {"towctrans", WideOp::Towctrans, CType::Int, IntIntParams},
    {"wctrans", WideOp::Wctrans, CType::Int, PtrParam},
    {"wcsftime", WideOp::Wcsftime, CType::SizeT, WcsftimeParams},
    {"wcwidth", WideOp::Wcwidth, CType::Int, IntParam},
};

} // namespace

static bool matchesProto(const TargetABI &ABI, const WideProto &Proto,
                         FunctionType *FT) {
  if (!ABI.matches(Proto.Return, FT->getReturnType()))
    return false;
  if (FT->isVarArg() || FT->getNumParams() != Proto.Params.size())
    return false;
  for (unsigned I = 0; I != Proto.Params.size(); ++I)
    if (!ABI.matches(Proto.Params[I], FT->getParamType(I)))
      return false;
  return true;
}

/// Enforce the libcall-wide no-poison rule, mirroring the built-in Library.
static std::optional<AnyValue> checkPoisonArgs(ArrayRef<AnyValue> Args,
                                               ExecutorBase &Exec) {
  for (auto [I, Arg] : enumerate(Args)) {
    if (!Arg.isPoison())
      continue;
    Exec.reportImmediateUB()
        << "Poison argument passed to a library call at argument index " << I
        << ".";
    return AnyValue::poison();
  }
  return std::nullopt;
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

/// Looks up a C-locale wide character class by property name.
static std::optional<WideClass> wideClassFromName(StringRef Name) {
  for (const WideClassName &Entry : WideClassNames)
    if (Entry.Name == Name)
      return Entry.Class;
  return std::nullopt;
}

/// Converts a wctype token back to a wide character class.
static std::optional<WideClass> wideClassFromToken(uint64_t Token) {
  if (Token < static_cast<uint64_t>(WideClass::Alnum) ||
      Token > static_cast<uint64_t>(WideClass::Xdigit))
    return std::nullopt;
  return static_cast<WideClass>(Token);
}

/// Tests a 32-bit guest wide character against a C-locale ASCII class.
static bool isWideClass(WideClass Class, uint32_t WC) {
  bool Digit = WC >= '0' && WC <= '9';
  bool Upper = WC >= 'A' && WC <= 'Z';
  bool Lower = WC >= 'a' && WC <= 'z';
  bool Alpha = Upper || Lower;
  bool Alnum = Alpha || Digit;
  bool Space = WC == ' ' || (WC >= '\t' && WC <= '\r');
  bool Print = WC >= 0x20 && WC <= 0x7E;
  bool Graph = WC >= 0x21 && WC <= 0x7E;
  bool Cntrl = WC <= 0x1F || WC == 0x7F;

  switch (Class) {
  case WideClass::Alnum:
    return Alnum;
  case WideClass::Alpha:
    return Alpha;
  case WideClass::Blank:
    return WC == ' ' || WC == '\t';
  case WideClass::Cntrl:
    return Cntrl;
  case WideClass::Digit:
    return Digit;
  case WideClass::Graph:
    return Graph;
  case WideClass::Lower:
    return Lower;
  case WideClass::Print:
    return Print;
  case WideClass::Punct:
    return Graph && !Alnum;
  case WideClass::Space:
    return Space;
  case WideClass::Upper:
    return Upper;
  case WideClass::Xdigit:
    return Digit || (WC >= 'A' && WC <= 'F') || (WC >= 'a' && WC <= 'f');
  }
  llvm_unreachable("unknown wide character class");
}

/// Maps an ASCII uppercase letter to lowercase in the C locale.
static uint32_t wideToLower(uint32_t WC) {
  return WC >= 'A' && WC <= 'Z' ? WC + ('a' - 'A') : WC;
}

/// Maps an ASCII lowercase letter to uppercase in the C locale.
static uint32_t wideToUpper(uint32_t WC) {
  return WC >= 'a' && WC <= 'z' ? WC - ('a' - 'A') : WC;
}

/// The value of WEOF on the supported 32-bit wchar_t targets.
constexpr uint32_t WideEof = 0xFFFFFFFFu;

/// Validates the wint_t argument of a wide classification or case-mapping
/// function. WEOF is always accepted; every other value must be a Unicode
/// scalar value representable by a 32-bit wchar_t.
static bool checkWideCharacter(const AnyValue &Value, StringRef Function,
                               ExecutorBase &Exec) {
  if (!Value.isInteger()) {
    Exec.reportImmediateUB() << Function << ": argument is not an integer.";
    return false;
  }
  uint32_t WC = static_cast<uint32_t>(Value.asInteger().getZExtValue());
  bool IsSurrogate = WC >= 0xD800u && WC <= 0xDFFFu;
  if (WC == WideEof || (WC <= 0x10FFFFu && !IsSurrogate))
    return true;

  Exec.reportImmediateUB()
      << Function << ": argument is outside the wide character domain.";
  return false;
}

/// Returns the target struct tm field types: nine ints, tm_gmtoff, tm_zone.
static ArrayRef<CType> wideTmFieldTypes() {
  static constexpr CType Fields[] = {
      CType::Int, CType::Int, CType::Int, CType::Int,  CType::Int, CType::Int,
      CType::Int, CType::Int, CType::Int, CType::Long, CType::Ptr};
  return Fields;
}

/// Resolves the target struct tm layout for wcsftime.
static std::optional<WideTmLayout> getWideTmLayout(const TargetABI &ABI) {
  std::optional<CStructLayout> Record = ABI.layout(wideTmFieldTypes());
  std::optional<CTypeInfo> IntInfo = ABI.getCType(CType::Int);
  std::optional<CTypeInfo> LongInfo = ABI.getCType(CType::Long);
  if (!Record || !IntInfo || !LongInfo)
    return std::nullopt;
  return WideTmLayout{std::move(*Record),
                      static_cast<unsigned>(IntInfo->Size * 8),
                      static_cast<unsigned>(LongInfo->Size * 8)};
}

/// Loads a guest struct tm for wcsftime, including the optional timezone.
static std::optional<WideGuestTm> loadWideGuestTm(Context &Ctx,
                                                  ExecutorBase &Exec,
                                                  const AnyValue &Ptr,
                                                  const WideTmLayout &Layout) {
  auto [Obj, Offset] = Exec.verifyMemAccess(Ptr.asPointer(), Layout.Record.Size,
                                            Align(Layout.Record.Align),
                                            /*IsStore=*/false);
  if (!Obj)
    return std::nullopt;

  Type *IntTy = Type::getIntNTy(Ctx.getContext(), Layout.IntBits);
  int Fields[WideTmIntFieldCount];
  for (unsigned I = 0; I != WideTmIntFieldCount; ++I) {
    bool Undef = false;
    AnyValue Value =
        Ctx.load(*Obj, Offset + Layout.Record.Fields[I].Offset, IntTy, &Undef);
    if (Undef) {
      Exec.reportImmediateUB() << "wcsftime: uninitialized struct tm field.";
      return std::nullopt;
    }
    if (!Value.isInteger())
      return std::nullopt;
    Fields[I] = static_cast<int>(Value.asInteger().getSExtValue());
  }

  WideGuestTm Result;
  Result.Host.tm_sec = Fields[0];
  Result.Host.tm_min = Fields[1];
  Result.Host.tm_hour = Fields[2];
  Result.Host.tm_mday = Fields[3];
  Result.Host.tm_mon = Fields[4];
  Result.Host.tm_year = Fields[5];
  Result.Host.tm_wday = Fields[6];
  Result.Host.tm_yday = Fields[7];
  Result.Host.tm_isdst = Fields[8];

  Type *LongTy = Type::getIntNTy(Ctx.getContext(), Layout.LongBits);
  bool GmtoffUndef = false;
  AnyValue Gmtoff =
      Ctx.load(*Obj, Offset + Layout.Record.Fields[WideTmIntFieldCount].Offset,
               LongTy, &GmtoffUndef);
  if (GmtoffUndef) {
    Exec.reportImmediateUB() << "wcsftime: uninitialized tm_gmtoff.";
    return std::nullopt;
  }
  if (!Gmtoff.isInteger())
    return std::nullopt;
#if !defined(_WIN32)
  Result.Host.tm_gmtoff = static_cast<long>(Gmtoff.asInteger().getSExtValue());
#endif

  Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
  bool ZoneUndef = false;
  AnyValue Zone = Ctx.load(
      *Obj, Offset + Layout.Record.Fields[WideTmIntFieldCount + 1].Offset,
      PtrTy, &ZoneUndef);
  if (ZoneUndef) {
    Exec.reportImmediateUB() << "wcsftime: uninitialized tm_zone.";
    return std::nullopt;
  }
  if (!Zone.isPointer())
    return std::nullopt;
  if (!Zone.asPointer().isNullPtr(0, Ctx.getDataLayout())) {
    auto ZoneString = Exec.readCString(Zone.asPointer());
    if (!ZoneString)
      return std::nullopt;
    Result.Zone = std::move(*ZoneString);
    Result.HasZone = true;
  }
  return Result;
}

std::optional<AnyValue> Libc::callWide(Function &Callee, CallBase &CB,
                                       ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  bool C23Alias = Callee.getName().starts_with("__isoc23_");
  const WideProto *Proto = nullptr;
  for (const WideProto &Candidate : WideProtos) {
    if (Candidate.Name != canonicalLibcName(Callee.getName()))
      continue;
    if (matchesProto(*ABI, Candidate, CB.getFunctionType())) {
      Proto = &Candidate;
      break;
    }
  }
  if (!Proto)
    return std::nullopt;

  std::optional<CTypeInfo> IntInfo = ABI->getCType(CType::Int);
  if (Ctx.getTargetTriple().isOSWindows() || !IntInfo || IntInfo->Size != 4) {
    Exec.reportError() << StringRef(Proto->Name)
                       << ": unsupported target wide-character ABI.";
    return AnyValue::poison();
  }

  if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
    return Poison;

  const unsigned IntBits = static_cast<unsigned>(IntInfo->Size * 8);
  const unsigned SizeTBits = getSizeTBits();
  if (SizeTBits == 0) {
    Exec.reportError() << StringRef(Proto->Name) << ": unsupported target ABI.";
    return AnyValue::poison();
  }

  const DataLayout &DL = Ctx.getDataLayout();
  const bool LittleEndian = DL.isLittleEndian();

  auto MakeSizeT = [&](uint64_t Value) {
    if (SizeTBits < 64)
      Value &= (uint64_t(1) << SizeTBits) - 1;
    return AnyValue(APInt(SizeTBits, Value));
  };
  auto MakeInt = [&](int64_t Value) {
    uint64_t Raw = static_cast<uint64_t>(Value);
    if (IntBits < 64)
      Raw &= (uint64_t(1) << IntBits) - 1;
    return AnyValue(APInt(IntBits, Raw));
  };
  auto Predicate = [&](WideClass Class) -> std::optional<AnyValue> {
    if (!checkWideCharacter(Args[0], StringRef(Proto->Name), Exec))
      return AnyValue::poison();
    uint32_t WC = static_cast<uint32_t>(Args[0].asInteger().getZExtValue());
    return MakeInt(isWideClass(Class, WC) ? 1 : 0);
  };

  auto LoadUnit = [&](const AnyValue &Base,
                      uint64_t Index) -> std::optional<uint32_t> {
    auto Bytes = loadBytes(addToPointer(Base.asPointer(), Index * WideUnitSize),
                           WideUnitSize, Exec);
    if (!Bytes)
      return std::nullopt;
    uint32_t Value;
    if (LittleEndian)
      Value = uint32_t((*Bytes)[0]) | (uint32_t((*Bytes)[1]) << 8) |
              (uint32_t((*Bytes)[2]) << 16) | (uint32_t((*Bytes)[3]) << 24);
    else
      Value = (uint32_t((*Bytes)[0]) << 24) | (uint32_t((*Bytes)[1]) << 16) |
              (uint32_t((*Bytes)[2]) << 8) | uint32_t((*Bytes)[3]);
    return Value;
  };

  auto StoreUnits = [&](const AnyValue &Base,
                        ArrayRef<uint32_t> Units) -> bool {
    if (Units.empty())
      return true;
    std::vector<uint8_t> Bytes;
    Bytes.reserve(Units.size() * WideUnitSize);
    for (uint32_t Unit : Units) {
      if (LittleEndian) {
        Bytes.push_back(static_cast<uint8_t>(Unit));
        Bytes.push_back(static_cast<uint8_t>(Unit >> 8));
        Bytes.push_back(static_cast<uint8_t>(Unit >> 16));
        Bytes.push_back(static_cast<uint8_t>(Unit >> 24));
      } else {
        Bytes.push_back(static_cast<uint8_t>(Unit >> 24));
        Bytes.push_back(static_cast<uint8_t>(Unit >> 16));
        Bytes.push_back(static_cast<uint8_t>(Unit >> 8));
        Bytes.push_back(static_cast<uint8_t>(Unit));
      }
    }
    return storeBytes(Base, Bytes, Exec);
  };

  auto ReadWideString = [&](const AnyValue &Base,
                            std::vector<uint32_t> &Units) -> bool {
    for (uint64_t I = 0;; ++I) {
      std::optional<uint32_t> Unit = LoadUnit(Base, I);
      if (!Unit)
        return false;
      Units.push_back(*Unit);
      if (*Unit == 0)
        return true;
    }
  };

  /// The C locale conversion state is stateless. Accept a null state pointer
  /// and reset a supplied state object to its initial, all-zero representation.
  auto ResetState = [&](const AnyValue &State) -> bool {
    if (State.asPointer().isNullPtr(0, DL))
      return true;
    const uint8_t Zeros[MbStateSize] = {};
    return storeBytes(State, ArrayRef<uint8_t>(Zeros, MbStateSize), Exec);
  };

  auto IsNull = [&](const AnyValue &Ptr) {
    return Ptr.asPointer().isNullPtr(0, DL);
  };

  auto WideToInteger = [&](bool Signed, CType Type) -> std::optional<AnyValue> {
    std::optional<CTypeInfo> Info = ABI->getCType(Type);
    if (!Info) {
      Exec.reportError() << StringRef(Proto->Name)
                         << ": unsupported target ABI.";
      return AnyValue::poison();
    }

    if (!checkNonNullPointer(Args[0], Proto->Name, "string", Exec, Ctx))
      return AnyValue::poison();

    int Base = static_cast<int>(Args[2].asInteger().getSExtValue());
    if (Base != 0 && (Base < 2 || Base > 36)) {
      Exec.reportImmediateUB() << Proto->Name << ": invalid base.";
      return AnyValue::poison();
    }

    if (!IsNull(Args[1])) {
      auto Access =
          Exec.verifyMemAccess(Args[1].asPointer(), DL.getPointerSize(0),
                               DL.getPointerABIAlignment(0), /*IsStore=*/true);
      if (!Access.first)
        return AnyValue::poison();
    }

    // Build the longest prefix of ASCII wide characters. Bytes in the C
    // locale are single-byte characters; anything above ASCII cannot be part
    // of an integer and therefore ends the source string for parsing.
    std::string Text;
    for (uint64_t I = 0;; ++I) {
      std::optional<uint32_t> Unit = LoadUnit(Args[0], I);
      if (!Unit)
        return AnyValue::poison();
      if (*Unit == 0 || *Unit > 0x7F)
        break;
      Text.push_back(static_cast<char>(*Unit));
    }

    ParsedInteger Parsed = parseInteger(Text, Base, Signed, C23Alias);
    uint64_t Raw = Parsed.Value;
    bool Overflow = Parsed.Overflow;

    uint64_t Offset =
        Parsed.End ? static_cast<uint64_t>(Parsed.End - Text.data()) : 0;
    if (!IsNull(Args[1])) {
      AnyValue Ptr = addToPointer(Args[0].asPointer(), Offset * WideUnitSize);
      if (!storePointerSlot(Args[1], Ptr, Ctx, Exec))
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
  };

  switch (Proto->Op) {
  case WideOp::Mbtowc: {
    if (IsNull(Args[1]))
      return MakeInt(0);

    auto Byte = loadByte(Args[1], Exec);
    if (!Byte)
      return AnyValue::poison();
    uint64_t Limit = Args[2].asInteger().getZExtValue();
    if (Limit == 0) {
      if (*Byte != 0)
        return MakeInt(-1);
      if (!IsNull(Args[0])) {
        uint32_t Unit = 0;
        if (!StoreUnits(Args[0], ArrayRef<uint32_t>(&Unit, 1)))
          return AnyValue::poison();
      }
      return MakeInt(0);
    }

    uint32_t Unit = *Byte;
    if (!IsNull(Args[0]) && !StoreUnits(Args[0], ArrayRef<uint32_t>(&Unit, 1)))
      return AnyValue::poison();
    return MakeInt(Unit == 0 ? 0 : 1);
  }

  case WideOp::Wctomb: {
    if (IsNull(Args[0]))
      return MakeInt(0);

    uint64_t Wide = Args[1].asInteger().getZExtValue();
    if (Wide > 0xFF) {
      setErrno(ErrnoIlseq);
      return MakeInt(-1);
    }
    uint8_t Byte = static_cast<uint8_t>(Wide);
    if (!storeBytes(Args[0], ArrayRef<uint8_t>(&Byte, 1), Exec))
      return AnyValue::poison();
    return MakeInt(1);
  }

  case WideOp::Mbrtowc: {
    if (!ResetState(Args[3]))
      return AnyValue::poison();
    if (IsNull(Args[1]))
      return MakeSizeT(0);

    uint64_t Limit = Args[2].asInteger().getZExtValue();
    if (Limit == 0)
      return MakeSizeT(static_cast<uint64_t>(-2));

    auto Byte = loadByte(Args[1], Exec);
    if (!Byte)
      return AnyValue::poison();

    uint32_t Unit = *Byte;
    if (!IsNull(Args[0]) && !StoreUnits(Args[0], ArrayRef<uint32_t>(&Unit, 1)))
      return AnyValue::poison();
    return MakeSizeT(Unit == 0 ? 0 : 1);
  }

  case WideOp::Wcrtomb: {
    if (!ResetState(Args[2]))
      return AnyValue::poison();
    if (IsNull(Args[0]))
      return MakeSizeT(1);

    uint64_t Wide = Args[1].asInteger().getZExtValue();
    if (Wide > 0xFF) {
      setErrno(ErrnoIlseq);
      return MakeSizeT(static_cast<uint64_t>(-1));
    }

    uint8_t Byte = static_cast<uint8_t>(Wide);
    if (!storeBytes(Args[0], ArrayRef<uint8_t>(&Byte, 1), Exec))
      return AnyValue::poison();
    return MakeSizeT(1);
  }

  case WideOp::Mbsrtowcs: {
    if (!checkNonNullPointer(Args[1], "mbsrtowcs", "source", Exec, Ctx))
      return AnyValue::poison();
    if (!ResetState(Args[3]))
      return AnyValue::poison();
    std::optional<AnyValue> Source = loadPointerSlot(Args[1], Ctx, Exec);
    if (!Source || IsNull(*Source))
      return AnyValue::poison();

    uint64_t Limit = Args[2].asInteger().getZExtValue();
    bool Write = !IsNull(Args[0]);
    const Pointer &Src = Source->asPointer();

    uint64_t Count = 0;
    if (!Write) {
      for (;;) {
        std::optional<uint8_t> Byte = loadByte(addToPointer(Src, Count), Exec);
        if (!Byte)
          return AnyValue::poison();
        if (*Byte == 0)
          return MakeSizeT(Count);
        ++Count;
      }
    }

    for (; Count < Limit; ++Count) {
      std::optional<uint8_t> Byte = loadByte(addToPointer(Src, Count), Exec);
      if (!Byte)
        return AnyValue::poison();
      uint32_t Wide = *Byte;
      if (!StoreUnits(addToPointer(Args[0].asPointer(), Count * WideUnitSize),
                      ArrayRef<uint32_t>(&Wide, 1)))
        return AnyValue::poison();
      if (Wide == 0) {
        if (!storePointerSlot(Args[1], nullPointer(), Ctx, Exec))
          return AnyValue::poison();
        return MakeSizeT(Count);
      }
    }

    if (!storePointerSlot(Args[1], addToPointer(Src, Count), Ctx, Exec))
      return AnyValue::poison();
    return MakeSizeT(Count);
  }

  case WideOp::Wcsrtombs: {
    if (!checkNonNullPointer(Args[1], "wcsrtombs", "source", Exec, Ctx))
      return AnyValue::poison();
    if (!ResetState(Args[3]))
      return AnyValue::poison();
    std::optional<AnyValue> Source = loadPointerSlot(Args[1], Ctx, Exec);
    if (!Source || IsNull(*Source))
      return AnyValue::poison();

    uint64_t Limit = Args[2].asInteger().getZExtValue();
    bool Write = !IsNull(Args[0]);
    const Pointer &Src = Source->asPointer();

    if (!Write) {
      uint64_t Count = 0;
      for (;;) {
        std::optional<uint32_t> Unit = LoadUnit(*Source, Count);
        if (!Unit)
          return AnyValue::poison();
        if (*Unit > 0xFF) {
          setErrno(ErrnoIlseq);
          return MakeSizeT(static_cast<uint64_t>(-1));
        }
        if (*Unit == 0)
          return MakeSizeT(Count);
        ++Count;
      }
    }

    for (uint64_t I = 0; I < Limit; ++I) {
      std::optional<uint32_t> Unit = LoadUnit(*Source, I);
      if (!Unit)
        return AnyValue::poison();
      if (*Unit > 0xFF) {
        setErrno(ErrnoIlseq);
        return MakeSizeT(static_cast<uint64_t>(-1));
      }
      uint8_t Byte = static_cast<uint8_t>(*Unit);
      if (!storeBytes(addToPointer(Args[0].asPointer(), I),
                      ArrayRef<uint8_t>(&Byte, 1), Exec))
        return AnyValue::poison();
      if (Byte == 0) {
        if (!storePointerSlot(Args[1], nullPointer(), Ctx, Exec))
          return AnyValue::poison();
        return MakeSizeT(I);
      }
    }

    if (!storePointerSlot(Args[1], addToPointer(Src, Limit * WideUnitSize), Ctx,
                          Exec))
      return AnyValue::poison();
    return MakeSizeT(Limit);
  }

  case WideOp::Mbstowcs: {
    if (!checkNonNullPointer(Args[1], "mbstowcs", "source", Exec, Ctx))
      return AnyValue::poison();
    uint64_t Limit = Args[2].asInteger().getZExtValue();
    if (IsNull(Args[0])) {
      uint64_t Count = 0;
      for (;;) {
        std::optional<uint8_t> Byte =
            loadByte(addToPointer(Args[1].asPointer(), Count), Exec);
        if (!Byte)
          return AnyValue::poison();
        if (*Byte == 0)
          return MakeSizeT(Count);
        ++Count;
      }
    }

    for (uint64_t I = 0; I < Limit; ++I) {
      std::optional<uint8_t> Byte =
          loadByte(addToPointer(Args[1].asPointer(), I), Exec);
      if (!Byte)
        return AnyValue::poison();
      uint32_t Unit = *Byte;
      if (!StoreUnits(addToPointer(Args[0].asPointer(), I * WideUnitSize),
                      ArrayRef<uint32_t>(&Unit, 1)))
        return AnyValue::poison();
      if (Unit == 0)
        return MakeSizeT(I);
    }
    return MakeSizeT(Limit);
  }

  case WideOp::Wcstombs: {
    if (!checkNonNullPointer(Args[1], "wcstombs", "source", Exec, Ctx))
      return AnyValue::poison();
    uint64_t Limit = Args[2].asInteger().getZExtValue();
    if (IsNull(Args[0])) {
      uint64_t Count = 0;
      for (;;) {
        std::optional<uint32_t> Unit = LoadUnit(Args[1], Count);
        if (!Unit)
          return AnyValue::poison();
        if (*Unit > 0xFF) {
          setErrno(ErrnoIlseq);
          return MakeSizeT(static_cast<uint64_t>(-1));
        }
        if (*Unit == 0)
          return MakeSizeT(Count);
        ++Count;
      }
    }

    for (uint64_t I = 0; I < Limit; ++I) {
      std::optional<uint32_t> Unit = LoadUnit(Args[1], I);
      if (!Unit)
        return AnyValue::poison();
      if (*Unit > 0xFF) {
        setErrno(ErrnoIlseq);
        return MakeSizeT(static_cast<uint64_t>(-1));
      }
      uint8_t Byte = static_cast<uint8_t>(*Unit);
      if (!storeBytes(addToPointer(Args[0].asPointer(), I),
                      ArrayRef<uint8_t>(&Byte, 1), Exec))
        return AnyValue::poison();
      if (Byte == 0)
        return MakeSizeT(I);
    }
    return MakeSizeT(Limit);
  }

  case WideOp::Btowc: {
    int64_t C = Args[0].asInteger().getSExtValue();
    if (C < 0 || C > 0xFF)
      return MakeInt(-1);
    return MakeInt(C);
  }

  case WideOp::Wctob: {
    uint64_t C = Args[0].asInteger().getZExtValue();
    if (C > 0xFF)
      return MakeInt(-1);
    return MakeInt(static_cast<int64_t>(C));
  }

  case WideOp::Mbsinit: {
    if (IsNull(Args[0]))
      return MakeInt(1);
    auto Bytes = loadBytes(Args[0], MbStateSize, Exec);
    if (!Bytes)
      return AnyValue::poison();
    bool Initial = all_of(*Bytes, [](uint8_t Byte) { return Byte == 0; });
    return MakeInt(Initial ? 1 : 0);
  }

  case WideOp::Wcslen: {
    if (!checkNonNullPointer(Args[0], "wcslen", "string", Exec, Ctx))
      return AnyValue::poison();
    uint64_t Length = 0;
    for (;; ++Length) {
      std::optional<uint32_t> Unit = LoadUnit(Args[0], Length);
      if (!Unit)
        return AnyValue::poison();
      if (*Unit == 0)
        break;
    }
    return MakeSizeT(Length);
  }

  case WideOp::Wcscpy: {
    if (!checkNonNullPointer(Args[0], "wcscpy", "destination", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "wcscpy", "source", Exec, Ctx))
      return AnyValue::poison();
    std::vector<uint32_t> Source;
    if (!ReadWideString(Args[1], Source))
      return AnyValue::poison();
    uint64_t Size = Source.size() * WideUnitSize;
    if (!checkNoOverlap(Args[1].asPointer(), Size, Args[0].asPointer(), Size,
                        "wcscpy", "source", "destination", Exec))
      return AnyValue::poison();
    if (!StoreUnits(Args[0], Source))
      return AnyValue::poison();
    return Args[0];
  }

  case WideOp::Wcsncpy: {
    if (!checkNonNullPointer(Args[0], "wcsncpy", "destination", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "wcsncpy", "source", Exec, Ctx))
      return AnyValue::poison();
    uint64_t Limit = Args[2].asInteger().getZExtValue();
    std::vector<uint32_t> Result;
    Result.reserve(Limit);
    for (uint64_t I = 0; I < Limit; ++I) {
      std::optional<uint32_t> Unit = LoadUnit(Args[1], I);
      if (!Unit)
        return AnyValue::poison();
      Result.push_back(*Unit);
      if (*Unit == 0)
        break;
    }
    uint64_t SourceUnits = Result.size();
    Result.resize(Limit, 0);
    if (!checkNoOverlap(Args[1].asPointer(), SourceUnits * WideUnitSize,
                        Args[0].asPointer(), Limit * WideUnitSize, "wcsncpy",
                        "source", "destination", Exec))
      return AnyValue::poison();
    if (!StoreUnits(Args[0], Result))
      return AnyValue::poison();
    return Args[0];
  }

  case WideOp::Wcscat: {
    if (!checkNonNullPointer(Args[0], "wcscat", "destination", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "wcscat", "source", Exec, Ctx))
      return AnyValue::poison();
    std::vector<uint32_t> Result;
    if (!ReadWideString(Args[0], Result))
      return AnyValue::poison();
    Result.pop_back();

    std::vector<uint32_t> Source;
    if (!ReadWideString(Args[1], Source))
      return AnyValue::poison();
    uint64_t DestinationUnits = Result.size() + Source.size();
    if (!checkNoOverlap(Args[1].asPointer(), Source.size() * WideUnitSize,
                        Args[0].asPointer(), DestinationUnits * WideUnitSize,
                        "wcscat", "source", "destination", Exec))
      return AnyValue::poison();
    Result.insert(Result.end(), Source.begin(), Source.end());
    if (!StoreUnits(Args[0], Result))
      return AnyValue::poison();
    return Args[0];
  }

  case WideOp::Wcsncat: {
    if (!checkNonNullPointer(Args[0], "wcsncat", "destination", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "wcsncat", "source", Exec, Ctx))
      return AnyValue::poison();
    uint64_t Limit = Args[2].asInteger().getZExtValue();
    std::vector<uint32_t> Result;
    if (!ReadWideString(Args[0], Result))
      return AnyValue::poison();
    Result.pop_back();

    uint64_t SourceUnits = 0;
    for (uint64_t I = 0; I < Limit; ++I) {
      std::optional<uint32_t> Unit = LoadUnit(Args[1], I);
      if (!Unit)
        return AnyValue::poison();
      Result.push_back(*Unit);
      ++SourceUnits;
      if (*Unit == 0)
        break;
    }
    if (Result.empty() || Result.back() != 0)
      Result.push_back(0);
    if (!checkNoOverlap(Args[1].asPointer(), SourceUnits * WideUnitSize,
                        Args[0].asPointer(), Result.size() * WideUnitSize,
                        "wcsncat", "source", "destination", Exec))
      return AnyValue::poison();
    if (!StoreUnits(Args[0], Result))
      return AnyValue::poison();
    return Args[0];
  }

  case WideOp::Wcscmp: {
    if (!checkNonNullPointer(Args[0], "wcscmp", "first string", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "wcscmp", "second string", Exec, Ctx))
      return AnyValue::poison();
    for (uint64_t I = 0;; ++I) {
      std::optional<uint32_t> A = LoadUnit(Args[0], I);
      std::optional<uint32_t> B = LoadUnit(Args[1], I);
      if (!A || !B)
        return AnyValue::poison();
      if (*A == *B) {
        if (*A == 0)
          return MakeInt(0);
        continue;
      }
      int32_t SA = static_cast<int32_t>(*A);
      int32_t SB = static_cast<int32_t>(*B);
      return MakeInt(SA < SB ? -1 : 1);
    }
  }

  case WideOp::Wcsncmp: {
    if (!checkNonNullPointer(Args[0], "wcsncmp", "first string", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "wcsncmp", "second string", Exec, Ctx))
      return AnyValue::poison();
    uint64_t Limit = Args[2].asInteger().getZExtValue();
    for (uint64_t I = 0; I < Limit; ++I) {
      std::optional<uint32_t> A = LoadUnit(Args[0], I);
      std::optional<uint32_t> B = LoadUnit(Args[1], I);
      if (!A || !B)
        return AnyValue::poison();
      if (*A == *B) {
        if (*A == 0)
          break;
        continue;
      }
      int32_t SA = static_cast<int32_t>(*A);
      int32_t SB = static_cast<int32_t>(*B);
      return MakeInt(SA < SB ? -1 : 1);
    }
    return MakeInt(0);
  }

  case WideOp::Wcschr: {
    if (!checkNonNullPointer(Args[0], "wcschr", "string", Exec, Ctx))
      return AnyValue::poison();
    uint32_t Target = static_cast<uint32_t>(Args[1].asInteger().getZExtValue());
    for (uint64_t I = 0;; ++I) {
      std::optional<uint32_t> Unit = LoadUnit(Args[0], I);
      if (!Unit)
        return AnyValue::poison();
      if (*Unit == Target)
        return addToPointer(Args[0].asPointer(), I * WideUnitSize);
      if (*Unit == 0)
        break;
    }
    return nullPointer();
  }

  case WideOp::Wcsrchr: {
    if (!checkNonNullPointer(Args[0], "wcsrchr", "string", Exec, Ctx))
      return AnyValue::poison();
    uint32_t Target = static_cast<uint32_t>(Args[1].asInteger().getZExtValue());
    std::optional<uint64_t> Found;
    for (uint64_t I = 0;; ++I) {
      std::optional<uint32_t> Unit = LoadUnit(Args[0], I);
      if (!Unit)
        return AnyValue::poison();
      if (*Unit == Target)
        Found = I;
      if (*Unit == 0)
        break;
    }
    if (Found)
      return addToPointer(Args[0].asPointer(), *Found * WideUnitSize);
    return nullPointer();
  }

  case WideOp::Wcsstr: {
    if (!checkNonNullPointer(Args[0], "wcsstr", "haystack", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "wcsstr", "needle", Exec, Ctx))
      return AnyValue::poison();
    std::vector<uint32_t> Haystack;
    std::vector<uint32_t> Needle;
    if (!ReadWideString(Args[0], Haystack) || !ReadWideString(Args[1], Needle))
      return AnyValue::poison();
    Haystack.pop_back();
    Needle.pop_back();
    if (Needle.empty())
      return Args[0];

    auto It = search(Haystack, Needle);
    if (It == Haystack.end())
      return nullPointer();
    return addToPointer(Args[0].asPointer(),
                        static_cast<uint64_t>(It - Haystack.begin()) *
                            WideUnitSize);
  }

  case WideOp::Wmemchr: {
    if (!checkNonNullPointer(Args[0], "wmemchr", "array", Exec, Ctx))
      return AnyValue::poison();
    uint64_t Limit = Args[2].asInteger().getZExtValue();
    uint32_t Target = static_cast<uint32_t>(Args[1].asInteger().getZExtValue());
    for (uint64_t I = 0; I < Limit; ++I) {
      std::optional<uint32_t> Unit = LoadUnit(Args[0], I);
      if (!Unit)
        return AnyValue::poison();
      if (*Unit == Target)
        return addToPointer(Args[0].asPointer(), I * WideUnitSize);
    }
    return nullPointer();
  }

  case WideOp::Wmemcmp: {
    if (!checkNonNullPointer(Args[0], "wmemcmp", "first array", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "wmemcmp", "second array", Exec, Ctx))
      return AnyValue::poison();
    uint64_t Limit = Args[2].asInteger().getZExtValue();
    for (uint64_t I = 0; I < Limit; ++I) {
      std::optional<uint32_t> A = LoadUnit(Args[0], I);
      std::optional<uint32_t> B = LoadUnit(Args[1], I);
      if (!A || !B)
        return AnyValue::poison();
      if (*A == *B)
        continue;
      int32_t SA = static_cast<int32_t>(*A);
      int32_t SB = static_cast<int32_t>(*B);
      return MakeInt(SA < SB ? -1 : 1);
    }
    return MakeInt(0);
  }

  case WideOp::Wmemcpy:
  case WideOp::Wmemmove: {
    if (!checkNonNullPointer(Args[0], Proto->Name, "destination", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], Proto->Name, "source", Exec, Ctx))
      return AnyValue::poison();
    uint64_t Limit = Args[2].asInteger().getZExtValue();
    uint64_t Size = Limit * WideUnitSize;
    if (Proto->Op == WideOp::Wmemcpy &&
        !checkNoOverlap(Args[1].asPointer(), Size, Args[0].asPointer(), Size,
                        Proto->Name, "source", "destination", Exec))
      return AnyValue::poison();
    std::vector<uint32_t> Units;
    Units.reserve(Limit);
    for (uint64_t I = 0; I < Limit; ++I) {
      std::optional<uint32_t> Unit = LoadUnit(Args[1], I);
      if (!Unit)
        return AnyValue::poison();
      Units.push_back(*Unit);
    }
    if (!StoreUnits(Args[0], Units))
      return AnyValue::poison();
    return Args[0];
  }

  case WideOp::Wmemset: {
    if (!checkNonNullPointer(Args[0], "wmemset", "destination", Exec, Ctx))
      return AnyValue::poison();
    uint64_t Limit = Args[2].asInteger().getZExtValue();
    uint32_t Value = static_cast<uint32_t>(Args[1].asInteger().getZExtValue());
    if (!StoreUnits(Args[0], std::vector<uint32_t>(Limit, Value)))
      return AnyValue::poison();
    return Args[0];
  }

  case WideOp::Wcstol:
    return WideToInteger(/*Signed=*/true, CType::Long);
  case WideOp::Wcstoul:
    return WideToInteger(/*Signed=*/false, CType::Long);
  case WideOp::Wcstoll:
    return WideToInteger(/*Signed=*/true, CType::LongLong);
  case WideOp::Wcstoull:
    return WideToInteger(/*Signed=*/false, CType::LongLong);

  case WideOp::Iswalpha:
    return Predicate(WideClass::Alpha);
  case WideOp::Iswdigit:
    return Predicate(WideClass::Digit);
  case WideOp::Iswspace:
    return Predicate(WideClass::Space);
  case WideOp::Iswupper:
    return Predicate(WideClass::Upper);
  case WideOp::Iswlower:
    return Predicate(WideClass::Lower);
  case WideOp::Iswalnum:
    return Predicate(WideClass::Alnum);
  case WideOp::Iswxdigit:
    return Predicate(WideClass::Xdigit);
  case WideOp::Iswpunct:
    return Predicate(WideClass::Punct);
  case WideOp::Iswprint:
    return Predicate(WideClass::Print);
  case WideOp::Iswgraph:
    return Predicate(WideClass::Graph);
  case WideOp::Iswcntrl:
    return Predicate(WideClass::Cntrl);
  case WideOp::Iswblank:
    return Predicate(WideClass::Blank);

  case WideOp::Iswctype: {
    if (!checkWideCharacter(Args[0], "iswctype", Exec))
      return AnyValue::poison();
    uint32_t WC = static_cast<uint32_t>(Args[0].asInteger().getZExtValue());
    uint64_t Token = Args[1].asInteger().getZExtValue();
    std::optional<WideClass> Class = wideClassFromToken(Token);
    return MakeInt(Class && isWideClass(*Class, WC) ? 1 : 0);
  }

  case WideOp::Wctype: {
    if (!checkNonNullPointer(Args[0], "wctype", "name", Exec, Ctx))
      return AnyValue::poison();
    auto Name = Exec.readCString(Args[0].asPointer());
    if (!Name)
      return AnyValue::poison();
    std::optional<WideClass> Class = wideClassFromName(*Name);
    return MakeInt(Class ? static_cast<int64_t>(*Class) : 0);
  }

  case WideOp::Towlower: {
    if (!checkWideCharacter(Args[0], "towlower", Exec))
      return AnyValue::poison();
    uint32_t WC = static_cast<uint32_t>(Args[0].asInteger().getZExtValue());
    return MakeInt(static_cast<int64_t>(wideToLower(WC)));
  }

  case WideOp::Towupper: {
    if (!checkWideCharacter(Args[0], "towupper", Exec))
      return AnyValue::poison();
    uint32_t WC = static_cast<uint32_t>(Args[0].asInteger().getZExtValue());
    return MakeInt(static_cast<int64_t>(wideToUpper(WC)));
  }

  case WideOp::Wcwidth: {
    if (!checkWideCharacter(Args[0], "wcwidth", Exec))
      return AnyValue::poison();
    uint32_t WC = static_cast<uint32_t>(Args[0].asInteger().getZExtValue());
    // The C locale gives NUL width zero, printable ASCII width one, and every
    // other wide character (including WEOF) width -1.
    int Width = WC == 0 ? 0 : (WC >= 0x20 && WC <= 0x7E ? 1 : -1);
    return MakeInt(Width);
  }

  case WideOp::Towctrans: {
    if (!checkWideCharacter(Args[0], "towctrans", Exec))
      return AnyValue::poison();
    uint32_t WC = static_cast<uint32_t>(Args[0].asInteger().getZExtValue());
    uint64_t Token = Args[1].asInteger().getZExtValue();
    if (Token == WctransLower)
      return MakeInt(static_cast<int64_t>(wideToLower(WC)));
    if (Token == WctransUpper)
      return MakeInt(static_cast<int64_t>(wideToUpper(WC)));
    Exec.reportImmediateUB() << "towctrans: invalid mapping token.";
    return AnyValue::poison();
  }

  case WideOp::Wctrans: {
    if (!checkNonNullPointer(Args[0], "wctrans", "name", Exec, Ctx))
      return AnyValue::poison();
    auto Name = Exec.readCString(Args[0].asPointer());
    if (!Name)
      return AnyValue::poison();
    if (*Name == "tolower")
      return MakeInt(WctransLower);
    if (*Name == "toupper")
      return MakeInt(WctransUpper);
    return MakeInt(0);
  }

  case WideOp::Wcsftime: {
    std::optional<WideTmLayout> Layout = getWideTmLayout(*ABI);
    if (!Layout) {
      Exec.reportError() << "wcsftime: unsupported target ABI.";
      return AnyValue::poison();
    }

    uint64_t Max = Args[1].asInteger().getZExtValue();
    if (Max != 0 &&
        !checkNonNullPointer(Args[0], "wcsftime", "buffer", Exec, Ctx))
      return AnyValue::poison();
    if (!checkNonNullPointer(Args[2], "wcsftime", "format", Exec, Ctx) ||
        !checkNonNullPointer(Args[3], "wcsftime", "time", Exec, Ctx))
      return AnyValue::poison();

    std::vector<uint32_t> WideFormat;
    if (!ReadWideString(Args[2], WideFormat))
      return AnyValue::poison();
    std::string Format;
    Format.reserve(WideFormat.size());
    for (uint32_t Unit : WideFormat) {
      if (Unit > 0xFF) {
        // The host formatter cannot represent this literal in the C locale.
        return MakeSizeT(0);
      }
      Format.push_back(static_cast<char>(Unit));
    }
    if (!checkStrftimeFormat(Format, "wcsftime", Exec))
      return AnyValue::poison();

    std::optional<WideGuestTm> Tm =
        loadWideGuestTm(Ctx, Exec, Args[3], *Layout);
    if (!Tm)
      return AnyValue::poison();

    if (Max == 0)
      return MakeSizeT(0);

    // strftime returns zero both for an empty result and for a buffer that is
    // too small. An empty format still has to store the terminating null.
    if (Format.size() == 1) {
      const uint32_t Terminator = 0;
      if (!StoreUnits(Args[0], ArrayRef<uint32_t>(&Terminator, 1)))
        return AnyValue::poison();
      return MakeSizeT(0);
    }

#if !defined(_WIN32)
    if (Tm->HasZone)
      Tm->Host.tm_zone = Tm->Zone.c_str();
#endif

    constexpr uint64_t InitialBufferSize = 256;
    std::vector<char> Buffer(
        static_cast<size_t>(std::min(Max, InitialBufferSize)));
    size_t Written = 0;
    for (;;) {
      Written = std::strftime(Buffer.data(), Buffer.size(), Format.c_str(),
                              &Tm->Host);
      if (Written != 0)
        break;
      if (Buffer.size() >= Max)
        return MakeSizeT(0);
      Buffer.resize(static_cast<size_t>(
          std::min<uint64_t>(Max, static_cast<uint64_t>(Buffer.size()) * 2)));
    }

    std::vector<uint32_t> WideResult;
    WideResult.reserve(Written + 1);
    for (size_t I = 0; I != Written + 1; ++I)
      WideResult.push_back(static_cast<uint8_t>(Buffer[I]));
    if (!StoreUnits(Args[0], WideResult))
      return AnyValue::poison();
    return MakeSizeT(Written);
  }
  }
  llvm_unreachable("unhandled wide libc function");
}

} // namespace pllvm::ubi
