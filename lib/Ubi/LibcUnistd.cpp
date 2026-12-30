// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/ErrorHandling.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <sys/resource.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#if defined(__linux__)
#include <sys/auxv.h>
#endif

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

#if defined(_WIN32)

std::optional<AnyValue> Libc::callUnistd(Function &Callee, CallBase &CB,
                                         ArrayRef<AnyValue> Args,
                                         ExecutorBase &Exec) {
  (void)Callee;
  (void)CB;
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

#else

namespace {

enum class UnistdOp {
  Chown,
  Fchown,
  Lchown,
  Chroot,
  Fchdir,
  TtyName,
  TtyNameR,
  GetLogin,
  GetLoginR,
  GetHostName,
  SetHostName,
  GetDomainName,
  SetDomainName,
  GetPriority,
  SetPriority,
  Nice,
  ConfStr,
  Pipe2,
  Dup3,
  PreRead,
  PreWrite,
  FDataSync,
  CopyFileRange,
  SyncFileRange,
  GetLoadAvg,
  GetNProcs,
  GetNProcsConf,
  GetAuxVal,
  GetHostId,
  SetHostId,
};

struct UnistdProto {
  StringLiteral Name;
  UnistdOp Op;
  CType Return;
  ArrayRef<CType> Params;
};

static const CType PtrParam[] = {CType::Ptr};
static const CType IntParam[] = {CType::Int};
static const CType LongParam[] = {CType::Long};
static const CType PtrSizeParams[] = {CType::Ptr, CType::SizeT};
static const CType IntPtrSizeParams[] = {CType::Int, CType::Ptr, CType::SizeT};
static const CType PtrIntIntParams[] = {CType::Ptr, CType::Int, CType::Int};
static const CType IntIntIntParams[] = {CType::Int, CType::Int, CType::Int};
static const CType PtrIntParams[] = {CType::Ptr, CType::Int};
static const CType IntIntParams[] = {CType::Int, CType::Int};
static const CType IntPtrSizeOffParams[] = {CType::Int, CType::Ptr,
                                            CType::SizeT, CType::OffT};
static const CType IntPtrSizeOff64Params[] = {CType::Int, CType::Ptr,
                                              CType::SizeT, CType::LongLong};
static const CType CopyFileRangeParams[] = {
    CType::Int, CType::Ptr, CType::Int, CType::Ptr, CType::SizeT, CType::Int};
static const CType SyncFileRangeParams[] = {CType::Int, CType::OffT,
                                            CType::OffT, CType::Int};
static const CType GetLoadAvgParams[] = {CType::Ptr, CType::Int};

static const UnistdProto UnistdProtos[] = {
    {"chown", UnistdOp::Chown, CType::Int, PtrIntIntParams},
    {"fchown", UnistdOp::Fchown, CType::Int, IntIntIntParams},
    {"lchown", UnistdOp::Lchown, CType::Int, PtrIntIntParams},
    {"chroot", UnistdOp::Chroot, CType::Int, PtrParam},
    {"fchdir", UnistdOp::Fchdir, CType::Int, IntParam},
    {"ttyname", UnistdOp::TtyName, CType::Ptr, IntParam},
    {"ttyname_r", UnistdOp::TtyNameR, CType::Int, IntPtrSizeParams},
    {"getlogin", UnistdOp::GetLogin, CType::Ptr, {}},
    {"getlogin_r", UnistdOp::GetLoginR, CType::Int, PtrSizeParams},
    {"gethostname", UnistdOp::GetHostName, CType::Int, PtrSizeParams},
    {"sethostname", UnistdOp::SetHostName, CType::Int, PtrSizeParams},
    {"getdomainname", UnistdOp::GetDomainName, CType::Int, PtrSizeParams},
    {"setdomainname", UnistdOp::SetDomainName, CType::Int, PtrSizeParams},
    {"getpriority", UnistdOp::GetPriority, CType::Int, IntIntParams},
    {"setpriority", UnistdOp::SetPriority, CType::Int, IntIntIntParams},
    {"nice", UnistdOp::Nice, CType::Int, IntParam},
    {"confstr", UnistdOp::ConfStr, CType::SizeT, IntPtrSizeParams},
    {"pipe2", UnistdOp::Pipe2, CType::Int, PtrIntParams},
    {"dup3", UnistdOp::Dup3, CType::Int, IntIntIntParams},
    {"pread", UnistdOp::PreRead, CType::SSizeT, IntPtrSizeOffParams},
    {"pwrite", UnistdOp::PreWrite, CType::SSizeT, IntPtrSizeOffParams},
    {"pread64", UnistdOp::PreRead, CType::SSizeT, IntPtrSizeOff64Params},
    {"pwrite64", UnistdOp::PreWrite, CType::SSizeT, IntPtrSizeOff64Params},
    {"fdatasync", UnistdOp::FDataSync, CType::Int, IntParam},
    {"copy_file_range", UnistdOp::CopyFileRange, CType::SSizeT,
     CopyFileRangeParams},
    {"sync_file_range", UnistdOp::SyncFileRange, CType::Int,
     SyncFileRangeParams},
    {"getloadavg", UnistdOp::GetLoadAvg, CType::Int, GetLoadAvgParams},
    {"get_nprocs", UnistdOp::GetNProcs, CType::Int, {}},
    {"get_nprocs_conf", UnistdOp::GetNProcsConf, CType::Int, {}},
    {"getauxval", UnistdOp::GetAuxVal, CType::Long, LongParam},
    {"gethostid", UnistdOp::GetHostId, CType::Long, {}},
    {"sethostid", UnistdOp::SetHostId, CType::Int, LongParam},
};

constexpr size_t HostNameBufferSize = 1024;
constexpr size_t TtyNameBufferSize = 4096;
constexpr size_t LoginNameBufferSize = 1024;

} // namespace

static bool matchesProto(const TargetABI &ABI, const UnistdProto &Proto,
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

static int getDomainName(char *Buffer, size_t Size) {
#if defined(__APPLE__)
  return ::getdomainname(Buffer, static_cast<int>(Size));
#else
  return ::getdomainname(Buffer, Size);
#endif
}

static int setDomainName(const char *Buffer, size_t Size) {
#if defined(__APPLE__)
  return ::setdomainname(Buffer, static_cast<int>(Size));
#else
  return ::setdomainname(Buffer, Size);
#endif
}

static int setHostName(const char *Buffer, size_t Size) {
#if defined(__APPLE__)
  return ::sethostname(Buffer, static_cast<int>(Size));
#else
  return ::sethostname(Buffer, Size);
#endif
}

/// Fetch the host's node or NIS domain name. On failure Error holds the host
/// errno value.
static bool fetchHostName(bool Domain, std::string &Name, int &Error) {
  std::array<char, HostNameBufferSize> Buffer{};
  errno = 0;
  int Result = Domain ? getDomainName(Buffer.data(), Buffer.size())
                      : ::gethostname(Buffer.data(), Buffer.size());
  Error = errno;
  if (Result < 0)
    return false;
  Buffer.back() = '\0';
  Name.assign(Buffer.data());
  return true;
}

/// Translate a guest PRIO_* value to the host's sys/resource.h value.
static bool translatePriorityWhich(int GuestWhich, int &HostWhich) {
  switch (GuestWhich) {
  case 0:
    HostWhich = PRIO_PROCESS;
    return true;
  case 1:
    HostWhich = PRIO_PGRP;
    return true;
  case 2:
    HostWhich = PRIO_USER;
    return true;
  default:
    return false;
  }
}

std::optional<AnyValue> Libc::callUnistd(Function &Callee, CallBase &CB,
                                         ArrayRef<AnyValue> Args,
                                         ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  StringRef Name = Callee.getName();
  FunctionType *FT = Callee.getFunctionType();
  FunctionType *CallFT = CB.getFunctionType();
  if (!FT || !CallFT || Args.size() != CallFT->getNumParams())
    return std::nullopt;

  const UnistdProto *Proto = nullptr;
  for (const UnistdProto &Candidate : UnistdProtos) {
    if (Candidate.Name != Name)
      continue;
    if (matchesProto(*ABI, Candidate, FT) &&
        matchesProto(*ABI, Candidate, CallFT)) {
      Proto = &Candidate;
      break;
    }
  }
  if (!Proto)
    return std::nullopt;

  if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
    return Poison;

  const DataLayout &DL = Ctx.getDataLayout();
  auto IntResult = [&](int64_t Value) {
    return AnyValue(
        APInt(Exec.getIntSize(), static_cast<uint64_t>(Value), true));
  };
  auto SsizeResult = [&](int64_t Value) {
    return AnyValue(APInt(getSSizeTBits(), static_cast<uint64_t>(Value), true));
  };
  auto SizeTResult = [&](uint64_t Value) {
    return AnyValue(APInt(getSizeTBits(), Value));
  };
  auto HostFdArg = [&](unsigned Arg) {
    return getHostFd(static_cast<int>(Args[Arg].asInteger().getSExtValue()),
                     Exec);
  };
  auto MakeString = [&](StringRef Origin, StringRef Value) -> AnyValue {
    auto Obj = allocateString(Origin, Value);
    if (!Obj) {
      consumeError(Obj.takeError());
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return AnyValue(Ctx.deriveFromMemoryObject(*Obj));
  };
  auto GetIntInfo = [&]() -> std::optional<CTypeInfo> {
    return ABI->getCType(CType::Int);
  };

  switch (Proto->Op) {
  case UnistdOp::Chown:
  case UnistdOp::Lchown: {
    if (!checkNonNullPointer(Args[0], Name, "path", Exec, Ctx))
      return AnyValue::poison();
    auto Path = Exec.readCString(Args[0].asPointer());
    if (!Path)
      return AnyValue::poison();
    auto Owner = static_cast<uid_t>(Args[1].asInteger().getZExtValue());
    auto Group = static_cast<gid_t>(Args[2].asInteger().getZExtValue());
    errno = 0;
    int Result = Proto->Op == UnistdOp::Chown
                     ? ::chown(Path->c_str(), Owner, Group)
                     : ::lchown(Path->c_str(), Owner, Group);
    if (Result < 0)
      setErrno(errno);
    return IntResult(Result);
  }
  case UnistdOp::Fchown: {
    std::optional<int> HostFd = HostFdArg(0);
    if (!HostFd)
      return IntResult(-1);
    auto Owner = static_cast<uid_t>(Args[1].asInteger().getZExtValue());
    auto Group = static_cast<gid_t>(Args[2].asInteger().getZExtValue());
    errno = 0;
    int Result = ::fchown(*HostFd, Owner, Group);
    if (Result < 0)
      setErrno(errno);
    return IntResult(Result);
  }
  case UnistdOp::Chroot: {
    if (!checkNonNullPointer(Args[0], Name, "path", Exec, Ctx))
      return AnyValue::poison();
    auto Path = Exec.readCString(Args[0].asPointer());
    if (!Path)
      return AnyValue::poison();
    errno = 0;
    int Result = ::chroot(Path->c_str());
    if (Result < 0)
      setErrno(errno);
    return IntResult(Result);
  }
  case UnistdOp::Fchdir: {
    std::optional<int> HostFd = HostFdArg(0);
    if (!HostFd)
      return IntResult(-1);
    errno = 0;
    int Result = ::fchdir(*HostFd);
    if (Result < 0)
      setErrno(errno);
    return IntResult(Result);
  }
  case UnistdOp::TtyName: {
    std::optional<int> HostFd = HostFdArg(0);
    if (!HostFd)
      return nullPointer();
    errno = 0;
    const char *HostName = ::ttyname(*HostFd);
    if (!HostName) {
      setErrno(errno);
      return nullPointer();
    }
    return MakeString("ttyname", HostName);
  }
  case UnistdOp::TtyNameR: {
    std::optional<int> HostFd = HostFdArg(0);
    if (!HostFd)
      return IntResult(ErrnoBadFd);

    uint64_t Capacity = Args[2].asInteger().getZExtValue();
    if (Capacity != 0 &&
        !checkNonNullPointer(Args[1], Name, "buffer", Exec, Ctx))
      return AnyValue::poison();

    std::array<char, TtyNameBufferSize> Buffer{};
    int HostError = ::ttyname_r(*HostFd, Buffer.data(), Buffer.size());
    if (HostError != 0)
      return IntResult(HostError);

    Buffer.back() = '\0';
    StringRef HostName(Buffer.data());
    uint64_t Required = HostName.size() + 1;
    if (Capacity < Required)
      return IntResult(ErrnoRange);

    std::vector<uint8_t> Bytes(HostName.begin(), HostName.end());
    Bytes.push_back(0);
    if (!storeBytes(Args[1], Bytes, Exec))
      return AnyValue::poison();
    return IntResult(0);
  }
  case UnistdOp::GetLogin: {
    errno = 0;
    const char *Login = ::getlogin();
    if (!Login) {
      setErrno(errno);
      return nullPointer();
    }
    return MakeString("getlogin", Login);
  }
  case UnistdOp::GetLoginR: {
    uint64_t Capacity = Args[1].asInteger().getZExtValue();
    if (Capacity != 0 &&
        !checkNonNullPointer(Args[0], Name, "buffer", Exec, Ctx))
      return AnyValue::poison();

    std::array<char, LoginNameBufferSize> Buffer{};
    int HostError = ::getlogin_r(Buffer.data(), Buffer.size());
    if (HostError != 0)
      return IntResult(HostError);

    Buffer.back() = '\0';
    StringRef Login(Buffer.data());
    uint64_t Required = Login.size() + 1;
    if (Capacity < Required)
      return IntResult(ErrnoRange);

    std::vector<uint8_t> Bytes(Login.begin(), Login.end());
    Bytes.push_back(0);
    if (!storeBytes(Args[0], Bytes, Exec))
      return AnyValue::poison();
    return IntResult(0);
  }
  case UnistdOp::GetHostName:
  case UnistdOp::GetDomainName: {
    uint64_t Capacity = Args[1].asInteger().getZExtValue();
    if (Capacity != 0 &&
        !checkNonNullPointer(Args[0], Name, "buffer", Exec, Ctx))
      return AnyValue::poison();

    bool Domain = Proto->Op == UnistdOp::GetDomainName;
    std::string HostName;
    int HostError = 0;
    if (!fetchHostName(Domain, HostName, HostError)) {
      setErrno(HostError);
      return IntResult(-1);
    }

    uint64_t Required = HostName.size() + 1;
    if (Capacity < Required) {
      // Like glibc, truncate into the caller's buffer and report that the
      // name did not fit.
      if (Capacity != 0) {
        std::vector<uint8_t> Bytes(HostName.begin(),
                                   HostName.begin() + Capacity);
        if (!storeBytes(Args[0], Bytes, Exec))
          return AnyValue::poison();
      }
      setErrno(ENAMETOOLONG);
      return IntResult(-1);
    }

    std::vector<uint8_t> Bytes(HostName.begin(), HostName.end());
    Bytes.push_back(0);
    if (!storeBytes(Args[0], Bytes, Exec))
      return AnyValue::poison();
    return IntResult(0);
  }
  case UnistdOp::SetHostName:
  case UnistdOp::SetDomainName: {
    uint64_t Length = Args[1].asInteger().getZExtValue();
    if (Length > std::numeric_limits<size_t>::max()) {
      setErrno(ErrnoInvalid);
      return IntResult(-1);
    }
#if defined(__APPLE__)
    if (Length > std::numeric_limits<int>::max()) {
      setErrno(ErrnoInvalid);
      return IntResult(-1);
    }
#endif
    if (Length != 0 && !checkNonNullPointer(Args[0], Name, "name", Exec, Ctx))
      return AnyValue::poison();
    std::string Value;
    if (Length != 0) {
      std::optional<std::vector<uint8_t>> Bytes =
          loadBytes(Args[0], Length, Exec);
      if (!Bytes)
        return AnyValue::poison();
      Value.assign(reinterpret_cast<const char *>(Bytes->data()),
                   Bytes->size());
    }

    errno = 0;
    int Result = Proto->Op == UnistdOp::SetHostName
                     ? setHostName(Value.c_str(), Value.size())
                     : setDomainName(Value.c_str(), Value.size());
    if (Result < 0)
      setErrno(errno);
    return IntResult(Result);
  }
  case UnistdOp::GetPriority: {
    int GuestWhich = static_cast<int>(Args[0].asInteger().getSExtValue());
    int HostWhich = 0;
    if (!translatePriorityWhich(GuestWhich, HostWhich)) {
      setErrno(ErrnoInvalid);
      return IntResult(-1);
    }
    auto Who = static_cast<id_t>(Args[1].asInteger().getZExtValue());
    errno = 0;
    int Result = ::getpriority(HostWhich, Who);
    if (Result == -1 && errno != 0)
      setErrno(errno);
    return IntResult(Result);
  }
  case UnistdOp::SetPriority: {
    int GuestWhich = static_cast<int>(Args[0].asInteger().getSExtValue());
    int HostWhich = 0;
    if (!translatePriorityWhich(GuestWhich, HostWhich)) {
      setErrno(ErrnoInvalid);
      return IntResult(-1);
    }
    auto Who = static_cast<id_t>(Args[1].asInteger().getZExtValue());
    int Priority = static_cast<int>(Args[2].asInteger().getSExtValue());
    errno = 0;
    int Result = ::setpriority(HostWhich, Who, Priority);
    if (Result < 0)
      setErrno(errno);
    return IntResult(Result);
  }
  case UnistdOp::Nice: {
    int Increment = static_cast<int>(Args[0].asInteger().getSExtValue());
    errno = 0;
    int Result = ::nice(Increment);
    if (Result == -1 && errno != 0)
      setErrno(errno);
    return IntResult(Result);
  }
  case UnistdOp::ConfStr: {
    int GuestName = static_cast<int>(Args[0].asInteger().getSExtValue());
    uint64_t Capacity = Args[2].asInteger().getZExtValue();
    if (Capacity != 0 &&
        !checkNonNullPointer(Args[1], Name, "buffer", Exec, Ctx))
      return AnyValue::poison();

    errno = 0;
    size_t Required = ::confstr(GuestName, nullptr, 0);
    int HostError = errno;
    if (Required == 0) {
      setErrno(HostError != 0 ? HostError : ErrnoInvalid);
      return SizeTResult(0);
    }

    if (Args[1].asPointer().isNullPtr(0, DL) || Capacity == 0)
      return SizeTResult(Required);

    std::vector<char> HostValue(Required);
    errno = 0;
    size_t Actual = ::confstr(GuestName, HostValue.data(), HostValue.size());
    if (Actual != Required) {
      setErrno(errno != 0 ? errno : ErrnoInvalid);
      return SizeTResult(0);
    }

    uint64_t CopyChars = std::min<uint64_t>(Capacity - 1, Required - 1);
    std::vector<uint8_t> Bytes(HostValue.begin(),
                               HostValue.begin() + CopyChars);
    Bytes.push_back(0);
    if (!storeBytes(Args[1], Bytes, Exec))
      return AnyValue::poison();
    return SizeTResult(Required);
  }
  case UnistdOp::Pipe2: {
    std::optional<CTypeInfo> IntInfo = GetIntInfo();
    if (!IntInfo) {
      Exec.reportError() << "pipe2: unsupported target ABI.";
      return AnyValue::poison();
    }
    if (!checkNonNullPointer(Args[0], Name, "pipefd", Exec, Ctx))
      return AnyValue::poison();
    auto [Obj, Offset] =
        Exec.verifyMemAccess(Args[0].asPointer(), IntInfo->Size * 2,
                             Align(IntInfo->Align), /*IsStore=*/true);
    if (!Obj)
      return AnyValue::poison();

    uint64_t FlagsValue = Args[1].asInteger().getZExtValue();
    if (FlagsValue > UINT32_MAX) {
      setErrno(ErrnoInvalid);
      return IntResult(-1);
    }
    int Flags = static_cast<int>(FlagsValue);
    int HostPipe[2];
    errno = 0;
#if defined(__linux__)
    int Result = ::pipe2(HostPipe, Flags);
#else
    int Result = ::pipe(HostPipe);
    if (Result == 0 && Flags != 0) {
      if ((Flags & ~(O_CLOEXEC | O_NONBLOCK)) != 0) {
        ::close(HostPipe[0]);
        ::close(HostPipe[1]);
        setErrno(ErrnoInvalid);
        return IntResult(-1);
      }
      for (int I = 0; I != 2; ++I) {
        if ((Flags & O_CLOEXEC) != 0 &&
            ::fcntl(HostPipe[I], F_SETFD, FD_CLOEXEC) < 0) {
          Result = -1;
          break;
        }
        if ((Flags & O_NONBLOCK) != 0) {
          int Status = ::fcntl(HostPipe[I], F_GETFL);
          if (Status < 0 ||
              ::fcntl(HostPipe[I], F_SETFL, Status | O_NONBLOCK) < 0) {
            Result = -1;
            break;
          }
        }
      }
      if (Result < 0) {
        int Error = errno;
        ::close(HostPipe[0]);
        ::close(HostPipe[1]);
        setErrno(Error);
        return IntResult(-1);
      }
    }
#endif
    if (Result < 0) {
      setErrno(errno);
      return IntResult(-1);
    }

    int GuestRead = registerFd(HostPipe[0]);
    int GuestWrite = registerFd(HostPipe[1]);
    unsigned Bits = static_cast<unsigned>(IntInfo->Size * 8);
    Type *IntTy = Type::getIntNTy(Ctx.getContext(), Bits);
    Ctx.store(*Obj, Offset, AnyValue(APInt(Bits, GuestRead)), IntTy);
    Ctx.store(*Obj, Offset + IntInfo->Size, AnyValue(APInt(Bits, GuestWrite)),
              IntTy);
    return IntResult(0);
  }
  case UnistdOp::Dup3: {
    int OldGuest = static_cast<int>(Args[0].asInteger().getSExtValue());
    int NewGuest = static_cast<int>(Args[1].asInteger().getSExtValue());
    if (NewGuest < 0) {
      setErrno(ErrnoBadFd);
      return IntResult(-1);
    }
    if (OldGuest == NewGuest) {
      setErrno(ErrnoInvalid);
      return IntResult(-1);
    }

    std::optional<int> OldHost = getHostFd(OldGuest, Exec);
    if (!OldHost)
      return IntResult(-1);

    uint64_t FlagsValue = Args[2].asInteger().getZExtValue();
    if (FlagsValue > UINT32_MAX ||
        (FlagsValue & ~static_cast<uint64_t>(O_CLOEXEC)) != 0) {
      setErrno(ErrnoInvalid);
      return IntResult(-1);
    }
    bool CloseOnExec = (FlagsValue & O_CLOEXEC) != 0;

    errno = 0;
#if defined(F_DUPFD_CLOEXEC)
    int NewHost = ::fcntl(*OldHost, CloseOnExec ? F_DUPFD_CLOEXEC : F_DUPFD, 0);
#else
    int NewHost = ::dup(*OldHost);
    if (NewHost >= 0 && CloseOnExec &&
        ::fcntl(NewHost, F_SETFD, FD_CLOEXEC) < 0) {
      int Error = errno;
      ::close(NewHost);
      setErrno(Error);
      return IntResult(-1);
    }
#endif
    if (NewHost < 0) {
      setErrno(errno);
      return IntResult(-1);
    }

    auto It = Fds.find(NewGuest);
    if (It != Fds.end()) {
      ::close(It->second);
      Fds.erase(It);
    }
    Fds[NewGuest] = NewHost;
    return IntResult(NewGuest);
  }
  case UnistdOp::PreRead:
  case UnistdOp::PreWrite: {
    std::optional<int> HostFd = HostFdArg(0);
    if (!HostFd)
      return SsizeResult(-1);

    uint64_t Count = Args[2].asInteger().getZExtValue();
    if (Count > std::numeric_limits<size_t>::max()) {
      setErrno(ErrnoInvalid);
      return SsizeResult(-1);
    }
    off_t Offset = static_cast<off_t>(Args[3].asInteger().getSExtValue());
    if (Count == 0)
      return SsizeResult(0);
    if (!checkNonNullPointer(Args[1], Name, "buffer", Exec, Ctx))
      return AnyValue::poison();

    if (Proto->Op == UnistdOp::PreRead) {
      auto [Obj, OffsetInObj] = Exec.verifyMemAccess(
          Args[1].asPointer(), Count, Align(1), /*IsStore=*/true);
      if (!Obj)
        return AnyValue::poison();

      AlignedByteBuffer Buffer(static_cast<size_t>(Count));
      if (!Buffer.valid()) {
        setErrno(ErrnoNoMem);
        return SsizeResult(-1);
      }
      errno = 0;
      ssize_t Result =
          ::pread(*HostFd, Buffer.data(), static_cast<size_t>(Count), Offset);
      if (Result < 0) {
        setErrno(errno);
        return SsizeResult(-1);
      }
      if (Result != 0)
        Ctx.storeRawBytes(*Obj, OffsetInObj, Buffer.data(),
                          static_cast<size_t>(Result));
      return SsizeResult(static_cast<int64_t>(Result));
    }

    auto Bytes = loadBytes(Args[1], Count, Exec);
    if (!Bytes)
      return AnyValue::poison();
    AlignedByteBuffer Buffer(static_cast<size_t>(Count));
    if (!Buffer.valid()) {
      setErrno(ErrnoNoMem);
      return SsizeResult(-1);
    }
    std::memcpy(Buffer.data(), Bytes->data(), static_cast<size_t>(Count));
    errno = 0;
    ssize_t Result =
        ::pwrite(*HostFd, Buffer.data(), static_cast<size_t>(Count), Offset);
    if (Result < 0) {
      setErrno(errno);
      return SsizeResult(-1);
    }
    if (Result > 0)
      updateFileMappings(*HostFd, static_cast<uint64_t>(Offset),
                         ArrayRef<uint8_t>(Bytes->data(), Result));
    return SsizeResult(static_cast<int64_t>(Result));
  }
  case UnistdOp::FDataSync: {
    std::optional<int> HostFd = HostFdArg(0);
    if (!HostFd)
      return IntResult(-1);
    errno = 0;
    int Result = ::fdatasync(*HostFd);
    if (Result < 0)
      setErrno(errno);
    return IntResult(Result);
  }
  case UnistdOp::CopyFileRange:
  case UnistdOp::SyncFileRange: {
    bool Copy = Proto->Op == UnistdOp::CopyFileRange;
    std::optional<CTypeInfo> OffInfo = ABI->getCType(CType::OffT);
    if (!OffInfo) {
      Exec.reportError() << Name << ": unsupported target ABI.";
      return AnyValue::poison();
    }
    Type *OffTy = Type::getIntNTy(Ctx.getContext(),
                                  static_cast<unsigned>(OffInfo->Size * 8));

    if (!Copy) {
      std::optional<int> HostFd = HostFdArg(0);
      if (!HostFd)
        return IntResult(-1);
      off_t Offset = static_cast<off_t>(Args[1].asInteger().getSExtValue());
      off_t Bytes = static_cast<off_t>(Args[2].asInteger().getSExtValue());
      unsigned Flags =
          static_cast<unsigned>(Args[3].asInteger().getZExtValue());
      errno = 0;
#if defined(__linux__)
      int Result = ::sync_file_range(*HostFd, Offset, Bytes, Flags);
#else
      setErrno(ENOSYS);
      return IntResult(-1);
#endif
      if (Result < 0)
        setErrno(errno);
      return IntResult(Result);
    }

    std::optional<int> InFd = HostFdArg(0);
    if (!InFd)
      return SsizeResult(-1);
    std::optional<int> OutFd = HostFdArg(2);
    if (!OutFd)
      return SsizeResult(-1);

    auto LoadOffset = [&](unsigned Arg, off_t &Storage, off_t *&Ptr) -> bool {
      if (Args[Arg].asPointer().isNullPtr(0, DL)) {
        Ptr = nullptr;
        return true;
      }
      auto [Obj, Offset] = Exec.verifyMemAccess(
          Args[Arg].asPointer(), OffInfo->Size, Align(OffInfo->Align),
          /*IsStore=*/true);
      if (!Obj)
        return false;
      AnyValue Value = Exec.load(Args[Arg], Align(OffInfo->Align), OffTy,
                                 /*NoUndef=*/true);
      if (Value.isPoison())
        return false;
      Storage = static_cast<off_t>(Value.asInteger().getSExtValue());
      Ptr = &Storage;
      return true;
    };

    off_t InOffset = 0;
    off_t OutOffset = 0;
    off_t *InOffsetPtr = nullptr;
    off_t *OutOffsetPtr = nullptr;
    if (!LoadOffset(1, InOffset, InOffsetPtr) ||
        !LoadOffset(3, OutOffset, OutOffsetPtr))
      return AnyValue::poison();

    uint64_t Length = Args[4].asInteger().getZExtValue();
    if (Length > std::numeric_limits<size_t>::max()) {
      setErrno(ErrnoInvalid);
      return SsizeResult(-1);
    }
    unsigned Flags = static_cast<unsigned>(Args[5].asInteger().getZExtValue());
    errno = 0;
#if defined(__linux__)
    ssize_t Result = ::copy_file_range(*InFd, InOffsetPtr, *OutFd, OutOffsetPtr,
                                       static_cast<size_t>(Length), Flags);
#else
    setErrno(ENOSYS);
    return SsizeResult(-1);
#endif
    if (Result < 0) {
      setErrno(errno);
      return SsizeResult(-1);
    }

    auto StoreOffset = [&](unsigned Arg, off_t Value) {
      Exec.store(Args[Arg], Align(OffInfo->Align),
                 AnyValue(APInt(static_cast<unsigned>(OffInfo->Size * 8),
                                static_cast<uint64_t>(Value), true)),
                 OffTy);
    };
    if (InOffsetPtr)
      StoreOffset(1, InOffset);
    if (OutOffsetPtr)
      StoreOffset(3, OutOffset);
    return SsizeResult(static_cast<int64_t>(Result));
  }
  case UnistdOp::GetLoadAvg: {
    std::optional<CTypeInfo> DoubleInfo = ABI->getCType(CType::Double);
    if (!DoubleInfo) {
      Exec.reportError() << "getloadavg: unsupported target ABI.";
      return AnyValue::poison();
    }
    int Nelem = static_cast<int>(Args[1].asInteger().getSExtValue());
    if (Nelem < 0) {
      setErrno(ErrnoInvalid);
      return IntResult(-1);
    }
    if (Nelem == 0)
      return IntResult(0);
    if (!checkNonNullPointer(Args[0], Name, "loadavg", Exec, Ctx))
      return AnyValue::poison();

    int Count = std::min(Nelem, 3);
    uint64_t Bytes = static_cast<uint64_t>(Count) * DoubleInfo->Size;
    auto [Obj, Offset] = Exec.verifyMemAccess(Args[0].asPointer(), Bytes,
                                              Align(DoubleInfo->Align),
                                              /*IsStore=*/true);
    if (!Obj)
      return AnyValue::poison();

    double Loads[3] = {};
    errno = 0;
    int Result = ::getloadavg(Loads, Count);
    if (Result < 0) {
      if (errno != 0)
        setErrno(errno);
      return IntResult(-1);
    }

    Type *DoubleTy = Type::getDoubleTy(Ctx.getContext());
    for (int I = 0; I != Result; ++I)
      Exec.store(addToPointer(Args[0].asPointer(),
                              static_cast<uint64_t>(I) * DoubleInfo->Size),
                 Align(DoubleInfo->Align), AnyValue(APFloat(Loads[I])),
                 DoubleTy);
    return IntResult(Result);
  }
  case UnistdOp::GetNProcs:
  case UnistdOp::GetNProcsConf: {
    long Count =
        ::sysconf(Proto->Op == UnistdOp::GetNProcs ? _SC_NPROCESSORS_ONLN
                                                   : _SC_NPROCESSORS_CONF);
    if (Count <= 0)
      Count = 1;
    if (Count > std::numeric_limits<int>::max())
      Count = std::numeric_limits<int>::max();
    return IntResult(static_cast<int>(Count));
  }
  case UnistdOp::GetAuxVal: {
    std::optional<CTypeInfo> LongInfo = ABI->getCType(CType::Long);
    if (!LongInfo) {
      Exec.reportError() << "getauxval: unsupported target ABI.";
      return AnyValue::poison();
    }
    unsigned Bits = static_cast<unsigned>(LongInfo->Size * 8);
#if defined(__linux__)
    auto TypeValue =
        static_cast<unsigned long>(Args[0].asInteger().getZExtValue());
    errno = 0;
    unsigned long Result = ::getauxval(TypeValue);
    if (errno != 0)
      setErrno(errno);
#else
    setErrno(ENOSYS);
    unsigned long Result = 0;
#endif
    return AnyValue(APInt(Bits, static_cast<uint64_t>(Result)));
  }
  case UnistdOp::GetHostId: {
    std::optional<CTypeInfo> LongInfo = ABI->getCType(CType::Long);
    if (!LongInfo) {
      Exec.reportError() << "gethostid: unsupported target ABI.";
      return AnyValue::poison();
    }
    long HostId = ::gethostid();
    return AnyValue(APInt(static_cast<unsigned>(LongInfo->Size * 8),
                          static_cast<uint64_t>(HostId), true));
  }
  case UnistdOp::SetHostId: {
    long HostId = static_cast<long>(Args[0].asInteger().getSExtValue());
#if defined(__APPLE__)
    // Darwin declares sethostid as returning void.
    ::sethostid(HostId);
    return IntResult(0);
#else
    errno = 0;
    int Result = ::sethostid(HostId);
    if (Result < 0)
      setErrno(errno);
    return IntResult(Result);
#endif
  }
  }
  llvm_unreachable("unhandled unistd function");
}

#endif // !defined(_WIN32)

} // namespace pllvm::ubi
