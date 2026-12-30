// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/MathExtras.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <sys/utsname.h>
#include <unistd.h>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

namespace {

// Linux fcntl(2) command numbers. The guest values are fixed by the target
// libc, so they must not be confused with the host's numbers.
constexpr int LinuxFDupFd = 0;
constexpr int LinuxFGetFd = 1;
constexpr int LinuxFSetFd = 2;
constexpr int LinuxFGetFl = 3;
constexpr int LinuxFSetFl = 4;
constexpr int LinuxFSetOwn = 8;
constexpr int LinuxFGetOwn = 9;
constexpr int LinuxFGetLk = 5;
constexpr int LinuxFSetLk = 6;
constexpr int LinuxFSetLkw = 7;
constexpr int LinuxFDupFdCloexec = 1030;
constexpr int LinuxFrdlck = 0;
constexpr int LinuxFwrclk = 1;
constexpr int LinuxFunlck = 2;

struct FlockLayout {
  uint64_t StartOffset = 0;
  uint64_t LenOffset = 0;
  uint64_t PidOffset = 0;
  uint64_t Size = 0;
  uint64_t Align = 1;
  unsigned OffBits = 0;
  unsigned IntBits = 0;
};

// Linux struct utsname: six 65-byte character arrays.
constexpr uint64_t UtsFieldSize = 65;
constexpr uint64_t UtsFieldCount = 6;
constexpr uint64_t UtsSize = UtsFieldSize * UtsFieldCount;
} // namespace

static std::optional<FlockLayout> getFlockLayout(const TargetABI &ABI) {
  std::optional<CTypeInfo> OffInfo = ABI.getCType(CType::OffT);
  std::optional<CTypeInfo> IntInfo = ABI.getCType(CType::Int);
  if (!OffInfo || !IntInfo || OffInfo->Align == 0 || IntInfo->Align == 0 ||
      OffInfo->Size == 0 || IntInfo->Size == 0)
    return std::nullopt;
  uint64_t StartOffset = alignTo(uint64_t{4}, OffInfo->Align);
  uint64_t LenOffset = StartOffset + OffInfo->Size;
  uint64_t PidOffset = alignTo(LenOffset + OffInfo->Size, IntInfo->Align);
  uint64_t Align =
      std::max<uint64_t>({uint64_t{2}, OffInfo->Align, IntInfo->Align});
  uint64_t Size = alignTo(PidOffset + IntInfo->Size, Align);
  return FlockLayout{StartOffset,
                     LenOffset,
                     PidOffset,
                     Size,
                     Align,
                     static_cast<unsigned>(OffInfo->Size * 8),
                     static_cast<unsigned>(IntInfo->Size * 8)};
}

static std::optional<int64_t> loadFlockField(Context &Ctx, ExecutorBase &Exec,
                                             MemoryObject &Obj, uint64_t Offset,
                                             unsigned Bits, StringRef Name) {
  Type *Ty = Type::getIntNTy(Ctx.getContext(), Bits);
  bool Undefined = false;
  AnyValue Value = Ctx.load(Obj, Offset, Ty, &Undefined);
  if (Undefined || !Value.isInteger()) {
    Exec.reportImmediateUB()
        << "fcntl: undefined " << Name << " in struct flock.";
    return std::nullopt;
  }
  return Value.asInteger().getSExtValue();
}

static void storeFlockField(Context &Ctx, MemoryObject &Obj, uint64_t Offset,
                            unsigned Bits, int64_t Value) {
  Type *Ty = Type::getIntNTy(Ctx.getContext(), Bits);
  Ctx.store(Obj, Offset,
            AnyValue(APInt(Bits, static_cast<uint64_t>(Value), true)), Ty);
}

static void copyUtsField(MutableArrayRef<uint8_t> Buffer, uint64_t Offset,
                         const char *Value) {
  MutableArrayRef<uint8_t> Field = Buffer.slice(Offset, UtsFieldSize);
  StringRef Str(Value, ::strnlen(Value, Field.size()));
  std::memcpy(Field.data(), Str.data(), Str.size());
}

std::optional<AnyValue> Libc::fcntl(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  int GuestFd = static_cast<int>(Args[0].asInteger().getSExtValue());
  std::optional<int> HostFd = getHostFd(GuestFd, Exec);
  if (!HostFd)
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));

  int Cmd = static_cast<int>(Args[1].asInteger().getSExtValue());
  int HostCmd;
  bool NeedsArg = false;
  bool LockArg = false;
  switch (Cmd) {
  case LinuxFDupFd:
    HostCmd = F_DUPFD;
    NeedsArg = true;
    break;
  case LinuxFDupFdCloexec:
#ifdef F_DUPFD_CLOEXEC
    HostCmd = F_DUPFD_CLOEXEC;
    NeedsArg = true;
    break;
#else
    setErrno(ErrnoInvalid);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
#endif
  case LinuxFGetFd:
    HostCmd = F_GETFD;
    break;
  case LinuxFSetFd:
    HostCmd = F_SETFD;
    NeedsArg = true;
    break;
  case LinuxFGetFl:
    HostCmd = F_GETFL;
    break;
  case LinuxFSetFl:
    HostCmd = F_SETFL;
    NeedsArg = true;
    break;
  case LinuxFGetOwn:
#ifdef F_GETOWN
    HostCmd = F_GETOWN;
    break;
#else
    setErrno(ErrnoInvalid);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
#endif
  case LinuxFSetOwn:
#ifdef F_SETOWN
    HostCmd = F_SETOWN;
    NeedsArg = true;
    break;
#else
    setErrno(ErrnoInvalid);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
#endif
  case LinuxFGetLk:
    HostCmd = F_GETLK;
    LockArg = true;
    break;
  case LinuxFSetLk:
    HostCmd = F_SETLK;
    LockArg = true;
    break;
  case LinuxFSetLkw:
    HostCmd = F_SETLKW;
    LockArg = true;
    break;
  default:
    setErrno(ErrnoInvalid);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }

  if ((NeedsArg || LockArg) && Args.size() < 3) {
    Exec.reportImmediateUB()
        << "fcntl: missing argument for command " << Cmd << ".";
    return AnyValue::poison();
  }

  errno = 0;
  int Result;
  if (LockArg) {
    std::optional<FlockLayout> Layout = getFlockLayout(*ABI);
    if (!Layout) {
      Exec.reportError() << "fcntl: unsupported target ABI for struct flock.";
      return AnyValue::poison();
    }
    if (!checkNonNullPointer(Args[2], "fcntl", "flock", Exec, Ctx))
      return AnyValue::poison();
    auto [Obj, Offset] =
        Exec.verifyMemAccess(Args[2].asPointer(), Layout->Size,
                             Align(Layout->Align), /*IsStore=*/true);
    if (!Obj)
      return AnyValue::poison();

    std::optional<int64_t> GuestType =
        loadFlockField(Ctx, Exec, *Obj, Offset, 16, "l_type");
    std::optional<int64_t> GuestWhence =
        loadFlockField(Ctx, Exec, *Obj, Offset + 2, 16, "l_whence");
    std::optional<int64_t> GuestStart =
        loadFlockField(Ctx, Exec, *Obj, Offset + Layout->StartOffset,
                       Layout->OffBits, "l_start");
    std::optional<int64_t> GuestLen = loadFlockField(
        Ctx, Exec, *Obj, Offset + Layout->LenOffset, Layout->OffBits, "l_len");
    if (!GuestType || !GuestWhence || !GuestStart || !GuestLen)
      return AnyValue::poison();

    int HostType = 0;
    switch (*GuestType) {
    case LinuxFrdlck:
      HostType = F_RDLCK;
      break;
    case LinuxFwrclk:
      HostType = F_WRLCK;
      break;
    case LinuxFunlck:
      HostType = F_UNLCK;
      break;
    default:
      setErrno(ErrnoInvalid);
      return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
    }
    int HostWhence = 0;
    switch (*GuestWhence) {
    case 0:
      HostWhence = SEEK_SET;
      break;
    case 1:
      HostWhence = SEEK_CUR;
      break;
    case 2:
      HostWhence = SEEK_END;
      break;
    default:
      setErrno(ErrnoInvalid);
      return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
    }

    struct flock HostLock{};
    HostLock.l_type = static_cast<short>(HostType);
    HostLock.l_whence = static_cast<short>(HostWhence);
    HostLock.l_start = static_cast<off_t>(*GuestStart);
    HostLock.l_len = static_cast<off_t>(*GuestLen);
    HostLock.l_pid = 0;

    Result = ::fcntl(*HostFd, HostCmd, &HostLock);
    if (Result >= 0 && Cmd == LinuxFGetLk) {
      int GuestType = LinuxFunlck;
      switch (HostLock.l_type) {
      case F_RDLCK:
        GuestType = LinuxFrdlck;
        break;
      case F_WRLCK:
        GuestType = LinuxFwrclk;
        break;
      case F_UNLCK:
        GuestType = LinuxFunlck;
        break;
      default:
        break;
      }
      storeFlockField(Ctx, *Obj, Offset, 16, GuestType);
      storeFlockField(Ctx, *Obj, Offset + 2, 16, HostLock.l_whence);
      storeFlockField(Ctx, *Obj, Offset + Layout->StartOffset, Layout->OffBits,
                      HostLock.l_start);
      storeFlockField(Ctx, *Obj, Offset + Layout->LenOffset, Layout->OffBits,
                      HostLock.l_len);
      storeFlockField(Ctx, *Obj, Offset + Layout->PidOffset, Layout->IntBits,
                      HostLock.l_pid);
    }
  } else if (NeedsArg) {
    // F_SETOWN and F_SETFD/F_SETFL take an int; F_DUPFD takes the minimum
    // descriptor, so a plain int conversion is correct for every case.
    int Arg = static_cast<int>(Args[2].asInteger().getSExtValue());
    Result = ::fcntl(*HostFd, HostCmd, Arg);
  } else {
    Result = ::fcntl(*HostFd, HostCmd);
  }

  if (Result < 0) {
    setErrno(errno);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }
  if (Cmd == LinuxFDupFd || Cmd == LinuxFDupFdCloexec)
    return AnyValue(APInt(Exec.getIntSize(), registerFd(Result)));
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::sysconf(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;
  std::optional<CTypeInfo> LongInfo = ABI->getCType(CType::Long);
  if (!LongInfo) {
    Exec.reportError() << "sysconf: unsupported target ABI.";
    return AnyValue::poison();
  }

  // The guest supplies Linux _SC_* names. Linux libc implementations use the
  // same numbering, so the host sysconf can be called directly.
  int Name = static_cast<int>(Args[0].asInteger().getSExtValue());
  errno = 0;
  long Result = ::sysconf(Name);
  if (Result < 0 && errno != 0)
    setErrno(errno);

  unsigned Bits = static_cast<unsigned>(LongInfo->Size * 8);
  return AnyValue(APInt(Bits, static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::uname(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "uname", "buffer", Exec, Ctx))
    return AnyValue::poison();

  auto [Obj, Offset] =
      Exec.verifyMemAccess(Args[0].asPointer(), UtsSize, Align(1), true);
  if (!Obj)
    return AnyValue::poison();

  struct utsname HostUname;
  errno = 0;
  if (::uname(&HostUname) < 0) {
    setErrno(errno);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }

  std::array<uint8_t, UtsSize> Buffer{};
  copyUtsField(Buffer, 0 * UtsFieldSize, HostUname.sysname);
  copyUtsField(Buffer, 1 * UtsFieldSize, HostUname.nodename);
  copyUtsField(Buffer, 2 * UtsFieldSize, HostUname.release);
  copyUtsField(Buffer, 3 * UtsFieldSize, HostUname.version);
  copyUtsField(Buffer, 4 * UtsFieldSize, HostUname.machine);
  copyUtsField(Buffer, 5 * UtsFieldSize, HostUname.domainname);

  Ctx.storeRawBytes(*Obj, Offset, Buffer.data(), Buffer.size());
  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::assertFail(ArrayRef<AnyValue> Args,
                                         ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "__assert_fail", "assertion", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "__assert_fail", "file", Exec, Ctx) ||
      !checkNonNullPointer(Args[3], "__assert_fail", "function", Exec, Ctx))
    return AnyValue::poison();

  auto Assertion = Exec.readCString(Args[0].asPointer());
  auto File = Exec.readCString(Args[1].asPointer());
  auto Function = Exec.readCString(Args[3].asPointer());
  if (!Assertion || !File || !Function)
    return AnyValue::poison();

  unsigned Line = static_cast<unsigned>(Args[2].asInteger().getZExtValue());
  std::fprintf(stderr, "%s:%u: %s: Assertion `%s' failed.\n", File->c_str(),
               Line, Function->c_str(), Assertion->c_str());
  std::fflush(stderr);

  Exec.requestProgramExit(ProgramExitInfo::ProgramExitKind::Aborted, 0);
  return AnyValue();
}

} // namespace pllvm::ubi
