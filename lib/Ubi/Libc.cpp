// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcProtos.inc"
#include "LibcUB.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Twine.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/MathExtras.h"

#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <string>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

static const LibcEntry *lookupLibcEntry(StringRef Name) {
  for (const LibcEntry &Entry : LibcEntries)
    if (Entry.Name == Name)
      return &Entry;
  return nullptr;
}

static bool matches(const TargetABI &ABI, const LibcEntry &Entry,
                    FunctionType *FT) {
  if (!ABI.matches(Entry.Return, FT->getReturnType()))
    return false;
  if (FT->isVarArg() != Entry.VarArg)
    return false;
  if (FT->getNumParams() != Entry.Params.size())
    return false;
  for (unsigned I = 0; I != Entry.Params.size(); ++I)
    if (!ABI.matches(Entry.Params[I], FT->getParamType(I)))
      return false;
  return true;
}

/// Enforce the libcall-wide no-poison rule. Explicit noundef attributes are
/// already applied by the interpreter before the external-call hook; this
/// check mirrors the built-in Library so individual shims never inspect
/// isPoison() and so hand-written IR without noundef cannot reach asInteger().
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

/// Returns the fields of the target's struct timespec, including the explicit
/// padding used when time_t is wider than long.
///
/// glibc and musl both keep struct timespec compact when time_t and long have
/// the same size. On ILP32 with a 64-bit time_t, they add 32 bits of padding
/// so that tv_nsec is at offset 8 on little-endian and offset 12 on
/// big-endian. The padding field is only there to make the record size and
/// offsets match the guest ABI; the shim never writes it.
static std::optional<SmallVector<CType, 3>> timespecFields(const TargetABI &ABI,
                                                           CType TimeT) {
  std::optional<CTypeInfo> TimeInfo = ABI.getCType(TimeT);
  std::optional<CTypeInfo> LongInfo = ABI.getCType(CType::Long);
  if (!TimeInfo || !LongInfo)
    return std::nullopt;
  if (TimeInfo->Size == LongInfo->Size)
    return SmallVector<CType, 3>{TimeT, CType::Long};
  if (TimeInfo->Size != 8 || LongInfo->Size != 4)
    return std::nullopt;
  std::optional<CTypeInfo> PadInfo = ABI.getCType(CType::Int);
  if (!PadInfo || PadInfo->Size != 4)
    return std::nullopt;
  if (ABI.isLittleEndian())
    return SmallVector<CType, 3>{TimeT, CType::Long, CType::Int};
  return SmallVector<CType, 3>{TimeT, CType::Int, CType::Long};
}

Libc::Libc(HostEnvironment &Env, Context &Ctx, StringRef ProgramName)
    : Env(Env), Ctx(Ctx), ProgramName(ProgramName.str()),
      ABI(TargetABI::create(Ctx.getModule())) {
  Fds[0] = 0;
  Fds[1] = 1;
  Fds[2] = 2;
}

unsigned Libc::getSizeTBits() const {
  if (!ABI)
    return 0;
  std::optional<CTypeInfo> Info = ABI->getCType(CType::SizeT);
  return Info ? static_cast<unsigned>(Info->Size * 8) : 0;
}

unsigned Libc::getSSizeTBits() const {
  if (!ABI)
    return 0;
  std::optional<CTypeInfo> Info = ABI->getCType(CType::SSizeT);
  return Info ? static_cast<unsigned>(Info->Size * 8) : 0;
}

unsigned Libc::getOffTBits() const {
  if (!ABI)
    return 0;
  std::optional<CTypeInfo> Info = ABI->getCType(CType::OffT);
  return Info ? static_cast<unsigned>(Info->Size * 8) : 0;
}

uint64_t Libc::getMaxAlign() const {
  return Ctx.getDataLayout().getPointerABIAlignment(0).value() >= 8 ? 16 : 8;
}

int Libc::getErrno() const {
  if (!ErrnoObj || !ABI)
    return 0;
  std::optional<CTypeInfo> Info = ABI->getCType(CType::Int);
  if (!Info)
    return 0;
  unsigned Bits = static_cast<unsigned>(Info->Size * 8);
  AnyValue Value =
      Ctx.load(*ErrnoObj, 0, Type::getIntNTy(Ctx.getContext(), Bits));
  return Value.isInteger() ? static_cast<int>(Value.asInteger().getSExtValue())
                           : 0;
}

void Libc::setErrno(int Value) {
  if (!ErrnoObj || !ABI)
    return;
  std::optional<CTypeInfo> Info = ABI->getCType(CType::Int);
  if (!Info)
    return;
  unsigned Bits = static_cast<unsigned>(Info->Size * 8);
  Ctx.store(*ErrnoObj, 0,
            AnyValue(APInt(Bits, static_cast<uint64_t>(Value), true)),
            Type::getIntNTy(Ctx.getContext(), Bits));
}

std::optional<uint8_t> Libc::loadByte(const AnyValue &Ptr, ExecutorBase &Exec) {
  AnyValue Value =
      Exec.load(Ptr, Align(1), Type::getInt8Ty(Ctx.getContext()), true);
  if (!Value.isInteger())
    return std::nullopt;
  return static_cast<uint8_t>(Value.asInteger().getZExtValue());
}

std::optional<std::vector<uint8_t>> Libc::loadBytes(const AnyValue &Ptr,
                                                    uint64_t Size,
                                                    ExecutorBase &Exec,
                                                    bool AllowUndefined) {
  if (Size == 0)
    return std::vector<uint8_t>();
  auto [Obj, Offset] =
      Exec.verifyMemAccess(Ptr.asPointer(), Size, Align(1), false);
  if (!Obj)
    return std::nullopt;

  std::vector<uint8_t> Result;
  Result.reserve(Size);
  for (const auto &B : Obj->getBytes().slice(Offset, Size)) {
    if (B.ConcreteMask != 0xFF) {
      if (!AllowUndefined)
        Exec.reportImmediateUB() << "read of uninitialized byte.";
      return std::nullopt;
    }
    Result.push_back(B.Value);
  }
  return Result;
}

bool Libc::storeBytes(const AnyValue &Ptr, ArrayRef<uint8_t> Bytes,
                      ExecutorBase &Exec) {
  if (Bytes.empty())
    return true;
  auto [Obj, Offset] =
      Exec.verifyMemAccess(Ptr.asPointer(), Bytes.size(), Align(1), true);
  if (!Obj)
    return false;
  Ctx.storeRawBytes(*Obj, Offset, Bytes.data(), Bytes.size());
  return true;
}

std::optional<std::vector<uint8_t>> Libc::readStringUpTo(const AnyValue &Ptr,
                                                         uint64_t Max,
                                                         bool &Terminated,
                                                         ExecutorBase &Exec) {
  std::vector<uint8_t> Result;
  for (uint64_t I = 0; I < Max; ++I) {
    auto Byte = loadByte(addToPointer(Ptr.asPointer(), I), Exec);
    if (!Byte)
      return std::nullopt;
    if (*Byte == 0) {
      Terminated = true;
      return Result;
    }
    Result.push_back(*Byte);
  }
  Terminated = false;
  return Result;
}

AnyValue Libc::addToPointer(const Pointer &Ptr, uint64_t Offset) const {
  APInt Address = Ptr.address() + APInt(Ptr.address().getBitWidth(), Offset);
  return AnyValue(Ptr.getWithNewAddr(Address));
}

AnyValue Libc::nullPointer() const {
  return AnyValue::getNullValue(Ctx, PointerType::get(Ctx.getContext(), 0));
}

Expected<IntrusiveRefCntPtr<MemoryObject>>
Libc::allocateString(StringRef Name, StringRef Value) {
  auto Obj = Ctx.allocate(Value.size() + 1, getMaxAlign(), Name, 0,
                          MemInitKind::Uninitialized, MemAllocKind::Malloc);
  if (!Obj)
    return createStringError(inconvertibleErrorCode(),
                             "failed to allocate guest string");
  Ctx.storeRawBytes(*Obj, 0, Value.data(), Value.size());
  Ctx.storeRawBytes(*Obj, Value.size(), "", 1);
  return Obj;
}

Expected<IntrusiveRefCntPtr<MemoryObject>>
Libc::allocateStream(StringRef Name, std::FILE *File, int GuestFd) {
  auto Obj = Ctx.allocate(1, 1, Name, 0, MemInitKind::Zeroed,
                          MemAllocKind::Global, /*IsIRGlobalValue=*/true);
  if (!Obj)
    return createStringError(inconvertibleErrorCode(),
                             "failed to allocate guest stdio handle");
  Files[Obj->getAddress()] = File;
  FileFds[Obj->getAddress()] = GuestFd;
  return Obj;
}

Expected<IntrusiveRefCntPtr<MemoryObject>>
Libc::allocateFile(StringRef Name, std::FILE *File, int GuestFd) {
  auto Obj =
      Ctx.allocate(1, 1, Name, 0, MemInitKind::Zeroed, MemAllocKind::Malloc);
  if (!Obj)
    return createStringError(inconvertibleErrorCode(),
                             "failed to allocate guest FILE handle");
  Files[Obj->getAddress()] = File;
  FileFds[Obj->getAddress()] =
      GuestFd >= 0 ? GuestFd : registerFd(::fileno(File));
  return Obj;
}

Error Libc::seedGlobal(StringRef Name,
                       const IntrusiveRefCntPtr<MemoryObject> &Obj) {
  return seedGlobalValue(Name, AnyValue(Ctx.deriveFromMemoryObject(Obj)),
                         PointerType::get(Ctx.getContext(), 0));
}

Error Libc::seedGlobalValue(StringRef Name, const AnyValue &Value, Type *Ty) {
  GlobalVariable *GV = Ctx.getModule().getGlobalVariable(Name);
  if (!GV || !GV->isDeclaration())
    return Error::success();

  if (GV->getAddressSpace() != 0 || GV->getValueType() != Ty)
    return createStringError(inconvertibleErrorCode(),
                             Twine("unexpected LLVM type for libc global '") +
                                 Name + "'");

  const MaterializedConstant *Global = Ctx.getConstantValue(GV);
  if (!Global || !Global->isPointer())
    return createStringError(inconvertibleErrorCode(),
                             Twine("cannot resolve libc global '") + Name +
                                 "'");

  MemoryObject *Slot = Global->asPointer().provenance().getMemoryObject();
  if (!Slot)
    return createStringError(inconvertibleErrorCode(),
                             Twine("libc global '") + Name +
                                 "' has no memory object");

  Ctx.store(*Slot, 0, Value, Ty);
  return Error::success();
}

Error Libc::seedIntegerGlobal(StringRef Name, int64_t Value) {
  if (!ABI)
    return Error::success();
  std::optional<CTypeInfo> Info = ABI->getCType(CType::Int);
  if (!Info)
    return createStringError(inconvertibleErrorCode(),
                             "unsupported target ABI for libc integer");
  unsigned Bits = static_cast<unsigned>(Info->Size * 8);
  return seedGlobalValue(
      Name, AnyValue(APInt(Bits, static_cast<uint64_t>(Value), true)),
      Type::getIntNTy(Ctx.getContext(), Bits));
}

Error Libc::seedPointerGlobal(StringRef Name, const AnyValue &Value) {
  return seedGlobalValue(Name, Value, PointerType::get(Ctx.getContext(), 0));
}

Error Libc::initializeGlobals() {
  if (!ABI)
    return Error::success();

  std::optional<CTypeInfo> IntInfo = ABI->getCType(CType::Int);
  if (!IntInfo)
    return createStringError(inconvertibleErrorCode(),
                             "unsupported target ABI for errno");
  auto ErrnoOrNull = Ctx.allocate(IntInfo->Size, IntInfo->Align, "errno", 0,
                                  MemInitKind::Zeroed, MemAllocKind::Global,
                                  /*IsIRGlobalValue=*/true);
  if (!ErrnoOrNull)
    return createStringError(inconvertibleErrorCode(),
                             "failed to allocate guest errno");
  ErrnoObj = std::move(ErrnoOrNull);

  auto StdinOrErr = allocateStream("stdin", stdin, 0);
  if (!StdinOrErr)
    return StdinOrErr.takeError();
  StdinObj = std::move(*StdinOrErr);

  auto StdoutOrErr = allocateStream("stdout", stdout, 1);
  if (!StdoutOrErr)
    return StdoutOrErr.takeError();
  StdoutObj = std::move(*StdoutOrErr);

  auto StderrOrErr = allocateStream("stderr", stderr, 2);
  if (!StderrOrErr)
    return StderrOrErr.takeError();
  StderrObj = std::move(*StderrOrErr);

  for (StringRef Name : {"stdin", "__stdinp"})
    if (Error E = seedGlobal(Name, StdinObj))
      return E;
  for (StringRef Name : {"stdout", "__stdoutp"})
    if (Error E = seedGlobal(Name, StdoutObj))
      return E;
  for (StringRef Name : {"stderr", "__stderrp"})
    if (Error E = seedGlobal(Name, StderrObj))
      return E;
  if (Error E = seedPointerGlobal("optarg", nullPointer()))
    return E;
  if (Error E = seedIntegerGlobal("optind", 1))
    return E;
  if (Error E = seedIntegerGlobal("opterr", 1))
    return E;
  if (Error E = seedIntegerGlobal("optopt", 0))
    return E;
  if (Error E = rebuildEnvironment())
    return E;
  return initializeCTypes();
}

std::FILE *Libc::getFile(const AnyValue &Arg, ExecutorBase &Exec) {
  const auto &Ptr = Arg.asPointer();
  auto It = Files.find(Ptr.address().getZExtValue());
  if (It == Files.end()) {
    Exec.reportImmediateUB() << "Unknown FILE pointer passed to libc.";
    return nullptr;
  }
  return It->second;
}

MemoryObject *Libc::getFileObject(const AnyValue &Arg, ExecutorBase &Exec) {
  const auto &Ptr = Arg.asPointer();
  auto It = Files.find(Ptr.address().getZExtValue());
  if (It == Files.end()) {
    Exec.reportImmediateUB() << "Unknown FILE pointer passed to libc.";
    return nullptr;
  }
  return Ptr.provenance().getMemoryObject();
}

namespace {

/// The integer type a printf length modifier selects for an output or '%n'
/// argument.
struct FormatIntTarget {
  unsigned Bits = 0;
  uint64_t Align = 1;
};

} // namespace

static std::optional<FormatIntTarget> getFormatIntTarget(const TargetABI &ABI,
                                                         const DataLayout &DL,
                                                         StringRef Length) {
  auto FromCType = [&](CType Type) -> std::optional<FormatIntTarget> {
    std::optional<CTypeInfo> Info = ABI.getCType(Type);
    if (!Info)
      return std::nullopt;
    uint64_t Bits = Info->Size * 8;
    if (Bits == 0 || Bits > 64)
      return std::nullopt;
    return FormatIntTarget{static_cast<unsigned>(Bits), Info->Align};
  };

  if (Length.empty())
    return FromCType(CType::Int);
  if (Length == "hh")
    return FormatIntTarget{8, 1};
  if (Length == "h")
    return FormatIntTarget{16, 2};
  if (Length == "l")
    return FromCType(CType::Long);
  if (Length == "ll" || Length == "j")
    return FromCType(CType::LongLong);
  if (Length == "z")
    return FromCType(CType::SizeT);
  if (Length == "t") {
    uint64_t Bits = DL.getPointerSizeInBits(0);
    if (Bits == 0 || Bits > 64)
      return std::nullopt;
    return FormatIntTarget{static_cast<unsigned>(Bits),
                           DL.getPointerABIAlignment(0).value()};
  }
  return std::nullopt;
}

static bool isDecimalDigit(char C) { return C >= '0' && C <= '9'; }

std::optional<int> Libc::formatMessage(ArrayRef<AnyValue> Args,
                                       unsigned FormatArg, ExecutorBase &Exec,
                                       std::string &Output) {
  if (FormatArg >= Args.size()) {
    Exec.reportImmediateUB() << "printf: missing format argument.";
    return std::nullopt;
  }
  if (!checkNonNullPointer(Args[FormatArg], "printf", "format", Exec, Ctx))
    return std::nullopt;

  auto FormatOrErr = Exec.readCString(Args[FormatArg].asPointer());
  if (!FormatOrErr)
    return std::nullopt;

  const std::string &Format = *FormatOrErr;
  unsigned ArgIndex = FormatArg + 1;
  uint64_t Written = 0;

  auto CanAppend = [&](uint64_t Size) -> bool {
    if (Size <= static_cast<uint64_t>(INT_MAX) - Written)
      return true;
    Exec.reportImmediateUB()
        << "printf: number of produced bytes exceeds INT_MAX.";
    return false;
  };

  auto Write = [&](StringRef Text) -> bool {
    if (!CanAppend(Text.size()))
      return false;
    Output.append(Text.data(), Text.size());
    Written += Text.size();
    return true;
  };

  auto Print = [&](const std::string &HostFormat, auto Value) -> bool {
    int Count = std::snprintf(nullptr, 0, HostFormat.c_str(), Value);
    if (Count < 0) {
      // Constructed host formats cannot fail to encode. A negative count is
      // an overflow, which matches a result that is not representable in int.
      Exec.reportImmediateUB()
          << "printf: number of produced bytes exceeds INT_MAX.";
      return false;
    }
    if (!CanAppend(static_cast<uint64_t>(Count)))
      return false;
    size_t OldSize = Output.size();
    Output.resize(OldSize + static_cast<size_t>(Count) + 1);
    int Actual =
        std::snprintf(Output.data() + OldSize, static_cast<size_t>(Count) + 1,
                      HostFormat.c_str(), Value);
    if (Actual != Count) {
      Output.resize(OldSize);
      return false;
    }
    Output.resize(OldSize + static_cast<size_t>(Count));
    Written += static_cast<uint64_t>(Count);
    return true;
  };

  auto NextArgument = [&](char Specifier,
                          std::optional<unsigned> Position =
                              std::nullopt) -> const AnyValue * {
    unsigned Index;
    if (Position) {
      if (*Position == 0 ||
          static_cast<uint64_t>(*Position) > Args.size() - FormatArg - 1) {
        Exec.reportImmediateUB() << "printf: positional argument " << *Position
                                 << " is out of range.";
        return nullptr;
      }
      Index = FormatArg + *Position;
    } else {
      if (ArgIndex >= Args.size()) {
        Exec.reportImmediateUB()
            << "printf: not enough arguments for format specifier '"
            << Specifier << "'.";
        return nullptr;
      }
      Index = ArgIndex;
    }
    ArgIndex = Index + 1;
    const AnyValue &Arg = Args[Index];
    if (Arg.isPoison()) {
      Exec.reportImmediateUB()
          << "Poison argument passed to printf for format specifier '"
          << Specifier << "' at argument index " << Index << ".";
      return nullptr;
    }
    return &Arg;
  };

  auto TakeIntArgument = [&](StringRef What, int64_t &Value,
                             std::optional<unsigned> Position =
                                 std::nullopt) -> bool {
    unsigned Index;
    if (Position) {
      if (*Position == 0 ||
          static_cast<uint64_t>(*Position) > Args.size() - FormatArg - 1) {
        Exec.reportImmediateUB() << "printf: positional argument " << *Position
                                 << " is out of range.";
        return false;
      }
      Index = FormatArg + *Position;
    } else {
      if (ArgIndex >= Args.size()) {
        Exec.reportImmediateUB()
            << "printf: not enough arguments for " << What << ".";
        return false;
      }
      Index = ArgIndex;
    }
    ArgIndex = Index + 1;
    const AnyValue &Arg = Args[Index];
    if (Arg.isPoison()) {
      Exec.reportImmediateUB() << "printf: poison argument for " << What
                               << " at argument index " << Index << ".";
      return false;
    }
    if (!Arg.isInteger() || (Arg.asInteger().getBitWidth() != 32 &&
                             Arg.asInteger().getBitWidth() != 64)) {
      Exec.reportImmediateUB()
          << "printf: " << What << " must be an int, but argument " << Index
          << " is not a 32-bit or 64-bit integer.";
      return false;
    }
    int64_t Raw = Arg.asInteger().getSExtValue();
    if (Raw < std::numeric_limits<int>::min() ||
        Raw > std::numeric_limits<int>::max()) {
      Exec.reportImmediateUB() << "printf: " << What << " argument " << Index
                               << " is not representable as int.";
      return false;
    }
    Value = Raw;
    return true;
  };

  auto TypeMismatch = [&](char Specifier) {
    Exec.reportImmediateUB()
        << "Argument type mismatch in printf for format specifier '"
        << Specifier << "' at argument index " << (ArgIndex - 1) << ".";
  };

  size_t I = 0;

  /// Parses an optional POSIX argument position such as the `2$` in
  /// `%2$d`. If the digits are not followed by '$', they are left for the
  /// width parser.
  auto ParsePosition = [&](std::optional<unsigned> &Position) -> bool {
    size_t Start = I;
    uint64_t Value = 0;
    bool Digits = false;
    while (I < Format.size() && isDecimalDigit(Format[I])) {
      Digits = true;
      unsigned Digit = static_cast<unsigned>(Format[I] - '0');
      if (Value > (UINT_MAX - Digit) / 10) {
        Exec.reportImmediateUB()
            << "printf: positional argument index is too large.";
        return false;
      }
      Value = Value * 10 + Digit;
      ++I;
    }
    if (!Digits || I >= Format.size() || Format[I] != '$') {
      I = Start;
      Position.reset();
      return true;
    }
    if (Value == 0) {
      Exec.reportImmediateUB() << "printf: argument position 0 is invalid.";
      return false;
    }
    ++I;
    Position = static_cast<unsigned>(Value);
    return true;
  };

  for (; I < Format.size();) {
    if (Format[I] != '%') {
      size_t End = I + 1;
      while (End < Format.size() && Format[End] != '%')
        ++End;
      if (!Write(StringRef(Format.data() + I, End - I)))
        return std::nullopt;
      I = End;
      continue;
    }

    ++I;
    if (I < Format.size() && Format[I] == '%') {
      if (!Write("%"))
        return std::nullopt;
      ++I;
      continue;
    }

    std::optional<unsigned> ValuePosition;
    if (!ParsePosition(ValuePosition))
      return std::nullopt;

    bool Minus = false;
    bool Plus = false;
    bool Space = false;
    bool Hash = false;
    bool Zero = false;
    bool Quote = false;
    while (I < Format.size()) {
      char Flag = Format[I];
      if (Flag == '-')
        Minus = true;
      else if (Flag == '+')
        Plus = true;
      else if (Flag == ' ')
        Space = true;
      else if (Flag == '#')
        Hash = true;
      else if (Flag == '0')
        Zero = true;
      else if (Flag == '\'')
        Quote = true;
      else
        break;
      ++I;
    }

    bool HasWidth = false;
    std::string WidthText;
    if (I < Format.size() && Format[I] == '*') {
      HasWidth = true;
      ++I;
      std::optional<unsigned> WidthPosition;
      if (!ParsePosition(WidthPosition))
        return std::nullopt;
      int64_t Width = 0;
      if (!TakeIntArgument("dynamic width", Width, WidthPosition))
        return std::nullopt;
      if (Width < 0) {
        Minus = true;
        Width = -Width;
      }
      WidthText = std::to_string(static_cast<uint64_t>(Width));
    } else {
      size_t WidthStart = I;
      while (I < Format.size() && isDecimalDigit(Format[I]))
        ++I;
      if (I != WidthStart) {
        HasWidth = true;
        WidthText = Format.substr(WidthStart, I - WidthStart);
      }
    }

    bool HasPrecision = false;
    std::string PrecisionText;
    if (I < Format.size() && Format[I] == '.') {
      HasPrecision = true;
      ++I;
      if (I < Format.size() && Format[I] == '*') {
        ++I;
        std::optional<unsigned> PrecisionPosition;
        if (!ParsePosition(PrecisionPosition))
          return std::nullopt;
        int64_t Precision = 0;
        if (!TakeIntArgument("dynamic precision", Precision, PrecisionPosition))
          return std::nullopt;
        // A negative precision is treated as if it were omitted.
        if (Precision < 0)
          HasPrecision = false;
        else
          PrecisionText = std::to_string(static_cast<uint64_t>(Precision));
      } else {
        size_t PrecisionStart = I;
        while (I < Format.size() && isDecimalDigit(Format[I]))
          ++I;
        PrecisionText = Format.substr(PrecisionStart, I - PrecisionStart);
      }
    }

    size_t LengthStart = I;
    while (I < Format.size() && StringRef("hljztL").contains(Format[I]))
      ++I;
    StringRef Length = StringRef(Format).slice(LengthStart, I);
    bool ValidLength = Length.empty() || Length == "h" || Length == "hh" ||
                       Length == "l" || Length == "ll" || Length == "j" ||
                       Length == "z" || Length == "t" || Length == "L";
    if (!ValidLength) {
      Exec.reportImmediateUB()
          << "printf: invalid length modifier '" << Length << "'.";
      return std::nullopt;
    }

    if (I >= Format.size()) {
      Exec.reportImmediateUB() << "printf: missing conversion specifier.";
      return std::nullopt;
    }

    char Specifier = Format[I++];
    if (Specifier == '%') {
      Exec.reportImmediateUB()
          << "printf: '%' conversion does not allow modifiers.";
      return std::nullopt;
    }

    bool IsSignedInt = Specifier == 'd' || Specifier == 'i';
    bool IsUnsignedInt = StringRef("uoxXb").contains(Specifier);
    bool IsInt = IsSignedInt || IsUnsignedInt;
    bool IsFloat = StringRef("aAeEfFgG").contains(Specifier);
    bool IsChar = Specifier == 'c';
    bool IsString = Specifier == 's';
    bool IsPointer = Specifier == 'p';
    bool IsCount = Specifier == 'n';
    bool IsErrorString = Specifier == 'm';
    if (!IsInt && !IsFloat && !IsChar && !IsString && !IsPointer && !IsCount &&
        !IsErrorString) {
      Exec.reportImmediateUB()
          << "printf: unknown conversion specifier '" << Specifier << "'.";
      return std::nullopt;
    }

    bool LengthValid;
    if (IsInt || IsCount)
      LengthValid = Length.empty() || Length == "h" || Length == "hh" ||
                    Length == "l" || Length == "ll" || Length == "j" ||
                    Length == "z" || Length == "t";
    else if (IsFloat)
      LengthValid = Length.empty() || Length == "l" || Length == "L";
    else if (IsChar || IsString)
      LengthValid = Length.empty() || Length == "l";
    else
      LengthValid = Length.empty();
    if (!LengthValid) {
      Exec.reportImmediateUB()
          << "printf: length modifier '" << Length
          << "' is not valid with conversion '" << Specifier << "'.";
      return std::nullopt;
    }

    char InvalidFlag = 0;
    if (Minus && IsCount)
      InvalidFlag = '-';
    else if (Plus && !(IsSignedInt || IsFloat))
      InvalidFlag = '+';
    else if (Space && !(IsSignedInt || IsFloat))
      InvalidFlag = ' ';
    else if (Hash && !(IsFloat || Specifier == 'o' || Specifier == 'x' ||
                       Specifier == 'X' || Specifier == 'b'))
      InvalidFlag = '#';
    else if (Zero && !(IsInt || IsFloat))
      InvalidFlag = '0';
    else if (Quote && !(IsInt || IsFloat))
      InvalidFlag = '\'';
    if (InvalidFlag != 0) {
      Exec.reportImmediateUB()
          << "printf: flag '" << InvalidFlag << "' is not valid with "
          << "conversion '" << Specifier << "'.";
      return std::nullopt;
    }

    if (IsCount && HasWidth) {
      Exec.reportImmediateUB()
          << "printf: field width is not valid with conversion '" << Specifier
          << "'.";
      return std::nullopt;
    }
    if (IsCount && HasPrecision) {
      Exec.reportImmediateUB()
          << "printf: precision is not valid with conversion '" << Specifier
          << "'.";
      return std::nullopt;
    }
    if (HasPrecision && (IsChar || IsPointer)) {
      Exec.reportImmediateUB()
          << "printf: precision is not valid with conversion '" << Specifier
          << "'.";
      return std::nullopt;
    }

    std::string Clean = "%";
    if (Minus)
      Clean += '-';
    if (Plus)
      Clean += '+';
    if (Space)
      Clean += ' ';
    if (Hash)
      Clean += '#';
    if (Zero)
      Clean += '0';
    if (Quote)
      Clean += '\'';
    Clean += WidthText;
    if (HasPrecision) {
      Clean += '.';
      Clean += PrecisionText;
    }

    if (IsCount) {
      if (!ABI) {
        Exec.reportError() << "printf: unsupported target ABI.";
        return std::nullopt;
      }
      std::optional<FormatIntTarget> Target =
          getFormatIntTarget(*ABI, Ctx.getDataLayout(), Length);
      if (!Target || Target->Bits == 0 || Target->Bits % 8 != 0) {
        Exec.reportError() << "printf: unsupported '%n' destination type.";
        return std::nullopt;
      }
      const AnyValue *Arg = NextArgument(Specifier, ValuePosition);
      if (!Arg)
        return std::nullopt;
      if (!Arg->isPointer()) {
        TypeMismatch(Specifier);
        return std::nullopt;
      }
      if (!checkNonNullPointer(*Arg, "printf", "'%n' argument", Exec, Ctx))
        return std::nullopt;
      Type *Ty = Type::getIntNTy(Ctx.getContext(), Target->Bits);
      auto [Obj, Offset] = Exec.verifyMemAccess(
          Arg->asPointer(), Target->Bits / 8, Align(Target->Align),
          /*IsStore=*/true);
      if (!Obj)
        return std::nullopt;
      Ctx.store(*Obj, Offset,
                AnyValue(APInt(Target->Bits, Written, /*isSigned=*/false,
                               /*implicitTrunc=*/true)),
                Ty);
      continue;
    }

    if (IsErrorString) {
      std::string Message = std::strerror(getErrno());
      if (!Print(Clean + "s", Message.c_str()))
        return std::nullopt;
      continue;
    }

    const AnyValue *Arg = NextArgument(Specifier, ValuePosition);
    if (!Arg)
      return std::nullopt;

    if (IsInt) {
      if (!Arg->isInteger() || (Arg->asInteger().getBitWidth() != 32 &&
                                Arg->asInteger().getBitWidth() != 64)) {
        TypeMismatch(Specifier);
        return std::nullopt;
      }
      if (!ABI) {
        Exec.reportError() << "printf: unsupported target ABI.";
        return std::nullopt;
      }
      std::optional<FormatIntTarget> Target =
          getFormatIntTarget(*ABI, Ctx.getDataLayout(), Length);
      if (!Target) {
        Exec.reportError() << "printf: unsupported integer conversion type.";
        return std::nullopt;
      }
      if (Specifier == 'b') {
        uint64_t Width = 0;
        if (HasWidth && StringRef(WidthText).getAsInteger(10, Width)) {
          Exec.reportImmediateUB() << "printf: field width is too large.";
          return std::nullopt;
        }
        uint64_t Precision = 0;
        if (HasPrecision &&
            StringRef(PrecisionText).getAsInteger(10, Precision)) {
          Exec.reportImmediateUB() << "printf: precision is too large.";
          return std::nullopt;
        }
        if (Width > static_cast<uint64_t>(INT_MAX) ||
            Precision > static_cast<uint64_t>(INT_MAX)) {
          Exec.reportImmediateUB()
              << "printf: number of produced bytes exceeds INT_MAX.";
          return std::nullopt;
        }

        uint64_t Value =
            Arg->asInteger().zextOrTrunc(Target->Bits).getZExtValue();
        bool IsZero = Value == 0;
        std::string Digits;
        if (!IsZero || !HasPrecision || Precision != 0) {
          do {
            Digits.insert(Digits.begin(), static_cast<char>('0' + (Value & 1)));
            Value >>= 1;
          } while (Value != 0);
        }
        if (HasPrecision && Digits.size() < Precision)
          Digits.insert(0, static_cast<size_t>(Precision) - Digits.size(), '0');

        std::string Prefix = Hash && !IsZero ? "0b" : "";
        std::string Body = Prefix + Digits;
        if (Width > Body.size()) {
          size_t Padding = static_cast<size_t>(Width) - Body.size();
          if (Minus)
            Body.append(Padding, ' ');
          else if (Zero && !HasPrecision)
            Body.insert(Prefix.size(), Padding, '0');
          else
            Body.insert(0, Padding, ' ');
        }
        if (!Write(Body))
          return std::nullopt;
        continue;
      }
      if (IsSignedInt) {
        long long Value = static_cast<long long>(
            Arg->asInteger().sextOrTrunc(Target->Bits).getSExtValue());
        if (!Print(Clean + "ll" + Specifier, Value))
          return std::nullopt;
      } else {
        unsigned long long Value = static_cast<unsigned long long>(
            Arg->asInteger().zextOrTrunc(Target->Bits).getZExtValue());
        if (!Print(Clean + "ll" + Specifier, Value))
          return std::nullopt;
      }
      continue;
    }

    if (IsChar) {
      if (!Arg->isInteger() || (Arg->asInteger().getBitWidth() != 32 &&
                                Arg->asInteger().getBitWidth() != 64)) {
        TypeMismatch(Specifier);
        return std::nullopt;
      }
      uint64_t Wide = Arg->asInteger().getZExtValue();
      if (Length == "l" && Wide > 0xFF) {
        setErrno(ErrnoIlseq);
        Exec.reportError() << "printf: wide character is not representable "
                              "in the C locale.";
        return std::nullopt;
      }
      int Value = static_cast<unsigned char>(Wide);
      if (!Print(Clean + Specifier, Value))
        return std::nullopt;
      continue;
    }

    if (IsFloat) {
      if (!Arg->isFloat()) {
        TypeMismatch(Specifier);
        return std::nullopt;
      }
      if (Length == "L") {
        if (!ABI ||
            &Arg->asFloat().getSemantics() != &ABI->getLongDoubleFormat()) {
          TypeMismatch(Specifier);
          return std::nullopt;
        }
        long double Value;
        if (!convertToHostLongDouble(Arg->asFloat(), Value)) {
          Exec.reportError()
              << "printf: cannot represent long double conversion '"
              << Specifier << "' on the host.";
          return std::nullopt;
        }
        if (!Print(Clean + "L" + Specifier, Value))
          return std::nullopt;
        continue;
      }
      if (&Arg->asFloat().getSemantics() != &APFloat::IEEEdouble()) {
        TypeMismatch(Specifier);
        return std::nullopt;
      }
      if (!Print(Clean + Specifier, Arg->asFloat().convertToDouble()))
        return std::nullopt;
      continue;
    }

    if (IsPointer) {
      if (!Arg->isPointer() || Arg->asPointer().address().getBitWidth() > 64) {
        TypeMismatch(Specifier);
        return std::nullopt;
      }
      if (!Write("0x"))
        return std::nullopt;
      unsigned long long Value = static_cast<unsigned long long>(
          Arg->asPointer().address().getZExtValue());
      if (!Print(Clean + "llx", Value))
        return std::nullopt;
      continue;
    }

    if (IsString) {
      if (!Arg->isPointer()) {
        TypeMismatch(Specifier);
        return std::nullopt;
      }
      if (!checkNonNullPointer(
              *Arg, "printf",
              Length == "l" ? "'%ls' argument" : "'%s' argument", Exec, Ctx))
        return std::nullopt;
      uint64_t Precision = 0;
      if (HasPrecision && !PrecisionText.empty() &&
          StringRef(PrecisionText).getAsInteger(10, Precision)) {
        Exec.reportImmediateUB() << "printf: precision is too large.";
        return std::nullopt;
      }
      if (HasPrecision && Precision > static_cast<uint64_t>(INT_MAX)) {
        Exec.reportImmediateUB() << "printf: precision is too large.";
        return std::nullopt;
      }
      if (Length == "l") {
        Type *WideTy = Type::getInt32Ty(Ctx.getContext());
        std::string WideText;
        for (uint64_t Offset = 0;; Offset += 4) {
          if (HasPrecision && WideText.size() >= Precision)
            break;
          AnyValue Unit = Exec.load(addToPointer(Arg->asPointer(), Offset),
                                    Align(4), WideTy, /*NoUndef=*/true);
          if (!Unit.isInteger())
            return std::nullopt;
          uint64_t Wide = Unit.asInteger().getZExtValue();
          if (Wide == 0)
            break;
          if (Wide > 0xFF) {
            setErrno(ErrnoIlseq);
            Exec.reportError() << "printf: wide character is not "
                                  "representable in the C locale.";
            return std::nullopt;
          }
          WideText.push_back(static_cast<char>(Wide));
        }
        if (!Print(Clean + "s", WideText.c_str()))
          return std::nullopt;
        continue;
      }
      std::string Str;
      if (HasPrecision) {
        Type *ByteTy = Type::getInt8Ty(Ctx.getContext());
        for (uint64_t Offset = 0; Offset < Precision; ++Offset) {
          AnyValue Byte = Exec.load(addToPointer(Arg->asPointer(), Offset),
                                    Align(1), ByteTy, /*NoUndef=*/true);
          if (!Byte.isInteger())
            return std::nullopt;
          uint64_t Ch = Byte.asInteger().getZExtValue();
          if (Ch == 0)
            break;
          Str.push_back(static_cast<char>(Ch));
        }
      } else {
        auto StrOrErr = Exec.readCString(Arg->asPointer());
        if (!StrOrErr)
          return std::nullopt;
        Str = std::move(*StrOrErr);
      }
      if (!Print(Clean + "s", Str.c_str()))
        return std::nullopt;
      continue;
    }

    llvm_unreachable("unhandled printf conversion");
  }

  if (Written > static_cast<uint64_t>(INT_MAX)) {
    Exec.reportImmediateUB()
        << "printf: number of produced bytes exceeds INT_MAX.";
    return std::nullopt;
  }
  return static_cast<int>(Written);
}

std::optional<AnyValue> Libc::printf(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  std::string Output;
  std::optional<int> Result = formatMessage(Args, 0, Exec, Output);
  if (!Result)
    return AnyValue::poison();
  if (!Output.empty() &&
      std::fwrite(Output.data(), 1, Output.size(), stdout) != Output.size())
    return AnyValue::poison();
  std::fflush(stdout);
  return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(*Result)));
}

std::optional<AnyValue> Libc::fprintf(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  std::FILE *File = getFile(Args[0], Exec);
  if (!File)
    return AnyValue::poison();
  std::string Output;
  std::optional<int> Result = formatMessage(Args, 1, Exec, Output);
  if (!Result)
    return AnyValue::poison();
  if (!Output.empty() &&
      std::fwrite(Output.data(), 1, Output.size(), File) != Output.size())
    return AnyValue::poison();
  std::fflush(File);
  return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(*Result)));
}

std::optional<AnyValue> Libc::snprintf(ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  uint64_t Size = Args[1].asInteger().getZExtValue();
  if (Size != 0) {
    if (!checkNonNullPointer(Args[0], "snprintf", "destination", Exec, Ctx))
      return AnyValue::poison();
    if (!Exec.verifyMemAccess(Args[0].asPointer(), 1, Align(1),
                              /*IsStore=*/true)
             .first)
      return AnyValue::poison();
  }

  std::string Output;
  std::optional<int> Result = formatMessage(Args, 2, Exec, Output);
  if (!Result)
    return AnyValue::poison();

  if (Size != 0) {
    uint64_t CopySize = Output.size();
    if (CopySize >= Size)
      CopySize = Size - 1;
    std::vector<uint8_t> Bytes(Output.begin(), Output.begin() + CopySize);
    Bytes.push_back(0);
    if (!storeBytes(Args[0], Bytes, Exec))
      return AnyValue::poison();
  }

  return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(*Result)));
}

std::optional<AnyValue> Libc::sprintf(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "sprintf", "destination", Exec, Ctx))
    return AnyValue::poison();
  if (!Exec.verifyMemAccess(Args[0].asPointer(), 1, Align(1),
                            /*IsStore=*/true)
           .first)
    return AnyValue::poison();

  std::string Output;
  std::optional<int> Result = formatMessage(Args, 1, Exec, Output);
  if (!Result)
    return AnyValue::poison();

  std::vector<uint8_t> Bytes(Output.begin(), Output.end());
  Bytes.push_back(0);
  if (!storeBytes(Args[0], Bytes, Exec))
    return AnyValue::poison();
  return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(*Result)));
}

std::optional<AnyValue> Libc::asprintf(ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "asprintf", "strp", Exec, Ctx))
    return AnyValue::poison();
  const DataLayout &DL = Ctx.getDataLayout();
  uint64_t PtrSize = DL.getPointerSize(0);
  Align PtrAlign = DL.getPointerABIAlignment(0);
  if (!Exec.verifyMemAccess(Args[0].asPointer(), PtrSize, PtrAlign, true).first)
    return AnyValue::poison();

  std::string Output;
  std::optional<int> Result = formatMessage(Args, 1, Exec, Output);
  if (!Result)
    return AnyValue::poison();

  auto Obj = allocateString("asprintf", Output);
  if (!Obj) {
    consumeError(Obj.takeError());
    setErrno(ErrnoNoMem);
    return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(-1), true));
  }
  Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
  Exec.store(Args[0], PtrAlign, AnyValue(Ctx.deriveFromMemoryObject(*Obj)),
             PtrTy);
  return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(*Result)));
}

std::optional<AnyValue> Libc::puts(ArrayRef<AnyValue> Args,
                                   ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "puts", "string", Exec, Ctx))
    return AnyValue::poison();
  auto Str = Exec.readCString(Args[0].asPointer());
  if (!Str)
    return AnyValue::poison();
  if (std::puts(Str->c_str()) == EOF)
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  std::fflush(stdout);
  return AnyValue(APInt(Exec.getIntSize(), 1));
}

std::optional<AnyValue> Libc::fputc(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  std::FILE *File = getFile(Args[1], Exec);
  if (!File)
    return AnyValue::poison();
  int C = static_cast<int>(Args[0].asInteger().getSExtValue());
  int Result = std::fputc(C, File);
  std::fflush(File);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::putc(ArrayRef<AnyValue> Args,
                                   ExecutorBase &Exec) {
  return fputc(Args, Exec);
}

std::optional<AnyValue> Libc::fputs(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "fputs", "string", Exec, Ctx))
    return AnyValue::poison();
  std::FILE *File = getFile(Args[1], Exec);
  if (!File)
    return AnyValue::poison();
  auto Str = Exec.readCString(Args[0].asPointer());
  if (!Str)
    return AnyValue::poison();
  int Result = std::fputs(Str->c_str(), File);
  std::fflush(File);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::fwrite(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "fwrite", "buffer", Exec, Ctx))
    return AnyValue::poison();
  std::FILE *File = getFile(Args[3], Exec);
  if (!File)
    return AnyValue::poison();
  if (!ABI)
    return std::nullopt;

  std::optional<CTypeInfo> SizeInfo = ABI->getCType(CType::SizeT);
  if (!SizeInfo) {
    Exec.reportError() << "fwrite: unsupported target ABI.";
    return AnyValue::poison();
  }

  uint64_t Size = Args[1].asInteger().getZExtValue();
  uint64_t Count = Args[2].asInteger().getZExtValue();
  unsigned Bits = static_cast<unsigned>(SizeInfo->Size * 8);
  if (Size == 0 || Count == 0)
    return AnyValue(APInt(Bits, 0));
  if (Count > UINT64_MAX / Size) {
    Exec.reportImmediateUB() << "fwrite: element count overflow.";
    return AnyValue::poison();
  }

  uint64_t Bytes = Size * Count;
  const auto &Ptr = Args[0].asPointer();
  auto [Obj, Offset] = Exec.verifyMemAccess(Ptr, Bytes, Align(1), false);
  if (!Obj)
    return AnyValue::poison();

  std::string Buffer;
  Buffer.reserve(Bytes);
  for (const auto &B : Obj->getBytes().slice(Offset, Bytes))
    Buffer.push_back(static_cast<char>(B.Value));

  size_t Written = std::fwrite(Buffer.data(), static_cast<size_t>(Size),
                               static_cast<size_t>(Count), File);
  std::fflush(File);
  return AnyValue(APInt(Bits, Written));
}

std::optional<AnyValue> Libc::putchar(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  int Result =
      std::putchar(static_cast<int>(Args[0].asInteger().getSExtValue()));
  std::fflush(stdout);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::clockGetTime(ArrayRef<AnyValue> Args,
                                           ExecutorBase &Exec, bool Time64) {
  if (!ABI)
    return std::nullopt;

  CType TimeT = Time64 ? CType::LongLong : CType::TimeT;
  std::optional<SmallVector<CType, 3>> Fields = timespecFields(*ABI, TimeT);
  if (!Fields) {
    Exec.reportError() << "clock_gettime: unsupported target ABI.";
    return AnyValue::poison();
  }

  std::optional<CStructLayout> Layout = ABI->layout(*Fields);
  if (!Layout) {
    Exec.reportError() << "clock_gettime: unsupported target ABI.";
    return AnyValue::poison();
  }

  const auto &Ptr = Args[1].asPointer();
  auto [Obj, Offset] =
      Exec.verifyMemAccess(Ptr, Layout->Size, Align(Layout->Align), true);
  if (!Obj)
    return AnyValue::poison();

  std::optional<CTypeInfo> TimeInfo = ABI->getCType(TimeT);
  std::optional<CTypeInfo> LongInfo = ABI->getCType(CType::Long);
  std::optional<CTypeInfo> IntInfo = ABI->getCType(CType::Int);
  if (!TimeInfo || !LongInfo || !IntInfo) {
    Exec.reportError() << "clock_gettime: unsupported target ABI.";
    return AnyValue::poison();
  }

  unsigned NsecIndex = 1;
  if (Fields->size() == 3 && !ABI->isLittleEndian())
    NsecIndex = 2;

  auto Ns =
      Env.clockGetTime(static_cast<int>(Args[0].asInteger().getSExtValue()));
  auto Secs = std::chrono::duration_cast<std::chrono::seconds>(Ns);
  auto Nsecs = std::chrono::duration_cast<std::chrono::nanoseconds>(Ns - Secs);
  int64_t SecVal = Secs.count();
  uint64_t NsecVal = static_cast<uint64_t>(Nsecs.count());

  unsigned TimeBits = static_cast<unsigned>(TimeInfo->Size * 8);
  unsigned LongBits = static_cast<unsigned>(LongInfo->Size * 8);
  unsigned IntBits = static_cast<unsigned>(IntInfo->Size * 8);
  if (!isIntN(TimeBits, SecVal)) {
    // Linux's legacy 32-bit clock_gettime reports EOVERFLOW instead of
    // wrapping.
    setErrno(ErrnoOverflow);
    return AnyValue(APInt::getAllOnes(IntBits));
  }

  auto &Ctx = Exec.getContext();
  Ctx.store(*Obj, Layout->Fields[0].Offset,
            AnyValue(APInt(TimeBits, static_cast<uint64_t>(SecVal), true)),
            Type::getIntNTy(Ctx.getContext(), TimeBits));
  Ctx.store(*Obj, Layout->Fields[NsecIndex].Offset,
            AnyValue(APInt(LongBits, NsecVal)),
            Type::getIntNTy(Ctx.getContext(), LongBits));
  return AnyValue(APInt(IntBits, 0));
}

std::optional<AnyValue> Libc::call(Function &Callee, CallBase &CB,
                                   ArrayRef<AnyValue> Args,
                                   ExecutorBase &Exec) {
  bool C23Alias = Callee.getName().starts_with("__isoc23_");
  StringRef Name = canonicalLibcName(Callee.getName());
  if (Name == "lldiv") {
    FunctionType *FT = CB.getFunctionType();
    auto *ST = dyn_cast<StructType>(FT->getReturnType());
    if (!ABI || FT->isVarArg() || FT->getNumParams() != 2 || !ST ||
        ST->getNumElements() != 2 ||
        !ABI->matches(CType::LongLong, FT->getParamType(0)) ||
        !ABI->matches(CType::LongLong, FT->getParamType(1)) ||
        !ABI->matches(CType::LongLong, ST->getElementType(0)) ||
        !ABI->matches(CType::LongLong, ST->getElementType(1)))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;
    return lldiv(Args, Exec);
  }
  const LibcEntry *Entry = lookupLibcEntry(Name);
  if (Entry) {
    if (!ABI || !matches(*ABI, *Entry, CB.getFunctionType()))
      return std::nullopt;

    if (Entry->Func == LibcFunc::ClockGetTime && !ABI->getCType(CType::TimeT))
      return std::nullopt;

    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;

    switch (Entry->Func) {
    case LibcFunc::PthreadSelf:
    case LibcFunc::PthreadKeyCreate:
    case LibcFunc::PthreadKeyDelete:
    case LibcFunc::PthreadGetSpecific:
    case LibcFunc::PthreadSetSpecific:
    case LibcFunc::PthreadMutexAttrInit:
    case LibcFunc::PthreadMutexAttrDestroy:
    case LibcFunc::PthreadMutexAttrSetPshared:
    case LibcFunc::PthreadMutexAttrSetRobust:
    case LibcFunc::PthreadMutexInit:
    case LibcFunc::PthreadMutexDestroy:
    case LibcFunc::PthreadMutexLock:
    case LibcFunc::PthreadMutexTrylock:
    case LibcFunc::PthreadMutexUnlock:
    case LibcFunc::PthreadMutexConsistent:
      return callThread(Callee, CB, Args, Exec);
    case LibcFunc::ClockGetTime:
      return clockGetTime(Args, Exec, /*Time64=*/false);
    case LibcFunc::ClockGetTime64:
      return clockGetTime(Args, Exec, /*Time64=*/true);
    case LibcFunc::ErrnoLocation:
      return errnoLocation(Args, Exec);
    case LibcFunc::Strerror:
      return strerror(Args, Exec);
    case LibcFunc::Perror:
      return perror(Args, Exec);
    case LibcFunc::Strlen:
      return strlen(Args, Exec);
    case LibcFunc::Strnlen:
      return strnlen(Args, Exec);
    case LibcFunc::Strcmp:
      return strcmp(Args, Exec);
    case LibcFunc::Strncmp:
      return strncmp(Args, Exec);
    case LibcFunc::Strcpy:
      return strcpy(Args, Exec);
    case LibcFunc::Strncpy:
      return strncpy(Args, Exec);
    case LibcFunc::Stpcpy:
      return stpcpy(Args, Exec);
    case LibcFunc::Stpncpy:
      return stpncpy(Args, Exec);
    case LibcFunc::Strcat:
      return strcat(Args, Exec);
    case LibcFunc::Strncat:
      return strncat(Args, Exec);
    case LibcFunc::Strlcpy:
      return strlcpy(Args, Exec);
    case LibcFunc::Strlcat:
      return strlcat(Args, Exec);
    case LibcFunc::Strchr:
      return strchr(Args, Exec);
    case LibcFunc::Strrchr:
      return strrchr(Args, Exec);
    case LibcFunc::Strstr:
      return strstr(Args, Exec);
    case LibcFunc::Memcmp:
      return memcmp(Args, Exec);
    case LibcFunc::Memchr:
      return memchr(Args, Exec);
    case LibcFunc::Strdup:
      return strdup(Args, Exec);
    case LibcFunc::Strspn:
      return strspn(Args, Exec);
    case LibcFunc::Strcspn:
      return strcspn(Args, Exec);
    case LibcFunc::Strpbrk:
      return strpbrk(Args, Exec);
    case LibcFunc::Strndup:
      return strndup(Args, Exec);
    case LibcFunc::Strcoll:
      return strcoll(Args, Exec);
    case LibcFunc::Realloc:
      return realloc(Args, Exec);
    case LibcFunc::Clock:
      return clock(Args, Exec);
    case LibcFunc::Time:
      return time(Args, Exec);
    case LibcFunc::Tzset:
      return tzset(Args, Exec);
    case LibcFunc::GetTimeOfDay:
      return gettimeofday(Args, Exec);
    case LibcFunc::Strtol:
      return strto(Args, Exec, /*Signed=*/true, /*LongLong=*/false,
                   /*C23=*/C23Alias);
    case LibcFunc::Strtoul:
      return strto(Args, Exec, /*Signed=*/false, /*LongLong=*/false,
                   /*C23=*/C23Alias);
    case LibcFunc::Strtoll:
      return strto(Args, Exec, /*Signed=*/true, /*LongLong=*/true,
                   /*C23=*/C23Alias);
    case LibcFunc::Strtoull:
      return strto(Args, Exec, /*Signed=*/false, /*LongLong=*/true,
                   /*C23=*/C23Alias);
    case LibcFunc::Strtoimax:
      return strto(Args, Exec, /*Signed=*/true, /*LongLong=*/true,
                   /*C23=*/C23Alias);
    case LibcFunc::Strtoumax:
      return strto(Args, Exec, /*Signed=*/false, /*LongLong=*/true,
                   /*C23=*/C23Alias);
    case LibcFunc::Strtod:
      return strtod(Args, Exec);
    case LibcFunc::Strtof:
      return strtof(Args, Exec);
    case LibcFunc::Atoi:
      return atoi(Args, Exec);
    case LibcFunc::Atol:
      return atol(Args, Exec);
    case LibcFunc::Getenv:
      return getenv(Args, Exec);
    case LibcFunc::Setenv:
      return setenv(Args, Exec);
    case LibcFunc::Unsetenv:
      return unsetenv(Args, Exec);
    case LibcFunc::Open:
      return open(Args, Exec);
    case LibcFunc::Open64:
      return open(Args, Exec);
    case LibcFunc::Openat:
    case LibcFunc::Openat64:
      return open(Args, Exec, /*IsAt=*/true);
    case LibcFunc::Close:
      return close(Args, Exec);
    case LibcFunc::Read:
      return read(Args, Exec);
    case LibcFunc::Write:
      return write(Args, Exec);
    case LibcFunc::Lseek:
      return lseek(Args, Exec);
    case LibcFunc::Lseek64:
      return lseek(Args, Exec, /*Is64=*/true);
    case LibcFunc::Mmap:
    case LibcFunc::Mmap64:
      return mmap(Args, Exec);
    case LibcFunc::Munmap:
      return munmap(Args, Exec);
    case LibcFunc::Msync:
      return msync(Args, Exec);
    case LibcFunc::Madvise:
      return madvise(Args, Exec);
    case LibcFunc::Mprotect:
      return mprotect(Args, Exec);
    case LibcFunc::Mremap:
      return mremap(Args, Exec);
    case LibcFunc::Access:
      return access(Args, Exec);
    case LibcFunc::Unlink:
      return unlink(Args, Exec);
    case LibcFunc::Unlinkat:
      return unlinkat(Args, Exec);
    case LibcFunc::Rename:
      return rename(Args, Exec);
    case LibcFunc::Getcwd:
      return getcwd(Args, Exec);
    case LibcFunc::Chdir:
      return chdir(Args, Exec);
    case LibcFunc::Getpid:
      return getpid(Args, Exec);
    case LibcFunc::Isatty:
      return isatty(Args, Exec);
    case LibcFunc::Dup:
      return dup(Args, Exec);
    case LibcFunc::Dup2:
      return dup2(Args, Exec);
    case LibcFunc::Pipe:
      return pipe(Args, Exec);
    case LibcFunc::Fsync:
      return fsync(Args, Exec);
    case LibcFunc::Ftruncate:
    case LibcFunc::Ftruncate64:
      return ftruncate(Args, Exec);
    case LibcFunc::Truncate:
      return truncate(Args, Exec);
    case LibcFunc::Readlink:
      return readlink(Args, Exec);
    case LibcFunc::Readlinkat:
      return readlinkat(Args, Exec);
    case LibcFunc::Symlink:
      return symlink(Args, Exec);
    case LibcFunc::Link:
      return link(Args, Exec);
    case LibcFunc::Linkat:
      return linkat(Args, Exec);
    case LibcFunc::Remove:
      return remove(Args, Exec);
    case LibcFunc::Mkdir:
      return mkdir(Args, Exec);
    case LibcFunc::Rmdir:
      return rmdir(Args, Exec);
    case LibcFunc::Chmod:
      return chmod(Args, Exec);
    case LibcFunc::Fchmod:
      return fchmod(Args, Exec);
    case LibcFunc::Lchmod:
      return lchmod(Args, Exec);
    case LibcFunc::Umask:
      return umask(Args, Exec);
    case LibcFunc::Getuid:
      return getuid(Args, Exec);
    case LibcFunc::Geteuid:
      return geteuid(Args, Exec);
    case LibcFunc::Getgid:
      return getgid(Args, Exec);
    case LibcFunc::Getegid:
      return getegid(Args, Exec);
    case LibcFunc::Getppid:
      return getppid(Args, Exec);
    case LibcFunc::Nanosleep:
      return nanosleep(Args, Exec);
    case LibcFunc::Sleep:
      return sleep(Args, Exec);
    case LibcFunc::Usleep:
      return usleep(Args, Exec);
    case LibcFunc::ClockGetRes:
      return clockGetRes(Args, Exec);
    case LibcFunc::Times:
      return times(Args, Exec);
    case LibcFunc::ClockGetCpuClockId:
      return clockGetCpuClockId(Args, Exec);
    case LibcFunc::Localtime:
      return localtime(Args, Exec);
    case LibcFunc::Gmtime:
      return gmtime(Args, Exec);
    case LibcFunc::LocaltimeR:
      return localtimeR(Args, Exec);
    case LibcFunc::GmtimeR:
      return gmtimeR(Args, Exec);
    case LibcFunc::AsctimeR:
      return asctimeR(Args, Exec);
    case LibcFunc::CtimeR:
      return ctimeR(Args, Exec);
    case LibcFunc::Mktime:
      return mktime(Args, Exec);
    case LibcFunc::Timegm:
      return timegm(Args, Exec);
    case LibcFunc::Strftime:
      return strftime(Args, Exec);
    case LibcFunc::Difftime:
      return difftime(Args, Exec);
    case LibcFunc::ClockNanosleep:
      return clockNanosleep(Args, Exec);
    case LibcFunc::Utimensat:
      return utimensat(Args, Exec);
    case LibcFunc::Futimens:
      return futimens(Args, Exec);
    case LibcFunc::Utime:
      return utime(Args, Exec);
    case LibcFunc::Utimes:
      return utimes(Args, Exec);
    case LibcFunc::Lutimes:
      return lutimes(Args, Exec);
    case LibcFunc::Futimesat:
      return futimesat(Args, Exec);
    case LibcFunc::Getopt:
      return getopt(Args, Exec);
    case LibcFunc::GetoptLong:
      return getoptLong(Args, Exec);
    case LibcFunc::GetoptLongOnly:
      return getoptLongOnly(Args, Exec);
    case LibcFunc::Fcntl:
    case LibcFunc::Fcntl64:
      return fcntl(Args, Exec);
    case LibcFunc::Sysconf:
      return sysconf(Args, Exec);
    case LibcFunc::Uname:
      return uname(Args, Exec);
    case LibcFunc::AssertFail:
      return assertFail(Args, Exec);
    case LibcFunc::Fseek:
      return fseek(Args, Exec);
    case LibcFunc::Fseeko:
      return fseeko(Args, Exec, /*Is64=*/false);
    case LibcFunc::Fseeko64:
      return fseeko(Args, Exec, /*Is64=*/true);
    case LibcFunc::Ftello:
      return ftello(Args, Exec, /*Is64=*/false);
    case LibcFunc::Ftello64:
      return ftello(Args, Exec, /*Is64=*/true);
    case LibcFunc::Ftell:
      return ftell(Args, Exec);
    case LibcFunc::Rewind:
      return rewind(Args, Exec);
    case LibcFunc::Setbuf:
      return setbuf(Args, Exec);
    case LibcFunc::Setvbuf:
      return setvbuf(Args, Exec);
    case LibcFunc::Freopen:
      return freopen(Args, Exec);
    case LibcFunc::Freopen64:
      return freopen(Args, Exec);
    case LibcFunc::Getline:
      return getline(Args, Exec);
    case LibcFunc::Getdelim:
      return getdelim(Args, Exec);
    case LibcFunc::Strtok:
      return strtok(Args, Exec);
    case LibcFunc::StrtokR:
      return strtokR(Args, Exec);
    case LibcFunc::Strcasecmp:
      return strcasecmp(Args, Exec);
    case LibcFunc::Strncasecmp:
      return strncasecmp(Args, Exec);
    case LibcFunc::Memmem:
      return memmem(Args, Exec);
    case LibcFunc::Memrchr:
      return memrchr(Args, Exec);
    case LibcFunc::Strsep:
      return strsep(Args, Exec);
    case LibcFunc::Rand:
      return rand(Args, Exec);
    case LibcFunc::Srand:
      return srand(Args, Exec);
    case LibcFunc::Random:
      return random(Args, Exec);
    case LibcFunc::Srandom:
      return srandom(Args, Exec);
    case LibcFunc::Abs:
      return abs(Args, Exec);
    case LibcFunc::Labs:
      return labs(Args, Exec);
    case LibcFunc::Llabs:
      return llabs(Args, Exec);
    case LibcFunc::AlignedAlloc:
      return alignedAlloc(Args, Exec);
    case LibcFunc::MallocUsableSize:
      return mallocUsableSize(Args, Exec);
    case LibcFunc::PosixMemalign:
      return posixMemalign(Args, Exec);
    case LibcFunc::Reallocarray:
      return reallocarray(Args, Exec);
    case LibcFunc::CtypeBLoc:
      return ctypeBLoc(Args, Exec);
    case LibcFunc::CtypeTolowerLoc:
      return ctypeTolowerLoc(Args, Exec);
    case LibcFunc::CtypeToupperLoc:
      return ctypeToupperLoc(Args, Exec);
    case LibcFunc::CtypeGetMbCurMax:
      return ctypeGetMbCurMax(Args, Exec);
    case LibcFunc::Tolower:
      return tolower(Args, Exec);
    case LibcFunc::Toupper:
      return toupper(Args, Exec);
    case LibcFunc::Isalpha:
      return ctypeTest(Args, Exec, CtypeAlphaBit);
    case LibcFunc::Isdigit:
      return ctypeTest(Args, Exec, CtypeDigitBit);
    case LibcFunc::Isspace:
      return ctypeTest(Args, Exec, CtypeSpaceBit);
    case LibcFunc::Isupper:
      return ctypeTest(Args, Exec, CtypeUpperBit);
    case LibcFunc::Islower:
      return ctypeTest(Args, Exec, CtypeLowerBit);
    case LibcFunc::Isalnum:
      return ctypeTest(Args, Exec, CtypeAlnumBit);
    case LibcFunc::Isxdigit:
      return ctypeTest(Args, Exec, CtypeXDigitBit);
    case LibcFunc::Ispunct:
      return ctypeTest(Args, Exec, CtypePunctBit);
    case LibcFunc::Isprint:
      return ctypeTest(Args, Exec, CtypePrintBit);
    case LibcFunc::Isgraph:
      return ctypeTest(Args, Exec, CtypeGraphBit);
    case LibcFunc::Iscntrl:
      return ctypeTest(Args, Exec, CtypeCntrlBit);
    case LibcFunc::Isblank:
      return ctypeTest(Args, Exec, CtypeBlankBit);
    case LibcFunc::Isascii:
      return isascii(Args, Exec);
    case LibcFunc::Toascii:
      return toascii(Args, Exec);
    case LibcFunc::Printf:
      return printf(Args, Exec);
    case LibcFunc::Fprintf:
      return fprintf(Args, Exec);
    case LibcFunc::Snprintf:
      return snprintf(Args, Exec);
    case LibcFunc::Sprintf:
      return sprintf(Args, Exec);
    case LibcFunc::Asprintf:
      return asprintf(Args, Exec);
    case LibcFunc::Fopen:
      return fopen(Args, Exec);
    case LibcFunc::Fopen64:
      return fopen(Args, Exec);
    case LibcFunc::Fdopen:
      return fdopen(Args, Exec);
    case LibcFunc::Fdopen64:
      return fdopen(Args, Exec);
    case LibcFunc::Tmpfile:
    case LibcFunc::Tmpfile64:
      return tmpfile(Args, Exec);
    case LibcFunc::Fclose:
      return fclose(Args, Exec);
    case LibcFunc::Fflush:
      return fflush(Args, Exec);
    case LibcFunc::Fileno:
      return fileno(Args, Exec);
    case LibcFunc::Fread:
      return fread(Args, Exec);
    case LibcFunc::Fgets:
      return fgets(Args, Exec);
    case LibcFunc::Fgetc:
      return fgetc(Args, Exec);
    case LibcFunc::Getc:
      return getc(Args, Exec);
    case LibcFunc::GetcUnlocked:
      return getc(Args, Exec);
    case LibcFunc::FgetcUnlocked:
      return fgetc(Args, Exec);
    case LibcFunc::Getchar:
      return getchar(Args, Exec);
    case LibcFunc::GetcharUnlocked:
      return getchar(Args, Exec);
    case LibcFunc::Feof:
      return feof(Args, Exec);
    case LibcFunc::Ferror:
      return ferror(Args, Exec);
    case LibcFunc::Clearerr:
      return clearerr(Args, Exec);
    case LibcFunc::Ungetc:
      return ungetc(Args, Exec);
    case LibcFunc::Puts:
      return puts(Args, Exec);
    case LibcFunc::Fputc:
      return fputc(Args, Exec);
    case LibcFunc::Putc:
      return putc(Args, Exec);
    case LibcFunc::PutcUnlocked:
      return putc(Args, Exec);
    case LibcFunc::FputcUnlocked:
      return fputc(Args, Exec);
    case LibcFunc::PutcharUnlocked:
      return putchar(Args, Exec);
    case LibcFunc::Fputs:
      return fputs(Args, Exec);
    case LibcFunc::Fwrite:
      return fwrite(Args, Exec);
    case LibcFunc::Putchar:
      return putchar(Args, Exec);
    }
    llvm_unreachable("unhandled libc function");
  }

  if (std::optional<AnyValue> Result = callStat(Callee, CB, Args, Exec))
    return Result;
  if (std::optional<AnyValue> Result = callDirent(Callee, CB, Args, Exec))
    return Result;
  if (std::optional<AnyValue> Result = callGlob(Callee, CB, Args, Exec))
    return Result;
  if (std::optional<AnyValue> Result = callMath(Callee, CB, Args, Exec))
    return Result;
  if (std::optional<AnyValue> Result = callPoll(Callee, CB, Args, Exec))
    return Result;
  if (std::optional<AnyValue> Result = callSocket(Callee, CB, Args, Exec))
    return Result;
  if (std::optional<AnyValue> Result = callTermios(Callee, CB, Args, Exec))
    return Result;
  if (std::optional<AnyValue> Result = callLocale(Callee, CB, Args, Exec))
    return Result;
  if (std::optional<AnyValue> Result = callRegex(Callee, CB, Args, Exec))
    return Result;
  if (std::optional<AnyValue> Result = callResource(Callee, CB, Args, Exec))
    return Result;
  if (std::optional<AnyValue> Result = callMisc(Callee, CB, Args, Exec))
    return Result;
  if (std::optional<AnyValue> Result = callUser(Callee, CB, Args, Exec))
    return Result;
  if (std::optional<AnyValue> Result = callSyslog(Callee, CB, Args, Exec))
    return Result;
  if (std::optional<AnyValue> Result = callEvent(Callee, CB, Args, Exec))
    return Result;
  if (std::optional<AnyValue> Result = callUio(Callee, CB, Args, Exec))
    return Result;
  if (std::optional<AnyValue> Result = callInet(Callee, CB, Args, Exec))
    return Result;
  if (std::optional<AnyValue> Result = callStdioVa(Callee, CB, Args, Exec))
    return Result;
  if (std::optional<AnyValue> Result = callUnistd(Callee, CB, Args, Exec))
    return Result;
  if (std::optional<AnyValue> Result = callScanf(Callee, CB, Args, Exec))
    return Result;
  if (std::optional<AnyValue> Result = callWide(Callee, CB, Args, Exec))
    return Result;
  if (std::optional<AnyValue> Result = callErr(Callee, CB, Args, Exec))
    return Result;
  if (std::optional<AnyValue> Result = callIpc(Callee, CB, Args, Exec))
    return Result;
  if (std::optional<AnyValue> Result = callMemory(Callee, CB, Args, Exec))
    return Result;
  if (std::optional<AnyValue> Result = callSignal(Callee, CB, Args, Exec))
    return Result;
  return std::nullopt;
}

} // namespace pllvm::ubi
