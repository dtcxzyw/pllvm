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
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <glob.h>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

namespace {

enum class GlobOp { Glob, GlobFree };

struct GlobProto {
  StringLiteral Name;
  GlobOp Op;
  CType Return;
  ArrayRef<CType> Params;
};

static const CType GlobParams[] = {CType::Ptr, CType::Int, CType::Ptr,
                                   CType::Ptr};
static const CType GlobFreeParams[] = {CType::Ptr};

static const GlobProto GlobProtos[] = {
    {"glob", GlobOp::Glob, CType::Int, GlobParams},
    {"glob64", GlobOp::Glob, CType::Int, GlobParams},
    {"globfree", GlobOp::GlobFree, CType::Void, GlobFreeParams},
    {"globfree64", GlobOp::GlobFree, CType::Void, GlobFreeParams},
};

constexpr int GlobFlagErr = 1 << 0;
constexpr int GlobFlagMark = 1 << 1;
constexpr int GlobFlagNoSort = 1 << 2;
constexpr int GlobFlagDoOffs = 1 << 3;
constexpr int GlobFlagNoCheck = 1 << 4;
constexpr int GlobFlagAppend = 1 << 5;
constexpr int GlobFlagNoEscape = 1 << 6;
constexpr int GlobFlagPeriod = 1 << 7;
constexpr int GlobFlagAltDirFunc = 1 << 9;
constexpr int GlobFlagBrace = 1 << 10;
constexpr int GlobFlagNoMagic = 1 << 11;
constexpr int GlobFlagTilde = 1 << 12;
constexpr int GlobFlagOnlyDir = 1 << 13;
constexpr int GlobFlagTildeCheck = 1 << 14;

constexpr int GlobKnownFlags =
    GlobFlagErr | GlobFlagMark | GlobFlagNoSort | GlobFlagDoOffs |
    GlobFlagNoCheck | GlobFlagAppend | GlobFlagNoEscape | GlobFlagPeriod |
    GlobFlagAltDirFunc | GlobFlagBrace | GlobFlagNoMagic | GlobFlagTilde |
    GlobFlagOnlyDir | GlobFlagTildeCheck;

constexpr int GlobNoSpace = 1;
constexpr int GlobNoSys = 4;

struct HostGlobDeleter {
  void operator()(glob_t *Host) const {
    if (!Host)
      return;
    ::globfree(Host);
    delete Host;
  }
};

using HostGlobPtr = std::unique_ptr<glob_t, HostGlobDeleter>;

struct GlobGuest {
  IntrusiveRefCntPtr<MemoryObject> Pathv;
  std::vector<IntrusiveRefCntPtr<MemoryObject>> Strings;
};

/// Host glob state for one guest glob_t address.
struct GlobState {
  HostGlobPtr Host{new glob_t()};
  GlobGuest Guest;
  uint64_t GuestOffs = 0;
  bool GuestDoOffs = false;

  GlobState() { std::memset(Host.get(), 0, sizeof(glob_t)); }
};

using GlobKey = std::pair<const Libc *, uint64_t>;
using GlobStateMap = DenseMap<GlobKey, std::unique_ptr<GlobState>>;

} // namespace

static GlobStateMap &globStates() {
  static GlobStateMap States;
  return States;
}

static bool matchesGlobProto(const TargetABI &ABI, const GlobProto &Proto,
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

static std::optional<AnyValue> checkGlobPoison(ArrayRef<AnyValue> Args,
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

static std::optional<CStructLayout> getGlobLayout(const TargetABI &ABI) {
  std::optional<CStructLayout> Layout =
      ABI.layout({CType::SizeT, CType::Ptr, CType::SizeT, CType::Int,
                  CType::Ptr, CType::Ptr, CType::Ptr, CType::Ptr, CType::Ptr});
  if (!Layout || Layout->Fields.size() != 9 || Layout->Align == 0)
    return std::nullopt;
  return Layout;
}

static uint64_t readInteger(ArrayRef<uint8_t> Bytes, uint64_t Offset,
                            uint64_t Size, bool LittleEndian) {
  uint64_t Value = 0;
  for (uint64_t I = 0; I != Size; ++I) {
    uint64_t Shift = 8 * (LittleEndian ? I : Size - 1 - I);
    Value |= static_cast<uint64_t>(Bytes[Offset + I]) << Shift;
  }
  return Value;
}

static void storeGlobStruct(Context &Ctx, MemoryObject &StructObj,
                            uint64_t StructOffset, const CStructLayout &Layout,
                            const CTypeInfo &SizeInfo, const CTypeInfo &IntInfo,
                            uint64_t PathCount, const AnyValue &Pathv,
                            uint64_t Offs, uint32_t Flags) {
  std::vector<uint8_t> Zero(Layout.Size, 0);
  Ctx.storeRawBytes(StructObj, StructOffset, Zero.data(), Zero.size());
  Type *SizeTy = Type::getIntNTy(Ctx.getContext(),
                                 static_cast<unsigned>(SizeInfo.Size * 8));
  Type *IntTy = Type::getIntNTy(Ctx.getContext(),
                                static_cast<unsigned>(IntInfo.Size * 8));
  Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
  Ctx.store(
      StructObj, StructOffset + Layout.Fields[0].Offset,
      AnyValue(APInt(static_cast<unsigned>(SizeInfo.Size * 8), PathCount)),
      SizeTy);
  Ctx.store(StructObj, StructOffset + Layout.Fields[1].Offset,
            Pathv.isPointer() ? Pathv : AnyValue::getNullValue(Ctx, PtrTy),
            PtrTy);
  Ctx.store(StructObj, StructOffset + Layout.Fields[2].Offset,
            AnyValue(APInt(static_cast<unsigned>(SizeInfo.Size * 8), Offs)),
            SizeTy);
  Ctx.store(StructObj, StructOffset + Layout.Fields[3].Offset,
            AnyValue(APInt(static_cast<unsigned>(IntInfo.Size * 8), Flags)),
            IntTy);
}

static bool releaseGlobGuest(Context &Ctx, ExecutorBase &Exec, GlobState &State,
                             StringRef Name) {
  for (auto &Obj : State.Guest.Strings) {
    if (!Obj)
      continue;
    if (!Ctx.free(*Obj)) {
      Exec.reportImmediateUB()
          << Name << ": failed to release a glob path string.";
      return false;
    }
  }
  State.Guest.Strings.clear();
  if (State.Guest.Pathv) {
    if (!Ctx.free(*State.Guest.Pathv)) {
      Exec.reportImmediateUB()
          << Name << ": failed to release the glob path array.";
      return false;
    }
    State.Guest.Pathv = nullptr;
  }
  return true;
}

static std::optional<GlobGuest> buildGlobGuest(Context &Ctx, glob_t &Host,
                                               const CTypeInfo &PtrInfo,
                                               uint64_t Offs) {
  uint64_t PtrSize = PtrInfo.Size;
  uint64_t PathCount = Host.gl_pathc;
  if (Offs > std::numeric_limits<uint64_t>::max() - PathCount - 1)
    return std::nullopt;
  uint64_t Slots = Offs + PathCount + 1;
  if (Slots > std::numeric_limits<uint64_t>::max() / PtrSize)
    return std::nullopt;
  uint64_t Bytes = Slots * PtrSize;

  auto Pathv = Ctx.allocate(
      Bytes,
      Ctx.getDataLayout().getPointerABIAlignment(0).value() >= 8 ? 16 : 8,
      "glob", 0, MemInitKind::Zeroed, MemAllocKind::Malloc);
  if (!Pathv)
    return std::nullopt;

  GlobGuest Result;
  Result.Pathv = Pathv;
  Result.Strings.reserve(static_cast<size_t>(
      std::min<uint64_t>(PathCount, std::numeric_limits<size_t>::max())));
  Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
  for (uint64_t I = 0; I != PathCount; ++I) {
    uint64_t Slot = Offs + I;
    if (Slot >= Slots || !Host.gl_pathv || !Host.gl_pathv[I]) {
      for (auto &Obj : Result.Strings)
        Ctx.free(*Obj);
      Ctx.free(*Result.Pathv);
      return std::nullopt;
    }
    StringRef Path(Host.gl_pathv[I]);
    auto Str = Ctx.allocate(Path.size() + 1, 16, "glob", 0,
                            MemInitKind::Uninitialized, MemAllocKind::Malloc);
    if (!Str) {
      for (auto &Obj : Result.Strings)
        Ctx.free(*Obj);
      Ctx.free(*Result.Pathv);
      return std::nullopt;
    }
    Ctx.storeRawBytes(*Str, 0, Path.data(), Path.size());
    Ctx.storeRawBytes(*Str, Path.size(), "", 1);
    Result.Strings.push_back(Str);
    Ctx.store(*Result.Pathv, Slot * PtrSize,
              AnyValue(Ctx.deriveFromMemoryObject(Str)), PtrTy);
  }
  return Result;
}

std::optional<AnyValue> Libc::callGlob(Function &Callee, CallBase &CB,
                                       ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  (void)CB;

  const GlobProto *Proto = nullptr;
  for (const GlobProto &Candidate : GlobProtos)
    if (Candidate.Name == Callee.getName()) {
      Proto = &Candidate;
      break;
    }
  if (!Proto || !ABI)
    return std::nullopt;

  if (!matchesGlobProto(*ABI, *Proto, Callee.getFunctionType()))
    return std::nullopt;

  if (std::optional<AnyValue> Poison = checkGlobPoison(Args, Exec))
    return Poison;

  Triple Target = Ctx.getTargetTriple();
  if (Target.getArch() == Triple::UnknownArch)
    Target = Triple(sys::getDefaultTargetTriple());
  if (!Target.isOSLinux()) {
    Exec.reportError() << Proto->Name << ": unsupported target ABI.";
    return AnyValue::poison();
  }

  std::optional<CStructLayout> Layout = getGlobLayout(*ABI);
  std::optional<CTypeInfo> PtrInfo = ABI->getCType(CType::Ptr);
  std::optional<CTypeInfo> SizeInfo = ABI->getCType(CType::SizeT);
  std::optional<CTypeInfo> IntInfo = ABI->getCType(CType::Int);
  if (!Layout || !PtrInfo || !SizeInfo || !IntInfo) {
    Exec.reportError() << Proto->Name << ": unsupported target ABI.";
    return AnyValue::poison();
  }

  bool LittleEndian = ABI->isLittleEndian();
  unsigned IntBits = static_cast<unsigned>(IntInfo->Size * 8);

  if (Proto->Op == GlobOp::Glob) {
    if (!checkNonNullPointer(Args[0], Proto->Name, "pattern", Exec, Ctx) ||
        !checkNonNullPointer(Args[3], Proto->Name, "pglob", Exec, Ctx))
      return AnyValue::poison();
    std::optional<std::string> Pattern = Exec.readCString(Args[0].asPointer());
    if (!Pattern)
      return AnyValue::poison();

    auto [StructObj, StructOffset] = Exec.verifyMemAccess(
        Args[3].asPointer(), Layout->Size, Align(Layout->Align), true);
    if (!StructObj)
      return AnyValue::poison();

    int Flags = static_cast<int>(Args[1].asInteger().getSExtValue());
    if ((Flags & ~GlobKnownFlags) != 0) {
      setErrno(ErrnoInvalid);
      return AnyValue(APInt(IntBits, static_cast<uint64_t>(-1), true));
    }
    if (Flags & GlobFlagAltDirFunc) {
      setErrno(ErrnoInvalid);
      return AnyValue(APInt(IntBits, static_cast<uint64_t>(GlobNoSys), true));
    }
    if (!Args[2].asPointer().isNullPtr(0, Ctx.getDataLayout())) {
      // Guest error callbacks cannot be invoked through the host glob
      // implementation.
      setErrno(ErrnoInvalid);
      return AnyValue(APInt(IntBits, static_cast<uint64_t>(GlobNoSys), true));
    }

    uint64_t RequestedOffs = 0;
    if (Flags & GlobFlagDoOffs) {
      auto Raw =
          loadBytes(addToPointer(Args[3].asPointer(), Layout->Fields[2].Offset),
                    SizeInfo->Size, Exec);
      if (!Raw)
        return AnyValue::poison();
      RequestedOffs = readInteger(*Raw, 0, SizeInfo->Size, LittleEndian);
    }

    uint64_t PtrAddr = Args[3].asPointer().address().getZExtValue();
    GlobKey Key(this, PtrAddr);
    GlobStateMap &States = globStates();
    auto Existing = States.find(Key);
    bool Append = (Flags & GlobFlagAppend) != 0;
    std::unique_ptr<GlobState> Fresh;
    GlobState *State = nullptr;
    bool PreserveOnError = false;
    if (Append && Existing != States.end()) {
      State = Existing->second.get();
      PreserveOnError = true;
    } else {
      if (Existing != States.end()) {
        if (!releaseGlobGuest(Ctx, Exec, *Existing->second, Proto->Name))
          return AnyValue::poison();
        States.erase(Existing);
      }
      Fresh = std::make_unique<GlobState>();
      State = Fresh.get();
    }

    if (!PreserveOnError) {
      State->GuestDoOffs = (Flags & GlobFlagDoOffs) != 0;
      State->GuestOffs =
          State->GuestDoOffs ? static_cast<uint64_t>(RequestedOffs) : 0;
    }
    // ASan's glob interceptor does not handle GLOB_DOOFFS+NULL slots. Ask the
    // host for an unoffset list and apply the guest offset when translating.
    State->Host->gl_offs = 0;

    errno = 0;
    int HostFlags = Flags & ~GlobFlagDoOffs;
    int Result =
        ::glob(Pattern->c_str(), HostFlags, nullptr, State->Host.get());
    int HostErrno = errno;

    if (Result != 0) {
      if (!PreserveOnError) {
        Fresh.reset();
        storeGlobStruct(Ctx, *StructObj, StructOffset, *Layout, *SizeInfo,
                        *IntInfo, 0, nullPointer(), 0, 0);
      }
      if (HostErrno)
        setErrno(HostErrno);
      return AnyValue(APInt(IntBits, static_cast<uint64_t>(Result), true));
    }

    std::optional<GlobGuest> Guest =
        buildGlobGuest(Ctx, *State->Host, *PtrInfo, State->GuestOffs);
    if (!Guest) {
      if (PreserveOnError) {
        if (!releaseGlobGuest(Ctx, Exec, *State, Proto->Name))
          return AnyValue::poison();
        States.erase(Key);
      } else {
        Fresh.reset();
      }
      setErrno(ErrnoNoMem);
      storeGlobStruct(Ctx, *StructObj, StructOffset, *Layout, *SizeInfo,
                      *IntInfo, 0, nullPointer(), 0, 0);
      return AnyValue(APInt(IntBits, static_cast<uint64_t>(GlobNoSpace), true));
    }

    if (PreserveOnError && !releaseGlobGuest(Ctx, Exec, *State, Proto->Name))
      return AnyValue::poison();

    State->Guest = std::move(*Guest);
    uint64_t PathCount = State->Host->gl_pathc;
    uint64_t Offs = State->GuestOffs;
    AnyValue PathvValue =
        AnyValue(Ctx.deriveFromMemoryObject(State->Guest.Pathv));
    uint32_t OutFlags = static_cast<uint32_t>(State->Host->gl_flags);
    if (State->GuestDoOffs)
      OutFlags |= GlobFlagDoOffs;
    storeGlobStruct(Ctx, *StructObj, StructOffset, *Layout, *SizeInfo, *IntInfo,
                    PathCount, PathvValue, Offs, OutFlags);

    if (Fresh)
      States[Key] = std::move(Fresh);
    return AnyValue(APInt(IntBits, 0));
  }

  // globfree/globfree64.
  if (!checkNonNullPointer(Args[0], Proto->Name, "pglob", Exec, Ctx))
    return AnyValue::poison();
  auto [StructObj, StructOffset] = Exec.verifyMemAccess(
      Args[0].asPointer(), Layout->Size, Align(Layout->Align), false);
  (void)StructOffset;
  if (!StructObj)
    return AnyValue::poison();

  uint64_t PtrAddr = Args[0].asPointer().address().getZExtValue();
  GlobStateMap &States = globStates();
  auto It = States.find({this, PtrAddr});
  if (It != States.end()) {
    if (!releaseGlobGuest(Ctx, Exec, *It->second, Proto->Name))
      return AnyValue::poison();
    States.erase(It);
  }
  return AnyValue();
}

} // namespace pllvm::ubi
