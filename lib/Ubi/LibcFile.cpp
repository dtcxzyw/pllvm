// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"

#include "llvm/ADT/APInt.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/Error.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

/// Returns true if \p Mode is one of the mode strings accepted by fopen and
/// freopen on Linux. The first character selects the open mode; the remaining
/// characters may request binary mode, exclusive creation, close-on-exec, and
/// the standards-defined update mode.
static bool isValidStreamMode(StringRef Mode) {
  if (Mode.empty())
    return false;
  if (Mode.front() != 'r' && Mode.front() != 'w' && Mode.front() != 'a')
    return false;

  unsigned PlusCount = 0;
  for (char C : Mode.drop_front()) {
    if (C == '+') {
      if (++PlusCount > 1)
        return false;
      continue;
    }
    if (C != 'b' && C != 'c' && C != 'e' && C != 'm' && C != 'x')
      return false;
  }
  return true;
}

std::optional<AnyValue> Libc::fopen(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "fopen", "path", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "fopen", "mode", Exec, Ctx))
    return AnyValue::poison();

  auto Path = Exec.readCString(Args[0].asPointer());
  auto Mode = Exec.readCString(Args[1].asPointer());
  if (!Path || !Mode)
    return AnyValue::poison();
  if (!isValidStreamMode(*Mode)) {
    Exec.reportImmediateUB() << "fopen: invalid mode string.";
    return AnyValue::poison();
  }

  errno = 0;
  std::FILE *File = std::fopen(Path->c_str(), Mode->c_str());
  if (!File) {
    setErrno(errno);
    return nullPointer();
  }

  auto Token = allocateFile("fopen", File);
  if (!Token) {
    consumeError(Token.takeError());
    std::fclose(File);
    setErrno(ErrnoNoMem);
    return nullPointer();
  }
  return AnyValue(Ctx.deriveFromMemoryObject(*Token));
}

std::optional<AnyValue> Libc::fdopen(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  int GuestFd = static_cast<int>(Args[0].asInteger().getSExtValue());
  std::optional<int> HostFd = getHostFd(GuestFd, Exec);
  if (!HostFd)
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));

  if (!checkNonNullPointer(Args[1], "fdopen", "mode", Exec, Ctx))
    return AnyValue::poison();
  auto Mode = Exec.readCString(Args[1].asPointer());
  if (!Mode)
    return AnyValue::poison();
  if (!isValidStreamMode(*Mode)) {
    Exec.reportImmediateUB() << "fdopen: invalid mode string.";
    return AnyValue::poison();
  }

  errno = 0;
  std::FILE *File = ::fdopen(*HostFd, Mode->c_str());
  if (!File) {
    setErrno(errno);
    return nullPointer();
  }

  auto Token = allocateFile("fdopen", File, GuestFd);
  if (!Token) {
    consumeError(Token.takeError());
    std::fclose(File);
    setErrno(ErrnoNoMem);
    return nullPointer();
  }
  return AnyValue(Ctx.deriveFromMemoryObject(*Token));
}

std::optional<AnyValue> Libc::tmpfile(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  errno = 0;
  std::FILE *File = std::tmpfile();
  if (!File) {
    setErrno(errno);
    return nullPointer();
  }

  auto Token = allocateFile("tmpfile", File);
  if (!Token) {
    consumeError(Token.takeError());
    std::fclose(File);
    setErrno(ErrnoNoMem);
    return nullPointer();
  }
  return AnyValue(Ctx.deriveFromMemoryObject(*Token));
}

std::optional<AnyValue> Libc::fclose(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  std::FILE *File = getFile(Args[0], Exec);
  MemoryObject *Token = getFileObject(Args[0], Exec);
  if (!File || !Token)
    return AnyValue::poison();

  int Result = std::fclose(File);
  Files.erase(Token->getAddress());
  auto FileFd = FileFds.find(Token->getAddress());
  if (FileFd != FileFds.end()) {
    Fds.erase(FileFd->second);
    FileFds.erase(FileFd);
  }
  if (Token->getAllocKind() == MemAllocKind::Malloc && !Ctx.free(*Token)) {
    Exec.reportImmediateUB() << "fclose: failed to release FILE handle.";
    return AnyValue::poison();
  }
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::fflush(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  std::FILE *File = nullptr;
  if (!Args[0].asPointer().isNullPtr(0, Ctx.getDataLayout())) {
    File = getFile(Args[0], Exec);
    if (!File)
      return AnyValue::poison();
  }

  int Result = std::fflush(File);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::fileno(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  std::FILE *File = getFile(Args[0], Exec);
  MemoryObject *Token = getFileObject(Args[0], Exec);
  if (!File || !Token)
    return AnyValue::poison();
  auto FileFd = FileFds.find(Token->getAddress());
  if (FileFd == FileFds.end()) {
    setErrno(ErrnoBadFd);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(FileFd->second), true));
}

std::optional<AnyValue> Libc::fread(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  std::FILE *File = getFile(Args[3], Exec);
  if (!File)
    return AnyValue::poison();

  uint64_t Size = Args[1].asInteger().getZExtValue();
  uint64_t Count = Args[2].asInteger().getZExtValue();
  if (!checkNonNullPointer(Args[0], "fread", "buffer", Exec, Ctx))
    return AnyValue::poison();
  if (Size == 0 || Count == 0)
    return AnyValue(APInt(getSizeTBits(), 0));
  if (Count > UINT64_MAX / Size) {
    Exec.reportImmediateUB() << "fread: element count overflow.";
    return AnyValue::poison();
  }

  std::vector<uint8_t> Buffer(Size * Count);
  size_t Read = std::fread(Buffer.data(), static_cast<size_t>(Size),
                           static_cast<size_t>(Count), File);
  uint64_t Bytes = static_cast<uint64_t>(Read) * Size;
  if (Bytes != 0) {
    Buffer.resize(Bytes);
    if (!storeBytes(Args[0], Buffer, Exec))
      return AnyValue::poison();
  }
  return AnyValue(APInt(getSizeTBits(), Read));
}

std::optional<AnyValue> Libc::fgets(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "fgets", "buffer", Exec, Ctx))
    return AnyValue::poison();

  std::FILE *File = getFile(Args[2], Exec);
  if (!File)
    return AnyValue::poison();

  int Size = static_cast<int>(Args[1].asInteger().getSExtValue());
  if (Size <= 0) {
    Exec.reportImmediateUB() << "fgets: non-positive buffer size.";
    return AnyValue::poison();
  }

  std::vector<char> Buffer(static_cast<size_t>(Size));
  if (!std::fgets(Buffer.data(), Size, File))
    return nullPointer();

  size_t Length = std::strlen(Buffer.data());
  std::vector<uint8_t> Bytes(Buffer.begin(), Buffer.begin() + Length + 1);
  if (!storeBytes(Args[0], Bytes, Exec))
    return AnyValue::poison();
  return Args[0];
}

std::optional<AnyValue> Libc::fgetc(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  std::FILE *File = getFile(Args[0], Exec);
  if (!File)
    return AnyValue::poison();
  int Result = std::fgetc(File);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::getc(ArrayRef<AnyValue> Args,
                                   ExecutorBase &Exec) {
  return fgetc(Args, Exec);
}

std::optional<AnyValue> Libc::getchar(ArrayRef<AnyValue>, ExecutorBase &Exec) {
  AnyValue Stdin = AnyValue(Ctx.deriveFromMemoryObject(StdinObj));
  std::FILE *File = getFile(Stdin, Exec);
  if (!File)
    return AnyValue::poison();
  int Result = std::fgetc(File);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::feof(ArrayRef<AnyValue> Args,
                                   ExecutorBase &Exec) {
  std::FILE *File = getFile(Args[0], Exec);
  if (!File)
    return AnyValue::poison();
  return AnyValue(APInt(Exec.getIntSize(), std::feof(File) != 0));
}

std::optional<AnyValue> Libc::ferror(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  std::FILE *File = getFile(Args[0], Exec);
  if (!File)
    return AnyValue::poison();
  return AnyValue(APInt(Exec.getIntSize(), std::ferror(File) != 0));
}

std::optional<AnyValue> Libc::clearerr(ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  std::FILE *File = getFile(Args[0], Exec);
  if (!File)
    return AnyValue::poison();
  std::clearerr(File);
  return AnyValue();
}

std::optional<AnyValue> Libc::ungetc(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  std::FILE *File = getFile(Args[1], Exec);
  if (!File)
    return AnyValue::poison();
  int C = static_cast<int>(Args[0].asInteger().getSExtValue());
  int Result = std::ungetc(C, File);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::fseek(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  std::FILE *File = getFile(Args[0], Exec);
  if (!File)
    return AnyValue::poison();

  long Offset = static_cast<long>(Args[1].asInteger().getSExtValue());
  int Whence = static_cast<int>(Args[2].asInteger().getSExtValue());
  if (Whence != SEEK_SET && Whence != SEEK_CUR && Whence != SEEK_END) {
    Exec.reportImmediateUB() << "fseek: invalid whence.";
    return AnyValue::poison();
  }
  errno = 0;
  int Result = std::fseek(File, Offset, Whence);
  if (Result != 0 && errno != 0)
    setErrno(errno);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::ftell(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  std::FILE *File = getFile(Args[0], Exec);
  if (!File)
    return AnyValue::poison();
  if (!ABI)
    return std::nullopt;

  std::optional<CTypeInfo> LongInfo = ABI->getCType(CType::Long);
  if (!LongInfo) {
    Exec.reportError() << "ftell: unsupported target ABI.";
    return AnyValue::poison();
  }

  errno = 0;
  long Result = std::ftell(File);
  if (Result < 0 && errno != 0)
    setErrno(errno);
  unsigned Bits = static_cast<unsigned>(LongInfo->Size * 8);
  return AnyValue(APInt(Bits, static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::fseeko(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec, bool Is64) {
  (void)Is64;
  std::FILE *File = getFile(Args[0], Exec);
  if (!File)
    return AnyValue::poison();

  off_t Offset = static_cast<off_t>(Args[1].asInteger().getSExtValue());
  int Whence = static_cast<int>(Args[2].asInteger().getSExtValue());
  if (Whence != SEEK_SET && Whence != SEEK_CUR && Whence != SEEK_END) {
    Exec.reportImmediateUB() << "fseeko: invalid whence.";
    return AnyValue::poison();
  }
  errno = 0;
  int Result = ::fseeko(File, Offset, Whence);
  if (Result != 0 && errno != 0)
    setErrno(errno);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::ftello(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec, bool Is64) {
  std::FILE *File = getFile(Args[0], Exec);
  if (!File)
    return AnyValue::poison();

  unsigned Bits = Is64 ? 64 : getOffTBits();
  if (Bits == 0) {
    Exec.reportError() << "ftello: unsupported target ABI.";
    return AnyValue::poison();
  }

  errno = 0;
  off_t Result = ::ftello(File);
  if (Result < 0) {
    setErrno(errno);
    return AnyValue(APInt::getAllOnes(Bits));
  }
  return AnyValue(APInt(Bits, static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::rewind(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  std::FILE *File = getFile(Args[0], Exec);
  if (!File)
    return AnyValue::poison();
  std::rewind(File);
  return AnyValue();
}

std::optional<AnyValue> Libc::setbuf(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  std::FILE *File = getFile(Args[0], Exec);
  if (!File)
    return AnyValue::poison();

  bool HasBuffer = !Args[1].asPointer().isNullPtr(0, Ctx.getDataLayout());
  errno = 0;
  int Result = std::setvbuf(File, nullptr, HasBuffer ? _IOFBF : _IONBF,
                            HasBuffer ? BUFSIZ : 0);
  if (Result != 0 && errno != 0)
    setErrno(errno);
  return AnyValue();
}

std::optional<AnyValue> Libc::setvbuf(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  std::FILE *File = getFile(Args[0], Exec);
  if (!File)
    return AnyValue::poison();

  int Mode = static_cast<int>(Args[2].asInteger().getSExtValue());
  uint64_t Size = Args[3].asInteger().getZExtValue();
  if (Mode != _IOFBF && Mode != _IOLBF && Mode != _IONBF) {
    Exec.reportImmediateUB() << "setvbuf: invalid mode.";
    return AnyValue::poison();
  }
  const auto &Buffer = Args[1].asPointer();
  if (!Buffer.isNullPtr(0, Ctx.getDataLayout()) && Size != 0) {
    auto [Obj, Offset] = Exec.verifyMemAccess(Buffer, Size, Align(1), true);
    if (!Obj)
      return AnyValue::poison();
  }

  // The guest buffer is not copied, so let the host allocate its own.
  errno = 0;
  int Result = std::setvbuf(File, nullptr, Mode, static_cast<size_t>(Size));
  if (Result != 0 && errno != 0)
    setErrno(errno);
  return AnyValue(
      APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::freopen(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  std::optional<std::string> Path;
  if (!Args[0].asPointer().isNullPtr(0, Ctx.getDataLayout())) {
    Path = Exec.readCString(Args[0].asPointer());
    if (!Path)
      return AnyValue::poison();
  }
  auto Mode = Exec.readCString(Args[1].asPointer());
  if (!Mode)
    return AnyValue::poison();
  if (!isValidStreamMode(*Mode)) {
    Exec.reportImmediateUB() << "freopen: invalid mode string.";
    return AnyValue::poison();
  }

  std::FILE *File = getFile(Args[2], Exec);
  MemoryObject *Token = getFileObject(Args[2], Exec);
  if (!File || !Token)
    return AnyValue::poison();

  auto FileFd = FileFds.find(Token->getAddress());
  int GuestFd = FileFd != FileFds.end() ? FileFd->second : -1;

  errno = 0;
  std::FILE *NewFile =
      std::freopen(Path ? Path->c_str() : nullptr, Mode->c_str(), File);
  if (!NewFile) {
    // The host closed the stream even though the reopen failed. Drop the
    // mapping so the closed FILE * cannot be passed back to the host.
    int Error = errno;
    Files.erase(Token->getAddress());
    if (GuestFd >= 0) {
      Fds.erase(GuestFd);
      FileFds.erase(Token->getAddress());
    }
    setErrno(Error);
    return nullPointer();
  }

  Files[Token->getAddress()] = NewFile;
  if (GuestFd < 0)
    GuestFd = registerFd(::fileno(NewFile));
  else
    Fds[GuestFd] = ::fileno(NewFile);
  FileFds[Token->getAddress()] = GuestFd;
  return AnyValue(Ctx.deriveFromMemoryObject(Token));
}

std::optional<AnyValue> Libc::getline(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  AnyValue GetdelimArgs[] = {
      Args[0], Args[1],
      AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>('\n'))), Args[2]};
  return getdelim(GetdelimArgs, Exec);
}

std::optional<AnyValue> Libc::getdelim(ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  std::optional<CTypeInfo> SizeInfo = ABI->getCType(CType::SizeT);
  if (!SizeInfo) {
    Exec.reportError() << "getdelim: unsupported target ABI.";
    return AnyValue::poison();
  }

  std::FILE *File = getFile(Args[3], Exec);
  if (!File)
    return AnyValue::poison();
  if (!checkNonNullPointer(Args[0], "getdelim", "line", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "getdelim", "size", Exec, Ctx))
    return AnyValue::poison();

  unsigned SizeBits = static_cast<unsigned>(SizeInfo->Size * 8);
  auto SizeAlign = Align(SizeInfo->Align);
  auto PtrAlign = Ctx.getDataLayout().getPointerABIAlignment(0);
  Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
  Type *SizeTy = Type::getIntNTy(Ctx.getContext(), SizeBits);

  AnyValue LineVal = Exec.load(Args[0], PtrAlign, PtrTy, true);
  if (LineVal.isPoison())
    return AnyValue::poison();

  // If *lineptr is null, *n is ignored and need not be initialized.
  bool HaveBuffer = !LineVal.asPointer().isNullPtr(0, Ctx.getDataLayout());
  uint64_t Capacity = 0;
  if (HaveBuffer) {
    AnyValue CapVal = Exec.load(Args[1], SizeAlign, SizeTy, true);
    if (CapVal.isPoison())
      return AnyValue::poison();
    Capacity = CapVal.asInteger().getZExtValue();
  } else {
    // Still require writable storage for the updated size.
    auto [Obj, Offset] = Exec.verifyMemAccess(Args[1].asPointer(),
                                              SizeInfo->Size, SizeAlign, true);
    if (!Obj)
      return AnyValue::poison();
  }

  int Delim = static_cast<int>(Args[2].asInteger().getSExtValue());
  char *HostLine = nullptr;
  size_t HostCapacity = 0;
  errno = 0;
  int64_t Result =
      static_cast<int64_t>(::getdelim(&HostLine, &HostCapacity, Delim, File));
  int HostError = errno;
  if (Result < 0) {
    std::free(HostLine);
    if (HostError != 0)
      setErrno(HostError);
    return AnyValue(
        APInt(getSSizeTBits(), static_cast<uint64_t>(Result), true));
  }

  uint64_t Bytes = static_cast<uint64_t>(Result) + 1;
  if (HaveBuffer && Capacity >= Bytes) {
    std::vector<uint8_t> Data(HostLine, HostLine + Bytes);
    std::free(HostLine);
    if (!storeBytes(LineVal, Data, Exec))
      return AnyValue::poison();
  } else {
    auto Obj = Ctx.allocate(Bytes, getMaxAlign(), "getdelim", 0,
                            MemInitKind::Uninitialized, MemAllocKind::Malloc);
    if (!Obj) {
      std::free(HostLine);
      setErrno(ErrnoNoMem);
      return AnyValue(APInt::getAllOnes(getSSizeTBits()));
    }

    Ctx.storeRawBytes(*Obj, 0, HostLine, Bytes);
    std::free(HostLine);

    if (HaveBuffer) {
      MemoryObject *Old = LineVal.asPointer().provenance().getMemoryObject();
      if (Old && Old->isHeapAllocated() &&
          LineVal.asPointer().address().getZExtValue() == Old->getAddress() &&
          !Ctx.free(*Old)) {
        Exec.reportImmediateUB()
            << "getdelim: failed to release the old line buffer.";
        return AnyValue::poison();
      }
    }

    Exec.store(Args[0], PtrAlign, AnyValue(Ctx.deriveFromMemoryObject(Obj)),
               PtrTy);
    Exec.store(Args[1], SizeAlign, AnyValue(APInt(SizeBits, Bytes)), SizeTy);
  }

  return AnyValue(APInt(getSSizeTBits(), static_cast<uint64_t>(Result), true));
}

} // namespace pllvm::ubi
