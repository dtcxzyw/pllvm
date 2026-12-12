// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

#include <array>
#include <cerrno>
#include <cstdint>
#include <optional>
#include <string>
#include <sys/resource.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <vector>

namespace pllvm::ubi {

using llvm::Align;
using llvm::APInt;
using llvm::ArrayRef;
using llvm::CallBase;
using llvm::Function;
using llvm::FunctionType;
using llvm::StringLiteral;
using llvm::StringRef;
using llvm::Triple;
using llvm::Type;
using llvm::ubi::AnyValue;
using llvm::ubi::ExecutorBase;
using llvm::ubi::MemoryObject;

namespace {

enum class ResourceOp {
  GetRlimit,
  SetRlimit,
  GetRusage,
  GetLoadAvg,
  StatVfs,
  FStatVfs,
  PathConf,
  FPathConf,
};

struct ResourceProto {
  StringLiteral Name;
  ResourceOp Op;
  CType Return;
  ArrayRef<CType> Params;
};

static const CType IntPtrParams[] = {CType::Int, CType::Ptr};
static const CType PtrPtrParams[] = {CType::Ptr, CType::Ptr};
static const CType PtrIntParams[] = {CType::Ptr, CType::Int};
static const CType IntIntParams[] = {CType::Int, CType::Int};

static const ResourceProto ResourceProtos[] = {
    {"getrlimit", ResourceOp::GetRlimit, CType::Int, IntPtrParams},
    {"setrlimit", ResourceOp::SetRlimit, CType::Int, IntPtrParams},
    {"getrusage", ResourceOp::GetRusage, CType::Int, IntPtrParams},
    {"getloadavg", ResourceOp::GetLoadAvg, CType::Int, PtrIntParams},
    {"statvfs", ResourceOp::StatVfs, CType::Int, PtrPtrParams},
    {"fstatvfs", ResourceOp::FStatVfs, CType::Int, IntPtrParams},
    {"pathconf", ResourceOp::PathConf, CType::Long, PtrIntParams},
    {"fpathconf", ResourceOp::FPathConf, CType::Long, IntIntParams},
};

/// Linux struct rusage has two timevals followed by fourteen longs.
constexpr unsigned RusageTimevalCount = 2;
constexpr unsigned RusageLongCount = 14;
constexpr unsigned RusageFieldCount = RusageTimevalCount * 2 + RusageLongCount;

/// Linux RUSAGE_SELF, RUSAGE_CHILDREN, and RUSAGE_THREAD.
constexpr int GuestRusageSelf = 0;
constexpr int GuestRusageChildren = -1;
constexpr int GuestRusageThread = 1;

} // namespace

/// Maps a guest Linux RLIMIT_* value to the host resource number. Returns
/// std::nullopt for values outside the Linux domain and for resources that the
/// host does not provide, so an out-of-range value is never treated as a valid
/// resource.
static std::optional<int> getHostResource(int GuestResource) {
  switch (GuestResource) {
  case 0:
    return RLIMIT_CPU;
  case 1:
    return RLIMIT_FSIZE;
  case 2:
    return RLIMIT_DATA;
  case 3:
    return RLIMIT_STACK;
  case 4:
    return RLIMIT_CORE;
#ifdef RLIMIT_RSS
  case 5:
    return RLIMIT_RSS;
#endif
#ifdef RLIMIT_NPROC
  case 6:
    return RLIMIT_NPROC;
#endif
  case 7:
    return RLIMIT_NOFILE;
#ifdef RLIMIT_MEMLOCK
  case 8:
    return RLIMIT_MEMLOCK;
#endif
#ifdef RLIMIT_AS
  case 9:
    return RLIMIT_AS;
#endif
#ifdef RLIMIT_LOCKS
  case 10:
    return RLIMIT_LOCKS;
#endif
#ifdef RLIMIT_SIGPENDING
  case 11:
    return RLIMIT_SIGPENDING;
#endif
#ifdef RLIMIT_MSGQUEUE
  case 12:
    return RLIMIT_MSGQUEUE;
#endif
#ifdef RLIMIT_NICE
  case 13:
    return RLIMIT_NICE;
#endif
#ifdef RLIMIT_RTPRIO
  case 14:
    return RLIMIT_RTPRIO;
#endif
#ifdef RLIMIT_RTTIME
  case 15:
    return RLIMIT_RTTIME;
#endif
  default:
    return std::nullopt;
  }
}

/// Maps a guest Linux RUSAGE_* who value to the host value. A host that lacks
/// RUSAGE_THREAD reports EINVAL for it instead of using a different resource.
static std::optional<int> getHostRusageWho(int GuestWho) {
  switch (GuestWho) {
  case GuestRusageSelf:
    return RUSAGE_SELF;
  case GuestRusageChildren:
    return RUSAGE_CHILDREN;
  case GuestRusageThread:
#ifdef RUSAGE_THREAD
    return RUSAGE_THREAD;
#else
    return std::nullopt;
#endif
  default:
    return std::nullopt;
  }
}

static bool matchesResourceProto(const TargetABI &ABI,
                                 const ResourceProto &Proto, FunctionType *FT) {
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
  for (auto [I, Arg] : llvm::enumerate(Args)) {
    if (!Arg.isPoison())
      continue;
    Exec.reportImmediateUB()
        << "Poison argument passed to a library call at argument index " << I
        << ".";
    return AnyValue::poison();
  }
  return std::nullopt;
}

static std::optional<Triple>
getLinuxTarget(llvm::ubi::Context &Ctx, StringRef Name, ExecutorBase &Exec) {
  Triple Target = Ctx.getTargetTriple();
  if (Target.getArch() == Triple::UnknownArch)
    Target = Triple(llvm::sys::getDefaultTargetTriple());
  if (!Target.isOSLinux() || Target.isAndroid() ||
      Target.getEnvironment() == Triple::GNUX32) {
    Exec.reportError() << Name << ": unsupported target ABI for "
                       << Target.str() << ".";
    return std::nullopt;
  }
  return Target;
}

static std::optional<unsigned> getTypeBits(const TargetABI &ABI, CType T) {
  std::optional<CTypeInfo> Info = ABI.getCType(T);
  if (!Info || Info->Size > UINT32_MAX / 8)
    return std::nullopt;
  return static_cast<unsigned>(Info->Size * 8);
}

/// Returns the target type of fsblkcnt_t and fsfilcnt_t. glibc keeps them as
/// unsigned long, while musl uses 64-bit counters even on ILP32 targets.
static std::optional<CType> getFsCountType(const TargetABI &ABI,
                                           const Triple &Target) {
  std::optional<CTypeInfo> Ptr = ABI.getCType(CType::Ptr);
  if (!Ptr)
    return std::nullopt;
  if (Ptr->Size == 8)
    return CType::Long;
  if (Ptr->Size == 4)
    return Target.isMusl() ? CType::LongLong : CType::Long;
  return std::nullopt;
}

static void storeInteger(llvm::ubi::Context &Ctx, MemoryObject &Obj,
                         uint64_t Offset, unsigned Bits, uint64_t Value,
                         bool IsSigned) {
  Ctx.store(Obj, Offset,
            AnyValue(APInt(Bits, Value, IsSigned, /*implicitTrunc=*/true)),
            Type::getIntNTy(Ctx.getContext(), Bits));
}

static std::optional<uint64_t> loadInteger(llvm::ubi::Context &Ctx,
                                           MemoryObject &Obj, uint64_t Offset,
                                           unsigned Bits, StringRef Caller,
                                           StringRef Field,
                                           ExecutorBase &Exec) {
  bool Undef = false;
  AnyValue Value =
      Ctx.load(Obj, Offset, Type::getIntNTy(Ctx.getContext(), Bits), &Undef);
  if (Undef || !Value.isInteger()) {
    Exec.reportImmediateUB()
        << Caller << ": uninitialized " << Field << " field.";
    return std::nullopt;
  }
  return Value.asInteger().getZExtValue();
}

static void zeroObject(llvm::ubi::Context &Ctx, MemoryObject &Obj,
                       uint64_t Offset, uint64_t Size) {
  std::vector<uint8_t> Zero(Size, 0);
  Ctx.storeRawBytes(Obj, Offset, Zero.data(), Zero.size());
}

std::optional<AnyValue> Libc::callResource(Function &Callee, CallBase &CB,
                                           ArrayRef<AnyValue> Args,
                                           ExecutorBase &Exec) {
  const ResourceProto *Proto = nullptr;
  for (const ResourceProto &Candidate : ResourceProtos)
    if (Candidate.Name == Callee.getName()) {
      Proto = &Candidate;
      break;
    }
  if (!Proto || !ABI)
    return std::nullopt;

  FunctionType *FT = Callee.getFunctionType();
  if (!matchesResourceProto(*ABI, *Proto, FT) ||
      !matchesResourceProto(*ABI, *Proto, CB.getFunctionType()) ||
      Args.size() != FT->getNumParams())
    return std::nullopt;

  if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
    return Poison;

  std::optional<Triple> Target = getLinuxTarget(Ctx, Proto->Name, Exec);
  if (!Target)
    return AnyValue::poison();

  std::optional<unsigned> LongBits = getTypeBits(*ABI, CType::Long);
  if (!LongBits) {
    Exec.reportError() << Proto->Name << ": unsupported target ABI.";
    return AnyValue::poison();
  }

  switch (Proto->Op) {
  case ResourceOp::GetRlimit:
  case ResourceOp::SetRlimit: {
    // Linux struct rlimit stores two target longs.
    std::optional<CStructLayout> Layout =
        ABI->layout({CType::Long, CType::Long});
    if (!Layout) {
      Exec.reportError() << Proto->Name << ": unsupported target ABI.";
      return AnyValue::poison();
    }

    std::optional<int> HostResource =
        getHostResource(static_cast<int>(Args[0].asInteger().getSExtValue()));
    if (!HostResource) {
      setErrno(ErrnoInvalid);
      return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
    }

    bool IsSet = Proto->Op == ResourceOp::SetRlimit;
    if (!checkNonNullPointer(Args[1], Proto->Name, "rlimit", Exec, Ctx))
      return AnyValue::poison();
    auto [Obj, Offset] = Exec.verifyMemAccess(Args[1].asPointer(), Layout->Size,
                                              Align(Layout->Align),
                                              /*IsStore=*/!IsSet);
    if (!Obj)
      return AnyValue::poison();

    if (!IsSet) {
      struct rlimit Host{};
      errno = 0;
      int Result = ::getrlimit(*HostResource, &Host);
      if (Result < 0) {
        setErrno(errno);
        return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
      }

      storeInteger(Ctx, *Obj, Offset + Layout->Fields[0].Offset, *LongBits,
                   static_cast<uint64_t>(Host.rlim_cur),
                   /*IsSigned=*/false);
      storeInteger(Ctx, *Obj, Offset + Layout->Fields[1].Offset, *LongBits,
                   static_cast<uint64_t>(Host.rlim_max),
                   /*IsSigned=*/false);
      return AnyValue(APInt(Exec.getIntSize(), 0));
    }

    std::optional<uint64_t> Cur =
        loadInteger(Ctx, *Obj, Offset + Layout->Fields[0].Offset, *LongBits,
                    Proto->Name, "rlim_cur", Exec);
    if (!Cur)
      return AnyValue::poison();
    std::optional<uint64_t> Max =
        loadInteger(Ctx, *Obj, Offset + Layout->Fields[1].Offset, *LongBits,
                    Proto->Name, "rlim_max", Exec);
    if (!Max)
      return AnyValue::poison();

    struct rlimit Host{};
    Host.rlim_cur = static_cast<rlim_t>(*Cur);
    Host.rlim_max = static_cast<rlim_t>(*Max);
    errno = 0;
    int Result = ::setrlimit(*HostResource, &Host);
    if (Result < 0) {
      setErrno(errno);
      return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
    }
    return AnyValue(APInt(Exec.getIntSize(), 0));
  }
  case ResourceOp::GetRusage: {
    std::optional<unsigned> TimeBits = getTypeBits(*ABI, CType::TimeT);
    std::optional<unsigned> IntBits = getTypeBits(*ABI, CType::Int);
    if (!TimeBits || !IntBits) {
      Exec.reportError() << Proto->Name << ": unsupported target ABI.";
      return AnyValue::poison();
    }

    std::optional<int> HostWho =
        getHostRusageWho(static_cast<int>(Args[0].asInteger().getSExtValue()));
    if (!HostWho) {
      setErrno(ErrnoInvalid);
      return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
    }
    if (!checkNonNullPointer(Args[1], Proto->Name, "rusage", Exec, Ctx))
      return AnyValue::poison();

    llvm::SmallVector<CType, RusageFieldCount> Fields;
    Fields.push_back(CType::TimeT);
    Fields.push_back(CType::Long);
    Fields.push_back(CType::TimeT);
    Fields.push_back(CType::Long);
    for (unsigned I = 0; I != RusageLongCount; ++I)
      Fields.push_back(CType::Long);

    std::optional<CStructLayout> Layout = ABI->layout(Fields);
    if (!Layout) {
      Exec.reportError() << Proto->Name << ": unsupported target ABI.";
      return AnyValue::poison();
    }

    auto [Obj, Offset] = Exec.verifyMemAccess(Args[1].asPointer(), Layout->Size,
                                              Align(Layout->Align),
                                              /*IsStore=*/true);
    if (!Obj)
      return AnyValue::poison();

    struct rusage Host{};
    errno = 0;
    int Result = ::getrusage(*HostWho, &Host);
    if (Result < 0) {
      setErrno(errno);
      return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
    }

    int64_t UtimeSec = static_cast<int64_t>(Host.ru_utime.tv_sec);
    int64_t StimeSec = static_cast<int64_t>(Host.ru_stime.tv_sec);
    if (!llvm::isIntN(*TimeBits, UtimeSec) ||
        !llvm::isIntN(*TimeBits, StimeSec)) {
      setErrno(ErrnoOverflow);
      return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
    }

    zeroObject(Ctx, *Obj, Offset, Layout->Size);
    storeInteger(Ctx, *Obj, Offset + Layout->Fields[0].Offset, *TimeBits,
                 static_cast<uint64_t>(UtimeSec), /*IsSigned=*/true);
    storeInteger(Ctx, *Obj, Offset + Layout->Fields[1].Offset, *LongBits,
                 static_cast<uint64_t>(Host.ru_utime.tv_usec),
                 /*IsSigned=*/false);
    storeInteger(Ctx, *Obj, Offset + Layout->Fields[2].Offset, *TimeBits,
                 static_cast<uint64_t>(StimeSec), /*IsSigned=*/true);
    storeInteger(Ctx, *Obj, Offset + Layout->Fields[3].Offset, *LongBits,
                 static_cast<uint64_t>(Host.ru_stime.tv_usec),
                 /*IsSigned=*/false);

    const std::array<long, RusageLongCount> HostLongs = {
        Host.ru_maxrss,  Host.ru_ixrss,  Host.ru_idrss,  Host.ru_isrss,
        Host.ru_minflt,  Host.ru_majflt, Host.ru_nswap,  Host.ru_inblock,
        Host.ru_oublock, Host.ru_msgsnd, Host.ru_msgrcv, Host.ru_nsignals,
        Host.ru_nvcsw,   Host.ru_nivcsw,
    };
    for (unsigned I = 0; I != RusageLongCount; ++I)
      storeInteger(Ctx, *Obj, Offset + Layout->Fields[4 + I].Offset, *LongBits,
                   static_cast<uint64_t>(HostLongs[I]), /*IsSigned=*/true);
    return AnyValue(APInt(*IntBits, 0));
  }
  case ResourceOp::GetLoadAvg: {
    int Nelem = static_cast<int>(Args[1].asInteger().getSExtValue());
    if (Nelem > 0 &&
        !checkNonNullPointer(Args[0], "getloadavg", "loadavg", Exec, Ctx))
      return AnyValue::poison();
    // Delegate the remaining argument and result handling to the unistd shim,
    // which owns getloadavg, so the two implementations cannot diverge.
    return callUnistd(Callee, CB, Args, Exec);
  }
  case ResourceOp::StatVfs:
  case ResourceOp::FStatVfs: {
    bool IsFd = Proto->Op == ResourceOp::FStatVfs;
    std::optional<CType> FsCount = getFsCountType(*ABI, *Target);
    if (!FsCount) {
      Exec.reportError() << Proto->Name << ": unsupported target ABI.";
      return AnyValue::poison();
    }
    std::optional<unsigned> FsBits = getTypeBits(*ABI, *FsCount);
    if (!FsBits) {
      Exec.reportError() << Proto->Name << ": unsupported target ABI.";
      return AnyValue::poison();
    }

    llvm::SmallVector<CType, 17> Fields = {
        CType::Long, CType::Long, *FsCount,   *FsCount,    *FsCount,
        *FsCount,    *FsCount,    *FsCount,   CType::Long, CType::Long,
        CType::Long, CType::Int,  CType::Int, CType::Int,  CType::Int,
        CType::Int,  CType::Int,
    };
    std::optional<CStructLayout> Layout = ABI->layout(Fields);
    if (!Layout) {
      Exec.reportError() << Proto->Name << ": unsupported target ABI.";
      return AnyValue::poison();
    }

    std::optional<std::string> Path;
    if (!IsFd) {
      if (!checkNonNullPointer(Args[0], Proto->Name, "path", Exec, Ctx))
        return AnyValue::poison();
      Path = Exec.readCString(Args[0].asPointer());
      if (!Path)
        return AnyValue::poison();
    }

    if (!checkNonNullPointer(Args[1], Proto->Name, "buffer", Exec, Ctx))
      return AnyValue::poison();
    auto [Obj, Offset] = Exec.verifyMemAccess(Args[1].asPointer(), Layout->Size,
                                              Align(Layout->Align),
                                              /*IsStore=*/true);
    if (!Obj)
      return AnyValue::poison();

    std::optional<int> HostFd;
    if (IsFd) {
      HostFd =
          getHostFd(static_cast<int>(Args[0].asInteger().getSExtValue()), Exec);
      if (!HostFd)
        return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
    }

    struct statvfs Host{};
    errno = 0;
    int Result =
        IsFd ? ::fstatvfs(*HostFd, &Host) : ::statvfs(Path->c_str(), &Host);
    if (Result < 0) {
      setErrno(errno);
      return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
    }

    struct StatVfsField {
      unsigned Index;
      uint64_t Value;
      unsigned Bits;
    };
    const StatVfsField Values[] = {
        {0, static_cast<uint64_t>(Host.f_bsize), *LongBits},
        {1, static_cast<uint64_t>(Host.f_frsize), *LongBits},
        {2, static_cast<uint64_t>(Host.f_blocks), *FsBits},
        {3, static_cast<uint64_t>(Host.f_bfree), *FsBits},
        {4, static_cast<uint64_t>(Host.f_bavail), *FsBits},
        {5, static_cast<uint64_t>(Host.f_files), *FsBits},
        {6, static_cast<uint64_t>(Host.f_ffree), *FsBits},
        {7, static_cast<uint64_t>(Host.f_favail), *FsBits},
        {8, static_cast<uint64_t>(Host.f_fsid), *LongBits},
        {9, static_cast<uint64_t>(Host.f_flag), *LongBits},
        {10, static_cast<uint64_t>(Host.f_namemax), *LongBits},
    };

    zeroObject(Ctx, *Obj, Offset, Layout->Size);
    for (const StatVfsField &Field : Values)
      storeInteger(Ctx, *Obj, Offset + Layout->Fields[Field.Index].Offset,
                   Field.Bits, Field.Value, /*IsSigned=*/false);
    return AnyValue(APInt(Exec.getIntSize(), 0));
  }
  case ResourceOp::PathConf:
  case ResourceOp::FPathConf: {
    bool IsFd = Proto->Op == ResourceOp::FPathConf;

    std::optional<std::string> Path;
    if (!IsFd) {
      if (!checkNonNullPointer(Args[0], Proto->Name, "path", Exec, Ctx))
        return AnyValue::poison();
      Path = Exec.readCString(Args[0].asPointer());
      if (!Path)
        return AnyValue::poison();
    }

    std::optional<int> HostFd;
    if (IsFd) {
      HostFd =
          getHostFd(static_cast<int>(Args[0].asInteger().getSExtValue()), Exec);
      if (!HostFd)
        return AnyValue(APInt::getAllOnes(*LongBits));
    }

    int Name = static_cast<int>(Args[1].asInteger().getSExtValue());
    errno = 0;
    long Result =
        IsFd ? ::fpathconf(*HostFd, Name) : ::pathconf(Path->c_str(), Name);
    if (Result < 0 && errno != 0)
      setErrno(errno);
    return AnyValue(APInt(*LongBits, static_cast<uint64_t>(Result),
                          /*isSigned=*/true, /*implicitTrunc=*/true));
  }
  }
  llvm_unreachable("unhandled resource function");
}

} // namespace pllvm::ubi
