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
#include <limits>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

namespace {

constexpr int MmapProtRead = 1;
constexpr int MmapProtWrite = 2;
constexpr int MmapProtExec = 4;
constexpr int MmapMapShared = 1;
constexpr int MmapMapPrivate = 2;
constexpr int MmapMapFixed = 0x10;
constexpr int MmapMapAnonymous = 0x20;
constexpr int MmapMapFixedNoreplace = 0x100000;
constexpr int MremapMayMove = 1;
constexpr int ErrnoNoDev = 19;
} // namespace

static AnyValue mapFailed(const Context &Ctx) {
  unsigned Bits = Ctx.getDataLayout().getPointerSizeInBits(0);
  return AnyValue(Pointer(APInt::getAllOnes(Bits)));
}

static bool roundUpToPage(uint64_t Value, uint64_t PageSize, uint64_t &Result) {
  uint64_t Remainder = Value % PageSize;
  if (Remainder == 0) {
    Result = Value;
    return true;
  }
  uint64_t Add = PageSize - Remainder;
  if (Value > std::numeric_limits<uint64_t>::max() - Add)
    return false;
  Result = Value + Add;
  return true;
}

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

std::optional<AnyValue> Libc::open(ArrayRef<AnyValue> Args, ExecutorBase &Exec,
                                   bool IsAt) {
  size_t ArgBase = IsAt ? 1 : 0;
  StringRef Name = IsAt ? "openat" : "open";
  if (!checkNonNullPointer(Args[ArgBase], Name, "path", Exec, Ctx))
    return AnyValue::poison();
  auto Path = Exec.readCString(Args[ArgBase].asPointer());
  if (!Path)
    return AnyValue::poison();

  int HostDirFd = AT_FDCWD;
  if (IsAt) {
    int GuestDirFd = static_cast<int>(Args[0].asInteger().getSExtValue());
    if (GuestDirFd != AT_FDCWD) {
      std::optional<int> DirFd = getHostFd(GuestDirFd, Exec);
      if (!DirFd)
        return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
      HostDirFd = *DirFd;
    }
  }

  int Flags = static_cast<int>(Args[ArgBase + 1].asInteger().getSExtValue());
  // Linux O_CREAT requires the variadic mode argument.
  if ((Flags & 64) != 0 && Args.size() < ArgBase + 3) {
    Exec.reportImmediateUB() << Name << ": missing mode argument for O_CREAT.";
    return AnyValue::poison();
  }
  mode_t Mode = 0;
  if (Args.size() > ArgBase + 2)
    Mode = static_cast<mode_t>(Args[ArgBase + 2].asInteger().getZExtValue());

  errno = 0;
  int HostFd = IsAt ? ::openat(HostDirFd, Path->c_str(), Flags, Mode)
                    : ::open(Path->c_str(), Flags, Mode);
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
  if (!Exec.verifyMemAccess(Args[1].asPointer(), Count, Align(1),
                            /*IsStore=*/true)
           .first)
    return AnyValue::poison();

  AlignedByteBuffer Buffer(static_cast<size_t>(Count));
  if (!Buffer.valid()) {
    setErrno(ErrnoNoMem);
    return AnyValue(APInt::getAllOnes(getSSizeTBits()));
  }
  errno = 0;
  ssize_t Result = ::read(*HostFd, Buffer.data(), static_cast<size_t>(Count));
  if (Result < 0) {
    setErrno(errno);
    return AnyValue(APInt::getAllOnes(getSSizeTBits()));
  }
  if (Result != 0 &&
      !storeBytes(Args[1],
                  ArrayRef<uint8_t>(Buffer.data(), static_cast<size_t>(Result)),
                  Exec))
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

  off_t StartOffset = MmapRegions.empty() ? 0 : ::lseek(*HostFd, 0, SEEK_CUR);
  AlignedByteBuffer Buffer(static_cast<size_t>(Count));
  if (!Buffer.valid()) {
    setErrno(ErrnoNoMem);
    return AnyValue(APInt::getAllOnes(getSSizeTBits()));
  }
  std::memcpy(Buffer.data(), Bytes->data(), static_cast<size_t>(Count));
  errno = 0;
  ssize_t Result = ::write(*HostFd, Buffer.data(), static_cast<size_t>(Count));
  if (Result < 0) {
    setErrno(errno);
    return AnyValue(APInt::getAllOnes(getSSizeTBits()));
  }
  if (Result > 0 && StartOffset >= 0)
    updateFileMappings(*HostFd, static_cast<uint64_t>(StartOffset),
                       ArrayRef<uint8_t>(Bytes->data(), Result));
  return AnyValue(APInt(getSSizeTBits(), static_cast<uint64_t>(Result), true));
}

std::optional<AnyValue> Libc::lseek(ArrayRef<AnyValue> Args, ExecutorBase &Exec,
                                    bool Is64) {
  unsigned ResultBits = Is64 ? 64 : getOffTBits();
  int GuestFd = static_cast<int>(Args[0].asInteger().getSExtValue());
  std::optional<int> HostFd = getHostFd(GuestFd, Exec);
  if (!HostFd)
    return AnyValue(APInt::getAllOnes(ResultBits));

  off_t Offset = static_cast<off_t>(Args[1].asInteger().getSExtValue());
  int Whence = static_cast<int>(Args[2].asInteger().getSExtValue());
  errno = 0;
  off_t Result = ::lseek(*HostFd, Offset, Whence);
  if (Result < 0) {
    setErrno(errno);
    return AnyValue(APInt::getAllOnes(ResultBits));
  }
  return AnyValue(
      APInt(ResultBits, static_cast<uint64_t>(Result), /*isSigned=*/true));
}

std::optional<AnyValue> Libc::mmap(ArrayRef<AnyValue> Args,
                                   ExecutorBase &Exec) {
  uint64_t LogicalLength = Args[1].asInteger().getZExtValue();
  int Prot = static_cast<int>(Args[2].asInteger().getSExtValue());
  int Flags = static_cast<int>(Args[3].asInteger().getSExtValue());
  int GuestFd = static_cast<int>(Args[4].asInteger().getSExtValue());
  int64_t RawOffset = Args[5].asInteger().getSExtValue();

  if ((Flags & (MmapMapFixed | MmapMapFixedNoreplace)) != 0) {
    Exec.reportError() << "mmap: MAP_FIXED is not supported.";
    return AnyValue::poison();
  }
  if (LogicalLength == 0 || RawOffset < 0 ||
      RawOffset > std::numeric_limits<off_t>::max() ||
      (Prot & ~(MmapProtRead | MmapProtWrite | MmapProtExec)) != 0) {
    setErrno(ErrnoInvalid);
    return mapFailed(Ctx);
  }
  bool Shared = (Flags & MmapMapShared) != 0;
  bool Private = (Flags & MmapMapPrivate) != 0;
  if (Shared == Private) {
    setErrno(ErrnoInvalid);
    return mapFailed(Ctx);
  }
  bool Anonymous = (Flags & MmapMapAnonymous) != 0;

  long HostPageRaw = ::sysconf(_SC_PAGESIZE);
  uint64_t PageSize =
      HostPageRaw > 0 ? static_cast<uint64_t>(HostPageRaw) : uint64_t{4096};
  if (static_cast<uint64_t>(RawOffset) % PageSize != 0) {
    setErrno(ErrnoInvalid);
    return mapFailed(Ctx);
  }
  uint64_t MappedLength = 0;
  if (!roundUpToPage(LogicalLength, PageSize, MappedLength)) {
    setErrno(ErrnoNoMem);
    return mapFailed(Ctx);
  }

  std::vector<uint8_t> FileBytes;
  uint64_t FileDev = 0;
  uint64_t FileIno = 0;
  int OwnedFd = -1;
  bool WriteBack = false;
  auto Fail = [&](int Error) {
    if (OwnedFd >= 0) {
      ::close(OwnedFd);
      OwnedFd = -1;
    }
    setErrno(Error);
    return mapFailed(Ctx);
  };

  if (!Anonymous) {
    std::optional<int> HostFd = getHostFd(GuestFd, Exec);
    if (!HostFd)
      return mapFailed(Ctx);

    struct stat HostStat;
    errno = 0;
    if (::fstat(*HostFd, &HostStat) < 0)
      return Fail(errno);
    if (!S_ISREG(HostStat.st_mode))
      return Fail(ErrnoNoDev);
    FileDev = static_cast<uint64_t>(HostStat.st_dev);
    FileIno = static_cast<uint64_t>(HostStat.st_ino);

    uint64_t Offset = static_cast<uint64_t>(RawOffset);
    uint64_t FileSize =
        HostStat.st_size > 0 ? static_cast<uint64_t>(HostStat.st_size) : 0;
    if (Shared && (Prot & MmapProtWrite) != 0) {
      int AccessMode = ::fcntl(*HostFd, F_GETFL);
      if (AccessMode >= 0 && (AccessMode & O_ACCMODE) == O_RDONLY)
        return Fail(EACCES);
      WriteBack = true;
    }
    OwnedFd = ::dup(*HostFd);
    if (OwnedFd < 0)
      return Fail(errno);

    uint64_t ToRead = 0;
    if (Offset < FileSize) {
      uint64_t Available = FileSize - Offset;
      ToRead = LogicalLength < Available ? LogicalLength : Available;
    }
    if constexpr (sizeof(size_t) < sizeof(uint64_t)) {
      if (ToRead > std::numeric_limits<size_t>::max())
        return Fail(ErrnoNoMem);
    }
    FileBytes.resize(static_cast<size_t>(ToRead));
    size_t Done = 0;
    while (Done < FileBytes.size()) {
      if (Offset >
          static_cast<uint64_t>(std::numeric_limits<off_t>::max()) - Done)
        return Fail(ErrnoOverflow);
      errno = 0;
      ssize_t Result =
          ::pread(*HostFd, FileBytes.data() + Done, FileBytes.size() - Done,
                  static_cast<off_t>(Offset + Done));
      if (Result < 0) {
        if (errno == EINTR)
          continue;
        return Fail(errno);
      }
      if (Result == 0)
        break;
      Done += static_cast<size_t>(Result);
    }
    FileBytes.resize(Done);
  }

  auto Obj = Ctx.allocate(MappedLength, PageSize, "mmap", 0,
                          MemInitKind::Zeroed, MemAllocKind::Malloc);
  if (!Obj)
    return Fail(ErrnoNoMem);
  if (!FileBytes.empty())
    Ctx.storeRawBytes(*Obj, 0, FileBytes.data(), FileBytes.size());

  MmapRegion Region;
  Region.Object = Obj;
  Region.Length = MappedLength;
  Region.LogicalLength = LogicalLength;
  Region.FileOffset = static_cast<uint64_t>(RawOffset);
  Region.FileDev = FileDev;
  Region.FileIno = FileIno;
  Region.OwnedFd = OwnedFd;
  Region.Shared = Shared;
  Region.WriteBack = WriteBack;
  uint64_t Address = Obj->getAddress();
  MmapRegions.try_emplace(Address, std::move(Region));
  return AnyValue(Ctx.deriveFromMemoryObject(Obj));
}

void Libc::updateFileMappings(int HostFd, uint64_t FileOffset,
                              ArrayRef<uint8_t> Bytes) {
  if (Bytes.empty() || MmapRegions.empty())
    return;
  struct stat HostStat;
  if (::fstat(HostFd, &HostStat) < 0)
    return;
  uint64_t StatDev = static_cast<uint64_t>(HostStat.st_dev);
  uint64_t StatIno = static_cast<uint64_t>(HostStat.st_ino);
  if (FileOffset > std::numeric_limits<uint64_t>::max() - Bytes.size())
    return;
  uint64_t WriteEnd = FileOffset + Bytes.size();
  for (auto &Entry : MmapRegions) {
    MmapRegion &Region = Entry.second;
    if (!Region.Shared || Region.FileDev != StatDev ||
        Region.FileIno != StatIno)
      continue;
    uint64_t RegionEnd = Region.FileOffset + Region.LogicalLength;
    uint64_t Start = std::max(Region.FileOffset, FileOffset);
    uint64_t End = std::min(RegionEnd, WriteEnd);
    if (Start >= End)
      continue;
    Ctx.storeRawBytes(*Region.Object, Start - Region.FileOffset,
                      Bytes.data() + (Start - FileOffset),
                      static_cast<size_t>(End - Start));
  }
}

std::optional<AnyValue> Libc::munmap(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  uint64_t Address = Args[0].asPointer().address().getZExtValue();
  uint64_t Length = Args[1].asInteger().getZExtValue();
  long HostPageRaw = ::sysconf(_SC_PAGESIZE);
  uint64_t PageSize =
      HostPageRaw > 0 ? static_cast<uint64_t>(HostPageRaw) : uint64_t{4096};
  if (Length == 0 || Address % PageSize != 0) {
    setErrno(ErrnoInvalid);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }
  uint64_t RoundedLength = 0;
  if (!roundUpToPage(Length, PageSize, RoundedLength)) {
    setErrno(ErrnoInvalid);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }

  auto It = MmapRegions.find(Address);
  if (It == MmapRegions.end()) {
    setErrno(ErrnoInvalid);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }
  MmapRegion &Region = It->second;
  if (RoundedLength != Region.Length) {
    Exec.reportError() << "munmap: partial unmapping is not supported.";
    return AnyValue::poison();
  }

  if (Region.WriteBack) {
    std::vector<uint8_t> Data(static_cast<size_t>(Region.LogicalLength));
    ArrayRef<Byte> Bytes = Region.Object->getBytes();
    for (uint64_t I = 0; I != Region.LogicalLength; ++I) {
      if (Bytes[I].ConcreteMask != 0xFF) {
        Exec.reportImmediateUB()
            << "munmap: writing an undefined byte to a shared mapping.";
        return AnyValue::poison();
      }
      Data[I] = Bytes[I].Value;
    }
    size_t Done = 0;
    while (Done < Data.size()) {
      if (Region.FileOffset >
          static_cast<uint64_t>(std::numeric_limits<off_t>::max()) - Done) {
        setErrno(ErrnoOverflow);
        return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
      }
      errno = 0;
      ssize_t Result =
          ::pwrite(Region.OwnedFd, Data.data() + Done, Data.size() - Done,
                   static_cast<off_t>(Region.FileOffset + Done));
      if (Result < 0) {
        if (errno == EINTR)
          continue;
        setErrno(errno);
        return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
      }
      if (Result == 0) {
        setErrno(ErrnoIo);
        return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
      }
      Done += static_cast<size_t>(Result);
    }
    ::close(Region.OwnedFd);
    Region.OwnedFd = -1;
  }

  MmapRegion Removed = std::move(It->second);
  MmapRegions.erase(It);
  if (Removed.OwnedFd >= 0)
    ::close(Removed.OwnedFd);
  if (!Ctx.free(*Removed.Object)) {
    Exec.reportError() << "munmap: failed to release mapping.";
    return AnyValue::poison();
  }
  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::msync(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "msync", "address", Exec, Ctx))
    return AnyValue::poison();
  uint64_t Address = Args[0].asPointer().address().getZExtValue();
  uint64_t Length = Args[1].asInteger().getZExtValue();
  int Flags = static_cast<int>(Args[2].asInteger().getSExtValue());

  long HostPageRaw = ::sysconf(_SC_PAGESIZE);
  uint64_t PageSize =
      HostPageRaw > 0 ? static_cast<uint64_t>(HostPageRaw) : uint64_t{4096};
  if (Length == 0 || Address % PageSize != 0 || (Flags & ~0x7) != 0 ||
      (Flags & 0x5) == 0 || (Flags & 0x5) == 0x5) {
    setErrno(ErrnoInvalid);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }
  uint64_t RoundedLength = 0;
  if (!roundUpToPage(Length, PageSize, RoundedLength)) {
    setErrno(ErrnoInvalid);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }
  if (Address > std::numeric_limits<uint64_t>::max() - RoundedLength) {
    setErrno(ErrnoNoMem);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }
  uint64_t RangeEnd = Address + RoundedLength;

  bool Found = false;
  for (auto &Entry : MmapRegions) {
    MmapRegion &Region = Entry.second;
    uint64_t VaStart = Entry.first;
    uint64_t VaEnd = VaStart + Region.Length;
    uint64_t Start = std::max(VaStart, Address);
    uint64_t End = std::min(VaEnd, RangeEnd);
    if (Start >= End)
      continue;
    Found = true;
    if (!Region.WriteBack)
      continue;
    uint64_t OffsetInRegion = Start - VaStart;
    if (OffsetInRegion >= Region.LogicalLength)
      continue;
    uint64_t Count =
        std::min(End - Start, Region.LogicalLength - OffsetInRegion);
    std::vector<uint8_t> Data(static_cast<size_t>(Count));
    ArrayRef<Byte> Bytes = Region.Object->getBytes();
    for (uint64_t I = 0; I != Count; ++I) {
      const Byte &B = Bytes[OffsetInRegion + I];
      if (B.ConcreteMask != 0xFF) {
        Exec.reportImmediateUB()
            << "msync: writing an undefined byte to a shared mapping.";
        return AnyValue::poison();
      }
      Data[I] = B.Value;
    }
    uint64_t FileOffset = Region.FileOffset + OffsetInRegion;
    size_t Done = 0;
    while (Done < Data.size()) {
      if (FileOffset >
          static_cast<uint64_t>(std::numeric_limits<off_t>::max()) - Done) {
        setErrno(ErrnoOverflow);
        return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
      }
      errno = 0;
      ssize_t Result =
          ::pwrite(Region.OwnedFd, Data.data() + Done, Data.size() - Done,
                   static_cast<off_t>(FileOffset + Done));
      if (Result < 0) {
        if (errno == EINTR)
          continue;
        setErrno(errno);
        return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
      }
      if (Result == 0) {
        setErrno(ErrnoIo);
        return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
      }
      Done += static_cast<size_t>(Result);
    }
  }
  if (!Found) {
    setErrno(ErrnoNoMem);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }
  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::madvise(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "madvise", "address", Exec, Ctx))
    return AnyValue::poison();
  uint64_t Length = Args[1].asInteger().getZExtValue();
  int Advice = static_cast<int>(Args[2].asInteger().getSExtValue());
  if (Advice < 0 || Advice > 23) {
    setErrno(ErrnoInvalid);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }
  if (Length == 0)
    return AnyValue(APInt(Exec.getIntSize(), 0));
  auto [Obj, Offset] =
      Exec.verifyMemAccess(Args[0].asPointer(), Length, Align(1), false);
  (void)Offset;
  if (!Obj)
    return AnyValue::poison();
  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::mprotect(ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "mprotect", "address", Exec, Ctx))
    return AnyValue::poison();
  uint64_t Address = Args[0].asPointer().address().getZExtValue();
  uint64_t Length = Args[1].asInteger().getZExtValue();
  int Prot = static_cast<int>(Args[2].asInteger().getSExtValue());

  long HostPageRaw = ::sysconf(_SC_PAGESIZE);
  uint64_t PageSize =
      HostPageRaw > 0 ? static_cast<uint64_t>(HostPageRaw) : uint64_t{4096};
  if (Address % PageSize != 0 ||
      (Prot & ~(MmapProtRead | MmapProtWrite | MmapProtExec)) != 0) {
    setErrno(ErrnoInvalid);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }
  if (Length == 0)
    return AnyValue(APInt(Exec.getIntSize(), 0));
  uint64_t RoundedLength = 0;
  if (!roundUpToPage(Length, PageSize, RoundedLength) ||
      Address > std::numeric_limits<uint64_t>::max() - RoundedLength) {
    setErrno(ErrnoNoMem);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }

  // The abstract memory model has no page-protection bits, so a valid
  // protection update only checks that the complete page range is live.
  auto [Obj, Offset] = Exec.verifyMemAccess(Args[0].asPointer(), RoundedLength,
                                            Align(1), /*IsStore=*/false);
  (void)Offset;
  if (!Obj)
    return AnyValue::poison();
  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::mremap(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  uint64_t NewLength = Args[2].asInteger().getZExtValue();
  int Flags = static_cast<int>(Args[3].asInteger().getSExtValue());
  if (NewLength == 0) {
    setErrno(ErrnoInvalid);
    return mapFailed(Ctx);
  }
  if ((Flags & ~MremapMayMove) != 0 || (Flags & MremapMayMove) == 0) {
    Exec.reportError() << "mremap: only MREMAP_MAYMOVE is supported.";
    return AnyValue::poison();
  }

  uint64_t Address = Args[0].asPointer().address().getZExtValue();
  auto It = MmapRegions.find(Address);
  if (It == MmapRegions.end()) {
    setErrno(ErrnoInvalid);
    return mapFailed(Ctx);
  }
  long HostPageRaw = ::sysconf(_SC_PAGESIZE);
  uint64_t PageSize =
      HostPageRaw > 0 ? static_cast<uint64_t>(HostPageRaw) : uint64_t{4096};
  uint64_t MappedLength = 0;
  if (!roundUpToPage(NewLength, PageSize, MappedLength)) {
    setErrno(ErrnoNoMem);
    return mapFailed(Ctx);
  }

  auto NewObj = Ctx.allocate(MappedLength, PageSize, "mremap", 0,
                             MemInitKind::Zeroed, MemAllocKind::Malloc);
  if (!NewObj) {
    setErrno(ErrnoNoMem);
    return mapFailed(Ctx);
  }
  auto FailNew = [&](int Error) {
    (void)Ctx.free(*NewObj);
    setErrno(Error);
    return mapFailed(Ctx);
  };

  MmapRegion &Old = It->second;
  uint64_t CopySize = std::min<uint64_t>(Old.LogicalLength, NewLength);
  if (CopySize != 0) {
    ArrayRef<Byte> OldBytes = Old.Object->getBytes();
    MutableArrayRef<Byte> NewBytes = NewObj->getBytes();
    for (uint64_t I = 0; I != CopySize; ++I)
      NewBytes[I] = OldBytes[I];
  }
  if (Old.OwnedFd >= 0 && NewLength > CopySize) {
    uint64_t ToRead = NewLength - CopySize;
    if constexpr (sizeof(size_t) < sizeof(uint64_t)) {
      if (ToRead > std::numeric_limits<size_t>::max())
        return FailNew(ErrnoNoMem);
    }
    if (Old.FileOffset > std::numeric_limits<uint64_t>::max() - CopySize)
      return FailNew(ErrnoOverflow);
    uint64_t BaseOffset = Old.FileOffset + CopySize;
    AlignedByteBuffer Data(static_cast<size_t>(ToRead));
    if (!Data.valid())
      return FailNew(ErrnoNoMem);
    size_t Done = 0;
    while (Done < static_cast<size_t>(ToRead)) {
      if (BaseOffset >
          static_cast<uint64_t>(std::numeric_limits<off_t>::max()) - Done)
        return FailNew(ErrnoOverflow);
      errno = 0;
      ssize_t Result = ::pread(Old.OwnedFd, Data.data() + Done,
                               static_cast<size_t>(ToRead) - Done,
                               static_cast<off_t>(BaseOffset + Done));
      if (Result < 0) {
        if (errno == EINTR)
          continue;
        return FailNew(errno);
      }
      if (Result == 0)
        break;
      Done += static_cast<size_t>(Result);
    }
    if (Done != 0)
      Ctx.storeRawBytes(*NewObj, CopySize, Data.data(), Done);
  }

  MmapRegion NewRegion;
  NewRegion.Object = NewObj;
  NewRegion.Length = MappedLength;
  NewRegion.LogicalLength = NewLength;
  NewRegion.FileOffset = Old.FileOffset;
  NewRegion.FileDev = Old.FileDev;
  NewRegion.FileIno = Old.FileIno;
  NewRegion.OwnedFd = Old.OwnedFd;
  NewRegion.Shared = Old.Shared;
  NewRegion.WriteBack = Old.WriteBack;
  Old.OwnedFd = -1;
  MmapRegion OldRegion = std::move(Old);
  MmapRegions.erase(It);
  uint64_t NewAddress = NewObj->getAddress();
  MmapRegions.try_emplace(NewAddress, std::move(NewRegion));
  if (!Ctx.free(*OldRegion.Object)) {
    Exec.reportError() << "mremap: failed to release old mapping.";
    return AnyValue::poison();
  }
  return AnyValue(Ctx.deriveFromMemoryObject(NewObj));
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

std::optional<AnyValue> Libc::unlinkat(ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[1], "unlinkat", "path", Exec, Ctx))
    return AnyValue::poison();
  auto Path = Exec.readCString(Args[1].asPointer());
  if (!Path)
    return AnyValue::poison();

  int HostDirFd = AT_FDCWD;
  int GuestDirFd = static_cast<int>(Args[0].asInteger().getSExtValue());
  if (GuestDirFd != AT_FDCWD) {
    std::optional<int> DirFd = getHostFd(GuestDirFd, Exec);
    if (!DirFd)
      return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
    HostDirFd = *DirFd;
  }
  int Flags = static_cast<int>(Args[2].asInteger().getSExtValue());
  errno = 0;
  int Result = ::unlinkat(HostDirFd, Path->c_str(), Flags);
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
      consumeError(Result.takeError());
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
  auto [Obj, Offset] = Exec.verifyMemAccess(
      Args[0].asPointer(), IntInfo->Size * 2, Align(IntInfo->Align), true);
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

std::optional<AnyValue> Libc::readlinkat(ArrayRef<AnyValue> Args,
                                         ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[1], "readlinkat", "path", Exec, Ctx))
    return AnyValue::poison();
  auto Path = Exec.readCString(Args[1].asPointer());
  if (!Path)
    return AnyValue::poison();

  int HostDirFd = AT_FDCWD;
  int GuestDirFd = static_cast<int>(Args[0].asInteger().getSExtValue());
  if (GuestDirFd != AT_FDCWD) {
    std::optional<int> DirFd = getHostFd(GuestDirFd, Exec);
    if (!DirFd)
      return AnyValue(APInt::getAllOnes(getSSizeTBits()));
    HostDirFd = *DirFd;
  }

  uint64_t Size = Args[3].asInteger().getZExtValue();
  if (Size == 0)
    return AnyValue(APInt(getSSizeTBits(), 0));
  if (!checkNonNullPointer(Args[2], "readlinkat", "buffer", Exec, Ctx))
    return AnyValue::poison();

  std::vector<char> Buffer(Size);
  errno = 0;
  ssize_t Result = ::readlinkat(HostDirFd, Path->c_str(), Buffer.data(),
                                static_cast<size_t>(Size));
  if (Result < 0) {
    setErrno(errno);
    return AnyValue(APInt::getAllOnes(getSSizeTBits()));
  }
  std::vector<uint8_t> Bytes(Buffer.begin(), Buffer.begin() + Result);
  if (!Bytes.empty() && !storeBytes(Args[2], Bytes, Exec))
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

std::optional<AnyValue> Libc::linkat(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[1], "linkat", "oldpath", Exec, Ctx) ||
      !checkNonNullPointer(Args[3], "linkat", "newpath", Exec, Ctx))
    return AnyValue::poison();
  auto OldPath = Exec.readCString(Args[1].asPointer());
  auto NewPath = Exec.readCString(Args[3].asPointer());
  if (!OldPath || !NewPath)
    return AnyValue::poison();

  int HostOldDirFd = AT_FDCWD;
  int GuestOldDirFd = static_cast<int>(Args[0].asInteger().getSExtValue());
  if (GuestOldDirFd != AT_FDCWD) {
    std::optional<int> DirFd = getHostFd(GuestOldDirFd, Exec);
    if (!DirFd)
      return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
    HostOldDirFd = *DirFd;
  }
  int HostNewDirFd = AT_FDCWD;
  int GuestNewDirFd = static_cast<int>(Args[2].asInteger().getSExtValue());
  if (GuestNewDirFd != AT_FDCWD) {
    std::optional<int> DirFd = getHostFd(GuestNewDirFd, Exec);
    if (!DirFd)
      return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
    HostNewDirFd = *DirFd;
  }

  int Flags = static_cast<int>(Args[4].asInteger().getSExtValue());
  errno = 0;
  int Result = ::linkat(HostOldDirFd, OldPath->c_str(), HostNewDirFd,
                        NewPath->c_str(), Flags);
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

std::optional<AnyValue> Libc::lchmod(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  if (!checkNonNullPointer(Args[0], "lchmod", "path", Exec, Ctx))
    return AnyValue::poison();
  auto Path = Exec.readCString(Args[0].asPointer());
  if (!Path)
    return AnyValue::poison();
  mode_t Mode = static_cast<mode_t>(Args[1].asInteger().getZExtValue());
  errno = 0;
  int Result = ::lchmod(Path->c_str(), Mode);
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
