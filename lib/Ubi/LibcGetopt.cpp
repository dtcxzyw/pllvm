// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

namespace {

enum class Ordering { Permute, RequireOrder, ReturnInOrder };

/// The argument shape that an optstring entry or a struct option declares.
enum class OptionArgument { None, Required, Optional };

/// The result of searching the long option table for a name.
struct LongLookup {
  enum class Status { NotFound, Found, Ambiguous };
  Status Result = Status::NotFound;
  uint64_t Index = 0;
  SmallVector<std::string, 4> Candidates;
};

/// Holds the state shared by getopt, getopt_long, and getopt_long_only.
///
/// The public optarg, optind, opterr, and optopt globals are read and written
/// through guest memory when the module declares them. The integer fallbacks
/// keep the scan state when a program only uses the return value and never
/// references those globals. GetoptNext points at the next character of an
/// active short option cluster; its presence also distinguishes an in-progress
/// scan from a fresh one.
class GetoptSession {
public:
  GetoptSession(Context &Ctx, ExecutorBase &Exec, std::optional<Pointer> &Next,
                int &FallbackOptInd, int &FallbackOptErr, int &FallbackOptOpt,
                StringRef Function, bool HasLong, bool LongOnly)
      : Ctx(Ctx), Exec(Exec), Next(Next), FallbackOptInd(FallbackOptInd),
        FallbackOptErr(FallbackOptErr), FallbackOptOpt(FallbackOptOpt),
        Function(Function), HasLong(HasLong), LongOnly(LongOnly) {
    const DataLayout &DL = Ctx.getDataLayout();
    PtrSize = DL.getPointerSize(0);
    PtrAlign = DL.getPointerABIAlignment(0);
    PtrTy = PointerType::get(Ctx.getContext(), 0);
    IntTy = Type::getInt32Ty(Ctx.getContext());
    IntAlign = DL.getABITypeAlign(IntTy);
    if (HasLong) {
      Type *Fields[] = {PtrTy, IntTy, PtrTy, IntTy};
      auto *OptionTy =
          StructType::get(Ctx.getContext(), ArrayRef<Type *>(Fields));
      const StructLayout *Layout = DL.getStructLayout(OptionTy);
      NameOffset = Layout->getElementOffset(0);
      HasArgOffset = Layout->getElementOffset(1);
      FlagOffset = Layout->getElementOffset(2);
      ValOffset = Layout->getElementOffset(3);
      OptionSize = Layout->getSizeInBytes();
    }
  }

  std::optional<AnyValue> run(ArrayRef<AnyValue> Args) {
    if (Args.size() < 3)
      return std::nullopt;

    int64_t RawArgc = Args[0].asInteger().getSExtValue();
    if (RawArgc < 0) {
      Exec.reportImmediateUB() << Function << ": negative argc.";
      return AnyValue::poison();
    }
    Argc = static_cast<int>(RawArgc);

    if (!checkNonNullPointer(Args[2], Function, "optstring", Exec, Ctx))
      return AnyValue::poison();

    Argv = Args[1];
    if (Argc > 0) {
      if (!checkNonNullPointer(Argv, Function, "argv", Exec, Ctx))
        return AnyValue::poison();
      if (!validateArgv())
        return AnyValue::poison();
    }

    LongOpts = Args.size() > 3 ? Args[3] : nullPointer();
    if (HasLong && !isNull(LongOpts) && !validateLongOpts())
      return AnyValue::poison();

    if (HasLong && Args.size() > 4 && !isNull(Args[4])) {
      LongIndex = Args[4];
      if (!validateLongIndex())
        return AnyValue::poison();
    }

    if (Argc < 1)
      return intValue(-1);

    auto Spec = Exec.readCString(Args[2].asPointer());
    if (!Spec)
      return AnyValue::poison();
    OptString = *Spec;

    size_t Pos = 0;
    if (Pos < OptString.size() && OptString[Pos] == '-') {
      Order = Ordering::ReturnInOrder;
      ++Pos;
    } else if (Pos < OptString.size() && OptString[Pos] == '+') {
      Order = Ordering::RequireOrder;
      ++Pos;
    } else {
      Order = Ordering::Permute;
    }
    if (Pos < OptString.size() && OptString[Pos] == ':') {
      LeadingColon = true;
      ++Pos;
    }
    SpecStart = Pos;

    OptInd = readGlobalInt("optind", FallbackOptInd);
    Opterr = readGlobalInt("opterr", FallbackOptErr);
    OptOpt = readGlobalInt("optopt", FallbackOptOpt);
    OptArg = nullPointer();
    if (!Valid)
      return AnyValue::poison();

    if (OptInd == 0)
      Next.reset();
    if (OptInd < 1)
      OptInd = 1;

    for (;;) {
      if (!Next) {
        if (OptInd >= Argc) {
          if (Order == Ordering::Permute)
            finishPermutation();
          return finish(-1);
        }
        auto Item = loadArgvItem(OptInd);
        if (!Item)
          return AnyValue::poison();
        auto Text = Exec.readCString(Item->asPointer());
        if (!Text)
          return AnyValue::poison();

        if (*Text == "--") {
          ++OptInd;
          Next.reset();
          if (Order == Ordering::Permute)
            finishPermutation();
          return finish(-1);
        }
        if (Text->size() < 2 || (*Text)[0] != '-') {
          if (Order == Ordering::RequireOrder)
            return finish(-1);
          if (Order == Ordering::ReturnInOrder) {
            OptArg = *Item;
            ++OptInd;
            return finish(1);
          }
          ++OptInd;
          continue;
        }

        bool TryLong = false;
        if (HasLong && !isNull(LongOpts)) {
          if ((*Text)[1] == '-')
            TryLong = true;
          else if (LongOnly &&
                   (Text->size() > 2 ||
                    !findShortOption(static_cast<unsigned char>((*Text)[1]))))
            TryLong = true;
        }
        if (TryLong) {
          LongOutcome Outcome = processLong(*Text, *Item);
          if (!Valid)
            return AnyValue::poison();
          if (!Outcome.Fallback)
            return finish(Outcome.Value);
        }
        Next = addToPointer(Item->asPointer(), 1).asPointer();
      }

      auto Byte = loadByte(*Next);
      if (!Byte)
        return AnyValue::poison();
      if (*Byte == 0) {
        Next.reset();
        ++OptInd;
        continue;
      }

      unsigned char Option = *Byte;
      Next = addToPointer(*Next, 1).asPointer();
      auto Following = loadByte(*Next);
      if (!Following)
        return AnyValue::poison();
      bool AtEnd = *Following == 0;
      if (AtEnd) {
        Next.reset();
        ++OptInd;
      }

      auto Kind = findShortOption(Option);
      if (!Kind) {
        OptOpt = Option;
        printError("invalid option -- '%c'", Option);
        return finish('?');
      }

      switch (*Kind) {
      case OptionArgument::None:
        OptArg = nullPointer();
        break;
      case OptionArgument::Required:
        if (!AtEnd) {
          OptArg = AnyValue(*Next);
          Next.reset();
          ++OptInd;
        } else if (OptInd < Argc) {
          auto Value = loadArgvItem(OptInd);
          if (!Value)
            return AnyValue::poison();
          OptArg = *Value;
          ++OptInd;
        } else {
          OptOpt = Option;
          printError("option requires an argument -- '%c'", Option);
          return finish(LeadingColon ? ':' : '?');
        }
        break;
      case OptionArgument::Optional:
        if (!AtEnd) {
          OptArg = AnyValue(*Next);
          Next.reset();
          ++OptInd;
        }
        break;
      }
      return finish(static_cast<unsigned char>(Option));
    }
  }

private:
  struct LongFields {
    int HasArg = 0;
    int Val = 0;
    std::optional<AnyValue> Flag;
  };

  struct LongOutcome {
    bool Fallback = false;
    int Value = '?';
  };

  enum class EntryStatus { Terminator, Name, Error };

  AnyValue addToPointer(const Pointer &Ptr, uint64_t Offset) const {
    APInt Address = Ptr.address() + APInt(Ptr.address().getBitWidth(), Offset);
    return AnyValue(Ptr.getWithNewAddr(Address));
  }

  AnyValue nullPointer() const { return AnyValue::getNullValue(Ctx, PtrTy); }

  AnyValue intValue(int Value) const {
    return AnyValue(APInt(IntTy->getIntegerBitWidth(),
                          static_cast<uint64_t>(static_cast<int64_t>(Value)),
                          true));
  }

  bool isNull(const AnyValue &Value) const {
    return Value.asPointer().isNullPtr(0, Ctx.getDataLayout());
  }

  std::optional<AnyValue> loadPointerAt(const AnyValue &Addr) {
    auto [Obj, Offset] =
        Exec.verifyMemAccess(Addr.asPointer(), PtrSize, PtrAlign, false);
    if (!Obj) {
      Valid = false;
      return std::nullopt;
    }
    bool Undefined = false;
    AnyValue Value = Ctx.load(*Obj, Offset, PtrTy, &Undefined);
    if (Undefined || !Value.isPointer()) {
      Exec.reportImmediateUB() << "getopt: read of uninitialized pointer.";
      Valid = false;
      return std::nullopt;
    }
    return Value;
  }

  bool storePointerAt(const AnyValue &Addr, const AnyValue &Value) {
    auto [Obj, Offset] =
        Exec.verifyMemAccess(Addr.asPointer(), PtrSize, PtrAlign, true);
    if (!Obj) {
      Valid = false;
      return false;
    }
    Ctx.store(*Obj, Offset, Value, PtrTy);
    return true;
  }

  std::optional<uint8_t> loadByte(const Pointer &Ptr) {
    auto [Obj, Offset] = Exec.verifyMemAccess(Ptr, 1, Align(1), false);
    if (!Obj) {
      Valid = false;
      return std::nullopt;
    }
    bool Undefined = false;
    AnyValue Value =
        Ctx.load(*Obj, Offset, Type::getInt8Ty(Ctx.getContext()), &Undefined);
    if (Undefined || !Value.isInteger()) {
      Exec.reportImmediateUB() << "getopt: read of uninitialized byte.";
      Valid = false;
      return std::nullopt;
    }
    return static_cast<uint8_t>(Value.asInteger().getZExtValue());
  }

  std::optional<int> loadIntAt(const AnyValue &Addr) {
    auto [Obj, Offset] = Exec.verifyMemAccess(
        Addr.asPointer(), IntTy->getIntegerBitWidth() / 8, IntAlign, false);
    if (!Obj) {
      Valid = false;
      return std::nullopt;
    }
    bool Undefined = false;
    AnyValue Value = Ctx.load(*Obj, Offset, IntTy, &Undefined);
    if (Undefined || !Value.isInteger()) {
      Exec.reportImmediateUB() << "getopt: read of uninitialized integer.";
      Valid = false;
      return std::nullopt;
    }
    return static_cast<int>(Value.asInteger().getSExtValue());
  }

  bool storeIntAt(const AnyValue &Addr, int Value) {
    auto [Obj, Offset] = Exec.verifyMemAccess(
        Addr.asPointer(), IntTy->getIntegerBitWidth() / 8, IntAlign, true);
    if (!Obj) {
      Valid = false;
      return false;
    }
    Ctx.store(*Obj, Offset, intValue(Value), IntTy);
    return true;
  }

  std::optional<AnyValue> loadArgvItem(uint64_t Index) {
    return loadPointerAt(addToPointer(Argv.asPointer(), Index * PtrSize));
  }

  bool storeArgvItem(uint64_t Index, const AnyValue &Value) {
    return storePointerAt(addToPointer(Argv.asPointer(), Index * PtrSize),
                          Value);
  }

  /// Validates every argv element up to the null terminator. A null element
  /// before argc is invalid because the scan would read it as a string.
  bool validateArgv() {
    uint64_t ArgcValue = static_cast<uint64_t>(Argc);
    for (uint64_t I = 0;; ++I) {
      auto Item = loadArgvItem(I);
      if (!Item)
        return false;
      if (isNull(*Item)) {
        if (I >= ArgcValue)
          return true;
        Exec.reportImmediateUB()
            << Function << ": null argv[" << I << "] pointer.";
        return false;
      }
      if (!Exec.readCString(Item->asPointer()))
        return false;
    }
  }

  /// Validates every long option before the terminator. Only the name and
  /// has_arg fields are read; a null name ends the table.
  bool validateLongOpts() {
    for (uint64_t Index = 0;; ++Index) {
      AnyValue Base = addToPointer(LongOpts.asPointer(), Index * OptionSize);
      auto NamePtr = loadPointerAt(addToPointer(Base.asPointer(), NameOffset));
      if (!NamePtr)
        return false;
      if (isNull(*NamePtr))
        return true;
      std::optional<std::string> EntryName =
          Exec.readCString(NamePtr->asPointer());
      if (!EntryName)
        return false;
      auto HasArg = loadIntAt(addToPointer(Base.asPointer(), HasArgOffset));
      if (!HasArg)
        return false;
      if (*HasArg >= 0 && *HasArg <= 2)
        continue;
      Exec.reportImmediateUB()
          << Function << ": long option '" << *EntryName
          << "' has invalid has_arg value " << *HasArg << ".";
      return false;
    }
  }

  /// Checks that a non-null longindex can receive the option index.
  bool validateLongIndex() {
    auto [Obj, Offset] = Exec.verifyMemAccess(
        LongIndex->asPointer(), IntTy->getIntegerBitWidth() / 8, IntAlign,
        /*IsStore=*/true);
    (void)Offset;
    return Obj != nullptr;
  }

  std::optional<AnyValue> globalAddress(StringRef Name) {
    GlobalVariable *GV = Ctx.getModule().getGlobalVariable(Name);
    if (!GV)
      return std::nullopt;
    const MaterializedConstant *Value = Ctx.getConstantValue(GV);
    if (!Value || !Value->isPointer()) {
      Exec.reportImmediateUB()
          << "getopt: cannot resolve libc global '" << Name << "'.";
      Valid = false;
      return std::nullopt;
    }
    return AnyValue(Value->asPointer());
  }

  int readGlobalInt(StringRef Name, int &Fallback) {
    auto Addr = globalAddress(Name);
    if (!Addr)
      return Fallback;
    auto Value = loadIntAt(*Addr);
    return Value ? *Value : Fallback;
  }

  void writeGlobalInt(StringRef Name, int Value, int &Fallback) {
    Fallback = Value;
    auto Addr = globalAddress(Name);
    if (!Addr)
      return;
    storeIntAt(*Addr, Value);
  }

  void writeGlobalPointer(StringRef Name, const AnyValue &Value) {
    auto Addr = globalAddress(Name);
    if (!Addr)
      return;
    storePointerAt(*Addr, Value);
  }

  bool printErrors() const { return Opterr != 0 && !LeadingColon; }

  const char *programName() {
    if (!ProgramNameLoaded) {
      ProgramNameLoaded = true;
      if (Argc > 0) {
        auto Item = loadArgvItem(0);
        if (Item) {
          auto Text = Exec.readCString(Item->asPointer());
          if (Text)
            ProgramName = *Text;
        }
      }
    }
    return ProgramName.empty() ? "pllvm" : ProgramName.c_str();
  }

  void printError(const char *Format, ...) {
    if (!printErrors())
      return;
    std::fprintf(stderr, "%s: ", programName());
    va_list Args;
    va_start(Args, Format);
    std::vfprintf(stderr, Format, Args);
    va_end(Args);
    std::fputc('\n', stderr);
    std::fflush(stderr);
  }

  std::optional<OptionArgument> findShortOption(unsigned char Option) const {
    for (size_t I = SpecStart; I < OptString.size(); ++I) {
      if (static_cast<unsigned char>(OptString[I]) != Option)
        continue;
      if (I + 1 == OptString.size() || OptString[I + 1] != ':')
        return OptionArgument::None;
      if (I + 2 < OptString.size() && OptString[I + 2] == ':')
        return OptionArgument::Optional;
      return OptionArgument::Required;
    }
    return std::nullopt;
  }

  /// Reads the name of long option table entry \p Index. A null name pointer
  /// terminates the table.
  EntryStatus readLongName(uint64_t Index, std::string &Name) {
    AnyValue Base = addToPointer(LongOpts.asPointer(), Index * OptionSize);
    auto Slot = loadPointerAt(addToPointer(Base.asPointer(), NameOffset));
    if (!Slot)
      return EntryStatus::Error;
    if (isNull(*Slot))
      return EntryStatus::Terminator;
    auto Text = Exec.readCString(Slot->asPointer());
    if (!Text) {
      Valid = false;
      return EntryStatus::Error;
    }
    Name = std::move(*Text);
    return EntryStatus::Name;
  }

  std::optional<LongFields> loadLongFields(uint64_t Index) {
    AnyValue Base = addToPointer(LongOpts.asPointer(), Index * OptionSize);
    auto HasArg = loadIntAt(addToPointer(Base.asPointer(), HasArgOffset));
    if (!HasArg)
      return std::nullopt;
    auto Flag = loadPointerAt(addToPointer(Base.asPointer(), FlagOffset));
    if (!Flag)
      return std::nullopt;
    auto Val = loadIntAt(addToPointer(Base.asPointer(), ValOffset));
    if (!Val)
      return std::nullopt;
    LongFields Fields;
    Fields.HasArg = *HasArg;
    if (!isNull(*Flag))
      Fields.Flag = *Flag;
    Fields.Val = *Val;
    return Fields;
  }

  static bool sameFlag(const std::optional<AnyValue> &A,
                       const std::optional<AnyValue> &B) {
    if (A.has_value() != B.has_value())
      return false;
    if (!A)
      return true;
    return A->asPointer().address() == B->asPointer().address();
  }

  LongLookup findLongOption(StringRef Name) {
    LongLookup Lookup;
    if (!HasLong || Name.empty())
      return Lookup;
    if (isNull(LongOpts))
      return Lookup;

    for (uint64_t Index = 0;; ++Index) {
      std::string EntryName;
      EntryStatus Status = readLongName(Index, EntryName);
      if (Status == EntryStatus::Error)
        return Lookup;
      if (Status == EntryStatus::Terminator)
        break;
      if (EntryName == Name) {
        Lookup.Result = LongLookup::Status::Found;
        Lookup.Index = Index;
        return Lookup;
      }
    }

    std::optional<LongFields> FirstFields;
    bool Ambiguous = false;
    for (uint64_t Index = 0;; ++Index) {
      std::string EntryName;
      EntryStatus Status = readLongName(Index, EntryName);
      if (Status == EntryStatus::Error)
        return Lookup;
      if (Status == EntryStatus::Terminator)
        break;
      if (EntryName.size() <= Name.size() ||
          EntryName.compare(0, Name.size(), Name) != 0)
        continue;
      auto Fields = loadLongFields(Index);
      if (!Fields)
        return Lookup;
      Lookup.Candidates.push_back(EntryName);
      if (!FirstFields) {
        FirstFields = Fields;
        Lookup.Index = Index;
        continue;
      }
      bool Same = Fields->HasArg == FirstFields->HasArg &&
                  Fields->Val == FirstFields->Val &&
                  sameFlag(Fields->Flag, FirstFields->Flag);
      if (LongOnly || !Same)
        Ambiguous = true;
    }

    if (FirstFields)
      Lookup.Result =
          Ambiguous ? LongLookup::Status::Ambiguous : LongLookup::Status::Found;
    return Lookup;
  }

  /// Returns whether a short option cluster takes its argument from the next
  /// argv element.
  bool shortConsumesNext(StringRef Text) const {
    for (size_t I = 1; I < Text.size(); ++I) {
      auto Kind = findShortOption(static_cast<unsigned char>(Text[I]));
      if (!Kind)
        continue;
      if (*Kind == OptionArgument::None)
        continue;
      return *Kind == OptionArgument::Required && I + 1 == Text.size();
    }
    return false;
  }

  /// Simulates a long option lookup during argv normalization, where user
  /// diagnostics must stay silent.
  enum class LongSimulation { NoNext, ConsumesNext, FallbackToShort };

  LongSimulation simulateLong(StringRef Text) {
    uint64_t PrefixLength = Text.size() > 1 && Text[1] == '-' ? 2 : 1;
    size_t NameEnd = Text.find('=', PrefixLength);
    if (NameEnd == StringRef::npos)
      NameEnd = Text.size();
    StringRef Name = Text.slice(PrefixLength, NameEnd);

    LongLookup Lookup = findLongOption(Name);
    if (!Valid)
      return LongSimulation::NoNext;
    if (Lookup.Result == LongLookup::Status::NotFound) {
      if (LongOnly && PrefixLength == 1 && Text.size() > 1 &&
          findShortOption(static_cast<unsigned char>(Text[1])))
        return LongSimulation::FallbackToShort;
      return LongSimulation::NoNext;
    }
    if (Lookup.Result == LongLookup::Status::Ambiguous)
      return LongSimulation::NoNext;
    auto Fields = loadLongFields(Lookup.Index);
    if (!Fields)
      return LongSimulation::NoNext;
    if (NameEnd < Text.size())
      return LongSimulation::NoNext;
    if (Fields->HasArg == 1)
      return LongSimulation::ConsumesNext;
    return LongSimulation::NoNext;
  }

  bool optionConsumesNext(StringRef Text) {
    bool UseLong = HasLong && !isNull(LongOpts);
    if (UseLong && Text.size() > 1 && Text[1] == '-') {
      return simulateLong(Text) == LongSimulation::ConsumesNext;
    }
    if (UseLong && LongOnly &&
        (Text.size() > 2 ||
         !findShortOption(static_cast<unsigned char>(Text[1])))) {
      LongSimulation Simulation = simulateLong(Text);
      if (Simulation != LongSimulation::FallbackToShort)
        return Simulation == LongSimulation::ConsumesNext;
    }
    return shortConsumesNext(Text);
  }

  /// Permutes argv so that option elements and their arguments precede all
  /// operands, with a terminating "--" at the boundary. This mirrors the
  /// stable reordering an incremental getopt performs as it scans. Returns the
  /// number of option elements and whether a "--" terminator was present.
  void normalizeArgv(uint64_t &OptionCount, bool &HasTerminator) {
    SmallVector<AnyValue, 16> OptionItems;
    SmallVector<AnyValue, 16> OperandItems;
    std::optional<AnyValue> Terminator;

    uint64_t Index = 1;
    for (; Index < static_cast<uint64_t>(Argc);) {
      auto Item = loadArgvItem(Index);
      if (!Item)
        return;
      auto Text = Exec.readCString(Item->asPointer());
      if (!Text) {
        Valid = false;
        return;
      }
      if (*Text == "--") {
        Terminator = *Item;
        ++Index;
        break;
      }
      if (Text->size() > 1 && (*Text)[0] == '-') {
        OptionItems.push_back(*Item);
        if (optionConsumesNext(*Text) &&
            Index + 1 < static_cast<uint64_t>(Argc)) {
          auto Value = loadArgvItem(Index + 1);
          if (!Value)
            return;
          OptionItems.push_back(*Value);
          Index += 2;
        } else {
          ++Index;
        }
        continue;
      }
      OperandItems.push_back(*Item);
      ++Index;
    }
    for (; Index < static_cast<uint64_t>(Argc); ++Index) {
      auto Item = loadArgvItem(Index);
      if (!Item)
        return;
      OperandItems.push_back(*Item);
    }

    uint64_t Out = 1;
    for (const AnyValue &Item : OptionItems)
      if (!storeArgvItem(Out++, Item))
        return;
    if (Terminator && !storeArgvItem(Out++, *Terminator))
      return;
    for (const AnyValue &Item : OperandItems)
      if (!storeArgvItem(Out++, Item))
        return;

    OptionCount = OptionItems.size();
    HasTerminator = Terminator.has_value();
  }

  /// Finishes a permuting scan by moving every option ahead of the operands
  /// and pointing optind at the first operand.
  void finishPermutation() {
    uint64_t OptionCount = 0;
    bool HasTerminator = false;
    normalizeArgv(OptionCount, HasTerminator);
    if (!Valid)
      return;
    OptInd = static_cast<int>(OptionCount + 1 + (HasTerminator ? 1 : 0));
    if (OptInd > Argc)
      OptInd = Argc;
  }

  LongOutcome processLong(StringRef Text, const AnyValue &ArgPtr) {
    uint64_t PrefixLength = Text.size() > 1 && Text[1] == '-' ? 2 : 1;
    StringRef Prefix = PrefixLength == 2 ? "--" : "-";
    size_t NameEnd = Text.find('=', PrefixLength);
    if (NameEnd == StringRef::npos)
      NameEnd = Text.size();
    StringRef Name = Text.slice(PrefixLength, NameEnd);

    LongLookup Lookup = findLongOption(Name);
    if (!Valid)
      return LongOutcome();
    if (Lookup.Result == LongLookup::Status::NotFound) {
      if (LongOnly && PrefixLength == 1 && Text.size() > 1 &&
          findShortOption(static_cast<unsigned char>(Text[1])))
        return LongOutcome{/*Fallback=*/true, '?'};
      printError("unrecognized option '%.*s'", static_cast<int>(Text.size()),
                 Text.data());
      OptOpt = 0;
      Next.reset();
      ++OptInd;
      return LongOutcome();
    }
    if (Lookup.Result == LongLookup::Status::Ambiguous) {
      if (printErrors()) {
        std::fprintf(stderr, "%s: option '%s%.*s' is ambiguous; possibilities:",
                     programName(), Prefix.data(),
                     static_cast<int>(Name.size()), Name.data());
        for (const std::string &Candidate : Lookup.Candidates)
          std::fprintf(stderr, " '%s%s'", Prefix.data(), Candidate.c_str());
        std::fputc('\n', stderr);
        std::fflush(stderr);
      }
      OptOpt = 0;
      Next.reset();
      ++OptInd;
      return LongOutcome();
    }

    auto Fields = loadLongFields(Lookup.Index);
    if (!Fields)
      return LongOutcome();
    OptionArgument Kind;
    switch (Fields->HasArg) {
    case 0:
      Kind = OptionArgument::None;
      break;
    case 1:
      Kind = OptionArgument::Required;
      break;
    case 2:
      Kind = OptionArgument::Optional;
      break;
    default:
      Exec.reportImmediateUB()
          << Function << ": long option '" << Name
          << "' has invalid has_arg value " << Fields->HasArg << ".";
      Valid = false;
      return LongOutcome();
    }

    ++OptInd;
    Next.reset();
    if (NameEnd < Text.size()) {
      if (Kind == OptionArgument::None) {
        printError("option '%s%.*s' doesn't allow an argument", Prefix.data(),
                   static_cast<int>(Name.size()), Name.data());
        OptOpt = Fields->Val;
        return LongOutcome();
      }
      // The option-argument is the bytes after '=' in the argv element.
      OptArg = addToPointer(ArgPtr.asPointer(), NameEnd + 1);
    } else if (Kind == OptionArgument::Required) {
      if (OptInd < Argc) {
        auto Value = loadArgvItem(OptInd);
        if (!Value)
          return LongOutcome();
        OptArg = *Value;
        ++OptInd;
      } else {
        printError("option '%s%.*s' requires an argument", Prefix.data(),
                   static_cast<int>(Name.size()), Name.data());
        OptOpt = Fields->Val;
        return LongOutcome{/*Fallback=*/false, LeadingColon ? ':' : '?'};
      }
    } else {
      OptArg = nullPointer();
    }

    if (LongIndex && !storeIntAt(*LongIndex, static_cast<int>(Lookup.Index)))
      return LongOutcome();
    if (Fields->Flag) {
      if (!storeIntAt(*Fields->Flag, Fields->Val))
        return LongOutcome();
      return LongOutcome{/*Fallback=*/false, 0};
    }
    return LongOutcome{/*Fallback=*/false, Fields->Val};
  }

  std::optional<AnyValue> finish(int Value) {
    if (!Valid)
      return AnyValue::poison();
    writeGlobalInt("optind", OptInd, FallbackOptInd);
    if (!Valid)
      return AnyValue::poison();
    writeGlobalInt("optopt", OptOpt, FallbackOptOpt);
    if (!Valid)
      return AnyValue::poison();
    writeGlobalPointer("optarg", OptArg);
    if (!Valid)
      return AnyValue::poison();
    return intValue(Value);
  }

  Context &Ctx;
  ExecutorBase &Exec;
  std::optional<Pointer> &Next;
  int &FallbackOptInd;
  int &FallbackOptErr;
  int &FallbackOptOpt;
  StringRef Function;
  const bool HasLong;
  const bool LongOnly;
  bool Valid = true;

  uint64_t PtrSize = 0;
  Align PtrAlign = Align(1);
  Type *PtrTy = nullptr;
  Type *IntTy = nullptr;
  Align IntAlign = Align(1);

  uint64_t NameOffset = 0;
  uint64_t HasArgOffset = 0;
  uint64_t FlagOffset = 0;
  uint64_t ValOffset = 0;
  uint64_t OptionSize = 0;

  int Argc = 0;
  AnyValue Argv;
  AnyValue LongOpts;
  std::optional<AnyValue> LongIndex;
  std::string OptString;
  size_t SpecStart = 0;
  bool LeadingColon = false;
  Ordering Order = Ordering::Permute;

  int OptInd = 1;
  int Opterr = 1;
  int OptOpt = 0;
  AnyValue OptArg;

  std::string ProgramName;
  bool ProgramNameLoaded = false;
};

} // namespace

std::optional<AnyValue> Libc::getopt(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  GetoptSession Session(Ctx, Exec, GetoptNext, GetoptOptInd, GetoptOptErr,
                        GetoptOptOpt, "getopt", /*HasLong=*/false,
                        /*LongOnly=*/false);
  return Session.run(Args);
}

std::optional<AnyValue> Libc::getoptLong(ArrayRef<AnyValue> Args,
                                         ExecutorBase &Exec) {
  GetoptSession Session(Ctx, Exec, GetoptNext, GetoptOptInd, GetoptOptErr,
                        GetoptOptOpt, "getopt_long", /*HasLong=*/true,
                        /*LongOnly=*/false);
  return Session.run(Args);
}

std::optional<AnyValue> Libc::getoptLongOnly(ArrayRef<AnyValue> Args,
                                             ExecutorBase &Exec) {
  GetoptSession Session(Ctx, Exec, GetoptNext, GetoptOptInd, GetoptOptErr,
                        GetoptOptOpt, "getopt_long_only", /*HasLong=*/true,
                        /*LongOnly=*/true);
  return Session.run(Args);
}

} // namespace pllvm::ubi
