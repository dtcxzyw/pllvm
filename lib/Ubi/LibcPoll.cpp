// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/Alignment.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <optional>
#include <poll.h>
#include <sys/select.h>
#include <sys/time.h>
#include <vector>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

/// Linux fd_set stores FD_SETSIZE bits in an array of unsigned long.
constexpr unsigned GuestFdSetSize = 1024;
constexpr uint64_t GuestFdSetBytes = GuestFdSetSize / 8;

/// Linux struct pollfd is { int fd; short events; short revents; }.
constexpr uint64_t GuestPollFdSize = 8;
constexpr uint64_t GuestPollFdOffsetRevents = 6;
constexpr uint16_t GuestPollNVal = 0x0020;

static bool matchesSignature(const TargetABI &ABI, FunctionType *FT,
                             CType Return, ArrayRef<CType> Params) {
  if (!ABI.matches(Return, FT->getReturnType()) || FT->isVarArg() ||
      FT->getNumParams() != Params.size())
    return false;
  for (unsigned I = 0; I != Params.size(); ++I)
    if (!ABI.matches(Params[I], FT->getParamType(I)))
      return false;
  return true;
}

/// Returns the fields of the target's struct timespec, including the explicit
/// padding used when time_t is wider than long. Kept in sync with the layout
/// used by clock_gettime and nanosleep.
static std::optional<SmallVector<CType, 3>> timespecFields(const TargetABI &ABI,
                                                           CType TimeT) {
  std::optional<CTypeInfo> TimeInfo = ABI.getCType(TimeT);
  std::optional<CTypeInfo> LongInfo = ABI.getCType(CType::Long);
  if (!TimeInfo || !LongInfo)
    return std::nullopt;
  if (TimeInfo->Size == LongInfo->Size)
    return SmallVector<CType, 3>{TimeT, CType::Long};
  if (TimeInfo->Size != 8 || LongInfo->Size != 4)
    return std::nullopt;
  std::optional<CTypeInfo> PadInfo = ABI.getCType(CType::Int);
  if (!PadInfo || PadInfo->Size != 4)
    return std::nullopt;
  if (ABI.isLittleEndian())
    return SmallVector<CType, 3>{TimeT, CType::Long, CType::Int};
  return SmallVector<CType, 3>{TimeT, CType::Int, CType::Long};
}

static unsigned timespecSubsecondIndex(ArrayRef<CType> Fields,
                                       const TargetABI &ABI) {
  return Fields.size() == 3 && !ABI.isLittleEndian() ? 2 : 1;
}

namespace {

/// Guest layout of struct timespec or struct timeval.
struct GuestTimeLayout {
  CStructLayout Layout;
  uint64_t SecOffset = 0;
  uint64_t SubOffset = 0;
  uint64_t SecSize = 0;
  uint64_t SubSize = 0;
  bool LittleEndian = true;
};

} // namespace

static std::optional<GuestTimeLayout> guestTimeValLayout(const TargetABI &ABI) {
  std::optional<CTypeInfo> TimeInfo = ABI.getCType(CType::TimeT);
  std::optional<CTypeInfo> LongInfo = ABI.getCType(CType::Long);
  std::optional<CStructLayout> Layout = ABI.layout({CType::TimeT, CType::Long});
  if (!TimeInfo || !LongInfo || !Layout)
    return std::nullopt;
  return GuestTimeLayout{
      *Layout,        Layout->Fields[0].Offset, Layout->Fields[1].Offset,
      TimeInfo->Size, LongInfo->Size,           ABI.isLittleEndian()};
}

static std::optional<GuestTimeLayout>
guestTimeSpecLayout(const TargetABI &ABI) {
  std::optional<SmallVector<CType, 3>> Fields =
      timespecFields(ABI, CType::TimeT);
  if (!Fields)
    return std::nullopt;
  std::optional<CTypeInfo> TimeInfo = ABI.getCType(CType::TimeT);
  std::optional<CTypeInfo> LongInfo = ABI.getCType(CType::Long);
  std::optional<CStructLayout> Layout = ABI.layout(*Fields);
  if (!TimeInfo || !LongInfo || !Layout)
    return std::nullopt;
  unsigned SubIndex = timespecSubsecondIndex(*Fields, ABI);
  return GuestTimeLayout{
      *Layout,        Layout->Fields[0].Offset, Layout->Fields[SubIndex].Offset,
      TimeInfo->Size, LongInfo->Size,           ABI.isLittleEndian()};
}

static uint64_t loadUInt(ArrayRef<uint8_t> Bytes, uint64_t Offset,
                         unsigned Size, bool LittleEndian) {
  uint64_t Value = 0;
  for (unsigned I = 0; I != Size; ++I) {
    unsigned Shift = LittleEndian ? I * 8 : (Size - 1 - I) * 8;
    Value |= static_cast<uint64_t>(Bytes[Offset + I]) << Shift;
  }
  return Value;
}

static int64_t loadSInt(ArrayRef<uint8_t> Bytes, uint64_t Offset, unsigned Size,
                        bool LittleEndian) {
  uint64_t Value = loadUInt(Bytes, Offset, Size, LittleEndian);
  unsigned Bits = Size * 8;
  if (Bits < 64 && (Value & (uint64_t(1) << (Bits - 1))))
    Value |= ~uint64_t(0) << Bits;
  return static_cast<int64_t>(Value);
}

static void storeUInt(MutableArrayRef<uint8_t> Bytes, uint64_t Offset,
                      unsigned Size, uint64_t Value, bool LittleEndian) {
  for (unsigned I = 0; I != Size; ++I) {
    unsigned Shift = LittleEndian ? I * 8 : (Size - 1 - I) * 8;
    Bytes[Offset + I] = static_cast<uint8_t>(Value >> Shift);
  }
}

static bool verifyGuestRange(ExecutorBase &Exec, const AnyValue &Ptr,
                             uint64_t Size, Align Alignment, bool IsStore) {
  auto Access = Exec.verifyMemAccess(Ptr.asPointer(), Size, Alignment, IsStore);
  return Access.first != nullptr;
}

static bool checkNonNullArray(const AnyValue &Value, StringRef Function,
                              StringRef Description, ExecutorBase &Exec,
                              const Context &Ctx) {
  if (!Value.isPointer()) {
    Exec.reportImmediateUB()
        << Function << ": " << Description << " is not a pointer.";
    return false;
  }
  if (isNullPointer(Value, Ctx)) {
    Exec.reportImmediateUB() << Function << ": null " << Description << ".";
    return false;
  }
  return true;
}

static bool testGuestFdBit(ArrayRef<uint8_t> Bytes, unsigned Fd,
                           unsigned LongSize, bool LittleEndian) {
  unsigned BitsPerWord = LongSize * 8;
  uint64_t WordOffset = static_cast<uint64_t>(Fd / BitsPerWord) * LongSize;
  unsigned Bit = Fd % BitsPerWord;
  return (loadUInt(Bytes, WordOffset, LongSize, LittleEndian) >> Bit) & 1;
}

static void setGuestFdBit(MutableArrayRef<uint8_t> Bytes, unsigned Fd,
                          unsigned LongSize, bool LittleEndian, bool Value) {
  unsigned BitsPerWord = LongSize * 8;
  uint64_t WordOffset = static_cast<uint64_t>(Fd / BitsPerWord) * LongSize;
  unsigned Bit = Fd % BitsPerWord;
  unsigned ByteInWord =
      LittleEndian ? Bit / 8 : LongSize - 1 - static_cast<unsigned>(Bit / 8);
  uint8_t Mask = static_cast<uint8_t>(1u << (Bit % 8));
  if (Value)
    Bytes[WordOffset + ByteInWord] |= Mask;
  else
    Bytes[WordOffset + ByteInWord] &= ~Mask;
}

static AnyValue intResult(int64_t Value, ExecutorBase &Exec) {
  return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(Value), true));
}

std::optional<AnyValue> Libc::callPoll(Function &Callee, CallBase &CB,
                                       ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  enum class Kind { Poll, PPoll, Select, PSelect };
  std::optional<Kind> Func;
  FunctionType *FT = CB.getFunctionType();
  StringRef Name = Callee.getName();

  if (Name == "poll") {
    if (matchesSignature(*ABI, FT, CType::Int,
                         {CType::Ptr, CType::Long, CType::Int}))
      Func = Kind::Poll;
  } else if (Name == "ppoll") {
    if (matchesSignature(*ABI, FT, CType::Int,
                         {CType::Ptr, CType::Long, CType::Ptr, CType::Ptr}))
      Func = Kind::PPoll;
  } else if (Name == "select") {
    if (matchesSignature(
            *ABI, FT, CType::Int,
            {CType::Int, CType::Ptr, CType::Ptr, CType::Ptr, CType::Ptr}))
      Func = Kind::Select;
  } else if (Name == "pselect") {
    if (matchesSignature(*ABI, FT, CType::Int,
                         {CType::Int, CType::Ptr, CType::Ptr, CType::Ptr,
                          CType::Ptr, CType::Ptr}))
      Func = Kind::PSelect;
  }

  if (!Func)
    return std::nullopt;

  for (unsigned I = 0; I != Args.size(); ++I) {
    if (!Args[I].isPoison())
      continue;
    Exec.reportImmediateUB()
        << "Poison argument passed to a library call at argument index " << I
        << ".";
    return AnyValue::poison();
  }

  // select, pselect, and ppoll interpret their timeout as a timespec or
  // timeval built from the target's time_t.
  if (*Func != Kind::Poll && !ABI->getCType(CType::TimeT))
    return std::nullopt;

  bool IsPPoll = *Func == Kind::PPoll;
  bool IsSelect = *Func == Kind::Select || *Func == Kind::PSelect;

  if (IsPPoll) {
    const auto &Sigmask = Args[3].asPointer();
    if (!Sigmask.isNullPtr(0, Ctx.getDataLayout())) {
      setErrno(ErrnoInvalid);
      return intResult(-1, Exec);
    }
  } else if (*Func == Kind::PSelect) {
    const auto &Sigmask = Args[5].asPointer();
    if (!Sigmask.isNullPtr(0, Ctx.getDataLayout())) {
      setErrno(ErrnoInvalid);
      return intResult(-1, Exec);
    }
  }

  if (!IsSelect) {
    int64_t SignedNFds = Args[1].asInteger().getSExtValue();
    if (SignedNFds < 0) {
      setErrno(ErrnoInvalid);
      return intResult(-1, Exec);
    }
    uint64_t NFds = static_cast<uint64_t>(SignedNFds);
    if (NFds > UINT64_MAX / GuestPollFdSize) {
      Exec.reportImmediateUB() << Name << ": pollfd array size overflow.";
      return AnyValue::poison();
    }
    uint64_t Bytes = NFds * GuestPollFdSize;
    if (Bytes != 0 &&
        !checkNonNullArray(Args[0], Name, "file descriptor array", Exec, Ctx))
      return AnyValue::poison();
    if (Bytes != 0 && !verifyGuestRange(Exec, Args[0], Bytes, Align(4), true))
      return AnyValue::poison();

    std::vector<uint8_t> GuestFds(Bytes, 0);
    if (Bytes != 0) {
      for (uint64_t I = 0; I != NFds; ++I) {
        uint64_t Offset = I * GuestPollFdSize;
        // poll() only consumes fd and events. revents is output-only and
        // callers are allowed to leave it uninitialized.
        std::optional<std::vector<uint8_t>> FdBuf =
            loadBytes(addToPointer(Args[0].asPointer(), Offset), 4, Exec);
        if (!FdBuf)
          return AnyValue::poison();
        std::optional<std::vector<uint8_t>> EventsBuf =
            loadBytes(addToPointer(Args[0].asPointer(), Offset + 4), 2, Exec);
        if (!EventsBuf)
          return AnyValue::poison();
        std::copy(FdBuf->begin(), FdBuf->end(), GuestFds.begin() + Offset);
        std::copy(EventsBuf->begin(), EventsBuf->end(),
                  GuestFds.begin() + Offset + 4);
      }
    }

    bool LittleEndian = ABI->isLittleEndian();
    std::vector<struct pollfd> HostFds(NFds);
    std::vector<uint8_t> InvalidFds(NFds, 0);
    for (uint64_t I = 0; I != NFds; ++I) {
      uint64_t Offset = I * GuestPollFdSize;
      int32_t GuestFd =
          static_cast<int32_t>(loadUInt(GuestFds, Offset, 4, LittleEndian));
      uint16_t Events = static_cast<uint16_t>(
          loadUInt(GuestFds, Offset + 4, 2, LittleEndian));
      HostFds[I] = {};
      HostFds[I].fd = -1;
      HostFds[I].events = static_cast<short>(Events);
      if (GuestFd < 0)
        continue;
      std::optional<int> HostFd = getHostFd(GuestFd, Exec);
      if (!HostFd) {
        // A nonnegative guest descriptor that is not mapped is not an error
        // for poll; report it through POLLNVAL like an invalid host fd.
        InvalidFds[I] = 1;
        continue;
      }
      HostFds[I].fd = *HostFd;
    }

    struct timespec HostTs = {};
    const struct timespec *HostTsPtr = nullptr;
    if (IsPPoll && !Args[2].asPointer().isNullPtr(0, Ctx.getDataLayout())) {
      std::optional<GuestTimeLayout> Layout = guestTimeSpecLayout(*ABI);
      if (!Layout) {
        Exec.reportError() << "ppoll: unsupported target ABI.";
        return AnyValue::poison();
      }
      if (!verifyGuestRange(Exec, Args[2], Layout->Layout.Size,
                            Align(Layout->Layout.Align), false))
        return AnyValue::poison();
      std::optional<std::vector<uint8_t>> Loaded =
          loadBytes(Args[2], Layout->Layout.Size, Exec);
      if (!Loaded)
        return AnyValue::poison();
      HostTs.tv_sec = static_cast<time_t>(loadSInt(
          *Loaded, Layout->SecOffset, Layout->SecSize, Layout->LittleEndian));
      HostTs.tv_nsec = static_cast<long>(loadSInt(
          *Loaded, Layout->SubOffset, Layout->SubSize, Layout->LittleEndian));
      HostTsPtr = &HostTs;
    }

    errno = 0;
    int Result;
    if (IsPPoll) {
#if defined(__linux__)
      Result = ::ppoll(HostFds.empty() ? nullptr : HostFds.data(),
                       static_cast<nfds_t>(NFds), HostTsPtr, nullptr);
#else
      int Timeout = -1;
      if (HostTsPtr) {
        if (HostTs.tv_sec < 0 || HostTs.tv_nsec < 0 ||
            HostTs.tv_nsec >= 1'000'000'000) {
          setErrno(ErrnoInvalid);
          return intResult(-1, Exec);
        }
        if (HostTs.tv_sec > INT_MAX / 1000) {
          Timeout = INT_MAX;
        } else {
          int64_t Millis = static_cast<int64_t>(HostTs.tv_sec) * 1000 +
                           (HostTs.tv_nsec + 999'999) / 1'000'000;
          Timeout = Millis > INT_MAX ? INT_MAX : static_cast<int>(Millis);
        }
      }
      Result = ::poll(HostFds.empty() ? nullptr : HostFds.data(),
                      static_cast<nfds_t>(NFds), Timeout);
#endif
    } else {
      int Timeout = static_cast<int>(Args[2].asInteger().getSExtValue());
      Result = ::poll(HostFds.empty() ? nullptr : HostFds.data(),
                      static_cast<nfds_t>(NFds), Timeout);
    }
    if (Result < 0) {
      setErrno(errno);
      return intResult(-1, Exec);
    }

    int Ready = 0;
    for (uint64_t I = 0; I != NFds; ++I) {
      uint16_t Revents = InvalidFds[I]
                             ? GuestPollNVal
                             : static_cast<uint16_t>(HostFds[I].revents);
      if (Revents != 0)
        ++Ready;
      storeUInt(GuestFds, I * GuestPollFdSize + GuestPollFdOffsetRevents, 2,
                Revents, LittleEndian);
    }
    if (!GuestFds.empty() && !storeBytes(Args[0], GuestFds, Exec))
      return AnyValue::poison();
    return intResult(Ready, Exec);
  }

  int64_t NFds64 = Args[0].asInteger().getSExtValue();
  if (NFds64 < 0 || NFds64 > GuestFdSetSize) {
    setErrno(ErrnoInvalid);
    return intResult(-1, Exec);
  }
  unsigned NFds = static_cast<unsigned>(NFds64);

  std::optional<CTypeInfo> LongInfo = ABI->getCType(CType::Long);
  if (!LongInfo || (LongInfo->Size != 4 && LongInfo->Size != 8)) {
    Exec.reportError() << "select: unsupported target ABI.";
    return AnyValue::poison();
  }
  unsigned LongSize = static_cast<unsigned>(LongInfo->Size);
  bool LittleEndian = ABI->isLittleEndian();
  bool IsPSelect = *Func == Kind::PSelect;

  struct GuestFdSet {
    bool Present = false;
    std::vector<uint8_t> Bytes;
  };
  GuestFdSet ReadSet;
  GuestFdSet WriteSet;
  GuestFdSet ExceptSet;

  auto LoadFdSet = [&](const AnyValue &Ptr, GuestFdSet &Set) -> bool {
    if (Ptr.asPointer().isNullPtr(0, Ctx.getDataLayout()))
      return true;
    Set.Present = true;
    if (!verifyGuestRange(Exec, Ptr, GuestFdSetBytes, Align(LongInfo->Align),
                          true))
      return false;
    std::optional<std::vector<uint8_t>> Loaded =
        loadBytes(Ptr, GuestFdSetBytes, Exec);
    if (!Loaded)
      return false;
    Set.Bytes = std::move(*Loaded);
    return true;
  };

  if (!LoadFdSet(Args[1], ReadSet) || !LoadFdSet(Args[2], WriteSet) ||
      !LoadFdSet(Args[3], ExceptSet))
    return AnyValue::poison();

  fd_set HostRead;
  fd_set HostWrite;
  fd_set HostExcept;
  FD_ZERO(&HostRead);
  FD_ZERO(&HostWrite);
  FD_ZERO(&HostExcept);

  int MaxHostFd = -1;
  std::vector<int> HostFds(NFds, -1);
  for (unsigned Fd = 0; Fd != NFds; ++Fd) {
    bool Read = ReadSet.Present &&
                testGuestFdBit(ReadSet.Bytes, Fd, LongSize, LittleEndian);
    bool Write = WriteSet.Present &&
                 testGuestFdBit(WriteSet.Bytes, Fd, LongSize, LittleEndian);
    bool Except = ExceptSet.Present &&
                  testGuestFdBit(ExceptSet.Bytes, Fd, LongSize, LittleEndian);
    if (!Read && !Write && !Except)
      continue;

    std::optional<int> HostFd = getHostFd(static_cast<int>(Fd), Exec);
    if (!HostFd) {
      setErrno(ErrnoBadFd);
      return intResult(-1, Exec);
    }
    if (*HostFd < 0 || *HostFd >= FD_SETSIZE) {
      setErrno(ErrnoBadFd);
      return intResult(-1, Exec);
    }
    HostFds[Fd] = *HostFd;
    if (Read)
      FD_SET(*HostFd, &HostRead);
    if (Write)
      FD_SET(*HostFd, &HostWrite);
    if (Except)
      FD_SET(*HostFd, &HostExcept);
    MaxHostFd = std::max(MaxHostFd, *HostFd);
  }

  struct timeval HostTv = {};
  timespec HostTs = {};
  const struct timespec *HostTsPtr = nullptr;
  std::vector<uint8_t> TimeoutBytes;
  std::optional<GuestTimeLayout> TimeoutLayout;
  bool HaveTimeout = !Args[4].asPointer().isNullPtr(0, Ctx.getDataLayout());
  if (HaveTimeout) {
    TimeoutLayout =
        IsPSelect ? guestTimeSpecLayout(*ABI) : guestTimeValLayout(*ABI);
    if (!TimeoutLayout) {
      Exec.reportError() << (IsPSelect ? "pselect" : "select")
                         << ": unsupported target ABI.";
      return AnyValue::poison();
    }
    if (!verifyGuestRange(Exec, Args[4], TimeoutLayout->Layout.Size,
                          Align(TimeoutLayout->Layout.Align), !IsPSelect))
      return AnyValue::poison();
    std::optional<std::vector<uint8_t>> Loaded =
        loadBytes(Args[4], TimeoutLayout->Layout.Size, Exec);
    if (!Loaded)
      return AnyValue::poison();
    int64_t Sec = loadSInt(*Loaded, TimeoutLayout->SecOffset,
                           TimeoutLayout->SecSize, LittleEndian);
    int64_t Sub = loadSInt(*Loaded, TimeoutLayout->SubOffset,
                           TimeoutLayout->SubSize, LittleEndian);
    if (IsPSelect) {
      HostTs.tv_sec = static_cast<time_t>(Sec);
      HostTs.tv_nsec = static_cast<long>(Sub);
      HostTsPtr = &HostTs;
    } else {
      HostTv.tv_sec = static_cast<time_t>(Sec);
      HostTv.tv_usec = static_cast<suseconds_t>(Sub);
      TimeoutBytes = std::move(*Loaded);
    }
  }

  errno = 0;
  int Result;
  if (IsPSelect) {
    Result = ::pselect(MaxHostFd + 1, ReadSet.Present ? &HostRead : nullptr,
                       WriteSet.Present ? &HostWrite : nullptr,
                       ExceptSet.Present ? &HostExcept : nullptr, HostTsPtr,
                       nullptr);
  } else {
    Result = ::select(MaxHostFd + 1, ReadSet.Present ? &HostRead : nullptr,
                      WriteSet.Present ? &HostWrite : nullptr,
                      ExceptSet.Present ? &HostExcept : nullptr,
                      HaveTimeout ? &HostTv : nullptr);
  }
  if (Result < 0) {
    setErrno(errno);
    return intResult(-1, Exec);
  }

  // Bits at or above nfds are not examined by select. Preserve them instead
  // of clearing the whole guest fd_set.
  std::vector<uint8_t> OutRead =
      ReadSet.Present ? ReadSet.Bytes : std::vector<uint8_t>();
  std::vector<uint8_t> OutWrite =
      WriteSet.Present ? WriteSet.Bytes : std::vector<uint8_t>();
  std::vector<uint8_t> OutExcept =
      ExceptSet.Present ? ExceptSet.Bytes : std::vector<uint8_t>();
  int Ready = 0;
  for (unsigned Fd = 0; Fd != NFds; ++Fd) {
    int HostFd = HostFds[Fd];
    bool ReadReady =
        HostFd >= 0 && ReadSet.Present && FD_ISSET(HostFd, &HostRead);
    bool WriteReady =
        HostFd >= 0 && WriteSet.Present && FD_ISSET(HostFd, &HostWrite);
    bool ExceptReady =
        HostFd >= 0 && ExceptSet.Present && FD_ISSET(HostFd, &HostExcept);
    if (ReadSet.Present) {
      setGuestFdBit(OutRead, Fd, LongSize, LittleEndian, ReadReady);
      Ready += ReadReady;
    }
    if (WriteSet.Present) {
      setGuestFdBit(OutWrite, Fd, LongSize, LittleEndian, WriteReady);
      Ready += WriteReady;
    }
    if (ExceptSet.Present) {
      setGuestFdBit(OutExcept, Fd, LongSize, LittleEndian, ExceptReady);
      Ready += ExceptReady;
    }
  }

  if ((ReadSet.Present && !storeBytes(Args[1], OutRead, Exec)) ||
      (WriteSet.Present && !storeBytes(Args[2], OutWrite, Exec)) ||
      (ExceptSet.Present && !storeBytes(Args[3], OutExcept, Exec)))
    return AnyValue::poison();

  if (!IsPSelect && HaveTimeout) {
    storeUInt(TimeoutBytes, TimeoutLayout->SecOffset, TimeoutLayout->SecSize,
              static_cast<uint64_t>(HostTv.tv_sec), LittleEndian);
    storeUInt(TimeoutBytes, TimeoutLayout->SubOffset, TimeoutLayout->SubSize,
              static_cast<uint64_t>(HostTv.tv_usec), LittleEndian);
    if (!storeBytes(Args[4], TimeoutBytes, Exec))
      return AnyValue::poison();
  }

  return intResult(Ready, Exec);
}

} // namespace pllvm::ubi
