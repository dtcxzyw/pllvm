// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "llvm/ADT/APInt.h"

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace pllvm::ubi {

using llvm::APInt;
using llvm::ArrayRef;
using llvm::ubi::AnyValue;
using llvm::ubi::ExecutorBase;

std::optional<int> Libc::getHostFd(int GuestFd, ExecutorBase &Exec) {
  (void)Exec;
  auto It = Fds.find(GuestFd);
  if (It == Fds.end()) {
    setErrno(ErrnoBadFd);
    return std::nullopt;
  }
  return It->second;
}

int Libc::registerFd(int HostFd) {
  while (Fds.count(NextFd))
    ++NextFd;
  int GuestFd = NextFd++;
  Fds[GuestFd] = HostFd;
  return GuestFd;
}

std::optional<AnyValue> Libc::open(ArrayRef<AnyValue> Args,
                                   ExecutorBase &Exec) {
  auto Path = Exec.readCString(Args[0].asPointer());
  if (!Path)
    return AnyValue::poison();

  int Flags = static_cast<int>(Args[1].asInteger().getSExtValue());
  mode_t Mode = 0;
  if (Args.size() > 2)
    Mode = static_cast<mode_t>(Args[2].asInteger().getZExtValue());

  errno = 0;
  int HostFd = ::open(Path->c_str(), Flags, Mode);
  if (HostFd < 0) {
    setErrno(errno);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }
  return AnyValue(APInt(Exec.getIntSize(), registerFd(HostFd)));
}

std::optional<AnyValue> Libc::close(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  int GuestFd = static_cast<int>(Args[0].asInteger().getSExtValue());
  std::optional<int> HostFd = getHostFd(GuestFd, Exec);
  if (!HostFd)
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));

  errno = 0;
  int Result = ::close(*HostFd);
  Fds.erase(GuestFd);
  if (Result < 0) {
    setErrno(errno);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }
  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::read(ArrayRef<AnyValue> Args,
                                   ExecutorBase &Exec) {
  int GuestFd = static_cast<int>(Args[0].asInteger().getSExtValue());
  std::optional<int> HostFd = getHostFd(GuestFd, Exec);
  if (!HostFd)
    return AnyValue(APInt::getAllOnes(getSSizeTBits()));

  uint64_t Count = Args[2].asInteger().getZExtValue();
  if (Count == 0)
    return AnyValue(APInt(getSSizeTBits(), 0));

  std::vector<uint8_t> Buffer(Count);
  errno = 0;
  ssize_t Result = ::read(*HostFd, Buffer.data(), static_cast<size_t>(Count));
  if (Result < 0) {
    setErrno(errno);
    return AnyValue(APInt::getAllOnes(getSSizeTBits()));
  }
  Buffer.resize(static_cast<size_t>(Result));
  if (!Buffer.empty() && !storeBytes(Args[1], Buffer, Exec))
    return AnyValue::poison();
  return AnyValue(APInt(getSSizeTBits(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::write(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  int GuestFd = static_cast<int>(Args[0].asInteger().getSExtValue());
  std::optional<int> HostFd = getHostFd(GuestFd, Exec);
  if (!HostFd)
    return AnyValue(APInt::getAllOnes(getSSizeTBits()));

  uint64_t Count = Args[2].asInteger().getZExtValue();
  if (Count == 0)
    return AnyValue(APInt(getSSizeTBits(), 0));

  auto Bytes = loadBytes(Args[1], Count, Exec);
  if (!Bytes)
    return AnyValue::poison();

  errno = 0;
  ssize_t Result = ::write(*HostFd, Bytes->data(), static_cast<size_t>(Count));
  if (Result < 0) {
    setErrno(errno);
    return AnyValue(APInt::getAllOnes(getSSizeTBits()));
  }
  return AnyValue(APInt(getSSizeTBits(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::lseek(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  int GuestFd = static_cast<int>(Args[0].asInteger().getSExtValue());
  std::optional<int> HostFd = getHostFd(GuestFd, Exec);
  if (!HostFd)
    return AnyValue(APInt::getAllOnes(getOffTBits()));

  off_t Offset = static_cast<off_t>(Args[1].asInteger().getSExtValue());
  int Whence = static_cast<int>(Args[2].asInteger().getSExtValue());
  errno = 0;
  off_t Result = ::lseek(*HostFd, Offset, Whence);
  if (Result < 0) {
    setErrno(errno);
    return AnyValue(APInt::getAllOnes(getOffTBits()));
  }
  return AnyValue(APInt(getOffTBits(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::access(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  auto Path = Exec.readCString(Args[0].asPointer());
  if (!Path)
    return AnyValue::poison();
  int Mode = static_cast<int>(Args[1].asInteger().getSExtValue());
  errno = 0;
  int Result = ::access(Path->c_str(), Mode);
  if (Result < 0)
    setErrno(errno);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::unlink(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  auto Path = Exec.readCString(Args[0].asPointer());
  if (!Path)
    return AnyValue::poison();
  errno = 0;
  int Result = ::unlink(Path->c_str());
  if (Result < 0)
    setErrno(errno);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::rename(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  auto OldPath = Exec.readCString(Args[0].asPointer());
  auto NewPath = Exec.readCString(Args[1].asPointer());
  if (!OldPath || !NewPath)
    return AnyValue::poison();
  errno = 0;
  int Result = ::rename(OldPath->c_str(), NewPath->c_str());
  if (Result < 0)
    setErrno(errno);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::getcwd(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  uint64_t Size = Args[1].asInteger().getZExtValue();
  if (Args[0].asPointer().isNullPtr(0, Ctx.getDataLayout()) || Size == 0) {
    setErrno(ErrnoInvalid);
    return nullPointer();
  }

  std::vector<char> Buffer(Size);
  errno = 0;
  if (!::getcwd(Buffer.data(), static_cast<size_t>(Size))) {
    setErrno(errno);
    return nullPointer();
  }

  std::vector<uint8_t> Bytes(Buffer.begin(),
                             Buffer.begin() + std::strlen(Buffer.data()) + 1);
  if (!storeBytes(Args[0], Bytes, Exec))
    return AnyValue::poison();
  return Args[0];
}

std::optional<AnyValue> Libc::chdir(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  auto Path = Exec.readCString(Args[0].asPointer());
  if (!Path)
    return AnyValue::poison();
  errno = 0;
  int Result = ::chdir(Path->c_str());
  if (Result < 0)
    setErrno(errno);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::getpid(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  (void)Args;
  return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(::getpid())));
}

std::optional<AnyValue> Libc::isatty(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  int GuestFd = static_cast<int>(Args[0].asInteger().getSExtValue());
  std::optional<int> HostFd = getHostFd(GuestFd, Exec);
  if (!HostFd)
    return AnyValue(APInt(Exec.getIntSize(), 0));
  return AnyValue(APInt(Exec.getIntSize(), ::isatty(*HostFd) != 0));
}

std::optional<AnyValue> Libc::dup(ArrayRef<AnyValue> Args, ExecutorBase &Exec) {
  int GuestFd = static_cast<int>(Args[0].asInteger().getSExtValue());
  std::optional<int> HostFd = getHostFd(GuestFd, Exec);
  if (!HostFd)
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));

  errno = 0;
  int Result = ::dup(*HostFd);
  if (Result < 0) {
    setErrno(errno);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }
  return AnyValue(APInt(Exec.getIntSize(), registerFd(Result)));
}

} // namespace pllvm::ubi
