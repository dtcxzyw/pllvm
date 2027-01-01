// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/ErrorHandling.h"

#include <cstdio>
#include <cstring>
#include <optional>
#include <string>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

namespace {

enum class ErrFunc {
  Err,
  ErrX,
  Warn,
  WarnX,
  Error,
  ErrorAtLine,
  Setprogname,
  Getprogname,
  Strptime,
};

struct ErrProto {
  StringLiteral Name;
  ErrFunc Func;
  CType Return;
  ArrayRef<CType> Params;
  bool VarArg = false;
};

constexpr CType ErrParams[] = {CType::Int, CType::Ptr};
constexpr CType WarnParams[] = {CType::Ptr};
constexpr CType ErrorParams[] = {CType::Int, CType::Int, CType::Ptr};
constexpr CType ErrorAtLineParams[] = {CType::Int, CType::Int, CType::Ptr,
                                       CType::Int, CType::Ptr};
constexpr CType PrognameParams[] = {CType::Ptr};
constexpr CType StrptimeParams[] = {CType::Ptr, CType::Ptr, CType::Ptr};

constexpr ErrProto Protos[] = {
    {"err", ErrFunc::Err, CType::Void, ErrParams, true},
    {"errx", ErrFunc::ErrX, CType::Void, ErrParams, true},
    {"warn", ErrFunc::Warn, CType::Void, WarnParams, true},
    {"warnx", ErrFunc::WarnX, CType::Void, WarnParams, true},
    {"error", ErrFunc::Error, CType::Void, ErrorParams, true},
    {"error_at_line", ErrFunc::ErrorAtLine, CType::Void, ErrorAtLineParams,
     true},
    {"setprogname", ErrFunc::Setprogname, CType::Void, PrognameParams, false},
    {"getprogname", ErrFunc::Getprogname, CType::Ptr, {}, false},
    {"strptime", ErrFunc::Strptime, CType::Ptr, StrptimeParams, false},
};

/// Guest program name state. The interpreter runs one context at a time, but
/// keying by Context keeps separate executions in one process isolated.
struct ErrState {
  const Module *Module = nullptr;
  bool HasProgramName = false;
  std::string ProgramName;
  IntrusiveRefCntPtr<MemoryObject> ProgramNameObj;
};

/// The guest struct tm fields shared with the time shims: nine ints followed
/// by tm_gmtoff and tm_zone.
struct StrptimeTmLayout {
  CStructLayout Record;
  unsigned IntBits = 0;
  unsigned LongBits = 0;
};

} // namespace

static ArrayRef<CType> tmFieldTypes() {
  static constexpr CType Fields[] = {
      CType::Int, CType::Int, CType::Int, CType::Int,  CType::Int, CType::Int,
      CType::Int, CType::Int, CType::Int, CType::Long, CType::Ptr};
  return Fields;
}

static std::optional<StrptimeTmLayout> getTmLayout(const TargetABI &ABI) {
  std::optional<CStructLayout> Record = ABI.layout(tmFieldTypes());
  std::optional<CTypeInfo> IntInfo = ABI.getCType(CType::Int);
  std::optional<CTypeInfo> LongInfo = ABI.getCType(CType::Long);
  if (!Record || !IntInfo || !LongInfo)
    return std::nullopt;
  return StrptimeTmLayout{std::move(*Record),
                          static_cast<unsigned>(IntInfo->Size * 8),
                          static_cast<unsigned>(LongInfo->Size * 8)};
}

static const ErrProto *lookupErrProto(StringRef Name) {
  for (const ErrProto &Proto : Protos)
    if (Proto.Name == Name)
      return &Proto;
  return nullptr;
}

static bool matchesErrProto(const TargetABI &ABI, const ErrProto &Proto,
                            FunctionType *FT) {
  if (!ABI.matches(Proto.Return, FT->getReturnType()))
    return false;
  if (FT->isVarArg() != Proto.VarArg)
    return false;
  if (FT->getNumParams() != Proto.Params.size())
    return false;
  for (unsigned I = 0; I != Proto.Params.size(); ++I)
    if (!ABI.matches(Proto.Params[I], FT->getParamType(I)))
      return false;
  return true;
}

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

static ErrState &getErrState(Context &Ctx) {
  static DenseMap<Context *, ErrState> States;
  ErrState &State = States[&Ctx];
  if (State.Module != &Ctx.getModule()) {
    State = ErrState();
    State.Module = &Ctx.getModule();
  }
  return State;
}

/// Reads a program name global such as program_invocation_short_name or
/// __progname when the guest module defines one. Returns no name when the
/// global is absent or holds a null pointer.
static std::optional<std::string> readGuestProgramName(Context &Ctx,
                                                       ExecutorBase &Exec) {
  const DataLayout &DL = Ctx.getDataLayout();
  Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
  for (StringRef Name : {"program_invocation_short_name", "__progname"}) {
    GlobalVariable *GV = Ctx.getModule().getGlobalVariable(Name);
    if (!GV || GV->isDeclaration() || !GV->getValueType()->isPointerTy())
      continue;

    const MaterializedConstant *Global = Ctx.getConstantValue(GV);
    if (!Global || !Global->isPointer())
      continue;
    auto [Obj, Offset] =
        Exec.verifyMemAccess(Global->asPointer(), DL.getPointerSize(0),
                             DL.getPointerABIAlignment(0), /*IsStore=*/false);
    if (!Obj)
      continue;

    bool Undef = false;
    AnyValue Value = Ctx.load(*Obj, Offset, PtrTy, &Undef);
    if (Undef || !Value.isPointer() ||
        Value.asPointer().isNullPtr(0, Ctx.getDataLayout()))
      continue;
    std::optional<std::string> Text = Exec.readCString(Value.asPointer());
    if (Text)
      return Text;
  }
  return std::nullopt;
}

/// Returns the program name used by the err and error families. An explicit
/// setprogname value wins; otherwise a guest program_invocation_short_name
/// global is honored; the final fallback is the interpreter name.
static std::string effectiveProgramName(Context &Ctx, ExecutorBase &Exec,
                                        StringRef Fallback) {
  ErrState &State = getErrState(Ctx);
  if (State.HasProgramName)
    return State.ProgramName;
  if (std::optional<std::string> Guest = readGuestProgramName(Ctx, Exec))
    return std::move(*Guest);
  if (!Fallback.empty()) {
    size_t Slash = Fallback.find_last_of("/\\");
    if (Slash != StringRef::npos)
      Fallback = Fallback.substr(Slash + 1);
    if (!Fallback.empty())
      return Fallback.str();
  }
  return "pllvm";
}

static void writeErrMessage(StringRef ProgramName, StringRef Message,
                            bool WithErrno, int Errnum, StringRef FileName,
                            bool HasFile, unsigned Line) {
  if (HasFile)
    std::fprintf(stderr, "%s:%s:%u: ", ProgramName.str().c_str(),
                 FileName.str().c_str(), Line);
  else
    std::fprintf(stderr, "%s: ", ProgramName.str().c_str());
  std::fprintf(stderr, "%s", Message.str().c_str());
  if (WithErrno)
    std::fprintf(stderr, ": %s", std::strerror(Errnum));
  std::fputc('\n', stderr);
  std::fflush(stderr);
}

static char asciiToLower(char C) {
  return C >= 'A' && C <= 'Z' ? static_cast<char>(C - 'A' + 'a') : C;
}

static bool startsWithCI(StringRef Text, size_t Pos, StringRef Prefix) {
  if (Pos > Text.size() || Text.size() - Pos < Prefix.size())
    return false;
  for (size_t I = 0; I != Prefix.size(); ++I)
    if (asciiToLower(Text[Pos + I]) != asciiToLower(Prefix[I]))
      return false;
  return true;
}

static bool isSpace(char C) {
  return C == ' ' || C == '\t' || C == '\n' || C == '\v' || C == '\f' ||
         C == '\r';
}

static bool isDigit(char C) { return C >= '0' && C <= '9'; }

/// Reports immediate UB for a strptime conversion that POSIX does not define.
static bool checkStrptimeFormat(StringRef Format, ExecutorBase &Exec) {
  for (size_t I = 0; I != Format.size(); ++I) {
    if (Format[I] != '%')
      continue;
    if (++I == Format.size()) {
      Exec.reportImmediateUB() << "strptime: format string ends with '%'.";
      return false;
    }

    while (I != Format.size() && StringRef("-_0^#").contains(Format[I]))
      ++I;
    while (I != Format.size() && isDigit(Format[I]))
      ++I;
    if (I == Format.size()) {
      Exec.reportImmediateUB()
          << "strptime: format string ends before a conversion.";
      return false;
    }

    char Conversion = Format[I];
    if (Conversion == 'E' || Conversion == 'O') {
      char Modifier = Conversion;
      if (++I == Format.size()) {
        Exec.reportImmediateUB()
            << "strptime: format string ends after '%" << Modifier << "'.";
        return false;
      }
      Conversion = Format[I];
      StringRef Allowed =
          Modifier == 'E' ? StringRef("cCxXyY") : StringRef("deHImMSuUVwWy");
      if (Allowed.contains(Conversion))
        continue;
      Exec.reportImmediateUB() << "strptime: invalid conversion specifier '%"
                               << Modifier << Conversion << "'.";
      return false;
    }

    if (StringRef("aAbBcCdDeFgGhHIjmMnprRStTuUVwWxXyYzZ%").contains(Conversion))
      continue;
    if (Conversion == 'k' || Conversion == 'l' || Conversion == 's' ||
        Conversion == 'P' || Conversion == '+')
      continue;

    Exec.reportImmediateUB()
        << "strptime: invalid conversion specifier '%" << Conversion << "'.";
    return false;
  }
  return true;
}

static void skipSpace(StringRef Text, size_t &Pos) {
  while (Pos < Text.size() && isSpace(Text[Pos]))
    ++Pos;
}

/// Parses an unsigned decimal number of at most MaxDigits digits.
static bool parseNumber(StringRef Text, size_t &Pos, unsigned MaxDigits,
                        unsigned &Value) {
  skipSpace(Text, Pos);
  size_t Start = Pos;
  unsigned Result = 0;
  unsigned Digits = 0;
  while (Pos < Text.size() && Digits != MaxDigits && isDigit(Text[Pos])) {
    Result = Result * 10 + static_cast<unsigned>(Text[Pos] - '0');
    ++Pos;
    ++Digits;
  }
  if (Digits == 0) {
    Pos = Start;
    return false;
  }
  Value = Result;
  return true;
}

namespace {
struct ParsedTm {
  int Sec = 0;
  int Min = 0;
  int Hour = 0;
  int Mday = 0;
  int Mon = 0;
  int Year = 0;
  int Wday = 0;
  int Yday = 0;
  int Isdst = 0;
  long Gmtoff = 0;
  bool HasYear = false;
  bool HasMon = false;
  bool HasMday = false;
  bool HasWday = false;
  bool HasYday = false;
  bool HasAmPm = false;
  bool IsPM = false;
};
} // namespace

/// Returns the number of days since 1970-01-01 for a proleptic Gregorian date.
static int64_t daysFromCivil(int Year, unsigned Month, unsigned Day) {
  Year -= Month <= 2;
  const int64_t Era = (Year >= 0 ? Year : Year - 399) / 400;
  const unsigned Yoe = static_cast<unsigned>(Year - Era * 400);
  const unsigned Doy = (153 * (Month + (Month > 2 ? -3 : 9)) + 2) / 5 + Day - 1;
  const unsigned Doe = Yoe * 365 + Yoe / 4 - Yoe / 100 + Doy;
  return Era * 146097 + static_cast<int64_t>(Doe) - 719468;
}

static int weekdayFromDays(int64_t Days) {
  // 1970-01-01 was a Thursday.
  int64_t Wday = (Days + 4) % 7;
  if (Wday < 0)
    Wday += 7;
  return static_cast<int>(Wday);
}

static std::optional<unsigned> matchMonth(StringRef Text, size_t &Pos,
                                          bool Full) {
  static constexpr StringLiteral Short[] = {"Jan", "Feb", "Mar", "Apr",
                                            "May", "Jun", "Jul", "Aug",
                                            "Sep", "Oct", "Nov", "Dec"};
  static constexpr StringLiteral Long[] = {
      "January", "February", "March",     "April",   "May",      "June",
      "July",    "August",   "September", "October", "November", "December"};
  for (unsigned I = 0; I != 12; ++I) {
    StringRef Name = Full ? StringRef(Long[I]) : StringRef(Short[I]);
    if (startsWithCI(Text, Pos, Name)) {
      Pos += Name.size();
      return I;
    }
  }
  return std::nullopt;
}

static std::optional<unsigned> matchWeekday(StringRef Text, size_t &Pos,
                                            bool Full) {
  static constexpr StringLiteral Short[] = {"Sun", "Mon", "Tue", "Wed",
                                            "Thu", "Fri", "Sat"};
  static constexpr StringLiteral Long[] = {"Sunday",    "Monday",   "Tuesday",
                                           "Wednesday", "Thursday", "Friday",
                                           "Saturday"};
  for (unsigned I = 0; I != 7; ++I) {
    StringRef Name = Full ? StringRef(Long[I]) : StringRef(Short[I]);
    if (startsWithCI(Text, Pos, Name)) {
      Pos += Name.size();
      return I;
    }
  }
  return std::nullopt;
}

/// Parses Text according to Format into the C-locale struct tm fields. Returns
/// the number of consumed input bytes, or std::nullopt when the input does not
/// match the format.
static std::optional<size_t> parseStrptime(StringRef Text, StringRef Format,
                                           ParsedTm &Result) {
  size_t Pos = 0;
  size_t FmtPos = 0;
  while (FmtPos != Format.size()) {
    char C = Format[FmtPos++];
    if (C != '%') {
      if (isSpace(C)) {
        skipSpace(Text, Pos);
        continue;
      }
      if (Pos == Text.size() || Text[Pos] != C)
        return std::nullopt;
      ++Pos;
      continue;
    }

    if (FmtPos == Format.size())
      return std::nullopt;
    char Directive = Format[FmtPos++];
    unsigned Value = 0;
    switch (Directive) {
    case 'Y':
      if (!parseNumber(Text, Pos, 4, Value))
        return std::nullopt;
      Result.Year = static_cast<int>(Value);
      Result.HasYear = true;
      break;
    case 'm':
      if (!parseNumber(Text, Pos, 2, Value) || Value < 1 || Value > 12)
        return std::nullopt;
      Result.Mon = static_cast<int>(Value) - 1;
      Result.HasMon = true;
      break;
    case 'd':
    case 'e':
      if (!parseNumber(Text, Pos, 2, Value) || Value < 1 || Value > 31)
        return std::nullopt;
      Result.Mday = static_cast<int>(Value);
      Result.HasMday = true;
      break;
    case 'H':
      if (!parseNumber(Text, Pos, 2, Value) || Value > 23)
        return std::nullopt;
      Result.Hour = static_cast<int>(Value);
      break;
    case 'M':
      if (!parseNumber(Text, Pos, 2, Value) || Value > 59)
        return std::nullopt;
      Result.Min = static_cast<int>(Value);
      break;
    case 'S':
      if (!parseNumber(Text, Pos, 2, Value) || Value > 60)
        return std::nullopt;
      Result.Sec = static_cast<int>(Value);
      break;
    case 'j':
      if (!parseNumber(Text, Pos, 3, Value) || Value < 1 || Value > 366)
        return std::nullopt;
      Result.Yday = static_cast<int>(Value) - 1;
      Result.HasYday = true;
      break;
    case 'w':
      if (!parseNumber(Text, Pos, 1, Value) || Value > 6)
        return std::nullopt;
      Result.Wday = static_cast<int>(Value);
      Result.HasWday = true;
      break;
    case 'b':
    case 'B': {
      std::optional<unsigned> Month = matchMonth(Text, Pos, /*Full=*/true);
      if (!Month)
        Month = matchMonth(Text, Pos, /*Full=*/false);
      if (!Month)
        return std::nullopt;
      Result.Mon = static_cast<int>(*Month);
      Result.HasMon = true;
      break;
    }
    case 'a':
    case 'A': {
      std::optional<unsigned> Wday = matchWeekday(Text, Pos, /*Full=*/true);
      if (!Wday)
        Wday = matchWeekday(Text, Pos, /*Full=*/false);
      if (!Wday)
        return std::nullopt;
      Result.Wday = static_cast<int>(*Wday);
      Result.HasWday = true;
      break;
    }
    case 'p':
      skipSpace(Text, Pos);
      Result.HasAmPm = true;
      if (startsWithCI(Text, Pos, "PM")) {
        Pos += 2;
        Result.IsPM = true;
      } else if (startsWithCI(Text, Pos, "AM")) {
        Pos += 2;
      } else {
        return std::nullopt;
      }
      break;
    case 'n':
    case 't':
      skipSpace(Text, Pos);
      break;
    case '%':
      if (Pos == Text.size() || Text[Pos] != '%')
        return std::nullopt;
      ++Pos;
      break;
    default:
      return std::nullopt;
    }
  }

  if (Result.HasAmPm) {
    if (Result.IsPM && Result.Hour < 12)
      Result.Hour += 12;
    else if (!Result.IsPM && Result.Hour == 12)
      Result.Hour = 0;
  }

  if (Result.HasYear && Result.HasMon && Result.HasMday) {
    int64_t Days =
        daysFromCivil(Result.Year, static_cast<unsigned>(Result.Mon + 1),
                      static_cast<unsigned>(Result.Mday));
    if (!Result.HasYday) {
      int64_t YearStart = daysFromCivil(Result.Year, 1, 1);
      Result.Yday = static_cast<int>(Days - YearStart);
      Result.HasYday = true;
    }
    if (!Result.HasWday) {
      Result.Wday = weekdayFromDays(Days);
      Result.HasWday = true;
    }
  } else if (Result.HasYear && Result.HasYday && !Result.HasWday) {
    Result.Wday =
        weekdayFromDays(daysFromCivil(Result.Year, 1, 1) + Result.Yday);
    Result.HasWday = true;
  }
  return Pos;
}

static void storeStrptimeTm(Context &Ctx, MemoryObject &Obj, uint64_t Offset,
                            const StrptimeTmLayout &Layout,
                            const ParsedTm &Value) {
  Type *IntTy = Type::getIntNTy(Ctx.getContext(), Layout.IntBits);
  const int Fields[9] = {
      Value.Sec,  Value.Min,  Value.Hour,
      Value.Mday, Value.Mon,  Value.HasYear ? Value.Year - 1900 : 0,
      Value.Wday, Value.Yday, Value.Isdst};
  for (unsigned I = 0; I != 9; ++I)
    Ctx.store(Obj, Offset + Layout.Record.Fields[I].Offset,
              AnyValue(APInt(Layout.IntBits, static_cast<uint64_t>(Fields[I]),
                             /*isSigned=*/true)),
              IntTy);

  Type *LongTy = Type::getIntNTy(Ctx.getContext(), Layout.LongBits);
  Ctx.store(Obj, Offset + Layout.Record.Fields[9].Offset,
            AnyValue(APInt(Layout.LongBits, static_cast<uint64_t>(Value.Gmtoff),
                           /*isSigned=*/true)),
            LongTy);

  Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
  Ctx.store(Obj, Offset + Layout.Record.Fields[10].Offset,
            AnyValue::getNullValue(Ctx, PtrTy), PtrTy);
}

std::optional<AnyValue> Libc::callErr(Function &Callee, CallBase &CB,
                                      ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  const ErrProto *Proto = lookupErrProto(Callee.getName());
  if (!Proto)
    return std::nullopt;

  FunctionType *FT = Callee.getFunctionType();
  if (!ABI || !matchesErrProto(*ABI, *Proto, FT) ||
      !matchesErrProto(*ABI, *Proto, CB.getFunctionType()) ||
      Args.size() != CB.arg_size())
    return std::nullopt;
  if (Proto->VarArg ? Args.size() < Proto->Params.size()
                    : Args.size() != Proto->Params.size())
    return std::nullopt;

  if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
    return Poison;

  switch (Proto->Func) {
  case ErrFunc::Err:
  case ErrFunc::ErrX:
  case ErrFunc::Warn:
  case ErrFunc::WarnX: {
    bool IsErr = Proto->Func == ErrFunc::Err || Proto->Func == ErrFunc::ErrX;
    bool WithErrno =
        Proto->Func == ErrFunc::Err || Proto->Func == ErrFunc::Warn;
    unsigned FormatArg = IsErr ? 1 : 0;
    if (!checkNonNullPointer(Args[FormatArg], Proto->Name, "format", Exec, Ctx))
      return AnyValue::poison();
    std::string Message;
    if (!formatMessage(Args, FormatArg, Exec, Message))
      return AnyValue::poison();

    int Status =
        IsErr ? static_cast<int>(Args[0].asInteger().getSExtValue()) : 0;
    writeErrMessage(effectiveProgramName(Ctx, Exec, ProgramName), Message,
                    WithErrno, getErrno(), StringRef(), false, 0);
    if (IsErr)
      Exec.requestProgramExit(ProgramExitInfo::ProgramExitKind::Exited,
                              static_cast<uint64_t>(Status));
    return AnyValue();
  }

  case ErrFunc::Error:
  case ErrFunc::ErrorAtLine: {
    bool AtLine = Proto->Func == ErrFunc::ErrorAtLine;
    int Status = static_cast<int>(Args[0].asInteger().getSExtValue());
    int Errnum = static_cast<int>(Args[1].asInteger().getSExtValue());
    unsigned FormatArg = AtLine ? 4 : 2;
    if (!checkNonNullPointer(Args[FormatArg], Proto->Name, "format", Exec, Ctx))
      return AnyValue::poison();

    std::optional<std::string> FileName;
    unsigned Line = 0;
    if (AtLine) {
      if (!Args[2].asPointer().isNullPtr(0, Ctx.getDataLayout())) {
        FileName = Exec.readCString(Args[2].asPointer());
        if (!FileName)
          return AnyValue::poison();
      }
      Line = static_cast<unsigned>(Args[3].asInteger().getZExtValue());
    }

    std::string Message;
    if (!formatMessage(Args, FormatArg, Exec, Message))
      return AnyValue::poison();

    writeErrMessage(effectiveProgramName(Ctx, Exec, ProgramName), Message,
                    Errnum != 0, Errnum,
                    FileName ? StringRef(*FileName) : StringRef(),
                    FileName.has_value(), Line);
    if (Status != 0)
      Exec.requestProgramExit(ProgramExitInfo::ProgramExitKind::Exited,
                              static_cast<uint64_t>(Status));
    return AnyValue();
  }

  case ErrFunc::Setprogname: {
    ErrState &State = getErrState(Ctx);
    std::string Name;
    if (!Args[0].asPointer().isNullPtr(0, Ctx.getDataLayout())) {
      std::optional<std::string> GuestName =
          Exec.readCString(Args[0].asPointer());
      if (!GuestName)
        return AnyValue::poison();
      Name = std::move(*GuestName);
    }

    auto Obj = allocateString("progname", Name);
    if (!Obj) {
      consumeError(Obj.takeError());
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    State.HasProgramName = true;
    State.ProgramName = std::move(Name);
    State.ProgramNameObj = std::move(*Obj);
    return AnyValue();
  }

  case ErrFunc::Getprogname: {
    ErrState &State = getErrState(Ctx);
    if (State.ProgramNameObj)
      return AnyValue(Ctx.deriveFromMemoryObject(State.ProgramNameObj));

    auto Obj = allocateString("progname",
                              effectiveProgramName(Ctx, Exec, ProgramName));
    if (!Obj) {
      consumeError(Obj.takeError());
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    State.ProgramNameObj = std::move(*Obj);
    return AnyValue(Ctx.deriveFromMemoryObject(State.ProgramNameObj));
  }

  case ErrFunc::Strptime: {
    std::optional<StrptimeTmLayout> Layout =
        ABI ? getTmLayout(*ABI) : std::nullopt;
    if (!Layout) {
      Exec.reportError() << "strptime: unsupported target ABI.";
      return AnyValue::poison();
    }

    if (!checkNonNullPointer(Args[0], "strptime", "input", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "strptime", "format", Exec, Ctx) ||
        !checkNonNullPointer(Args[2], "strptime", "result", Exec, Ctx))
      return AnyValue::poison();

    std::optional<std::string> Text = Exec.readCString(Args[0].asPointer());
    auto Format = Exec.readCString(Args[1].asPointer());
    if (!Text || !Format)
      return AnyValue::poison();
    if (!checkStrptimeFormat(*Format, Exec))
      return AnyValue::poison();

    auto [Obj, Offset] = Exec.verifyMemAccess(
        Args[2].asPointer(), Layout->Record.Size, Align(Layout->Record.Align),
        /*IsStore=*/true);
    if (!Obj)
      return AnyValue::poison();

    ParsedTm Value;
    std::optional<size_t> Consumed = parseStrptime(*Text, *Format, Value);
    if (!Consumed)
      return nullPointer();

    storeStrptimeTm(Ctx, *Obj, Offset, *Layout, Value);
    return addToPointer(Args[0].asPointer(), *Consumed);
  }
  }
  llvm_unreachable("unhandled err function");
}

} // namespace pllvm::ubi
