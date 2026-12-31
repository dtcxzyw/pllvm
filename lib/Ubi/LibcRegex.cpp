// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

#include <cstdint>
#include <fnmatch.h>
#include <limits>
#include <memory>
#include <optional>
#include <regex.h>
#include <string>
#include <utility>
#include <vector>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

namespace {

enum class RegexOp { Compile, Exec, Error, Free, FnMatch };

struct RegexProto {
  StringLiteral Name;
  RegexOp Op;
  CType Return;
  ArrayRef<CType> Params;
};

static const CType RegCompParams[] = {CType::Ptr, CType::Ptr, CType::Int};
static const CType RegExecParams[] = {CType::Ptr, CType::Ptr, CType::SizeT,
                                      CType::Ptr, CType::Int};
static const CType RegErrorParams[] = {CType::Int, CType::Ptr, CType::Ptr,
                                       CType::SizeT};
static const CType RegFreeParams[] = {CType::Ptr};
static const CType FnMatchParams[] = {CType::Ptr, CType::Ptr, CType::Int};

static const RegexProto RegexProtos[] = {
    {"regcomp", RegexOp::Compile, CType::Int, RegCompParams},
    {"regexec", RegexOp::Exec, CType::Int, RegExecParams},
    {"regerror", RegexOp::Error, CType::SizeT, RegErrorParams},
    {"regfree", RegexOp::Free, CType::Void, RegFreeParams},
    {"fnmatch", RegexOp::FnMatch, CType::Int, FnMatchParams},
};

struct RegexDeleter {
  /// regfree is only valid after a successful regcomp; a failed regcomp leaves
  /// the object undefined but the allocation still needs to be released.
  bool Compiled = false;

  void operator()(regex_t *Regex) const {
    if (!Regex)
      return;
    if (Compiled)
      ::regfree(Regex);
    delete Regex;
  }
};

using HostRegexPtr = std::unique_ptr<regex_t, RegexDeleter>;

/// Host state for one compiled guest regex_t.
struct RegexState {
  HostRegexPtr Compiled;
  IntrusiveRefCntPtr<MemoryObject> Token;
};

using RegexKey = std::pair<const Libc *, uint64_t>;
using RegexStateMap = DenseMap<RegexKey, RegexState>;

} // namespace

static RegexStateMap &regexStates() {
  static RegexStateMap States;
  return States;
}

static bool matchesProto(const TargetABI &ABI, const RegexProto &Proto,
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

/// The cflags accepted by regcomp.
constexpr int RegCompFlags = REG_EXTENDED | REG_ICASE | REG_NOSUB | REG_NEWLINE;

/// Reports UB if \p Flags contains a bit outside \p Allowed.
static bool checkFlags(int Flags, int Allowed, StringRef Function,
                       StringRef Kind, ExecutorBase &Exec) {
  if ((Flags & ~Allowed) == 0)
    return true;
  Exec.reportImmediateUB() << Function << ": invalid " << Kind << ".";
  return false;
}

/// Read the token pointer stored in a guest regex_t.
static std::optional<AnyValue> loadRegexToken(Context &Ctx, ExecutorBase &Exec,
                                              const AnyValue &Ptr,
                                              const CTypeInfo &PtrInfo,
                                              StringRef Caller) {
  auto [Obj, Offset] = Exec.verifyMemAccess(
      Ptr.asPointer(), PtrInfo.Size, Align(PtrInfo.Align), /*IsStore=*/false);
  if (!Obj)
    return std::nullopt;

  Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
  bool Undef = false;
  AnyValue Token = Ctx.load(*Obj, Offset, PtrTy, &Undef);
  if (Undef || Token.isPoison() || !Token.isPointer()) {
    Exec.reportImmediateUB() << Caller << ": uninitialized regex_t.";
    return std::nullopt;
  }
  return Token;
}

/// Resolve a token pointer to host state. A token only names a handle when its
/// address and its provenance both match the token object we allocated.
static RegexState *getRegexState(const Libc *Owner, const AnyValue &Token) {
  if (!Token.isPointer())
    return nullptr;
  RegexStateMap &States = regexStates();
  auto It = States.find({Owner, Token.asPointer().address().getZExtValue()});
  if (It == States.end())
    return nullptr;
  if (It->second.Token.get() !=
      Token.asPointer().provenance().getMemoryObject())
    return nullptr;
  return &It->second;
}

std::optional<AnyValue> Libc::callRegex(Function &Callee, CallBase &CB,
                                        ArrayRef<AnyValue> Args,
                                        ExecutorBase &Exec) {
  (void)CB;

  const RegexProto *Proto = nullptr;
  for (const RegexProto &Candidate : RegexProtos)
    if (Candidate.Name == Callee.getName()) {
      Proto = &Candidate;
      break;
    }
  if (!Proto || !ABI)
    return std::nullopt;

  if (!matchesProto(*ABI, *Proto, Callee.getFunctionType()))
    return std::nullopt;

  if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
    return Poison;

  std::optional<CTypeInfo> PtrInfo = ABI->getCType(CType::Ptr);
  std::optional<CTypeInfo> IntInfo = ABI->getCType(CType::Int);
  std::optional<CTypeInfo> SizeTInfo = ABI->getCType(CType::SizeT);
  if (!PtrInfo || !IntInfo || !SizeTInfo) {
    Exec.reportError() << Callee.getName() << ": unsupported target ABI.";
    return AnyValue::poison();
  }

  Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
  unsigned IntBits = static_cast<unsigned>(IntInfo->Size * 8);
  unsigned SizeTBits = static_cast<unsigned>(SizeTInfo->Size * 8);

  switch (Proto->Op) {
  case RegexOp::Compile: {
    if (!checkNonNullPointer(Args[0], "regcomp", "preg", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "regcomp", "regex", Exec, Ctx))
      return AnyValue::poison();

    int CFlags = static_cast<int>(Args[2].asInteger().getSExtValue());
    if (!checkFlags(CFlags, RegCompFlags, "regcomp", "cflags", Exec))
      return AnyValue::poison();

    auto [SlotObj, SlotOffset] = Exec.verifyMemAccess(
        Args[0].asPointer(), PtrInfo->Size, Align(PtrInfo->Align),
        /*IsStore=*/true);
    if (!SlotObj)
      return AnyValue::poison();

    std::optional<std::string> Pattern = Exec.readCString(Args[1].asPointer());
    if (!Pattern)
      return AnyValue::poison();

    HostRegexPtr Host(new regex_t());
    int Result = ::regcomp(Host.get(), Pattern->c_str(), CFlags);
    if (Result != 0)
      return AnyValue(APInt(IntBits, static_cast<uint64_t>(Result), true));
    Host.get_deleter().Compiled = true;

    auto Token = Ctx.allocate(1, 1, "regex_t", 0, MemInitKind::Zeroed,
                              MemAllocKind::Global);
    if (!Token) {
      setErrno(ErrnoNoMem);
      return AnyValue(APInt(IntBits, static_cast<uint64_t>(REG_ESPACE), true));
    }

    RegexState &State = regexStates()[{this, Token->getAddress()}];
    State.Compiled = std::move(Host);
    State.Token = Token;
    Ctx.store(*SlotObj, SlotOffset, AnyValue(Ctx.deriveFromMemoryObject(Token)),
              PtrTy);
    return AnyValue(APInt(IntBits, 0));
  }
  case RegexOp::Exec: {
    if (!checkNonNullPointer(Args[0], "regexec", "preg", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "regexec", "string", Exec, Ctx))
      return AnyValue::poison();

    std::optional<AnyValue> Token =
        loadRegexToken(Ctx, Exec, Args[0], *PtrInfo, Callee.getName());
    if (!Token)
      return AnyValue::poison();
    RegexState *State = getRegexState(this, *Token);
    if (!State) {
      Exec.reportImmediateUB() << "Unknown regex_t pointer passed to libc.";
      return AnyValue::poison();
    }

    std::optional<std::string> Subject = Exec.readCString(Args[1].asPointer());
    if (!Subject)
      return AnyValue::poison();

    // Linux libcs define regoff_t as int by default (glibc only widens it
    // when _REGEX_LARGE_OFFSETS is requested). Other targets retain the
    // long-on-LP64, int-on-ILP32 convention.
    Triple Target = Ctx.getTargetTriple();
    if (Target.getArch() == Triple::UnknownArch)
      Target = Triple(sys::getDefaultTargetTriple());
    CType RegOffType = Target.isOSLinux()
                           ? CType::Int
                           : (PtrInfo->Size == 8 ? CType::Long : CType::Int);
    std::optional<CTypeInfo> RegOffInfo = ABI->getCType(RegOffType);
    std::optional<CStructLayout> MatchLayout =
        ABI->layout({RegOffType, RegOffType});
    if (!RegOffInfo || !MatchLayout) {
      Exec.reportError() << "regexec: unsupported target ABI.";
      return AnyValue::poison();
    }

    uint64_t MatchCount = Args[2].asInteger().getZExtValue();
    if (MatchCount != 0 &&
        MatchLayout->Size > std::numeric_limits<uint64_t>::max() / MatchCount) {
      Exec.reportImmediateUB() << "regexec: pmatch array size overflow.";
      return AnyValue::poison();
    }
    uint64_t MatchBytes = MatchCount * MatchLayout->Size;
    if (MatchCount > std::numeric_limits<size_t>::max()) {
      Exec.reportError() << "regexec: nmatch exceeds the host size_t range.";
      return AnyValue::poison();
    }

    MemoryObject *MatchObj = nullptr;
    uint64_t MatchOffset = 0;
    if (MatchCount != 0) {
      if (!checkNonNullPointer(Args[3], "regexec", "pmatch", Exec, Ctx))
        return AnyValue::poison();
      auto [Obj, Offset] = Exec.verifyMemAccess(Args[3].asPointer(), MatchBytes,
                                                Align(MatchLayout->Align),
                                                /*IsStore=*/true);
      if (!Obj)
        return AnyValue::poison();
      MatchObj = Obj;
      MatchOffset = Offset;
    }

    std::vector<regmatch_t> Matches(static_cast<size_t>(MatchCount));
    int EFlags = static_cast<int>(Args[4].asInteger().getSExtValue());
    int AllowedEFlags = REG_NOTBOL | REG_NOTEOL;
#ifdef REG_STARTEND
    AllowedEFlags |= REG_STARTEND;
#endif
    if (!checkFlags(EFlags, AllowedEFlags, "regexec", "eflags", Exec))
      return AnyValue::poison();
    unsigned RegOffBits = static_cast<unsigned>(RegOffInfo->Size * 8);
    Type *RegOffTy = Type::getIntNTy(Ctx.getContext(), RegOffBits);

#ifdef REG_STARTEND
    if ((EFlags & REG_STARTEND) != 0) {
      if (!MatchObj) {
        Exec.reportImmediateUB() << "regexec: REG_STARTEND requires pmatch.";
        return AnyValue::poison();
      }
      const CStructLayout &Layout = *MatchLayout;
      bool SOUndef = false;
      bool EOUndef = false;
      AnyValue SOValue = Ctx.load(
          *MatchObj, MatchOffset + Layout.Fields[0].Offset, RegOffTy, &SOUndef);
      AnyValue EOValue = Ctx.load(
          *MatchObj, MatchOffset + Layout.Fields[1].Offset, RegOffTy, &EOUndef);
      if (SOUndef || EOUndef || SOValue.isPoison() || EOValue.isPoison() ||
          !SOValue.isInteger() || !EOValue.isInteger()) {
        Exec.reportImmediateUB() << "regexec: uninitialized pmatch[0].";
        return AnyValue::poison();
      }
      int64_t SO = SOValue.asInteger().getSExtValue();
      int64_t EO = EOValue.asInteger().getSExtValue();
      constexpr unsigned HostRegOffBits = sizeof(regoff_t) * 8;
      if (!isIntN(HostRegOffBits, SO) || !isIntN(HostRegOffBits, EO)) {
        setErrno(ErrnoOverflow);
        return AnyValue(
            APInt(IntBits, static_cast<uint64_t>(REG_ESPACE), true));
      }
      Matches[0].rm_so = static_cast<regoff_t>(SO);
      Matches[0].rm_eo = static_cast<regoff_t>(EO);
    }
#endif

    int Result =
        ::regexec(State->Compiled.get(), Subject->c_str(), Matches.size(),
                  Matches.empty() ? nullptr : Matches.data(), EFlags);
    if (Result == 0 && MatchObj) {
      const CStructLayout &Layout = *MatchLayout;
      for (uint64_t I = 0; I != MatchCount; ++I) {
        int64_t SO = static_cast<int64_t>(Matches[I].rm_so);
        int64_t EO = static_cast<int64_t>(Matches[I].rm_eo);
        if (!isIntN(RegOffBits, SO) || !isIntN(RegOffBits, EO)) {
          setErrno(ErrnoOverflow);
          return AnyValue(
              APInt(IntBits, static_cast<uint64_t>(REG_ESPACE), true));
        }
        uint64_t Base = MatchOffset + I * Layout.Size;
        Ctx.store(*MatchObj, Base + Layout.Fields[0].Offset,
                  AnyValue(APInt(RegOffBits, static_cast<uint64_t>(SO), true)),
                  RegOffTy);
        Ctx.store(*MatchObj, Base + Layout.Fields[1].Offset,
                  AnyValue(APInt(RegOffBits, static_cast<uint64_t>(EO), true)),
                  RegOffTy);
      }
    }
    return AnyValue(APInt(IntBits, static_cast<uint64_t>(Result), true));
  }
  case RegexOp::Error: {
    int ErrorCode = static_cast<int>(Args[0].asInteger().getSExtValue());
    uint64_t GuestSize = Args[3].asInteger().getZExtValue();

    // regerror is defined to ignore preg apart from the locale-specific
    // message table, and callers commonly invoke it after regcomp fails, when
    // the guest regex_t has not received a token yet. Validate a non-null
    // regex_t pointer, but fall back to a zeroed host object when its contents
    // are not one of our handles.
    regex_t Dummy{};
    regex_t *Host = &Dummy;
    if (!Args[1].asPointer().isNullPtr(0, Ctx.getDataLayout())) {
      auto [Obj, Offset] = Exec.verifyMemAccess(
          Args[1].asPointer(), PtrInfo->Size, Align(PtrInfo->Align),
          /*IsStore=*/false);
      if (!Obj)
        return AnyValue::poison();
      bool Undef = false;
      AnyValue Token = Ctx.load(*Obj, Offset, PtrTy, &Undef);
      if (!Undef && !Token.isPoison() && Token.isPointer())
        if (RegexState *State = getRegexState(this, Token))
          Host = State->Compiled.get();
    }

    size_t Required = ::regerror(ErrorCode, Host, nullptr, 0);
    uint64_t CopySize = std::min<uint64_t>(GuestSize, Required);
    if (CopySize != 0) {
      if (!checkNonNullPointer(Args[2], "regerror", "errbuf", Exec, Ctx))
        return AnyValue::poison();
      auto [Obj, Offset] = Exec.verifyMemAccess(Args[2].asPointer(), CopySize,
                                                Align(1), /*IsStore=*/true);
      if (!Obj)
        return AnyValue::poison();
      std::vector<char> Buffer(static_cast<size_t>(CopySize));
      ::regerror(ErrorCode, Host, Buffer.data(), Buffer.size());
      Ctx.storeRawBytes(*Obj, Offset, Buffer.data(), Buffer.size());
    }
    return AnyValue(APInt(SizeTBits, static_cast<uint64_t>(Required)));
  }
  case RegexOp::Free: {
    if (!checkNonNullPointer(Args[0], "regfree", "preg", Exec, Ctx))
      return AnyValue::poison();
    std::optional<AnyValue> Token =
        loadRegexToken(Ctx, Exec, Args[0], *PtrInfo, Callee.getName());
    if (!Token)
      return AnyValue::poison();
    RegexState *State = getRegexState(this, *Token);
    if (!State) {
      Exec.reportImmediateUB() << "Unknown regex_t pointer passed to libc.";
      return AnyValue::poison();
    }
    regexStates().erase({this, Token->asPointer().address().getZExtValue()});
    return AnyValue();
  }
  case RegexOp::FnMatch: {
    if (!checkNonNullPointer(Args[0], "fnmatch", "pattern", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "fnmatch", "string", Exec, Ctx))
      return AnyValue::poison();

    std::optional<std::string> Pattern = Exec.readCString(Args[0].asPointer());
    if (!Pattern)
      return AnyValue::poison();
    std::optional<std::string> Subject = Exec.readCString(Args[1].asPointer());
    if (!Subject)
      return AnyValue::poison();

    int Flags = static_cast<int>(Args[2].asInteger().getSExtValue());
    int AllowedFlags = FNM_PATHNAME | FNM_NOESCAPE | FNM_PERIOD;
#ifdef FNM_LEADING_DIR
    AllowedFlags |= FNM_LEADING_DIR;
#endif
#ifdef FNM_CASEFOLD
    AllowedFlags |= FNM_CASEFOLD;
#endif
    if (!checkFlags(Flags, AllowedFlags, "fnmatch", "flags", Exec))
      return AnyValue::poison();
    int Result = ::fnmatch(Pattern->c_str(), Subject->c_str(), Flags);
    return AnyValue(APInt(IntBits, static_cast<uint64_t>(Result), true));
  }
  }
  llvm_unreachable("unhandled regex function");
}

} // namespace pllvm::ubi
