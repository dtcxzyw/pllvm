// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/Alignment.h"

#include <cerrno>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#if defined(__linux__)
#include <ctime>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/timerfd.h>
#include <unistd.h>
#endif

namespace pllvm::ubi {

using llvm::APInt;
using llvm::ArrayRef;
using llvm::FunctionType;
using llvm::StringRef;
using llvm::ubi::AnyValue;
using llvm::ubi::ExecutorBase;

#if defined(__linux__)

/// Linux guest ABI flags. The event bits are part of the Linux UAPI, so they
/// are shared between the guest and a Linux host; only the file-status flags
/// need translating to their host <fcntl.h> counterparts.
constexpr uint32_t GuestInNonBlock = 0x00000800;
constexpr uint32_t GuestInCloExec = 0x00080000;
constexpr uint32_t GuestEfdSemaphore = 0x00000001;
constexpr uint32_t GuestEfdNonBlock = 0x00000800;
constexpr uint32_t GuestEfdCloExec = 0x00080000;
constexpr uint32_t GuestTfdNonBlock = 0x00000800;
constexpr uint32_t GuestTfdCloExec = 0x00080000;
constexpr uint32_t GuestTfdTimerAbstime = 0x00000001;
constexpr uint32_t GuestTfdTimerCancelOnSet = 0x00000002;
constexpr uint32_t GuestEpollCloExec = 0x00080000;
constexpr uint32_t GuestInAllEvents = 0x00000fff;
constexpr uint32_t GuestInValidMask = 0xefff | 0xff000000;

constexpr int GuestEpollCtlAdd = 1;
constexpr int GuestEpollCtlDel = 2;
constexpr int GuestEpollCtlMod = 3;

/// The guest layout of struct epoll_event is the packed Linux x86_64 record
/// { u32 events; u64 data; } for every supported target. Linux 32-bit targets
/// use the same packed layout, and pllvm uses it for 64-bit targets too so the
/// layout is target-independent apart from byte order. The host record is read
/// and written field by field, so its size and alignment never leak into the
/// guest ABI.
constexpr uint64_t GuestEpollEventSize = 12;
constexpr uint64_t GuestEpollEventsOffset = 0;
constexpr uint64_t GuestEpollDataOffset = 4;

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

static AnyValue intResult(int64_t Value, ExecutorBase &Exec) {
  return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(Value), true));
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

static void storeUInt(llvm::MutableArrayRef<uint8_t> Bytes, uint64_t Offset,
                      unsigned Size, uint64_t Value, bool LittleEndian) {
  for (unsigned I = 0; I != Size; ++I) {
    unsigned Shift = LittleEndian ? I * 8 : (Size - 1 - I) * 8;
    Bytes[Offset + I] = static_cast<uint8_t>(Value >> Shift);
  }
}

static bool verifyGuestRange(ExecutorBase &Exec, const AnyValue &Ptr,
                             uint64_t Size, llvm::Align Alignment,
                             bool IsStore) {
  auto Access = Exec.verifyMemAccess(Ptr.asPointer(), Size, Alignment, IsStore);
  return Access.first != nullptr;
}

static bool checkNonNullArray(const AnyValue &Value, StringRef Function,
                              StringRef Description, ExecutorBase &Exec,
                              const llvm::ubi::Context &Ctx) {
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

/// Returns the fields of the target's struct timespec, including the explicit
/// padding used when time_t is wider than long. Kept in sync with the layout
/// used by clock_gettime and nanosleep.
static std::optional<llvm::SmallVector<CType, 3>>
timespecFields(const TargetABI &ABI, CType TimeT) {
  std::optional<CTypeInfo> TimeInfo = ABI.getCType(TimeT);
  std::optional<CTypeInfo> LongInfo = ABI.getCType(CType::Long);
  if (!TimeInfo || !LongInfo)
    return std::nullopt;
  if (TimeInfo->Size == LongInfo->Size)
    return llvm::SmallVector<CType, 3>{TimeT, CType::Long};
  if (TimeInfo->Size != 8 || LongInfo->Size != 4)
    return std::nullopt;
  std::optional<CTypeInfo> PadInfo = ABI.getCType(CType::Int);
  if (!PadInfo || PadInfo->Size != 4)
    return std::nullopt;
  if (ABI.isLittleEndian())
    return llvm::SmallVector<CType, 3>{TimeT, CType::Long, CType::Int};
  return llvm::SmallVector<CType, 3>{TimeT, CType::Int, CType::Long};
}

namespace {

struct GuestItimerspecLayout {
  CStructLayout Record;
  uint64_t SecSize = 0;
  uint64_t NsecSize = 0;
  uint64_t IntervalSecOffset = 0;
  uint64_t IntervalNsecOffset = 0;
  uint64_t ValueSecOffset = 0;
  uint64_t ValueNsecOffset = 0;
  bool LittleEndian = true;
};

} // namespace

/// Builds the target layout of struct itimerspec, which is a pair of target
/// struct timespec records, each with its own padding.
static std::optional<GuestItimerspecLayout>
guestItimerspecLayout(const TargetABI &ABI) {
  std::optional<CTypeInfo> TimeInfo = ABI.getCType(CType::TimeT);
  std::optional<CTypeInfo> LongInfo = ABI.getCType(CType::Long);
  std::optional<llvm::SmallVector<CType, 3>> Fields =
      timespecFields(ABI, CType::TimeT);
  if (!TimeInfo || !LongInfo || !Fields)
    return std::nullopt;

  llvm::SmallVector<CType, 6> All(Fields->begin(), Fields->end());
  All.append(Fields->begin(), Fields->end());
  std::optional<CStructLayout> Record = ABI.layout(All);
  if (!Record)
    return std::nullopt;

  unsigned NsecIndex = Fields->size() == 3 && !ABI.isLittleEndian() ? 2 : 1;
  unsigned ValueBase = Fields->size();
  uint64_t IntervalSecOffset = Record->Fields[0].Offset;
  uint64_t IntervalNsecOffset = Record->Fields[NsecIndex].Offset;
  uint64_t ValueSecOffset = Record->Fields[ValueBase].Offset;
  uint64_t ValueNsecOffset = Record->Fields[ValueBase + NsecIndex].Offset;
  return GuestItimerspecLayout{std::move(*Record), TimeInfo->Size,
                               LongInfo->Size,     IntervalSecOffset,
                               IntervalNsecOffset, ValueSecOffset,
                               ValueNsecOffset,    ABI.isLittleEndian()};
}

static struct itimerspec loadGuestItimerspec(ArrayRef<uint8_t> Bytes,
                                             const GuestItimerspecLayout &L) {
  struct itimerspec Host = {};
  Host.it_interval.tv_sec = static_cast<time_t>(
      loadSInt(Bytes, L.IntervalSecOffset, L.SecSize, L.LittleEndian));
  Host.it_interval.tv_nsec = static_cast<long>(
      loadSInt(Bytes, L.IntervalNsecOffset, L.NsecSize, L.LittleEndian));
  Host.it_value.tv_sec = static_cast<time_t>(
      loadSInt(Bytes, L.ValueSecOffset, L.SecSize, L.LittleEndian));
  Host.it_value.tv_nsec = static_cast<long>(
      loadSInt(Bytes, L.ValueNsecOffset, L.NsecSize, L.LittleEndian));
  return Host;
}

static std::vector<uint8_t>
storeGuestItimerspec(const struct itimerspec &Host,
                     const GuestItimerspecLayout &L) {
  std::vector<uint8_t> Bytes(L.Record.Size, 0);
  storeUInt(Bytes, L.IntervalSecOffset, L.SecSize,
            static_cast<uint64_t>(Host.it_interval.tv_sec), L.LittleEndian);
  storeUInt(Bytes, L.IntervalNsecOffset, L.NsecSize,
            static_cast<uint64_t>(Host.it_interval.tv_nsec), L.LittleEndian);
  storeUInt(Bytes, L.ValueSecOffset, L.SecSize,
            static_cast<uint64_t>(Host.it_value.tv_sec), L.LittleEndian);
  storeUInt(Bytes, L.ValueNsecOffset, L.NsecSize,
            static_cast<uint64_t>(Host.it_value.tv_nsec), L.LittleEndian);
  return Bytes;
}

static bool translateInotifyFlags(uint32_t GuestFlags, int &HostFlags) {
  if (GuestFlags & ~(GuestInNonBlock | GuestInCloExec))
    return false;
  HostFlags = 0;
  if (GuestFlags & GuestInNonBlock)
    HostFlags |= IN_NONBLOCK;
  if (GuestFlags & GuestInCloExec)
    HostFlags |= IN_CLOEXEC;
  return true;
}

static bool translateEventFdFlags(uint32_t GuestFlags, int &HostFlags) {
  if (GuestFlags & ~(GuestEfdSemaphore | GuestEfdNonBlock | GuestEfdCloExec))
    return false;
  HostFlags = 0;
  if (GuestFlags & GuestEfdSemaphore)
    HostFlags |= EFD_SEMAPHORE;
  if (GuestFlags & GuestEfdNonBlock)
    HostFlags |= EFD_NONBLOCK;
  if (GuestFlags & GuestEfdCloExec)
    HostFlags |= EFD_CLOEXEC;
  return true;
}

static bool translateTimerFdCreateFlags(uint32_t GuestFlags, int &HostFlags) {
  if (GuestFlags & ~(GuestTfdNonBlock | GuestTfdCloExec))
    return false;
  HostFlags = 0;
  if (GuestFlags & GuestTfdNonBlock)
    HostFlags |= TFD_NONBLOCK;
  if (GuestFlags & GuestTfdCloExec)
    HostFlags |= TFD_CLOEXEC;
  return true;
}

static bool translateTimerFdSetFlags(uint32_t GuestFlags, int &HostFlags) {
  if (GuestFlags & ~(GuestTfdTimerAbstime | GuestTfdTimerCancelOnSet))
    return false;
  HostFlags = 0;
  if (GuestFlags & GuestTfdTimerAbstime)
    HostFlags |= TFD_TIMER_ABSTIME;
  if (GuestFlags & GuestTfdTimerCancelOnSet)
    HostFlags |= TFD_TIMER_CANCEL_ON_SET;
  return true;
}

static bool translateEpollCtlOp(int GuestOp, int &HostOp) {
  switch (GuestOp) {
  case GuestEpollCtlAdd:
    HostOp = EPOLL_CTL_ADD;
    return true;
  case GuestEpollCtlDel:
    HostOp = EPOLL_CTL_DEL;
    return true;
  case GuestEpollCtlMod:
    HostOp = EPOLL_CTL_MOD;
    return true;
  default:
    return false;
  }
}

#endif // defined(__linux__)

std::optional<llvm::ubi::AnyValue>
Libc::callEvent(llvm::Function &Callee, llvm::CallBase &CB,
                llvm::ArrayRef<llvm::ubi::AnyValue> Args,
                llvm::ubi::ExecutorBase &Exec) {
#if !defined(__linux__)
  (void)Callee;
  (void)CB;
  (void)Args;
  (void)Exec;
  // Inotify, eventfd, timerfd, and epoll are Linux interfaces. Other hosts
  // leave the calls to the interpreter's unsupported-call path.
  return std::nullopt;
#else
  if (!ABI)
    return std::nullopt;

  enum class Kind {
    InotifyInit,
    InotifyInit1,
    InotifyAddWatch,
    InotifyRmWatch,
    EventFd,
    EventFdRead,
    EventFdWrite,
    TimerFdCreate,
    TimerFdSetTime,
    TimerFdGetTime,
    EpollCreate,
    EpollCreate1,
    EpollCtl,
    EpollWait,
    EpollPWait,
  };

  std::optional<Kind> Func;
  FunctionType *FT = CB.getFunctionType();
  StringRef Name = Callee.getName();

  if (Name == "inotify_init") {
    if (matchesSignature(*ABI, FT, CType::Int, {}))
      Func = Kind::InotifyInit;
  } else if (Name == "inotify_init1") {
    if (matchesSignature(*ABI, FT, CType::Int, {CType::Int}))
      Func = Kind::InotifyInit1;
  } else if (Name == "inotify_add_watch") {
    if (matchesSignature(*ABI, FT, CType::Int,
                         {CType::Int, CType::Ptr, CType::Int}))
      Func = Kind::InotifyAddWatch;
  } else if (Name == "inotify_rm_watch") {
    if (matchesSignature(*ABI, FT, CType::Int, {CType::Int, CType::Int}))
      Func = Kind::InotifyRmWatch;
  } else if (Name == "eventfd") {
    if (matchesSignature(*ABI, FT, CType::Int, {CType::Int, CType::Int}))
      Func = Kind::EventFd;
  } else if (Name == "eventfd_read") {
    if (matchesSignature(*ABI, FT, CType::Int, {CType::Int, CType::Ptr}))
      Func = Kind::EventFdRead;
  } else if (Name == "eventfd_write") {
    if (matchesSignature(*ABI, FT, CType::Int, {CType::Int, CType::LongLong}))
      Func = Kind::EventFdWrite;
  } else if (Name == "timerfd_create") {
    if (matchesSignature(*ABI, FT, CType::Int, {CType::Int, CType::Int}))
      Func = Kind::TimerFdCreate;
  } else if (Name == "timerfd_settime") {
    if (matchesSignature(*ABI, FT, CType::Int,
                         {CType::Int, CType::Int, CType::Ptr, CType::Ptr}))
      Func = Kind::TimerFdSetTime;
  } else if (Name == "timerfd_gettime") {
    if (matchesSignature(*ABI, FT, CType::Int, {CType::Int, CType::Ptr}))
      Func = Kind::TimerFdGetTime;
  } else if (Name == "epoll_create") {
    if (matchesSignature(*ABI, FT, CType::Int, {CType::Int}))
      Func = Kind::EpollCreate;
  } else if (Name == "epoll_create1") {
    if (matchesSignature(*ABI, FT, CType::Int, {CType::Int}))
      Func = Kind::EpollCreate1;
  } else if (Name == "epoll_ctl") {
    if (matchesSignature(*ABI, FT, CType::Int,
                         {CType::Int, CType::Int, CType::Int, CType::Ptr}))
      Func = Kind::EpollCtl;
  } else if (Name == "epoll_wait") {
    if (matchesSignature(*ABI, FT, CType::Int,
                         {CType::Int, CType::Ptr, CType::Int, CType::Int}))
      Func = Kind::EpollWait;
  } else if (Name == "epoll_pwait") {
    if (matchesSignature(
            *ABI, FT, CType::Int,
            {CType::Int, CType::Ptr, CType::Int, CType::Int, CType::Ptr}))
      Func = Kind::EpollPWait;
  }

  if (!Func)
    return std::nullopt;

  if ((*Func == Kind::TimerFdSetTime || *Func == Kind::TimerFdGetTime) &&
      !ABI->getCType(CType::TimeT))
    return std::nullopt;

  for (unsigned I = 0; I != Args.size(); ++I) {
    if (!Args[I].isPoison())
      continue;
    Exec.reportImmediateUB()
        << "Poison argument passed to a library call at argument index " << I
        << ".";
    return AnyValue::poison();
  }

  switch (*Func) {
  case Kind::InotifyInit: {
    errno = 0;
    int HostFd = ::inotify_init();
    if (HostFd < 0) {
      setErrno(errno);
      return intResult(-1, Exec);
    }
    return intResult(registerFd(HostFd), Exec);
  }
  case Kind::InotifyInit1: {
    uint32_t Flags = static_cast<uint32_t>(Args[0].asInteger().getZExtValue());
    int HostFlags;
    if (!translateInotifyFlags(Flags, HostFlags)) {
      setErrno(ErrnoInvalid);
      return intResult(-1, Exec);
    }
    errno = 0;
    int HostFd = ::inotify_init1(HostFlags);
    if (HostFd < 0) {
      setErrno(errno);
      return intResult(-1, Exec);
    }
    return intResult(registerFd(HostFd), Exec);
  }
  case Kind::InotifyAddWatch: {
    if (!checkNonNullPointer(Args[1], "inotify_add_watch", "path", Exec, Ctx))
      return AnyValue::poison();
    std::optional<std::string> Path = Exec.readCString(Args[1].asPointer());
    if (!Path)
      return AnyValue::poison();

    std::optional<int> HostFd =
        getHostFd(static_cast<int>(Args[0].asInteger().getSExtValue()), Exec);
    if (!HostFd)
      return intResult(-1, Exec);

    uint32_t Mask = static_cast<uint32_t>(Args[2].asInteger().getZExtValue());
    if ((Mask & ~GuestInValidMask) != 0 || (Mask & GuestInAllEvents) == 0) {
      setErrno(ErrnoInvalid);
      return intResult(-1, Exec);
    }
    errno = 0;
    int Result = ::inotify_add_watch(*HostFd, Path->c_str(), Mask);
    if (Result < 0) {
      setErrno(errno);
      return intResult(-1, Exec);
    }
    return intResult(Result, Exec);
  }
  case Kind::InotifyRmWatch: {
    std::optional<int> HostFd =
        getHostFd(static_cast<int>(Args[0].asInteger().getSExtValue()), Exec);
    if (!HostFd)
      return intResult(-1, Exec);

    int Watch = static_cast<int>(Args[1].asInteger().getSExtValue());
    errno = 0;
    int Result = ::inotify_rm_watch(*HostFd, Watch);
    if (Result < 0) {
      setErrno(errno);
      return intResult(-1, Exec);
    }
    return intResult(Result, Exec);
  }
  case Kind::EventFd: {
    unsigned InitVal =
        static_cast<unsigned>(Args[0].asInteger().getZExtValue());
    uint32_t Flags = static_cast<uint32_t>(Args[1].asInteger().getZExtValue());
    int HostFlags;
    if (!translateEventFdFlags(Flags, HostFlags)) {
      setErrno(ErrnoInvalid);
      return intResult(-1, Exec);
    }
    errno = 0;
    int HostFd = ::eventfd(InitVal, HostFlags);
    if (HostFd < 0) {
      setErrno(errno);
      return intResult(-1, Exec);
    }
    return intResult(registerFd(HostFd), Exec);
  }
  case Kind::EventFdRead: {
    std::optional<int> HostFd =
        getHostFd(static_cast<int>(Args[0].asInteger().getSExtValue()), Exec);
    if (!HostFd)
      return intResult(-1, Exec);

    if (!checkNonNullPointer(Args[1], "eventfd_read", "value", Exec, Ctx))
      return AnyValue::poison();
    std::optional<CTypeInfo> ValueInfo = ABI->getCType(CType::LongLong);
    if (!ValueInfo || ValueInfo->Size != sizeof(uint64_t)) {
      Exec.reportError() << "eventfd_read: unsupported target ABI.";
      return AnyValue::poison();
    }
    if (!verifyGuestRange(Exec, Args[1], sizeof(uint64_t),
                          llvm::Align(ValueInfo->Align), true))
      return AnyValue::poison();

    uint64_t Value = 0;
    errno = 0;
    ssize_t Result = ::read(*HostFd, &Value, sizeof(Value));
    if (Result < 0) {
      setErrno(errno);
      return intResult(-1, Exec);
    }
    if (static_cast<size_t>(Result) != sizeof(Value)) {
      setErrno(ErrnoInvalid);
      return intResult(-1, Exec);
    }

    std::vector<uint8_t> Bytes(sizeof(Value), 0);
    storeUInt(Bytes, 0, sizeof(Value), Value, ABI->isLittleEndian());
    if (!storeBytes(Args[1], Bytes, Exec))
      return AnyValue::poison();
    return intResult(0, Exec);
  }
  case Kind::EventFdWrite: {
    std::optional<int> HostFd =
        getHostFd(static_cast<int>(Args[0].asInteger().getSExtValue()), Exec);
    if (!HostFd)
      return intResult(-1, Exec);

    uint64_t Value = Args[1].asInteger().getZExtValue();
    errno = 0;
    ssize_t Result = ::write(*HostFd, &Value, sizeof(Value));
    if (Result < 0) {
      setErrno(errno);
      return intResult(-1, Exec);
    }
    if (static_cast<size_t>(Result) != sizeof(Value)) {
      setErrno(ErrnoInvalid);
      return intResult(-1, Exec);
    }
    return intResult(0, Exec);
  }
  case Kind::TimerFdCreate: {
    int ClockId = static_cast<int>(Args[0].asInteger().getSExtValue());
    uint32_t Flags = static_cast<uint32_t>(Args[1].asInteger().getZExtValue());
    int HostFlags;
    if (!translateTimerFdCreateFlags(Flags, HostFlags)) {
      setErrno(ErrnoInvalid);
      return intResult(-1, Exec);
    }
    errno = 0;
    int HostFd = ::timerfd_create(ClockId, HostFlags);
    if (HostFd < 0) {
      setErrno(errno);
      return intResult(-1, Exec);
    }
    return intResult(registerFd(HostFd), Exec);
  }
  case Kind::TimerFdSetTime: {
    std::optional<int> HostFd =
        getHostFd(static_cast<int>(Args[0].asInteger().getSExtValue()), Exec);
    if (!HostFd)
      return intResult(-1, Exec);

    uint32_t Flags = static_cast<uint32_t>(Args[1].asInteger().getZExtValue());
    int HostFlags;
    if (!translateTimerFdSetFlags(Flags, HostFlags)) {
      setErrno(ErrnoInvalid);
      return intResult(-1, Exec);
    }

    std::optional<GuestItimerspecLayout> Layout = guestItimerspecLayout(*ABI);
    if (!Layout) {
      Exec.reportError() << "timerfd_settime: unsupported target ABI.";
      return AnyValue::poison();
    }

    if (!checkNonNullPointer(Args[2], "timerfd_settime", "new value", Exec,
                             Ctx))
      return AnyValue::poison();
    if (!verifyGuestRange(Exec, Args[2], Layout->Record.Size,
                          llvm::Align(Layout->Record.Align), false))
      return AnyValue::poison();
    std::optional<std::vector<uint8_t>> NewBytes =
        loadBytes(Args[2], Layout->Record.Size, Exec);
    if (!NewBytes)
      return AnyValue::poison();
    struct itimerspec NewValue = loadGuestItimerspec(*NewBytes, *Layout);

    bool HaveOld = !isNullPointer(Args[3], Ctx);
    if (HaveOld && !verifyGuestRange(Exec, Args[3], Layout->Record.Size,
                                     llvm::Align(Layout->Record.Align), true))
      return AnyValue::poison();

    struct itimerspec OldValue = {};
    errno = 0;
    int Result = ::timerfd_settime(*HostFd, HostFlags, &NewValue,
                                   HaveOld ? &OldValue : nullptr);
    if (Result < 0) {
      setErrno(errno);
      return intResult(-1, Exec);
    }
    if (HaveOld) {
      std::vector<uint8_t> OldBytes = storeGuestItimerspec(OldValue, *Layout);
      if (!storeBytes(Args[3], OldBytes, Exec))
        return AnyValue::poison();
    }
    return intResult(0, Exec);
  }
  case Kind::TimerFdGetTime: {
    std::optional<int> HostFd =
        getHostFd(static_cast<int>(Args[0].asInteger().getSExtValue()), Exec);
    if (!HostFd)
      return intResult(-1, Exec);

    std::optional<GuestItimerspecLayout> Layout = guestItimerspecLayout(*ABI);
    if (!Layout) {
      Exec.reportError() << "timerfd_gettime: unsupported target ABI.";
      return AnyValue::poison();
    }

    if (!checkNonNullPointer(Args[1], "timerfd_gettime", "current value", Exec,
                             Ctx))
      return AnyValue::poison();
    if (!verifyGuestRange(Exec, Args[1], Layout->Record.Size,
                          llvm::Align(Layout->Record.Align), true))
      return AnyValue::poison();

    struct itimerspec Current = {};
    errno = 0;
    int Result = ::timerfd_gettime(*HostFd, &Current);
    if (Result < 0) {
      setErrno(errno);
      return intResult(-1, Exec);
    }
    std::vector<uint8_t> Bytes = storeGuestItimerspec(Current, *Layout);
    if (!storeBytes(Args[1], Bytes, Exec))
      return AnyValue::poison();
    return intResult(0, Exec);
  }
  case Kind::EpollCreate: {
    int Size = static_cast<int>(Args[0].asInteger().getSExtValue());
    if (Size <= 0) {
      setErrno(ErrnoInvalid);
      return intResult(-1, Exec);
    }
    errno = 0;
    int HostFd = ::epoll_create(Size);
    if (HostFd < 0) {
      setErrno(errno);
      return intResult(-1, Exec);
    }
    return intResult(registerFd(HostFd), Exec);
  }
  case Kind::EpollCreate1: {
    uint32_t Flags = static_cast<uint32_t>(Args[0].asInteger().getZExtValue());
    if (Flags & ~GuestEpollCloExec) {
      setErrno(ErrnoInvalid);
      return intResult(-1, Exec);
    }
    errno = 0;
    int HostFd =
        ::epoll_create1((Flags & GuestEpollCloExec) ? EPOLL_CLOEXEC : 0);
    if (HostFd < 0) {
      setErrno(errno);
      return intResult(-1, Exec);
    }
    return intResult(registerFd(HostFd), Exec);
  }
  case Kind::EpollCtl: {
    std::optional<int> HostEpfd =
        getHostFd(static_cast<int>(Args[0].asInteger().getSExtValue()), Exec);
    if (!HostEpfd)
      return intResult(-1, Exec);

    int HostOp;
    if (!translateEpollCtlOp(
            static_cast<int>(Args[1].asInteger().getSExtValue()), HostOp)) {
      setErrno(ErrnoInvalid);
      return intResult(-1, Exec);
    }

    std::optional<int> HostFd =
        getHostFd(static_cast<int>(Args[2].asInteger().getSExtValue()), Exec);
    if (!HostFd)
      return intResult(-1, Exec);

    struct epoll_event HostEvent = {};
    struct epoll_event *HostEventPtr = nullptr;
    bool NullEvent = isNullPointer(Args[3], Ctx);
    if (!NullEvent) {
      if (!verifyGuestRange(Exec, Args[3], GuestEpollEventSize, llvm::Align(1),
                            false))
        return AnyValue::poison();
      std::optional<std::vector<uint8_t>> EventBytes =
          loadBytes(Args[3], GuestEpollEventSize, Exec);
      if (!EventBytes)
        return AnyValue::poison();
      HostEvent.events = static_cast<uint32_t>(loadUInt(
          *EventBytes, GuestEpollEventsOffset, 4, ABI->isLittleEndian()));
      HostEvent.data.u64 =
          loadUInt(*EventBytes, GuestEpollDataOffset, 8, ABI->isLittleEndian());
      HostEventPtr = &HostEvent;
    } else if (HostOp != EPOLL_CTL_DEL) {
      // Linux requires an event for ADD and MOD.
      Exec.reportImmediateUB() << "epoll_ctl: null event pointer.";
      return AnyValue::poison();
    }

    errno = 0;
    int Result = ::epoll_ctl(*HostEpfd, HostOp, *HostFd, HostEventPtr);
    if (Result < 0) {
      setErrno(errno);
      return intResult(-1, Exec);
    }
    return intResult(0, Exec);
  }
  case Kind::EpollWait:
  case Kind::EpollPWait: {
    bool IsPWait = *Func == Kind::EpollPWait;
    if (IsPWait && !Args[4].asPointer().isNullPtr(0, Ctx.getDataLayout())) {
      setErrno(ErrnoInvalid);
      return intResult(-1, Exec);
    }

    std::optional<int> HostEpfd =
        getHostFd(static_cast<int>(Args[0].asInteger().getSExtValue()), Exec);
    if (!HostEpfd)
      return intResult(-1, Exec);

    int MaxEvents = static_cast<int>(Args[2].asInteger().getSExtValue());
    if (MaxEvents <= 0) {
      setErrno(ErrnoInvalid);
      return intResult(-1, Exec);
    }

    uint64_t EventBytes =
        static_cast<uint64_t>(MaxEvents) * GuestEpollEventSize;
    if (!checkNonNullArray(Args[1], Name, "event array", Exec, Ctx))
      return AnyValue::poison();
    if (!verifyGuestRange(Exec, Args[1], EventBytes, llvm::Align(1), true))
      return AnyValue::poison();

    int Timeout = static_cast<int>(Args[3].asInteger().getSExtValue());
    std::vector<struct epoll_event> HostEvents(static_cast<size_t>(MaxEvents));
    errno = 0;
    int Result;
    if (IsPWait)
      Result = ::epoll_pwait(*HostEpfd, HostEvents.data(), MaxEvents, Timeout,
                             nullptr);
    else
      Result = ::epoll_wait(*HostEpfd, HostEvents.data(), MaxEvents, Timeout);
    if (Result < 0) {
      setErrno(errno);
      return intResult(-1, Exec);
    }
    if (Result == 0)
      return intResult(0, Exec);

    bool LittleEndian = ABI->isLittleEndian();
    std::vector<uint8_t> GuestEvents(static_cast<size_t>(Result) *
                                     GuestEpollEventSize);
    for (int I = 0; I != Result; ++I) {
      uint64_t Offset = static_cast<uint64_t>(I) * GuestEpollEventSize;
      storeUInt(GuestEvents, Offset + GuestEpollEventsOffset, 4,
                HostEvents[I].events, LittleEndian);
      storeUInt(GuestEvents, Offset + GuestEpollDataOffset, 8,
                HostEvents[I].data.u64, LittleEndian);
    }
    if (!storeBytes(Args[1], GuestEvents, Exec))
      return AnyValue::poison();
    return intResult(Result, Exec);
  }
  }

  llvm_unreachable("unhandled event function kind");
#endif
}

} // namespace pllvm::ubi
