// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"

#include "llvm/ADT/APInt.h"
#include "llvm/IR/Type.h"

#include <cerrno>
#include <cstdint>
#include <cstdlib>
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
using llvm::Type;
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
  if (!checkNonNullPointer(Args[0], "open", "path", Exec, Ctx))
    return AnyValue::poison();
  auto Path = Exec.readCString(Args[0].asPointer());
  if (!Path)
    return AnyValue::poison();

  int Flags = static_cast<int>(Args[1].asInteger().getSExtValue());
  // Linux O_CREAT requires the variadic mode argument.
  if ((Flags & 64) != 0 && Args.size() < 3) {
    Exec.reportImmediateUB() << "open: missing mode argument for O_CREAT.";
    return AnyValue::poison();
  }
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
  if (!checkNonNullPointer(Args[1], "read", "buffer", Exec, Ctx))
    return AnyValue::poison();
  if (!Exec.verifyMemAccess(Args[1].asPointer(), Count, llvm::Align(1),
                            /*IsStore=*/true)
           .first)
    return AnyValue::poison();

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
  if (!checkNonNullPointer(Args[1], "write", "buffer", Exec, Ctx))
    return AnyValue::poison();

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
  if (!checkNonNullPointer(Args[0], "access", "path", Exec, Ctx))
    return AnyValue::poison();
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
  if (!checkNonNullPointer(Args[0], "unlink", "path", Exec, Ctx))
    return AnyValue::poison();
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
  if (!checkNonNullPointer(Args[0], "rename", "oldpath", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "rename", "newpath", Exec, Ctx))
    return AnyValue::poison();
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
  if (Args[0].asPointer().isNullPtr(0, Ctx.getDataLayout())) {
    if (Size != 0) {
      setErrno(ErrnoInvalid);
      return nullPointer();
    }

    // The null-buffer zero-size form allocates the result.
    errno = 0;
    char *HostPath = ::getcwd(nullptr, 0);
    if (!HostPath) {
      setErrno(errno);
      return nullPointer();
    }
    auto Result = allocateString("getcwd", HostPath);
    std::free(HostPath);
    if (!Result) {
      llvm::consumeError(Result.takeError());
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return AnyValue(Ctx.deriveFromMemoryObject(*Result));
  }
  if (Size == 0) {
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
  if (!checkNonNullPointer(Args[0], "chdir", "path", Exec, Ctx))
    return AnyValue::poison();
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

std::optional<AnyValue> Libc::dup2(ArrayRef<AnyValue> Args,
                                   ExecutorBase &Exec) {
  int OldGuest = static_cast<int>(Args[0].asInteger().getSExtValue());
  int NewGuest = static_cast<int>(Args[1].asInteger().getSExtValue());
  if (OldGuest == NewGuest)
    return AnyValue(APInt(Exec.getIntSize(), NewGuest));

  std::optional<int> OldHost = getHostFd(OldGuest, Exec);
  if (!OldHost)
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));

  errno = 0;
  int NewHost = ::dup(*OldHost);
  if (NewHost < 0) {
    setErrno(errno);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }
  auto It = Fds.find(NewGuest);
  if (It != Fds.end()) {
    ::close(It->second);
    Fds.erase(It);
  }
  Fds[NewGuest] = NewHost;
  return AnyValue(APInt(Exec.getIntSize(), NewGuest));
}

std::optional<AnyValue> Libc::pipe(ArrayRef<AnyValue> Args,
                                   ExecutorBase &Exec) {
  std::optional<CTypeInfo> IntInfo = ABI->getCType(CType::Int);
  if (!IntInfo) {
    Exec.reportError() << "pipe: unsupported target ABI.";
    return AnyValue::poison();
  }
  if (!checkNonNullPointer(Args[0], "pipe", "pipefd", Exec, Ctx))
    return AnyValue::poison();
  auto [Obj, Offset] =
      Exec.verifyMemAccess(Args[0].asPointer(), IntInfo->Size * 2,
                           llvm::Align(IntInfo->Align), true);
  if (!Obj)
    return AnyValue::poison();

  int HostPipe[2];
  errno = 0;
  if (::pipe(HostPipe) < 0) {
    setErrno(errno);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }

  int ReadFd = registerFd(HostPipe[0]);
  int WriteFd = registerFd(HostPipe[1]);
  unsigned Bits = static_cast<unsigned>(IntInfo->Size * 8);
  Type *IntTy = Type::getIntNTy(Ctx.getContext(), Bits);
  Ctx.store(*Obj, Offset, AnyValue(APInt(Bits, ReadFd)), IntTy);
  Ctx.store(*Obj, Offset + IntInfo->Size, AnyValue(APInt(Bits, WriteFd)),
            IntTy);
  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::fsync(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  int GuestFd = static_cast<int>(Args[0].asInteger().getSExtValue());
  std::optional<int> HostFd = getHostFd(GuestFd, Exec);
  if (!HostFd)
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  errno = 0;
  int Result = ::fsync(*HostFd);
  if (Result < 0)
    setErrno(errno);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::ftruncate(ArrayRef<AnyValue> Args,
                                        ExecutorBase &Exec) {
  int GuestFd = static_cast<int>(Args[0].asInteger().getSExtValue());
  std::optional<int> HostFd = getHostFd(GuestFd, Exec);
  if (!HostFd)
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  off_t Length = static_cast<off_t>(Args[1].asInteger().getSExtValue());
  errno = 0;
  int Result = ::ftruncate(*HostFd, Length);
  if (Result < 0)
    setErrno(errno);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::truncate(ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "truncate", "path", Exec, Ctx))
    return AnyValue::poison();
  auto Path = Exec.readCString(Args[0].asPointer());
  if (!Path)
    return AnyValue::poison();
  off_t Length = static_cast<off_t>(Args[1].asInteger().getSExtValue());
  errno = 0;
  int Result = ::truncate(Path->c_str(), Length);
  if (Result < 0)
    setErrno(errno);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::readlink(ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "readlink", "path", Exec, Ctx))
    return AnyValue::poison();
  auto Path = Exec.readCString(Args[0].asPointer());
  if (!Path)
    return AnyValue::poison();
  uint64_t Size = Args[2].asInteger().getZExtValue();
  if (Size == 0)
    return AnyValue(APInt(getSSizeTBits(), 0));
  if (!checkNonNullPointer(Args[1], "readlink", "buffer", Exec, Ctx))
    return AnyValue::poison();

  std::vector<char> Buffer(Size);
  errno = 0;
  ssize_t Result =
      ::readlink(Path->c_str(), Buffer.data(), static_cast<size_t>(Size));
  if (Result < 0) {
    setErrno(errno);
    return AnyValue(APInt::getAllOnes(getSSizeTBits()));
  }
  std::vector<uint8_t> Bytes(Buffer.begin(), Buffer.begin() + Result);
  if (!Bytes.empty() && !storeBytes(Args[1], Bytes, Exec))
    return AnyValue::poison();
  return AnyValue(APInt(getSSizeTBits(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::symlink(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "symlink", "target", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "symlink", "linkpath", Exec, Ctx))
    return AnyValue::poison();
  auto Target = Exec.readCString(Args[0].asPointer());
  auto LinkPath = Exec.readCString(Args[1].asPointer());
  if (!Target || !LinkPath)
    return AnyValue::poison();
  errno = 0;
  int Result = ::symlink(Target->c_str(), LinkPath->c_str());
  if (Result < 0)
    setErrno(errno);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::link(ArrayRef<AnyValue> Args,
                                   ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "link", "oldpath", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "link", "newpath", Exec, Ctx))
    return AnyValue::poison();
  auto OldPath = Exec.readCString(Args[0].asPointer());
  auto NewPath = Exec.readCString(Args[1].asPointer());
  if (!OldPath || !NewPath)
    return AnyValue::poison();
  errno = 0;
  int Result = ::link(OldPath->c_str(), NewPath->c_str());
  if (Result < 0)
    setErrno(errno);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::remove(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "remove", "path", Exec, Ctx))
    return AnyValue::poison();
  auto Path = Exec.readCString(Args[0].asPointer());
  if (!Path)
    return AnyValue::poison();
  errno = 0;
  int Result = ::remove(Path->c_str());
  if (Result < 0)
    setErrno(errno);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::mkdir(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "mkdir", "path", Exec, Ctx))
    return AnyValue::poison();
  auto Path = Exec.readCString(Args[0].asPointer());
  if (!Path)
    return AnyValue::poison();
  mode_t Mode = static_cast<mode_t>(Args[1].asInteger().getZExtValue());
  errno = 0;
  int Result = ::mkdir(Path->c_str(), Mode);
  if (Result < 0)
    setErrno(errno);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::rmdir(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "rmdir", "path", Exec, Ctx))
    return AnyValue::poison();
  auto Path = Exec.readCString(Args[0].asPointer());
  if (!Path)
    return AnyValue::poison();
  errno = 0;
  int Result = ::rmdir(Path->c_str());
  if (Result < 0)
    setErrno(errno);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::chmod(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "chmod", "path", Exec, Ctx))
    return AnyValue::poison();
  auto Path = Exec.readCString(Args[0].asPointer());
  if (!Path)
    return AnyValue::poison();
  mode_t Mode = static_cast<mode_t>(Args[1].asInteger().getZExtValue());
  errno = 0;
  int Result = ::chmod(Path->c_str(), Mode);
  if (Result < 0)
    setErrno(errno);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::fchmod(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  int GuestFd = static_cast<int>(Args[0].asInteger().getSExtValue());
  std::optional<int> HostFd = getHostFd(GuestFd, Exec);
  if (!HostFd)
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  mode_t Mode = static_cast<mode_t>(Args[1].asInteger().getZExtValue());
  errno = 0;
  int Result = ::fchmod(*HostFd, Mode);
  if (Result < 0)
    setErrno(errno);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::umask(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  mode_t Mask = static_cast<mode_t>(Args[0].asInteger().getZExtValue());
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(::umask(Mask))));
}

std::optional<AnyValue> Libc::getuid(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  (void)Args;
  return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(::getuid())));
}

std::optional<AnyValue> Libc::geteuid(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  (void)Args;
  return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(::geteuid())));
}

std::optional<AnyValue> Libc::getgid(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  (void)Args;
  return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(::getgid())));
}

std::optional<AnyValue> Libc::getegid(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  (void)Args;
  return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(::getegid())));
}

std::optional<AnyValue> Libc::getppid(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  (void)Args;
  return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(::getppid())));
}

} // namespace pllvm::ubi
