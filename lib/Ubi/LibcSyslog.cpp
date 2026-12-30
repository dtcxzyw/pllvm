// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <optional>
#include <random>
#include <string>
#include <vector>

#if defined(__linux__)
#include <sys/random.h>
#include <sys/statfs.h>
#include <sys/sysinfo.h>
#elif defined(__APPLE__)
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/random.h>
#endif

#if defined(__unix__) || defined(__APPLE__)
#include <syslog.h>
#endif

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

namespace {

/// Linux ENOSYS. The shims report their own host availability with the guest's
/// Linux errno numbers instead of leaking a different host's numbering.
[[maybe_unused]] constexpr int ErrnoNoSys = 38;

/// The guest ident passed to openlog is only borrowed by the host, so keep an
/// owned copy alive for as long as the host logging state may refer to it.
thread_local std::string HostOpenlogIdent;

enum class SyslogFunc {
  Openlog,
  Syslog,
  Closelog,
  Setlogmask,
  Sysinfo,
  Statfs,
  Fstatfs,
  Getrandom,
  Getentropy,
  Syscall,
  Arc4random,
  Arc4randomBuf,
  Arc4randomUniform,
};

struct SyslogProto {
  StringLiteral Name;
  SyslogFunc Func;
  CType Return;
  ArrayRef<CType> Params;
  bool VarArg = false;
};

constexpr CType OpenlogParams[] = {CType::Ptr, CType::Int, CType::Int};
constexpr CType SyslogParams[] = {CType::Int, CType::Ptr};
constexpr CType SetlogmaskParams[] = {CType::Int};
constexpr CType SysinfoParams[] = {CType::Ptr};
constexpr CType StatfsParams[] = {CType::Ptr, CType::Ptr};
constexpr CType FstatfsParams[] = {CType::Int, CType::Ptr};
constexpr CType GetrandomParams[] = {CType::Ptr, CType::SizeT, CType::Int};
constexpr CType SyscallParams[] = {CType::Long};
constexpr CType GetentropyParams[] = {CType::Ptr, CType::SizeT};
constexpr CType Arc4randomBufParams[] = {CType::Ptr, CType::SizeT};
constexpr CType Arc4randomUniformParams[] = {CType::Int};

constexpr SyslogProto Protos[] = {
    {"openlog", SyslogFunc::Openlog, CType::Void, OpenlogParams, false},
    {"syslog", SyslogFunc::Syslog, CType::Void, SyslogParams, true},
    {"closelog", SyslogFunc::Closelog, CType::Void, {}, false},
    {"setlogmask", SyslogFunc::Setlogmask, CType::Int, SetlogmaskParams, false},
    {"sysinfo", SyslogFunc::Sysinfo, CType::Int, SysinfoParams, false},
    {"statfs", SyslogFunc::Statfs, CType::Int, StatfsParams, false},
    {"fstatfs", SyslogFunc::Fstatfs, CType::Int, FstatfsParams, false},
    {"getrandom", SyslogFunc::Getrandom, CType::SSizeT, GetrandomParams, false},
    {"getentropy", SyslogFunc::Getentropy, CType::Int, GetentropyParams, false},
    {"syscall", SyslogFunc::Syscall, CType::Long, SyscallParams, true},
    {"arc4random", SyslogFunc::Arc4random, CType::Int, {}, false},
    {"arc4random_buf", SyslogFunc::Arc4randomBuf, CType::Void,
     Arc4randomBufParams, false},
    {"arc4random_uniform", SyslogFunc::Arc4randomUniform, CType::Int,
     Arc4randomUniformParams, false},
};

/// Guest offsets of the Linux struct sysinfo fields that do not follow the
/// natural layout of an array of longs: the explicit pad after procs, the
/// mem_unit field, and the trailing flexible byte array.
struct SysinfoLayout {
  uint64_t Size = 0;
  uint64_t Alignment = 1;
  unsigned LongBits = 0;
  unsigned IntBits = 0;
  uint64_t LoadsOffset = 0;
  uint64_t ProcsOffset = 0;
  uint64_t TotalHighOffset = 0;
  uint64_t MemUnitOffset = 0;
};

struct SysinfoValues {
  int64_t Uptime = 0;
  uint64_t Loads[3] = {};
  uint64_t TotalRam = 0;
  uint64_t FreeRam = 0;
  uint64_t SharedRam = 0;
  uint64_t BufferRam = 0;
  uint64_t TotalSwap = 0;
  uint64_t FreeSwap = 0;
  uint16_t Procs = 0;
  uint64_t TotalHigh = 0;
  uint64_t FreeHigh = 0;
  uint32_t MemUnit = 0;
};

struct StatfsValues {
  int64_t Type = 0;
  int64_t Bsize = 0;
  uint64_t Blocks = 0;
  uint64_t Bfree = 0;
  uint64_t Bavail = 0;
  uint64_t Files = 0;
  uint64_t Ffree = 0;
  int32_t Fsid0 = 0;
  int32_t Fsid1 = 0;
  int64_t NameLen = 0;
  int64_t Frsize = 0;
  int64_t Flags = 0;
};

} // namespace

static const SyslogProto *lookupSyslogProto(StringRef Name) {
  for (const SyslogProto &Proto : Protos)
    if (Proto.Name == Name)
      return &Proto;
  return nullptr;
}

static bool matchesSyslogProto(const TargetABI &ABI, const SyslogProto &Proto,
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

/// Enforce the libcall-wide no-poison rule for the extension hook, mirroring
/// the check that Libc::call performs for TableGen entries.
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

static Triple getGuestTriple(const Module &M) {
  Triple T(M.getTargetTriple());
  if (T.getArch() == Triple::UnknownArch)
    T = Triple(sys::getDefaultTargetTriple());
  return T;
}

static bool isLinuxGuest(const Module &M) {
  Triple T = getGuestTriple(M);
  return T.isOSLinux() && !T.isAndroid() &&
         T.getEnvironment() != Triple::GNUX32;
}

static std::optional<SysinfoLayout> getSysinfoLayout(const TargetABI &ABI) {
  std::optional<CTypeInfo> LongInfo = ABI.getCType(CType::Long);
  std::optional<CTypeInfo> IntInfo = ABI.getCType(CType::Int);
  if (!LongInfo || !IntInfo || IntInfo->Size != 4)
    return std::nullopt;

  uint64_t LongSize = LongInfo->Size;
  if (LongSize != 4 && LongSize != 8)
    return std::nullopt;
  if (2 * LongSize + IntInfo->Size > 20)
    return std::nullopt;

  uint64_t ProcsOffset = 10 * LongSize;
  uint64_t TotalHighOffset = alignTo(ProcsOffset + 2 * 2, LongInfo->Align);
  uint64_t MemUnitOffset = TotalHighOffset + 2 * LongSize;
  if (MemUnitOffset % IntInfo->Align != 0)
    return std::nullopt;

  return SysinfoLayout{
      alignTo(TotalHighOffset + 20, LongInfo->Align),
      LongInfo->Align,
      static_cast<unsigned>(LongSize * 8),
      static_cast<unsigned>(IntInfo->Size * 8),
      LongSize,
      ProcsOffset,
      TotalHighOffset,
      MemUnitOffset,
  };
}

static bool hostSysinfo(SysinfoValues &Values, int &HostErrno) {
#if defined(__linux__)
  struct sysinfo Host;
  errno = 0;
  if (::sysinfo(&Host) < 0) {
    HostErrno = errno;
    return false;
  }

  Values.Uptime = static_cast<int64_t>(Host.uptime);
  Values.Loads[0] = static_cast<uint64_t>(Host.loads[0]);
  Values.Loads[1] = static_cast<uint64_t>(Host.loads[1]);
  Values.Loads[2] = static_cast<uint64_t>(Host.loads[2]);
  Values.TotalRam = static_cast<uint64_t>(Host.totalram);
  Values.FreeRam = static_cast<uint64_t>(Host.freeram);
  Values.SharedRam = static_cast<uint64_t>(Host.sharedram);
  Values.BufferRam = static_cast<uint64_t>(Host.bufferram);
  Values.TotalSwap = static_cast<uint64_t>(Host.totalswap);
  Values.FreeSwap = static_cast<uint64_t>(Host.freeswap);
  Values.Procs = static_cast<uint16_t>(Host.procs);
  Values.TotalHigh = static_cast<uint64_t>(Host.totalhigh);
  Values.FreeHigh = static_cast<uint64_t>(Host.freehigh);
  Values.MemUnit = static_cast<uint32_t>(Host.mem_unit);
  return true;
#else
  (void)Values;
  HostErrno = ErrnoNoSys;
  return false;
#endif
}

/// Guest layout of the Linux struct statfs. fsblkcnt_t and fsfilcnt_t are
/// target longs on the Linux ABIs pllvm models, and fsid_t is two ints.
static std::optional<CStructLayout> getStatfsLayout(const TargetABI &ABI) {
  static constexpr CType Fields[] = {
      CType::Long, CType::Long, CType::Long, CType::Long,
      CType::Long, CType::Long, CType::Long, CType::Int,
      CType::Int,  CType::Long, CType::Long, CType::Long,
      CType::Long, CType::Long, CType::Long, CType::Long,
  };
  return ABI.layout(Fields);
}

static int hostStatfs(const char *Path, bool IsFstatfs, int HostFd,
                      StatfsValues &Values, int &HostErrno) {
#if defined(__linux__) || defined(__APPLE__)
  struct statfs Host;
  errno = 0;
  int Result = IsFstatfs ? ::fstatfs(HostFd, &Host) : ::statfs(Path, &Host);
  HostErrno = errno;
  if (Result < 0)
    return -1;

  Values.Type = static_cast<int64_t>(Host.f_type);
  Values.Bsize = static_cast<int64_t>(Host.f_bsize);
  Values.Blocks = static_cast<uint64_t>(Host.f_blocks);
  Values.Bfree = static_cast<uint64_t>(Host.f_bfree);
  Values.Bavail = static_cast<uint64_t>(Host.f_bavail);
  Values.Files = static_cast<uint64_t>(Host.f_files);
  Values.Ffree = static_cast<uint64_t>(Host.f_ffree);
  Values.Flags = static_cast<int64_t>(Host.f_flags);
#if defined(__APPLE__)
  Values.Fsid0 = Host.f_fsid.val[0];
  Values.Fsid1 = Host.f_fsid.val[1];
#else
  Values.Fsid0 = Host.f_fsid.__val[0];
  Values.Fsid1 = Host.f_fsid.__val[1];
  Values.NameLen = static_cast<int64_t>(Host.f_namelen);
  Values.Frsize = static_cast<int64_t>(Host.f_frsize);
#endif
  return 0;
#else
  (void)Path;
  (void)IsFstatfs;
  (void)HostFd;
  HostErrno = ErrnoNoSys;
  return -1;
#endif
}

static std::optional<uint64_t> getGetRandomSyscallNumber(const Module &M) {
  if (!isLinuxGuest(M))
    return std::nullopt;
  Triple T = getGuestTriple(M);
  switch (T.getArch()) {
  case Triple::x86_64:
    return 318;
  case Triple::x86:
    return 355;
  case Triple::aarch64:
  case Triple::aarch64_be:
  case Triple::aarch64_32:
  case Triple::riscv32:
  case Triple::riscv64:
  case Triple::riscv64be:
    return 278;
  case Triple::arm:
  case Triple::thumb:
    return 384;
  case Triple::ppc:
  case Triple::ppcle:
  case Triple::ppc64:
  case Triple::ppc64le:
    return 359;
  case Triple::systemz:
    return 349;
  default:
    return std::nullopt;
  }
}

static ssize_t hostGetRandom(void *Buffer, size_t Count, unsigned Flags,
                             int &HostErrno) {
#if defined(__linux__)
  errno = 0;
  ssize_t Result = ::getrandom(Buffer, Count, Flags);
  HostErrno = errno;
  return Result;
#elif defined(__APPLE__)
  if (Flags != 0) {
    HostErrno = EINVAL;
    return -1;
  }
  uint8_t *Out = static_cast<uint8_t *>(Buffer);
  size_t Done = 0;
  while (Done < Count) {
    size_t Chunk = std::min<size_t>(Count - Done, 256);
    if (::getentropy(Out + Done, Chunk) != 0) {
      HostErrno = errno;
      return Done == 0 ? -1 : static_cast<ssize_t>(Done);
    }
    Done += Chunk;
  }
  HostErrno = 0;
  return static_cast<ssize_t>(Done);
#else
  if (Flags != 0) {
    HostErrno = EINVAL;
    return -1;
  }
  std::random_device Device;
  uint8_t *Out = static_cast<uint8_t *>(Buffer);
  for (size_t I = 0; I != Count; ++I)
    Out[I] = static_cast<uint8_t>(Device());
  HostErrno = 0;
  return static_cast<ssize_t>(Count);
#endif
}

static bool fillHostRandom(void *Buffer, size_t Count, int &HostErrno) {
  uint8_t *Out = static_cast<uint8_t *>(Buffer);
  size_t Done = 0;
  while (Done < Count) {
    int Error = 0;
    ssize_t Result = hostGetRandom(Out + Done, Count - Done, 0, Error);
    if (Result <= 0) {
      HostErrno = Error != 0 ? Error : 5;
      return false;
    }
    Done += static_cast<size_t>(Result);
  }
  HostErrno = 0;
  return true;
}

/// Stores the low Bits bits of Value at Offset. The host record was zeroed
/// first, so padding and reserved fields stay deterministic. Narrow targets
/// see the same truncation a C assignment to the target field would perform.
static void storeInteger(Context &Ctx, MemoryObject &Obj, uint64_t Offset,
                         unsigned Bits, uint64_t Value) {
  uint64_t Masked = Bits == 64 ? Value : Value & ((uint64_t{1} << Bits) - 1);
  Ctx.store(Obj, Offset, AnyValue(APInt(Bits, Masked)),
            Type::getIntNTy(Ctx.getContext(), Bits));
}

static AnyValue allOnes(unsigned Bits) {
  return AnyValue(APInt::getAllOnes(Bits));
}

std::optional<AnyValue> Libc::getrandom(ArrayRef<AnyValue> Args,
                                        ExecutorBase &Exec, StringRef Name) {
  unsigned SSBits = getSSizeTBits();
  if (SSBits == 0) {
    Exec.reportError() << Name << ": unsupported target ABI.";
    return AnyValue::poison();
  }
  if (Args.size() < 3 || !Args[0].isPointer() || !Args[1].isInteger() ||
      !Args[2].isInteger()) {
    Exec.reportImmediateUB() << Name << ": invalid getrandom arguments.";
    return AnyValue::poison();
  }

  uint64_t Count = Args[1].asInteger().getZExtValue();
  unsigned Flags = static_cast<unsigned>(Args[2].asInteger().getZExtValue());
  if constexpr (sizeof(size_t) < sizeof(uint64_t)) {
    if (Count > std::numeric_limits<size_t>::max()) {
      setErrno(ErrnoInvalid);
      return allOnes(SSBits);
    }
  }

  uint8_t *Buffer = nullptr;
  size_t HostCount = 0;
  std::vector<uint8_t> Bytes;
  MemoryObject *Obj = nullptr;
  uint64_t Offset = 0;
  if (Count != 0) {
    if (!checkNonNullPointer(Args[0], Name, "buffer", Exec, Ctx))
      return AnyValue::poison();
    auto [StoreObj, StoreOffset] =
        Exec.verifyMemAccess(Args[0].asPointer(), Count, Align(1), true);
    if (!StoreObj)
      return AnyValue::poison();
    Obj = StoreObj;
    Offset = StoreOffset;
    HostCount = static_cast<size_t>(Count);
    Bytes.resize(HostCount);
    Buffer = Bytes.data();
  }

  int HostErrno = 0;
  ssize_t Result = hostGetRandom(Buffer, HostCount, Flags, HostErrno);
  if (Result < 0) {
    setErrno(HostErrno);
    return allOnes(SSBits);
  }
  if (Result > 0)
    Ctx.storeRawBytes(*Obj, Offset, Bytes.data(), static_cast<size_t>(Result));
  return AnyValue(APInt(SSBits, static_cast<uint64_t>(Result),
                        /*isSigned=*/true));
}

std::optional<AnyValue> Libc::callSyslog(Function &Callee, CallBase &CB,
                                         ArrayRef<AnyValue> Args,
                                         ExecutorBase &Exec) {
  const SyslogProto *Proto = lookupSyslogProto(Callee.getName());
  if (!Proto)
    return std::nullopt;

  // Validate both the declaration and the call operand type so a bitcast call
  // with unexpected argument types cannot reach asPointer()/asInteger().
  FunctionType *FT = Callee.getFunctionType();
  if (!ABI || !matchesSyslogProto(*ABI, *Proto, FT) ||
      !matchesSyslogProto(*ABI, *Proto, CB.getFunctionType()) ||
      Args.size() != CB.arg_size())
    return std::nullopt;
  if (Proto->VarArg ? Args.size() < Proto->Params.size()
                    : Args.size() != Proto->Params.size())
    return std::nullopt;

  if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
    return Poison;

  switch (Proto->Func) {
  case SyslogFunc::Openlog: {
    int Option = static_cast<int>(Args[1].asInteger().getSExtValue());
    int Facility = static_cast<int>(Args[2].asInteger().getSExtValue());
    std::optional<std::string> Ident;
    if (!Args[0].asPointer().isNullPtr(0, Ctx.getDataLayout())) {
      Ident = Exec.readCString(Args[0].asPointer());
      if (!Ident)
        return AnyValue::poison();
    }
#if defined(__unix__) || defined(__APPLE__)
    if (Ident) {
      HostOpenlogIdent = std::move(*Ident);
      ::openlog(HostOpenlogIdent.c_str(), Option, Facility);
    } else {
      HostOpenlogIdent.clear();
      ::openlog(nullptr, Option, Facility);
    }
#else
    (void)Option;
    (void)Facility;
#endif
    return AnyValue();
  }

  case SyslogFunc::Syslog: {
    int Priority = static_cast<int>(Args[0].asInteger().getSExtValue());
    if (!checkNonNullPointer(Args[1], "syslog", "format", Exec, Ctx))
      return AnyValue::poison();
    std::string Message;
    std::optional<int> Result = formatMessage(Args, 1, Exec, Message);
    if (!Result)
      return AnyValue::poison();
#if defined(__unix__) || defined(__APPLE__)
    ::syslog(Priority, "%s", Message.c_str());
#else
    (void)Priority;
#endif
    return AnyValue();
  }

  case SyslogFunc::Closelog:
#if defined(__unix__) || defined(__APPLE__)
    ::closelog();
    HostOpenlogIdent.clear();
#endif
    return AnyValue();

  case SyslogFunc::Setlogmask: {
    int Mask = static_cast<int>(Args[0].asInteger().getSExtValue());
#if defined(__unix__) || defined(__APPLE__)
    int Previous = ::setlogmask(Mask);
#else
    static int PreviousMask = 0xFF;
    int Previous = PreviousMask;
    if (Mask != 0)
      PreviousMask = Mask;
#endif
    return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(Previous),
                          /*isSigned=*/true));
  }

  case SyslogFunc::Sysinfo: {
    if (!isLinuxGuest(Ctx.getModule())) {
      Exec.reportError() << "sysinfo: unsupported target ABI for "
                         << getGuestTriple(Ctx.getModule()).str() << ".";
      return AnyValue::poison();
    }
    std::optional<SysinfoLayout> Layout = getSysinfoLayout(*ABI);
    if (!Layout) {
      Exec.reportError() << "sysinfo: unsupported target ABI.";
      return AnyValue::poison();
    }

    if (!checkNonNullPointer(Args[0], "sysinfo", "buffer", Exec, Ctx))
      return AnyValue::poison();
    auto [Obj, Offset] = Exec.verifyMemAccess(Args[0].asPointer(), Layout->Size,
                                              Align(Layout->Alignment), true);
    if (!Obj)
      return AnyValue::poison();

    SysinfoValues Values;
    int HostErrno = 0;
    if (!hostSysinfo(Values, HostErrno)) {
      setErrno(HostErrno);
      return allOnes(Exec.getIntSize());
    }

    std::vector<uint8_t> Zero(Layout->Size, 0);
    Ctx.storeRawBytes(*Obj, Offset, Zero.data(), Zero.size());

    uint64_t LongSize = Layout->LongBits / 8;
    storeInteger(Ctx, *Obj, Offset, Layout->LongBits,
                 static_cast<uint64_t>(Values.Uptime));
    const uint64_t WideValues[] = {
        Values.Loads[0],  Values.Loads[1],  Values.Loads[2],
        Values.TotalRam,  Values.FreeRam,   Values.SharedRam,
        Values.BufferRam, Values.TotalSwap, Values.FreeSwap,
    };
    for (auto [I, Value] : enumerate(WideValues))
      storeInteger(Ctx, *Obj, Offset + Layout->LoadsOffset + I * LongSize,
                   Layout->LongBits, Value);
    storeInteger(Ctx, *Obj, Offset + Layout->ProcsOffset, 16, Values.Procs);
    storeInteger(Ctx, *Obj, Offset + Layout->TotalHighOffset, Layout->LongBits,
                 Values.TotalHigh);
    storeInteger(Ctx, *Obj, Offset + Layout->TotalHighOffset + LongSize,
                 Layout->LongBits, Values.FreeHigh);
    storeInteger(Ctx, *Obj, Offset + Layout->MemUnitOffset, Layout->IntBits,
                 Values.MemUnit);
    return AnyValue(APInt(Exec.getIntSize(), 0));
  }

  case SyslogFunc::Statfs:
  case SyslogFunc::Fstatfs: {
    if (!isLinuxGuest(Ctx.getModule())) {
      Exec.reportError() << Proto->Name << ": unsupported target ABI for "
                         << getGuestTriple(Ctx.getModule()).str() << ".";
      return AnyValue::poison();
    }
    std::optional<CStructLayout> Layout = getStatfsLayout(*ABI);
    std::optional<CTypeInfo> LongInfo = ABI->getCType(CType::Long);
    std::optional<CTypeInfo> IntInfo = ABI->getCType(CType::Int);
    if (!Layout || !LongInfo || !IntInfo || IntInfo->Size != 4) {
      Exec.reportError() << Proto->Name << ": unsupported target ABI.";
      return AnyValue::poison();
    }
    // The layout is { long f_type, long f_bsize, six fsblkcnt_t/fsfilcnt_t,
    // fsid_t, long f_namelen, long f_frsize, long f_flags, long f_spare[4] }.
    constexpr unsigned TypeIndex = 0;
    constexpr unsigned BsizeIndex = 1;
    constexpr unsigned BlocksIndex = 2;
    constexpr unsigned BfreeIndex = 3;
    constexpr unsigned BavailIndex = 4;
    constexpr unsigned FilesIndex = 5;
    constexpr unsigned FfreeIndex = 6;
    constexpr unsigned Fsid0Index = 7;
    constexpr unsigned Fsid1Index = 8;
    constexpr unsigned NameLenIndex = 9;
    constexpr unsigned FrsizeIndex = 10;
    constexpr unsigned FlagsIndex = 11;

    if (!checkNonNullPointer(Args[1], Proto->Name, "buffer", Exec, Ctx))
      return AnyValue::poison();
    auto [Obj, Offset] = Exec.verifyMemAccess(Args[1].asPointer(), Layout->Size,
                                              Align(Layout->Align), true);
    if (!Obj)
      return AnyValue::poison();

    std::optional<std::string> Path;
    std::optional<int> HostFd;
    if (Proto->Func == SyslogFunc::Statfs) {
      if (!checkNonNullPointer(Args[0], Proto->Name, "path", Exec, Ctx))
        return AnyValue::poison();
      Path = Exec.readCString(Args[0].asPointer());
      if (!Path)
        return AnyValue::poison();
    } else {
      int GuestFd = static_cast<int>(Args[0].asInteger().getSExtValue());
      HostFd = getHostFd(GuestFd, Exec);
      if (!HostFd)
        return allOnes(Exec.getIntSize());
    }

    StatfsValues Values;
    int HostErrno = 0;
    if (hostStatfs(Path ? Path->c_str() : nullptr,
                   Proto->Func == SyslogFunc::Fstatfs, HostFd.value_or(-1),
                   Values, HostErrno) < 0) {
      setErrno(HostErrno);
      return allOnes(Exec.getIntSize());
    }

    std::vector<uint8_t> Zero(Layout->Size, 0);
    Ctx.storeRawBytes(*Obj, Offset, Zero.data(), Zero.size());
    unsigned LongBits = static_cast<unsigned>(LongInfo->Size * 8);
    unsigned IntBits = static_cast<unsigned>(IntInfo->Size * 8);
    auto StoreField = [&](MemoryObject &Record, uint64_t Base, unsigned Index,
                          unsigned Bits, uint64_t Value) {
      storeInteger(Ctx, Record, Base + Layout->Fields[Index].Offset, Bits,
                   Value);
    };
    StoreField(*Obj, Offset, TypeIndex, LongBits,
               static_cast<uint64_t>(Values.Type));
    StoreField(*Obj, Offset, BsizeIndex, LongBits,
               static_cast<uint64_t>(Values.Bsize));
    StoreField(*Obj, Offset, BlocksIndex, LongBits, Values.Blocks);
    StoreField(*Obj, Offset, BfreeIndex, LongBits, Values.Bfree);
    StoreField(*Obj, Offset, BavailIndex, LongBits, Values.Bavail);
    StoreField(*Obj, Offset, FilesIndex, LongBits, Values.Files);
    StoreField(*Obj, Offset, FfreeIndex, LongBits, Values.Ffree);
    StoreField(*Obj, Offset, Fsid0Index, IntBits,
               static_cast<uint64_t>(Values.Fsid0));
    StoreField(*Obj, Offset, Fsid1Index, IntBits,
               static_cast<uint64_t>(Values.Fsid1));
    StoreField(*Obj, Offset, NameLenIndex, LongBits,
               static_cast<uint64_t>(Values.NameLen));
    StoreField(*Obj, Offset, FrsizeIndex, LongBits,
               static_cast<uint64_t>(Values.Frsize));
    StoreField(*Obj, Offset, FlagsIndex, LongBits,
               static_cast<uint64_t>(Values.Flags));
    return AnyValue(APInt(Exec.getIntSize(), 0));
  }

  case SyslogFunc::Getrandom:
    return getrandom(Args, Exec, "getrandom");

  case SyslogFunc::Syscall: {
    uint64_t Number = Args[0].asInteger().getZExtValue();
    std::optional<uint64_t> GetRandomNumber =
        getGetRandomSyscallNumber(Ctx.getModule());
    unsigned LongBits = getSSizeTBits();
    if (LongBits == 0) {
      Exec.reportError() << "syscall: unsupported target ABI.";
      return AnyValue::poison();
    }
    if (!GetRandomNumber || Number != *GetRandomNumber) {
      setErrno(ErrnoNoSys);
      return allOnes(LongBits);
    }
    if (Args.size() < 4) {
      Exec.reportImmediateUB() << "syscall: missing getrandom arguments.";
      return AnyValue::poison();
    }
    return getrandom(Args.drop_front(1), Exec, "syscall");
  }

  case SyslogFunc::Getentropy: {
    uint64_t Count = Args[1].asInteger().getZExtValue();
    if (Count > 256) {
      setErrno(ErrnoIo);
      return allOnes(Exec.getIntSize());
    }
    if (Count == 0)
      return AnyValue(APInt(Exec.getIntSize(), 0));
    if (!checkNonNullPointer(Args[0], "getentropy", "buffer", Exec, Ctx))
      return AnyValue::poison();
    auto [Obj, Offset] =
        Exec.verifyMemAccess(Args[0].asPointer(), Count, Align(1), true);
    if (!Obj)
      return AnyValue::poison();

    std::vector<uint8_t> Bytes(static_cast<size_t>(Count));
    size_t Done = 0;
    while (Done < Bytes.size()) {
      int HostErrno = 0;
      ssize_t Result =
          hostGetRandom(Bytes.data() + Done, Bytes.size() - Done, 0, HostErrno);
      if (Result <= 0) {
        setErrno(HostErrno != 0 ? HostErrno : ErrnoIo);
        return allOnes(Exec.getIntSize());
      }
      Done += static_cast<size_t>(Result);
    }
    Ctx.storeRawBytes(*Obj, Offset, Bytes.data(), Bytes.size());
    return AnyValue(APInt(Exec.getIntSize(), 0));
  }

  case SyslogFunc::Arc4random: {
    uint32_t Value = 0;
    int HostErrno = 0;
    if (!fillHostRandom(&Value, sizeof(Value), HostErrno)) {
      Exec.reportError() << "arc4random: failed to obtain random bytes.";
      return AnyValue::poison();
    }
    return AnyValue(APInt(Exec.getIntSize(), Value));
  }

  case SyslogFunc::Arc4randomBuf: {
    uint64_t Count = Args[1].asInteger().getZExtValue();
    if (Count == 0)
      return AnyValue();
    if constexpr (sizeof(size_t) < sizeof(uint64_t)) {
      if (Count > std::numeric_limits<size_t>::max()) {
        Exec.reportError() << "arc4random_buf: buffer size is too large.";
        return AnyValue();
      }
    }
    if (!checkNonNullPointer(Args[0], "arc4random_buf", "buffer", Exec, Ctx))
      return AnyValue::poison();
    auto [Obj, Offset] =
        Exec.verifyMemAccess(Args[0].asPointer(), Count, Align(1), true);
    if (!Obj)
      return AnyValue::poison();

    std::vector<uint8_t> Bytes(static_cast<size_t>(Count));
    int HostErrno = 0;
    if (!fillHostRandom(Bytes.data(), Bytes.size(), HostErrno)) {
      Exec.reportError() << "arc4random_buf: failed to obtain random bytes.";
      return AnyValue();
    }
    Ctx.storeRawBytes(*Obj, Offset, Bytes.data(), Bytes.size());
    return AnyValue();
  }

  case SyslogFunc::Arc4randomUniform: {
    uint32_t Bound = static_cast<uint32_t>(Args[0].asInteger().getZExtValue());
    if (Bound < 2)
      return AnyValue(APInt(Exec.getIntSize(), 0));
    uint32_t Threshold = (0u - Bound) % Bound;
    uint32_t Value = 0;
    do {
      int HostErrno = 0;
      if (!fillHostRandom(&Value, sizeof(Value), HostErrno)) {
        Exec.reportError()
            << "arc4random_uniform: failed to obtain random bytes.";
        return AnyValue::poison();
      }
    } while (Value < Threshold);
    return AnyValue(APInt(Exec.getIntSize(), Value % Bound));
  }
  }
  llvm_unreachable("unhandled syslog function");
}

} // namespace pllvm::ubi
