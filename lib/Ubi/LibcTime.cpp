// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/MathExtras.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/times.h>
#include <utime.h>
#include <vector>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

/// Returns the fields of the target's struct timespec, including the explicit
/// padding used when time_t is wider than long. Kept in sync with the layout
/// used by clock_gettime.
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

/// Returns the index of tv_nsec in the field list returned by timespecFields.
static unsigned timespecNsecIndex(ArrayRef<CType> Fields,
                                  const TargetABI &ABI) {
  return Fields.size() == 3 && !ABI.isLittleEndian() ? 2 : 1;
}

namespace {

/// Number of int fields at the start of the target struct tm.
constexpr unsigned TmIntFieldCount = 9;

/// Target layout information shared by the struct tm accessors.
struct TmLayout {
  CStructLayout Record;
  unsigned IntBits = 0;
  unsigned LongBits = 0;
};

/// A host struct tm plus the guest tm_zone string it points at.
struct GuestTm {
  std::tm Host{};
  std::string Zone;
  bool HasZone = false;
};

} // namespace

/// Returns the target struct tm field types: nine ints, tm_gmtoff, tm_zone.
static ArrayRef<CType> tmFieldTypes() {
  static constexpr CType Fields[] = {
      CType::Int, CType::Int, CType::Int, CType::Int,  CType::Int, CType::Int,
      CType::Int, CType::Int, CType::Int, CType::Long, CType::Ptr};
  return Fields;
}

static std::optional<TmLayout> getTmLayout(const TargetABI &ABI) {
  std::optional<CStructLayout> Record = ABI.layout(tmFieldTypes());
  std::optional<CTypeInfo> IntInfo = ABI.getCType(CType::Int);
  std::optional<CTypeInfo> LongInfo = ABI.getCType(CType::Long);
  if (!Record || !IntInfo || !LongInfo)
    return std::nullopt;
  return TmLayout{std::move(*Record), static_cast<unsigned>(IntInfo->Size * 8),
                  static_cast<unsigned>(LongInfo->Size * 8)};
}

static AnyValue getNullPointer(Context &Ctx) {
  return AnyValue::getNullValue(Ctx, PointerType::get(Ctx.getContext(), 0));
}

/// Point the host tm_zone at the owned zone string after the GuestTm moved.
static void bindHostZone(GuestTm &Tm) {
#if defined(_WIN32)
  (void)Tm;
#else
  Tm.Host.tm_zone = Tm.HasZone ? Tm.Zone.c_str() : nullptr;
#endif
}

static std::optional<GuestTm> loadGuestTm(Context &Ctx, ExecutorBase &Exec,
                                          MemoryObject &Obj, uint64_t Offset,
                                          const TmLayout &Layout,
                                          StringRef Caller) {
  Type *IntTy = Type::getIntNTy(Ctx.getContext(), Layout.IntBits);
  int Fields[TmIntFieldCount];
  for (unsigned I = 0; I != TmIntFieldCount; ++I) {
    bool Undef = false;
    AnyValue Value =
        Ctx.load(Obj, Offset + Layout.Record.Fields[I].Offset, IntTy, &Undef);
    if (Undef) {
      Exec.reportImmediateUB() << Caller << ": uninitialized struct tm field.";
      return std::nullopt;
    }
    if (!Value.isInteger())
      return std::nullopt;
    Fields[I] = static_cast<int>(Value.asInteger().getSExtValue());
  }

  GuestTm Result;
  Result.Host.tm_sec = Fields[0];
  Result.Host.tm_min = Fields[1];
  Result.Host.tm_hour = Fields[2];
  Result.Host.tm_mday = Fields[3];
  Result.Host.tm_mon = Fields[4];
  Result.Host.tm_year = Fields[5];
  Result.Host.tm_wday = Fields[6];
  Result.Host.tm_yday = Fields[7];
  Result.Host.tm_isdst = Fields[8];

#if !defined(_WIN32)
  Type *LongTy = Type::getIntNTy(Ctx.getContext(), Layout.LongBits);
  bool GmtoffUndef = false;
  AnyValue Gmtoff =
      Ctx.load(Obj, Offset + Layout.Record.Fields[TmIntFieldCount].Offset,
               LongTy, &GmtoffUndef);
  if (GmtoffUndef) {
    Exec.reportImmediateUB() << Caller << ": uninitialized tm_gmtoff.";
    return std::nullopt;
  }
  if (!Gmtoff.isInteger())
    return std::nullopt;
  Result.Host.tm_gmtoff = static_cast<long>(Gmtoff.asInteger().getSExtValue());
#endif

  Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
  bool ZoneUndef = false;
  AnyValue Zone =
      Ctx.load(Obj, Offset + Layout.Record.Fields[TmIntFieldCount + 1].Offset,
               PtrTy, &ZoneUndef);
  if (ZoneUndef) {
    Exec.reportImmediateUB() << Caller << ": uninitialized tm_zone.";
    return std::nullopt;
  }
  if (!Zone.isPointer())
    return std::nullopt;
  if (!Zone.asPointer().isNullPtr(0, Ctx.getDataLayout())) {
    auto ZoneString = Exec.readCString(Zone.asPointer());
    if (!ZoneString)
      return std::nullopt;
    Result.Zone = std::move(*ZoneString);
    Result.HasZone = true;
  }
  return Result;
}

static bool fillGuestTm(Context &Ctx, MemoryObject &Obj, uint64_t Offset,
                        const std::tm &Tm, const TmLayout &Layout) {
  Type *IntTy = Type::getIntNTy(Ctx.getContext(), Layout.IntBits);
  const int Fields[TmIntFieldCount] = {Tm.tm_sec,  Tm.tm_min,  Tm.tm_hour,
                                       Tm.tm_mday, Tm.tm_mon,  Tm.tm_year,
                                       Tm.tm_wday, Tm.tm_yday, Tm.tm_isdst};
  for (unsigned I = 0; I != TmIntFieldCount; ++I)
    Ctx.store(Obj, Offset + Layout.Record.Fields[I].Offset,
              AnyValue(APInt(Layout.IntBits, static_cast<uint64_t>(Fields[I]),
                             /*isSigned=*/true)),
              IntTy);

  long Gmtoff = 0;
  const char *Zone = nullptr;
#if !defined(_WIN32)
  Gmtoff = Tm.tm_gmtoff;
  Zone = Tm.tm_zone;
#endif
  Type *LongTy = Type::getIntNTy(Ctx.getContext(), Layout.LongBits);
  Ctx.store(Obj, Offset + Layout.Record.Fields[TmIntFieldCount].Offset,
            AnyValue(APInt(Layout.LongBits, static_cast<uint64_t>(Gmtoff),
                           /*isSigned=*/true)),
            LongTy);

  AnyValue ZonePtr = getNullPointer(Ctx);
  if (Zone) {
    uint64_t Size = std::strlen(Zone) + 1;
    uint64_t Align = Ctx.getDataLayout().getPointerABIAlignment(0).value();
    auto ZoneObj =
        Ctx.allocate(Size, Align, "tm_zone", 0, MemInitKind::Uninitialized,
                     MemAllocKind::Global);
    if (!ZoneObj)
      return false;
    Ctx.storeRawBytes(*ZoneObj, 0, Zone, Size);
    ZonePtr = AnyValue(Ctx.deriveFromMemoryObject(ZoneObj));
  }
  Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
  Ctx.store(Obj, Offset + Layout.Record.Fields[TmIntFieldCount + 1].Offset,
            ZonePtr, PtrTy);
  return true;
}

static std::optional<int64_t> loadGuestTimeT(Context &Ctx, ExecutorBase &Exec,
                                             const AnyValue &Ptr,
                                             const CTypeInfo &Info,
                                             StringRef Caller) {
  auto [Obj, Offset] =
      Exec.verifyMemAccess(Ptr.asPointer(), Info.Size, Align(Info.Align),
                           /*IsStore=*/false);
  if (!Obj)
    return std::nullopt;

  unsigned Bits = static_cast<unsigned>(Info.Size * 8);
  bool Undef = false;
  AnyValue Value =
      Ctx.load(*Obj, Offset, Type::getIntNTy(Ctx.getContext(), Bits), &Undef);
  if (Undef) {
    Exec.reportImmediateUB() << Caller << ": uninitialized time_t.";
    return std::nullopt;
  }
  if (!Value.isInteger())
    return std::nullopt;
  return Value.asInteger().getSExtValue();
}

static std::optional<AnyValue> getTimeTValue(const CTypeInfo &Info,
                                             int64_t Value) {
  unsigned Bits = static_cast<unsigned>(Info.Size * 8);
  if (!isIntN(Bits, Value))
    return std::nullopt;
  return AnyValue(APInt(Bits, static_cast<uint64_t>(Value),
                        /*isSigned=*/true));
}

static std::time_t hostTimegm(std::tm *Tm) {
#if defined(_WIN32)
  return _mkgmtime(Tm);
#else
  return ::timegm(Tm);
#endif
}

/// Formats a struct tm in the C locale's asctime_r layout. Returns null when
/// the result would not fit in the standard 26-byte buffer including the
/// terminating null.
static std::optional<std::string> formatAsctime(const std::tm &Tm) {
  static const char *const Weekdays[] = {"Sun", "Mon", "Tue", "Wed",
                                         "Thu", "Fri", "Sat"};
  static const char *const Months[] = {"Jan", "Feb", "Mar", "Apr",
                                       "May", "Jun", "Jul", "Aug",
                                       "Sep", "Oct", "Nov", "Dec"};
  const char *Weekday =
      Tm.tm_wday >= 0 && Tm.tm_wday <= 6 ? Weekdays[Tm.tm_wday] : "???";
  const char *Month =
      Tm.tm_mon >= 0 && Tm.tm_mon <= 11 ? Months[Tm.tm_mon] : "???";
  long long Year = static_cast<long long>(Tm.tm_year) + 1900;
  char Buffer[128];
  int Length = std::snprintf(
      Buffer, sizeof(Buffer), "%.3s %.3s%3d %.2d:%.2d:%.2d %lld\n", Weekday,
      Month, Tm.tm_mday, Tm.tm_hour, Tm.tm_min, Tm.tm_sec, Year);
  if (Length < 0 || Length > 25 ||
      static_cast<size_t>(Length) >= sizeof(Buffer))
    return std::nullopt;
  return std::string(Buffer, static_cast<size_t>(Length));
}

/// Writes a formatted asctime result and its terminating null into the guest
/// buffer, returning the buffer pointer on success.
static std::optional<AnyValue> storeAsctime(Context &Ctx, ExecutorBase &Exec,
                                            const AnyValue &BufferPtr,
                                            StringRef Text) {
  auto [Obj, Offset] = Exec.verifyMemAccess(
      BufferPtr.asPointer(), Text.size() + 1, Align(1), /*IsStore=*/true);
  if (!Obj)
    return AnyValue::poison();
  Ctx.storeRawBytes(*Obj, Offset, Text.data(), Text.size());
  Ctx.storeRawBytes(*Obj, Offset + Text.size(), "", 1);
  return BufferPtr;
}

std::optional<AnyValue> Libc::asctimeR(ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  std::optional<TmLayout> Layout = getTmLayout(*ABI);
  if (!Layout) {
    Exec.reportError() << "asctime_r: unsupported target ABI.";
    return AnyValue::poison();
  }
  if (!checkNonNullPointer(Args[0], "asctime_r", "tm", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "asctime_r", "buffer", Exec, Ctx))
    return AnyValue::poison();

  auto [Obj, Offset] = Exec.verifyMemAccess(
      Args[0].asPointer(), Layout->Record.Size, Align(Layout->Record.Align),
      /*IsStore=*/false);
  if (!Obj)
    return AnyValue::poison();

  Type *IntTy = Type::getIntNTy(Ctx.getContext(), Layout->IntBits);
  int Fields[TmIntFieldCount];
  for (unsigned I = 0; I != TmIntFieldCount; ++I) {
    bool Undef = false;
    AnyValue Value =
        Ctx.load(*Obj, Offset + Layout->Record.Fields[I].Offset, IntTy, &Undef);
    if (Undef) {
      Exec.reportImmediateUB() << "asctime_r: uninitialized struct tm field.";
      return AnyValue::poison();
    }
    if (!Value.isInteger())
      return AnyValue::poison();
    Fields[I] = static_cast<int>(Value.asInteger().getSExtValue());
  }

  std::tm Host{};
  Host.tm_sec = Fields[0];
  Host.tm_min = Fields[1];
  Host.tm_hour = Fields[2];
  Host.tm_mday = Fields[3];
  Host.tm_mon = Fields[4];
  Host.tm_year = Fields[5];
  Host.tm_wday = Fields[6];
  Host.tm_yday = Fields[7];
  Host.tm_isdst = Fields[8];

  std::optional<std::string> Text = formatAsctime(Host);
  if (!Text) {
    setErrno(ErrnoOverflow);
    return nullPointer();
  }
  std::optional<AnyValue> Stored = storeAsctime(Ctx, Exec, Args[1], *Text);
  if (!Stored)
    return AnyValue::poison();
  return *Stored;
}

std::optional<AnyValue> Libc::ctimeR(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  std::optional<CTypeInfo> TimeInfo = ABI->getCType(CType::TimeT);
  if (!TimeInfo) {
    Exec.reportError() << "ctime_r: unsupported target ABI.";
    return AnyValue::poison();
  }
  if (!checkNonNullPointer(Args[0], "ctime_r", "timer", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "ctime_r", "buffer", Exec, Ctx))
    return AnyValue::poison();

  std::optional<int64_t> Seconds =
      loadGuestTimeT(Ctx, Exec, Args[0], *TimeInfo, "ctime_r");
  if (!Seconds)
    return AnyValue::poison();

  std::time_t HostTime = static_cast<std::time_t>(*Seconds);
  std::tm *HostTm = std::localtime(&HostTime);
  if (!HostTm) {
    setErrno(ErrnoOverflow);
    return nullPointer();
  }
  std::optional<std::string> Text = formatAsctime(*HostTm);
  if (!Text) {
    setErrno(ErrnoOverflow);
    return nullPointer();
  }
  std::optional<AnyValue> Stored = storeAsctime(Ctx, Exec, Args[1], *Text);
  if (!Stored)
    return AnyValue::poison();
  return *Stored;
}

std::optional<AnyValue> Libc::clock(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  (void)Args;
  auto Ns = Env.clock();
  int64_t Ticks =
      std::chrono::duration_cast<std::chrono::microseconds>(Ns).count();

  std::optional<CTypeInfo> Info = ABI->getCType(CType::Long);
  if (!Info) {
    Exec.reportError() << "clock: unsupported target ABI.";
    return AnyValue::poison();
  }
  unsigned Bits = static_cast<unsigned>(Info->Size * 8);
  if (!isIntN(Bits, Ticks)) {
    setErrno(ErrnoOverflow);
    return AnyValue(APInt::getAllOnes(Bits));
  }
  return AnyValue(APInt(Bits, static_cast<uint64_t>(Ticks), true));
}

std::optional<AnyValue> Libc::time(ArrayRef<AnyValue> Args,
                                   ExecutorBase &Exec) {
  auto Ns = Env.clockGetTime(0);
  int64_t SecVal = std::chrono::duration_cast<std::chrono::seconds>(Ns).count();

  std::optional<CTypeInfo> Info = ABI->getCType(CType::TimeT);
  if (!Info) {
    Exec.reportError() << "time: unsupported target ABI.";
    return AnyValue::poison();
  }
  unsigned Bits = static_cast<unsigned>(Info->Size * 8);

  const auto &Ptr = Args[0].asPointer();
  if (!Ptr.isNullPtr(0, Ctx.getDataLayout())) {
    if (!isIntN(Bits, SecVal)) {
      setErrno(ErrnoOverflow);
      return AnyValue(APInt::getAllOnes(Bits));
    }
    auto [Obj, Offset] =
        Exec.verifyMemAccess(Ptr, Info->Size, Align(Info->Align), true);
    if (!Obj)
      return AnyValue::poison();
    Ctx.store(*Obj, Offset,
              AnyValue(APInt(Bits, static_cast<uint64_t>(SecVal), true)),
              Type::getIntNTy(Ctx.getContext(), Bits));
  }

  if (!isIntN(Bits, SecVal)) {
    setErrno(ErrnoOverflow);
    return AnyValue(APInt::getAllOnes(Bits));
  }
  return AnyValue(APInt(Bits, static_cast<uint64_t>(SecVal), true));
}

std::optional<AnyValue> Libc::tzset(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
#if defined(_WIN32)
  _tzset();
#else
  ::tzset();
#endif
  return AnyValue();
}

std::optional<AnyValue> Libc::gettimeofday(ArrayRef<AnyValue> Args,
                                           ExecutorBase &Exec) {
  std::optional<CTypeInfo> TimeInfo = ABI->getCType(CType::TimeT);
  std::optional<CTypeInfo> LongInfo = ABI->getCType(CType::Long);
  std::optional<CTypeInfo> IntInfo = ABI->getCType(CType::Int);
  if (!TimeInfo || !LongInfo || !IntInfo) {
    Exec.reportError() << "gettimeofday: unsupported target ABI.";
    return AnyValue::poison();
  }

  std::optional<CStructLayout> Layout =
      ABI->layout({CType::TimeT, CType::Long});
  if (!Layout) {
    Exec.reportError() << "gettimeofday: unsupported target ABI.";
    return AnyValue::poison();
  }

  auto Ns = Env.clockGetTime(0);
  auto Secs = std::chrono::duration_cast<std::chrono::seconds>(Ns);
  auto Nsecs = std::chrono::duration_cast<std::chrono::nanoseconds>(Ns - Secs);
  int64_t SecVal = Secs.count();
  uint64_t UsecVal = static_cast<uint64_t>(Nsecs.count()) / 1000;

  unsigned TimeBits = static_cast<unsigned>(TimeInfo->Size * 8);
  unsigned LongBits = static_cast<unsigned>(LongInfo->Size * 8);
  if (!isIntN(TimeBits, SecVal)) {
    setErrno(ErrnoOverflow);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }

  const auto &TvPtr = Args[0].asPointer();
  if (!TvPtr.isNullPtr(0, Ctx.getDataLayout())) {
    auto [Obj, Offset] =
        Exec.verifyMemAccess(TvPtr, Layout->Size, Align(Layout->Align), true);
    if (!Obj)
      return AnyValue::poison();
    Ctx.store(*Obj, Offset + Layout->Fields[0].Offset,
              AnyValue(APInt(TimeBits, static_cast<uint64_t>(SecVal), true)),
              Type::getIntNTy(Ctx.getContext(), TimeBits));
    Ctx.store(*Obj, Offset + Layout->Fields[1].Offset,
              AnyValue(APInt(LongBits, UsecVal)),
              Type::getIntNTy(Ctx.getContext(), LongBits));
  }

  const auto &TzPtr = Args[1].asPointer();
  if (!TzPtr.isNullPtr(0, Ctx.getDataLayout())) {
    std::vector<uint8_t> Zeros(IntInfo->Size * 2, 0);
    if (!storeBytes(Args[1], Zeros, Exec))
      return AnyValue::poison();
  }

  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::nanosleep(ArrayRef<AnyValue> Args,
                                        ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  std::optional<CTypeInfo> TimeInfo = ABI->getCType(CType::TimeT);
  std::optional<CTypeInfo> LongInfo = ABI->getCType(CType::Long);
  if (!TimeInfo || !LongInfo)
    return std::nullopt;

  std::optional<SmallVector<CType, 3>> Fields =
      timespecFields(*ABI, CType::TimeT);
  if (!Fields) {
    Exec.reportError() << "nanosleep: unsupported target ABI.";
    return AnyValue::poison();
  }

  std::optional<CStructLayout> Layout = ABI->layout(*Fields);
  if (!Layout) {
    Exec.reportError() << "nanosleep: unsupported target ABI.";
    return AnyValue::poison();
  }

  const auto &ReqPtr = Args[0].asPointer();
  auto [Obj, Offset] =
      Exec.verifyMemAccess(ReqPtr, Layout->Size, Align(Layout->Align), false);
  if (!Obj)
    return AnyValue::poison();

  unsigned TimeBits = static_cast<unsigned>(TimeInfo->Size * 8);
  unsigned LongBits = static_cast<unsigned>(LongInfo->Size * 8);
  unsigned NsecIndex = timespecNsecIndex(*Fields, *ABI);

  bool SecUndef = false;
  AnyValue SecValue =
      Ctx.load(*Obj, Offset + Layout->Fields[0].Offset,
               Type::getIntNTy(Ctx.getContext(), TimeBits), &SecUndef);
  bool NsecUndef = false;
  AnyValue NsecValue =
      Ctx.load(*Obj, Offset + Layout->Fields[NsecIndex].Offset,
               Type::getIntNTy(Ctx.getContext(), LongBits), &NsecUndef);
  if (SecUndef || NsecUndef) {
    Exec.reportImmediateUB() << "nanosleep: uninitialized timespec.";
    return AnyValue::poison();
  }
  if (!SecValue.isInteger() || !NsecValue.isInteger())
    return AnyValue::poison();

  int64_t Sec = SecValue.asInteger().getSExtValue();
  int64_t Nsec = NsecValue.asInteger().getSExtValue();
  if (Sec < 0 || Nsec < 0 || Nsec >= 1'000'000'000) {
    setErrno(ErrnoInvalid);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }

  const auto &RemPtr = Args[1].asPointer();
  if (!RemPtr.isNullPtr(0, Ctx.getDataLayout())) {
    auto RemAccess =
        Exec.verifyMemAccess(RemPtr, Layout->Size, Align(Layout->Align), true);
    if (!RemAccess.first)
      return AnyValue::poison();
  }

  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::sleep(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  (void)Args;
  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::usleep(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  (void)Args;
  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::clockGetRes(ArrayRef<AnyValue> Args,
                                          ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  std::optional<CTypeInfo> TimeInfo = ABI->getCType(CType::TimeT);
  std::optional<CTypeInfo> LongInfo = ABI->getCType(CType::Long);
  if (!TimeInfo || !LongInfo)
    return std::nullopt;

  std::optional<SmallVector<CType, 3>> Fields =
      timespecFields(*ABI, CType::TimeT);
  if (!Fields) {
    Exec.reportError() << "clock_getres: unsupported target ABI.";
    return AnyValue::poison();
  }

  std::optional<CStructLayout> Layout = ABI->layout(*Fields);
  if (!Layout) {
    Exec.reportError() << "clock_getres: unsupported target ABI.";
    return AnyValue::poison();
  }

  const auto &ResPtr = Args[1].asPointer();
  if (!ResPtr.isNullPtr(0, Ctx.getDataLayout())) {
    auto [Obj, Offset] =
        Exec.verifyMemAccess(ResPtr, Layout->Size, Align(Layout->Align), true);
    if (!Obj)
      return AnyValue::poison();

    unsigned TimeBits = static_cast<unsigned>(TimeInfo->Size * 8);
    unsigned LongBits = static_cast<unsigned>(LongInfo->Size * 8);
    unsigned NsecIndex = timespecNsecIndex(*Fields, *ABI);

    Ctx.store(*Obj, Offset + Layout->Fields[0].Offset,
              AnyValue(APInt(TimeBits, 0)),
              Type::getIntNTy(Ctx.getContext(), TimeBits));
    Ctx.store(*Obj, Offset + Layout->Fields[NsecIndex].Offset,
              AnyValue(APInt(LongBits, 1)),
              Type::getIntNTy(Ctx.getContext(), LongBits));
  }

  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::localtime(ArrayRef<AnyValue> Args,
                                        ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  std::optional<CTypeInfo> TimeInfo = ABI->getCType(CType::TimeT);
  std::optional<TmLayout> Layout = getTmLayout(*ABI);
  if (!TimeInfo || !Layout) {
    Exec.reportError() << "localtime: unsupported target ABI.";
    return AnyValue::poison();
  }
  if (!checkNonNullPointer(Args[0], "localtime", "timer", Exec, Ctx))
    return AnyValue::poison();

  std::optional<int64_t> Seconds =
      loadGuestTimeT(Ctx, Exec, Args[0], *TimeInfo, "localtime");
  if (!Seconds)
    return AnyValue::poison();

  std::time_t HostTime = static_cast<std::time_t>(*Seconds);
  std::tm *HostTm = std::localtime(&HostTime);
  if (!HostTm) {
    setErrno(ErrnoOverflow);
    return nullPointer();
  }

  if (!TmLocalObj) {
    auto Obj =
        Ctx.allocate(Layout->Record.Size, Layout->Record.Align, "localtime", 0,
                     MemInitKind::Zeroed, MemAllocKind::Global);
    if (!Obj) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    TmLocalObj = std::move(Obj);
  }
  if (!fillGuestTm(Ctx, *TmLocalObj, 0, *HostTm, *Layout)) {
    setErrno(ErrnoNoMem);
    return nullPointer();
  }
  return AnyValue(Ctx.deriveFromMemoryObject(TmLocalObj));
}

std::optional<AnyValue> Libc::gmtime(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  std::optional<CTypeInfo> TimeInfo = ABI->getCType(CType::TimeT);
  std::optional<TmLayout> Layout = getTmLayout(*ABI);
  if (!TimeInfo || !Layout) {
    Exec.reportError() << "gmtime: unsupported target ABI.";
    return AnyValue::poison();
  }
  if (!checkNonNullPointer(Args[0], "gmtime", "timer", Exec, Ctx))
    return AnyValue::poison();

  std::optional<int64_t> Seconds =
      loadGuestTimeT(Ctx, Exec, Args[0], *TimeInfo, "gmtime");
  if (!Seconds)
    return AnyValue::poison();

  std::time_t HostTime = static_cast<std::time_t>(*Seconds);
  std::tm *HostTm = std::gmtime(&HostTime);
  if (!HostTm) {
    setErrno(ErrnoOverflow);
    return nullPointer();
  }

  if (!TmGmObj) {
    auto Obj = Ctx.allocate(Layout->Record.Size, Layout->Record.Align, "gmtime",
                            0, MemInitKind::Zeroed, MemAllocKind::Global);
    if (!Obj) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    TmGmObj = std::move(Obj);
  }
  if (!fillGuestTm(Ctx, *TmGmObj, 0, *HostTm, *Layout)) {
    setErrno(ErrnoNoMem);
    return nullPointer();
  }
  return AnyValue(Ctx.deriveFromMemoryObject(TmGmObj));
}

std::optional<AnyValue> Libc::localtimeR(ArrayRef<AnyValue> Args,
                                         ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  std::optional<CTypeInfo> TimeInfo = ABI->getCType(CType::TimeT);
  std::optional<TmLayout> Layout = getTmLayout(*ABI);
  if (!TimeInfo || !Layout) {
    Exec.reportError() << "localtime_r: unsupported target ABI.";
    return AnyValue::poison();
  }
  if (!checkNonNullPointer(Args[0], "localtime_r", "timer", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "localtime_r", "result", Exec, Ctx))
    return AnyValue::poison();

  std::optional<int64_t> Seconds =
      loadGuestTimeT(Ctx, Exec, Args[0], *TimeInfo, "localtime_r");
  if (!Seconds)
    return AnyValue::poison();

  auto [Obj, Offset] = Exec.verifyMemAccess(
      Args[1].asPointer(), Layout->Record.Size, Align(Layout->Record.Align),
      /*IsStore=*/true);
  if (!Obj)
    return AnyValue::poison();

  std::time_t HostTime = static_cast<std::time_t>(*Seconds);
  std::tm *HostTm = std::localtime(&HostTime);
  if (!HostTm) {
    setErrno(ErrnoOverflow);
    return nullPointer();
  }
  if (!fillGuestTm(Ctx, *Obj, Offset, *HostTm, *Layout)) {
    setErrno(ErrnoNoMem);
    return nullPointer();
  }
  return Args[1];
}

std::optional<AnyValue> Libc::gmtimeR(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  std::optional<CTypeInfo> TimeInfo = ABI->getCType(CType::TimeT);
  std::optional<TmLayout> Layout = getTmLayout(*ABI);
  if (!TimeInfo || !Layout) {
    Exec.reportError() << "gmtime_r: unsupported target ABI.";
    return AnyValue::poison();
  }
  if (!checkNonNullPointer(Args[0], "gmtime_r", "timer", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], "gmtime_r", "result", Exec, Ctx))
    return AnyValue::poison();

  std::optional<int64_t> Seconds =
      loadGuestTimeT(Ctx, Exec, Args[0], *TimeInfo, "gmtime_r");
  if (!Seconds)
    return AnyValue::poison();

  auto [Obj, Offset] = Exec.verifyMemAccess(
      Args[1].asPointer(), Layout->Record.Size, Align(Layout->Record.Align),
      /*IsStore=*/true);
  if (!Obj)
    return AnyValue::poison();

  std::time_t HostTime = static_cast<std::time_t>(*Seconds);
  std::tm *HostTm = std::gmtime(&HostTime);
  if (!HostTm) {
    setErrno(ErrnoOverflow);
    return nullPointer();
  }
  if (!fillGuestTm(Ctx, *Obj, Offset, *HostTm, *Layout)) {
    setErrno(ErrnoNoMem);
    return nullPointer();
  }
  return Args[1];
}

std::optional<AnyValue> Libc::mktime(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  std::optional<CTypeInfo> TimeInfo = ABI->getCType(CType::TimeT);
  std::optional<TmLayout> Layout = getTmLayout(*ABI);
  if (!TimeInfo || !Layout) {
    Exec.reportError() << "mktime: unsupported target ABI.";
    return AnyValue::poison();
  }
  if (!checkNonNullPointer(Args[0], "mktime", "time", Exec, Ctx))
    return AnyValue::poison();

  auto [Obj, Offset] = Exec.verifyMemAccess(
      Args[0].asPointer(), Layout->Record.Size, Align(Layout->Record.Align),
      /*IsStore=*/false);
  if (!Obj)
    return AnyValue::poison();

  std::optional<GuestTm> Guest =
      loadGuestTm(Ctx, Exec, *Obj, Offset, *Layout, "mktime");
  if (!Guest)
    return AnyValue::poison();
  bindHostZone(*Guest);

  std::time_t HostResult = std::mktime(&Guest->Host);
  if (std::optional<AnyValue> Result = getTimeTValue(*TimeInfo, HostResult))
    return Result;

  setErrno(ErrnoOverflow);
  return AnyValue(APInt::getAllOnes(static_cast<unsigned>(TimeInfo->Size * 8)));
}

std::optional<AnyValue> Libc::timegm(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  std::optional<CTypeInfo> TimeInfo = ABI->getCType(CType::TimeT);
  std::optional<TmLayout> Layout = getTmLayout(*ABI);
  if (!TimeInfo || !Layout) {
    Exec.reportError() << "timegm: unsupported target ABI.";
    return AnyValue::poison();
  }
  if (!checkNonNullPointer(Args[0], "timegm", "time", Exec, Ctx))
    return AnyValue::poison();

  auto [Obj, Offset] = Exec.verifyMemAccess(
      Args[0].asPointer(), Layout->Record.Size, Align(Layout->Record.Align),
      /*IsStore=*/false);
  if (!Obj)
    return AnyValue::poison();

  std::optional<GuestTm> Guest =
      loadGuestTm(Ctx, Exec, *Obj, Offset, *Layout, "timegm");
  if (!Guest)
    return AnyValue::poison();
  bindHostZone(*Guest);

  std::time_t HostResult = hostTimegm(&Guest->Host);
  if (std::optional<AnyValue> Result = getTimeTValue(*TimeInfo, HostResult))
    return Result;

  setErrno(ErrnoOverflow);
  return AnyValue(APInt::getAllOnes(static_cast<unsigned>(TimeInfo->Size * 8)));
}

std::optional<AnyValue> Libc::strftime(ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  std::optional<CTypeInfo> SizeInfo = ABI->getCType(CType::SizeT);
  std::optional<TmLayout> Layout = getTmLayout(*ABI);
  if (!SizeInfo || !Layout) {
    Exec.reportError() << "strftime: unsupported target ABI.";
    return AnyValue::poison();
  }

  unsigned SizeTBits = static_cast<unsigned>(SizeInfo->Size * 8);
  uint64_t Max = Args[1].asInteger().getZExtValue();
  if (Max != 0 &&
      !checkNonNullPointer(Args[0], "strftime", "buffer", Exec, Ctx))
    return AnyValue::poison();
  if (!checkNonNullPointer(Args[2], "strftime", "format", Exec, Ctx) ||
      !checkNonNullPointer(Args[3], "strftime", "time", Exec, Ctx))
    return AnyValue::poison();

  auto Format = Exec.readCString(Args[2].asPointer());
  if (!Format)
    return AnyValue::poison();
  if (!checkStrftimeFormat(*Format, "strftime", Exec))
    return AnyValue::poison();

  auto [TmObj, TmOffset] = Exec.verifyMemAccess(
      Args[3].asPointer(), Layout->Record.Size, Align(Layout->Record.Align),
      /*IsStore=*/false);
  if (!TmObj)
    return AnyValue::poison();

  std::optional<GuestTm> Guest =
      loadGuestTm(Ctx, Exec, *TmObj, TmOffset, *Layout, "strftime");
  if (!Guest)
    return AnyValue::poison();

  // A zero-sized buffer cannot hold even the terminating null, so the result
  // is zero without accessing the destination.
  if (Max == 0)
    return AnyValue(APInt(SizeTBits, 0));

  bindHostZone(*Guest);

  constexpr uint64_t InitialBufferSize = 256;
  std::vector<char> Buffer(
      static_cast<size_t>(std::min(Max, InitialBufferSize)));
  size_t Written = 0;
  for (;;) {
    Written = std::strftime(Buffer.data(), Buffer.size(), Format->c_str(),
                            &Guest->Host);
    if (Written != 0)
      break;
    if (Buffer.size() >= Max)
      return AnyValue(APInt(SizeTBits, 0));
    Buffer.resize(static_cast<size_t>(
        std::min<uint64_t>(Max, static_cast<uint64_t>(Buffer.size()) * 2)));
  }

  auto [DestObj, DestOffset] =
      Exec.verifyMemAccess(Args[0].asPointer(), Written + 1, Align(1),
                           /*IsStore=*/true);
  if (!DestObj)
    return AnyValue::poison();
  Ctx.storeRawBytes(*DestObj, DestOffset, Buffer.data(), Written + 1);
  return AnyValue(APInt(SizeTBits, Written));
}

std::optional<AnyValue> Libc::difftime(ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  (void)Exec;
  if (!ABI || !ABI->getCType(CType::TimeT))
    return std::nullopt;

  int64_t Time1 = Args[0].asInteger().getSExtValue();
  int64_t Time0 = Args[1].asInteger().getSExtValue();
  return AnyValue(
      APFloat(static_cast<double>(Time1) - static_cast<double>(Time0)));
}

std::optional<AnyValue> Libc::clockNanosleep(ArrayRef<AnyValue> Args,
                                             ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  std::optional<SmallVector<CType, 3>> Fields =
      timespecFields(*ABI, CType::TimeT);
  if (!Fields) {
    Exec.reportError() << "clock_nanosleep: unsupported target ABI.";
    return AnyValue::poison();
  }

  std::optional<CStructLayout> Layout = ABI->layout(*Fields);
  if (!Layout) {
    Exec.reportError() << "clock_nanosleep: unsupported target ABI.";
    return AnyValue::poison();
  }

  std::optional<CTypeInfo> TimeInfo = ABI->getCType(CType::TimeT);
  std::optional<CTypeInfo> LongInfo = ABI->getCType(CType::Long);
  if (!TimeInfo || !LongInfo) {
    Exec.reportError() << "clock_nanosleep: unsupported target ABI.";
    return AnyValue::poison();
  }

  auto [Obj, Offset] = Exec.verifyMemAccess(Args[2].asPointer(), Layout->Size,
                                            Align(Layout->Align),
                                            /*IsStore=*/false);
  if (!Obj)
    return AnyValue::poison();

  unsigned TimeBits = static_cast<unsigned>(TimeInfo->Size * 8);
  unsigned LongBits = static_cast<unsigned>(LongInfo->Size * 8);
  unsigned NsecIndex = timespecNsecIndex(*Fields, *ABI);

  bool SecUndef = false;
  AnyValue SecValue =
      Ctx.load(*Obj, Offset + Layout->Fields[0].Offset,
               Type::getIntNTy(Ctx.getContext(), TimeBits), &SecUndef);
  bool NsecUndef = false;
  AnyValue NsecValue =
      Ctx.load(*Obj, Offset + Layout->Fields[NsecIndex].Offset,
               Type::getIntNTy(Ctx.getContext(), LongBits), &NsecUndef);
  if (SecUndef || NsecUndef) {
    Exec.reportImmediateUB() << "clock_nanosleep: uninitialized timespec.";
    return AnyValue::poison();
  }
  if (!SecValue.isInteger() || !NsecValue.isInteger())
    return AnyValue::poison();

  int64_t Sec = SecValue.asInteger().getSExtValue();
  int64_t Nsec = NsecValue.asInteger().getSExtValue();
  if (Sec < 0 || Nsec < 0 || Nsec >= 1'000'000'000)
    return AnyValue(APInt(Exec.getIntSize(), ErrnoInvalid));

  const auto &RemPtr = Args[3].asPointer();
  if (!RemPtr.isNullPtr(0, Ctx.getDataLayout())) {
    auto RemAccess =
        Exec.verifyMemAccess(RemPtr, Layout->Size, Align(Layout->Align),
                             /*IsStore=*/true);
    if (!RemAccess.first)
      return AnyValue::poison();
  }

  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::utimensat(ArrayRef<AnyValue> Args,
                                        ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  std::optional<SmallVector<CType, 3>> Fields =
      timespecFields(*ABI, CType::TimeT);
  std::optional<CTypeInfo> TimeInfo = ABI->getCType(CType::TimeT);
  std::optional<CTypeInfo> LongInfo = ABI->getCType(CType::Long);
  if (!Fields || !TimeInfo || !LongInfo) {
    Exec.reportError() << "utimensat: unsupported target ABI.";
    return AnyValue::poison();
  }
  std::optional<CStructLayout> Layout = ABI->layout(*Fields);
  if (!Layout) {
    Exec.reportError() << "utimensat: unsupported target ABI.";
    return AnyValue::poison();
  }

  int GuestDirFd = static_cast<int>(Args[0].asInteger().getSExtValue());
  int HostDirFd = GuestDirFd;
  if (GuestDirFd != AT_FDCWD) {
    std::optional<int> HostFd = getHostFd(GuestDirFd, Exec);
    if (!HostFd)
      return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
    HostDirFd = *HostFd;
  }

  std::optional<std::string> Path;
  const char *PathPtr = nullptr;
  if (!Args[1].asPointer().isNullPtr(0, Ctx.getDataLayout())) {
    Path = Exec.readCString(Args[1].asPointer());
    if (!Path)
      return AnyValue::poison();
    PathPtr = Path->c_str();
  }

  struct timespec Times[2];
  const struct timespec *TimesPtr = nullptr;
  if (!Args[2].asPointer().isNullPtr(0, Ctx.getDataLayout())) {
    auto [Obj, Offset] = Exec.verifyMemAccess(
        Args[2].asPointer(), Layout->Size * 2, Align(Layout->Align), false);
    if (!Obj)
      return AnyValue::poison();

    unsigned TimeBits = static_cast<unsigned>(TimeInfo->Size * 8);
    unsigned LongBits = static_cast<unsigned>(LongInfo->Size * 8);
    unsigned NsecIndex = timespecNsecIndex(*Fields, *ABI);
    for (unsigned I = 0; I != 2; ++I) {
      uint64_t Base = Offset + I * Layout->Size;
      bool SecUndef = false;
      AnyValue SecValue =
          Ctx.load(*Obj, Base + Layout->Fields[0].Offset,
                   Type::getIntNTy(Ctx.getContext(), TimeBits), &SecUndef);
      bool NsecUndef = false;
      AnyValue NsecValue =
          Ctx.load(*Obj, Base + Layout->Fields[NsecIndex].Offset,
                   Type::getIntNTy(Ctx.getContext(), LongBits), &NsecUndef);
      if (SecUndef || NsecUndef) {
        Exec.reportImmediateUB() << "utimensat: uninitialized timespec.";
        return AnyValue::poison();
      }
      if (!SecValue.isInteger() || !NsecValue.isInteger())
        return AnyValue::poison();
      Times[I].tv_sec =
          static_cast<time_t>(SecValue.asInteger().getSExtValue());
      Times[I].tv_nsec =
          static_cast<long>(NsecValue.asInteger().getSExtValue());
    }
    TimesPtr = Times;
  }

  errno = 0;
  int Result =
      ::utimensat(HostDirFd, PathPtr, TimesPtr,
                  static_cast<int>(Args[3].asInteger().getSExtValue()));
  if (Result != 0) {
    setErrno(errno);
    return AnyValue(
        APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
  }
  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::utime(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  std::optional<CTypeInfo> TimeInfo = ABI->getCType(CType::TimeT);
  std::optional<CStructLayout> Layout =
      ABI->layout({CType::TimeT, CType::TimeT});
  if (!TimeInfo || !Layout) {
    Exec.reportError() << "utime: unsupported target ABI.";
    return AnyValue::poison();
  }
  if (!checkNonNullPointer(Args[0], "utime", "filename", Exec, Ctx))
    return AnyValue::poison();
  auto Path = Exec.readCString(Args[0].asPointer());
  if (!Path)
    return AnyValue::poison();

  struct utimbuf Times;
  const struct utimbuf *TimesPtr = nullptr;
  if (!Args[1].asPointer().isNullPtr(0, Ctx.getDataLayout())) {
    auto [Obj, Offset] = Exec.verifyMemAccess(Args[1].asPointer(), Layout->Size,
                                              Align(Layout->Align), false);
    if (!Obj)
      return AnyValue::poison();
    unsigned TimeBits = static_cast<unsigned>(TimeInfo->Size * 8);
    Type *TimeTy = Type::getIntNTy(Ctx.getContext(), TimeBits);
    bool ATimeUndef = false;
    AnyValue ATimeValue =
        Ctx.load(*Obj, Offset + Layout->Fields[0].Offset, TimeTy, &ATimeUndef);
    bool MTimeUndef = false;
    AnyValue MTimeValue =
        Ctx.load(*Obj, Offset + Layout->Fields[1].Offset, TimeTy, &MTimeUndef);
    if (ATimeUndef || MTimeUndef) {
      Exec.reportImmediateUB() << "utime: uninitialized utimbuf.";
      return AnyValue::poison();
    }
    if (!ATimeValue.isInteger() || !MTimeValue.isInteger())
      return AnyValue::poison();
    Times.actime = static_cast<time_t>(ATimeValue.asInteger().getSExtValue());
    Times.modtime = static_cast<time_t>(MTimeValue.asInteger().getSExtValue());
    TimesPtr = &Times;
  }

  errno = 0;
  int Result = ::utime(Path->c_str(), TimesPtr);
  if (Result != 0) {
    setErrno(errno);
    return AnyValue(
        APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
  }
  return AnyValue(APInt(Exec.getIntSize(), 0));
}

static bool loadTimevalPair(const TargetABI &ABI, Context &Ctx,
                            ExecutorBase &Exec, const AnyValue &Ptr,
                            StringRef Name, struct timeval (&Times)[2],
                            const struct timeval *&TimesPtr) {
  std::optional<CTypeInfo> TimeInfo = ABI.getCType(CType::TimeT);
  std::optional<CTypeInfo> LongInfo = ABI.getCType(CType::Long);
  if (!TimeInfo || !LongInfo) {
    Exec.reportError() << Name << ": unsupported target ABI.";
    return false;
  }
  std::optional<CStructLayout> Layout = ABI.layout({CType::TimeT, CType::Long});
  if (!Layout) {
    Exec.reportError() << Name << ": unsupported target ABI.";
    return false;
  }

  TimesPtr = nullptr;
  if (Ptr.asPointer().isNullPtr(0, Ctx.getDataLayout()))
    return true;

  auto [Obj, Offset] = Exec.verifyMemAccess(Ptr.asPointer(), Layout->Size * 2,
                                            Align(Layout->Align), false);
  if (!Obj)
    return false;

  unsigned TimeBits = static_cast<unsigned>(TimeInfo->Size * 8);
  unsigned LongBits = static_cast<unsigned>(LongInfo->Size * 8);
  for (unsigned I = 0; I != 2; ++I) {
    uint64_t Base = Offset + I * Layout->Size;
    bool SecUndef = false;
    AnyValue SecValue =
        Ctx.load(*Obj, Base + Layout->Fields[0].Offset,
                 Type::getIntNTy(Ctx.getContext(), TimeBits), &SecUndef);
    bool UsecUndef = false;
    AnyValue UsecValue =
        Ctx.load(*Obj, Base + Layout->Fields[1].Offset,
                 Type::getIntNTy(Ctx.getContext(), LongBits), &UsecUndef);
    if (SecUndef || UsecUndef) {
      Exec.reportImmediateUB() << Name << ": uninitialized timeval.";
      return false;
    }
    if (!SecValue.isInteger() || !UsecValue.isInteger())
      return false;
    Times[I].tv_sec = static_cast<time_t>(SecValue.asInteger().getSExtValue());
    Times[I].tv_usec =
        static_cast<suseconds_t>(UsecValue.asInteger().getSExtValue());
  }
  TimesPtr = Times;
  return true;
}

std::optional<AnyValue> Libc::utimes(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;
  if (!checkNonNullPointer(Args[0], "utimes", "filename", Exec, Ctx))
    return AnyValue::poison();
  auto Path = Exec.readCString(Args[0].asPointer());
  if (!Path)
    return AnyValue::poison();

  struct timeval Times[2];
  const struct timeval *TimesPtr = nullptr;
  if (!loadTimevalPair(*ABI, Ctx, Exec, Args[1], "utimes", Times, TimesPtr))
    return AnyValue::poison();

  errno = 0;
  int Result = ::utimes(Path->c_str(), TimesPtr);
  if (Result != 0) {
    setErrno(errno);
    return AnyValue(
        APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
  }
  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::lutimes(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;
  if (!checkNonNullPointer(Args[0], "lutimes", "filename", Exec, Ctx))
    return AnyValue::poison();
  auto Path = Exec.readCString(Args[0].asPointer());
  if (!Path)
    return AnyValue::poison();

  struct timeval Times[2];
  const struct timeval *TimesPtr = nullptr;
  if (!loadTimevalPair(*ABI, Ctx, Exec, Args[1], "lutimes", Times, TimesPtr))
    return AnyValue::poison();

  errno = 0;
  int Result = ::lutimes(Path->c_str(), TimesPtr);
  if (Result != 0) {
    setErrno(errno);
    return AnyValue(
        APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
  }
  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::futimesat(ArrayRef<AnyValue> Args,
                                        ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;
  if (!checkNonNullPointer(Args[1], "futimesat", "pathname", Exec, Ctx))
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

  struct timeval Times[2];
  const struct timeval *TimesPtr = nullptr;
  if (!loadTimevalPair(*ABI, Ctx, Exec, Args[2], "futimesat", Times, TimesPtr))
    return AnyValue::poison();

  errno = 0;
  int Result = ::futimesat(HostDirFd, Path->c_str(), TimesPtr);
  if (Result != 0) {
    setErrno(errno);
    return AnyValue(
        APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
  }
  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::futimens(ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  AnyValue UtimensatArgs[] = {Args[0], nullPointer(), Args[1],
                              AnyValue(APInt(Exec.getIntSize(), 0))};
  return utimensat(UtimensatArgs, Exec);
}

std::optional<AnyValue> Libc::times(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  std::optional<CTypeInfo> LongInfo = ABI->getCType(CType::Long);
  std::optional<CStructLayout> Layout =
      ABI->layout({CType::Long, CType::Long, CType::Long, CType::Long});
  if (!LongInfo || !Layout) {
    Exec.reportError() << "times: unsupported target ABI.";
    return AnyValue::poison();
  }

  const auto &BufPtr = Args[0].asPointer();
  MemoryObject *Obj = nullptr;
  uint64_t Offset = 0;
  if (!BufPtr.isNullPtr(0, Ctx.getDataLayout())) {
    auto Access =
        Exec.verifyMemAccess(BufPtr, Layout->Size, Align(Layout->Align),
                             /*IsStore=*/true);
    if (!Access.first)
      return AnyValue::poison();
    Obj = Access.first;
    Offset = Access.second;
  }

  struct tms HostTms{};
  std::clock_t HostResult = ::times(&HostTms);
  unsigned LongBits = static_cast<unsigned>(LongInfo->Size * 8);
  if (Obj) {
    Type *LongTy = Type::getIntNTy(Ctx.getContext(), LongBits);
    const std::clock_t Fields[4] = {HostTms.tms_utime, HostTms.tms_stime,
                                    HostTms.tms_cutime, HostTms.tms_cstime};
    for (unsigned I = 0; I != 4; ++I)
      Ctx.store(*Obj, Offset + Layout->Fields[I].Offset,
                AnyValue(APInt(LongBits, static_cast<uint64_t>(Fields[I]),
                               /*isSigned=*/false, /*implicitTrunc=*/true)),
                LongTy);
  }

  return AnyValue(APInt(LongBits, static_cast<uint64_t>(HostResult),
                        /*isSigned=*/false, /*implicitTrunc=*/true));
}

std::optional<AnyValue> Libc::clockGetCpuClockId(ArrayRef<AnyValue> Args,
                                                 ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  std::optional<CTypeInfo> IntInfo = ABI->getCType(CType::Int);
  if (!IntInfo) {
    Exec.reportError() << "clock_getcpuclockid: unsupported target ABI.";
    return AnyValue::poison();
  }

  auto [Obj, Offset] =
      Exec.verifyMemAccess(Args[1].asPointer(), IntInfo->Size,
                           Align(IntInfo->Align), /*IsStore=*/true);
  if (!Obj)
    return AnyValue::poison();

  pid_t Pid = static_cast<pid_t>(Args[0].asInteger().getSExtValue());
  clockid_t HostClockId = 0;
  int HostResult = ::clock_getcpuclockid(Pid, &HostClockId);

  unsigned IntBits = static_cast<unsigned>(IntInfo->Size * 8);
  if (HostResult == 0) {
    int ClockId = static_cast<int>(HostClockId);
    Ctx.store(*Obj, Offset,
              AnyValue(APInt(IntBits, static_cast<uint64_t>(ClockId),
                             /*isSigned=*/false, /*implicitTrunc=*/true)),
              Type::getIntNTy(Ctx.getContext(), IntBits));
  }
  return AnyValue(APInt(IntBits, static_cast<uint64_t>(HostResult),
                        /*isSigned=*/false, /*implicitTrunc=*/true));
}

} // namespace pllvm::ubi
