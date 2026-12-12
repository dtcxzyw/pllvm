// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/ErrorHandling.h"

#include <cerrno>
#include <cstdint>
#include <ctime>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <fcntl.h>
#include <mqueue.h>
#include <semaphore.h>
#include <sys/stat.h>
#endif

namespace pllvm::ubi {

using llvm::Align;
using llvm::APInt;
using llvm::ArrayRef;
using llvm::CallBase;
using llvm::Function;
using llvm::FunctionType;
using llvm::IntrusiveRefCntPtr;
using llvm::StringLiteral;
using llvm::StringRef;
using llvm::ubi::AnyValue;
using llvm::ubi::Context;
using llvm::ubi::ExecutorBase;
using llvm::ubi::MemAllocKind;
using llvm::ubi::MemInitKind;
using llvm::ubi::MemoryObject;

#if defined(__linux__)

namespace {

enum class IpcOp {
  SemOpen,
  SemClose,
  SemUnlink,
  SemWait,
  SemTryWait,
  SemTimedWait,
  SemPost,
  SemGetValue,
  SemInit,
  SemDestroy,
  MqOpen,
  MqClose,
  MqUnlink,
  MqSend,
  MqReceive,
  MqTimedSend,
  MqTimedReceive,
  MqGetAttr,
  MqSetAttr,
};

struct IpcProto {
  StringLiteral Name;
  IpcOp Op;
  CType Return;
  ArrayRef<CType> Params;
  bool VarArg;
};

static const CType SemOpenParams[] = {CType::Ptr, CType::Int};
static const CType SemSemaphoreParams[] = {CType::Ptr};
static const CType SemTimedWaitParams[] = {CType::Ptr, CType::Ptr};
static const CType SemGetValueParams[] = {CType::Ptr, CType::Ptr};
static const CType SemInitParams[] = {CType::Ptr, CType::Int, CType::Int};
static const CType MqOpenParams[] = {CType::Ptr, CType::Int};
static const CType MqCloseParams[] = {CType::Int};
static const CType MqNameParams[] = {CType::Ptr};
static const CType MqSendParams[] = {CType::Int, CType::Ptr, CType::SizeT,
                                     CType::Int};
static const CType MqReceiveParams[] = {CType::Int, CType::Ptr, CType::SizeT,
                                        CType::Ptr};
static const CType MqTimedSendParams[] = {CType::Int, CType::Ptr, CType::SizeT,
                                          CType::Int, CType::Ptr};
static const CType MqTimedReceiveParams[] = {
    CType::Int, CType::Ptr, CType::SizeT, CType::Ptr, CType::Ptr};
static const CType MqGetAttrParams[] = {CType::Int, CType::Ptr};
static const CType MqSetAttrParams[] = {CType::Int, CType::Ptr, CType::Ptr};

static const IpcProto IpcProtos[] = {
    {"sem_open", IpcOp::SemOpen, CType::Ptr, SemOpenParams, /*VarArg=*/true},
    {"sem_close", IpcOp::SemClose, CType::Int, SemSemaphoreParams, false},
    {"sem_unlink", IpcOp::SemUnlink, CType::Int, SemSemaphoreParams, false},
    {"sem_wait", IpcOp::SemWait, CType::Int, SemSemaphoreParams, false},
    {"sem_trywait", IpcOp::SemTryWait, CType::Int, SemSemaphoreParams, false},
    {"sem_timedwait", IpcOp::SemTimedWait, CType::Int, SemTimedWaitParams,
     false},
    {"sem_post", IpcOp::SemPost, CType::Int, SemSemaphoreParams, false},
    {"sem_getvalue", IpcOp::SemGetValue, CType::Int, SemGetValueParams, false},
    {"sem_init", IpcOp::SemInit, CType::Int, SemInitParams, false},
    {"sem_destroy", IpcOp::SemDestroy, CType::Int, SemSemaphoreParams, false},
    {"mq_open", IpcOp::MqOpen, CType::Int, MqOpenParams, /*VarArg=*/true},
    {"mq_close", IpcOp::MqClose, CType::Int, MqCloseParams, false},
    {"mq_unlink", IpcOp::MqUnlink, CType::Int, MqNameParams, false},
    {"mq_send", IpcOp::MqSend, CType::Int, MqSendParams, false},
    {"mq_receive", IpcOp::MqReceive, CType::SSizeT, MqReceiveParams, false},
    {"mq_timedsend", IpcOp::MqTimedSend, CType::Int, MqTimedSendParams, false},
    {"mq_timedreceive", IpcOp::MqTimedReceive, CType::SSizeT,
     MqTimedReceiveParams, false},
    {"mq_getattr", IpcOp::MqGetAttr, CType::Int, MqGetAttrParams, false},
    {"mq_setattr", IpcOp::MqSetAttr, CType::Int, MqSetAttrParams, false},
};

/// Linux guest open flags. The values are shared by glibc and musl.
constexpr uint32_t GuestOAccMode = 0x3;
constexpr uint32_t GuestORdOnly = 0x0;
constexpr uint32_t GuestOWrOnly = 0x1;
constexpr uint32_t GuestORdWr = 0x2;
constexpr uint32_t GuestOCreat = 0x40;
constexpr uint32_t GuestOExcl = 0x80;
constexpr uint32_t GuestONonBlock = 0x800;
constexpr uint32_t GuestOCloExec = 0x80000;

/// Linux MQ_PRIO_MAX. Priorities at or above this value are rejected with
/// EINVAL instead of being passed to the host queue.
constexpr unsigned GuestMqPrioMax = 32768;

/// The target layout of struct timespec, including the padding inserted when
/// time_t is wider than long. Kept in sync with clock_gettime and nanosleep.
/// Only the two named fields are accessed, so the trailing padding may stay
/// uninitialized and does not need to be part of the guest object.
struct GuestTimespecLayout {
  uint64_t Align = 1;
  uint64_t AccessSize = 0;
  uint64_t SecOffset = 0;
  uint64_t NsecOffset = 0;
  uint64_t SecSize = 0;
  uint64_t NsecSize = 0;
};

/// The target layout of struct mq_attr. Linux and both supported libcs use four
/// attribute fields followed by four reserved longs. The reserved longs are
/// padding for pllvm's purposes and are neither read nor written.
struct GuestMqAttrLayout {
  uint64_t Align = 1;
  uint64_t FieldsSize = 0;
  uint64_t FlagsOffset = 0;
  uint64_t MaxMsgOffset = 0;
  uint64_t MsgSizeOffset = 0;
  uint64_t CurMsgsOffset = 0;
  uint64_t LongSize = 0;
  bool LittleEndian = true;
};

/// Owns one host sem_t. Anonymous semaphores come from sem_init and must be
/// destroyed and deleted; named semaphores come from sem_open and must be
/// closed.
struct HostSemDeleter {
  bool Named = false;

  void operator()(sem_t *Sem) const {
    if (!Sem)
      return;
    if (Named) {
      ::sem_close(Sem);
    } else {
      ::sem_destroy(Sem);
      delete Sem;
    }
  }
};

struct SemHandle {
  std::unique_ptr<sem_t, HostSemDeleter> Host;
  IntrusiveRefCntPtr<MemoryObject> Token;
  bool Named = false;
};

/// Owns one host message-queue descriptor.
struct MqHandle {
  mqd_t Host = -1;

  MqHandle() = default;
  explicit MqHandle(mqd_t Host) : Host(Host) {}
  MqHandle(const MqHandle &) = delete;
  MqHandle &operator=(const MqHandle &) = delete;
  MqHandle(MqHandle &&Other) noexcept : Host(Other.Host) { Other.Host = -1; }
  MqHandle &operator=(MqHandle &&Other) noexcept {
    if (this != &Other) {
      reset();
      Host = Other.Host;
      Other.Host = -1;
    }
    return *this;
  }
  ~MqHandle() { reset(); }

  void reset() {
    if (Host != -1) {
      ::mq_close(Host);
      Host = -1;
    }
  }
};

struct IpcState {
  llvm::DenseMap<uint64_t, SemHandle> Sems;
  llvm::DenseMap<int, MqHandle> Queues;
  int NextMqd = 1;
};

} // namespace

static llvm::DenseMap<const Libc *, IpcState> &ipcStates() {
  static llvm::DenseMap<const Libc *, IpcState> States;
  return States;
}

static bool matchesIpcProto(const TargetABI &ABI, const IpcProto &Proto,
                            FunctionType *FT) {
  if (!ABI.matches(Proto.Return, FT->getReturnType()))
    return false;
  if (FT->isVarArg() != Proto.VarArg ||
      FT->getNumParams() != Proto.Params.size())
    return false;
  for (auto [I, Param] : llvm::enumerate(Proto.Params))
    if (!ABI.matches(Param, FT->getParamType(I)))
      return false;
  return true;
}

/// Enforce the libcall-wide no-poison rule, mirroring the built-in Library.
static std::optional<AnyValue> checkPoisonArgs(ArrayRef<AnyValue> Args,
                                               ExecutorBase &Exec) {
  for (auto [I, Arg] : llvm::enumerate(Args)) {
    if (!Arg.isPoison())
      continue;
    Exec.reportImmediateUB()
        << "Poison argument passed to a library call at argument index " << I
        << ".";
    return AnyValue::poison();
  }
  return std::nullopt;
}

static AnyValue intResult(unsigned Bits, int64_t Value) {
  return AnyValue(APInt(Bits, static_cast<uint64_t>(Value), true));
}

static AnyValue guestNullPointer(Context &Ctx) {
  return AnyValue::getNullValue(Ctx,
                                llvm::PointerType::get(Ctx.getContext(), 0));
}

static void storeUInt(llvm::MutableArrayRef<uint8_t> Bytes, uint64_t Offset,
                      uint64_t Size, uint64_t Value, bool LittleEndian) {
  for (uint64_t I = 0; I != Size; ++I) {
    unsigned Shift = LittleEndian ? I * 8 : (Size - 1 - I) * 8;
    Bytes[Offset + I] = static_cast<uint8_t>(Value >> Shift);
  }
}

static bool verifyGuestRange(ExecutorBase &Exec, const AnyValue &Ptr,
                             uint64_t Size, Align Alignment, bool IsStore) {
  auto Access = Exec.verifyMemAccess(Ptr.asPointer(), Size, Alignment, IsStore);
  return Access.first != nullptr;
}

/// Loads one field of a guest structure. Fields are loaded individually so
/// padding and fields that the call does not inspect may stay uninitialized.
static std::optional<int64_t> loadTargetSigned(Context &Ctx, ExecutorBase &Exec,
                                               MemoryObject &Obj,
                                               uint64_t Offset, uint64_t Size,
                                               StringRef Caller,
                                               StringRef Field) {
  unsigned Bits = static_cast<unsigned>(Size * 8);
  bool Undef = false;
  AnyValue Value = Ctx.load(
      Obj, Offset, llvm::Type::getIntNTy(Ctx.getContext(), Bits), &Undef);
  if (Undef || Value.isPoison() || !Value.isInteger()) {
    Exec.reportImmediateUB()
        << Caller << ": uninitialized " << Field << " field.";
    return std::nullopt;
  }
  return Value.asInteger().getSExtValue();
}

/// Returns the fields of the target's struct timespec, including the explicit
/// padding used when time_t is wider than long.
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

static std::optional<GuestTimespecLayout>
guestTimespecLayout(const TargetABI &ABI) {
  std::optional<CTypeInfo> TimeInfo = ABI.getCType(CType::TimeT);
  std::optional<CTypeInfo> LongInfo = ABI.getCType(CType::Long);
  std::optional<llvm::SmallVector<CType, 3>> Fields =
      timespecFields(ABI, CType::TimeT);
  if (!TimeInfo || !LongInfo || !Fields)
    return std::nullopt;

  std::optional<CStructLayout> Record = ABI.layout(*Fields);
  if (!Record)
    return std::nullopt;

  unsigned NsecIndex = Fields->size() == 3 && !ABI.isLittleEndian() ? 2 : 1;
  uint64_t SecOffset = Record->Fields[0].Offset;
  uint64_t NsecOffset = Record->Fields[NsecIndex].Offset;
  uint64_t SecEnd = SecOffset + TimeInfo->Size;
  uint64_t NsecEnd = NsecOffset + LongInfo->Size;
  return GuestTimespecLayout{
      Record->Align,  SecEnd > NsecEnd ? SecEnd : NsecEnd,
      SecOffset,      NsecOffset,
      TimeInfo->Size, LongInfo->Size};
}

static std::optional<struct timespec>
loadGuestTimespec(Context &Ctx, ExecutorBase &Exec, MemoryObject &Obj,
                  uint64_t Offset, const GuestTimespecLayout &Layout,
                  StringRef Caller) {
  std::optional<int64_t> Sec =
      loadTargetSigned(Ctx, Exec, Obj, Offset + Layout.SecOffset,
                       Layout.SecSize, Caller, "tv_sec");
  if (!Sec)
    return std::nullopt;
  std::optional<int64_t> Nsec =
      loadTargetSigned(Ctx, Exec, Obj, Offset + Layout.NsecOffset,
                       Layout.NsecSize, Caller, "tv_nsec");
  if (!Nsec)
    return std::nullopt;

  struct timespec Host = {};
  Host.tv_sec = static_cast<time_t>(*Sec);
  Host.tv_nsec = static_cast<long>(*Nsec);
  return Host;
}

/// The target sem_t has the same shape in glibc and musl: four target longs
/// with the alignment of long.
static std::optional<CTypeInfo> guestSemTInfo(const TargetABI &ABI) {
  std::optional<CTypeInfo> LongInfo = ABI.getCType(CType::Long);
  if (!LongInfo || LongInfo->Size > UINT64_MAX / 4)
    return std::nullopt;
  return CTypeInfo{LongInfo->Size * 4, LongInfo->Align};
}

static std::optional<GuestMqAttrLayout>
guestMqAttrLayout(const TargetABI &ABI) {
  std::optional<CTypeInfo> LongInfo = ABI.getCType(CType::Long);
  if (!LongInfo)
    return std::nullopt;

  llvm::SmallVector<CType, 8> Fields(8, CType::Long);
  std::optional<CStructLayout> Record = ABI.layout(Fields);
  if (!Record)
    return std::nullopt;

  uint64_t FlagsOffset = Record->Fields[0].Offset;
  uint64_t MaxMsgOffset = Record->Fields[1].Offset;
  uint64_t MsgSizeOffset = Record->Fields[2].Offset;
  uint64_t CurMsgsOffset = Record->Fields[3].Offset;
  uint64_t FieldsSize = CurMsgsOffset + LongInfo->Size;
  return GuestMqAttrLayout{Record->Align,  FieldsSize,          FlagsOffset,
                           MaxMsgOffset,   MsgSizeOffset,       CurMsgsOffset,
                           LongInfo->Size, ABI.isLittleEndian()};
}

static std::optional<long> loadMqAttrLong(Context &Ctx, ExecutorBase &Exec,
                                          MemoryObject &Obj, uint64_t Base,
                                          uint64_t FieldOffset,
                                          const GuestMqAttrLayout &Layout,
                                          StringRef Caller, StringRef Field) {
  std::optional<int64_t> Value = loadTargetSigned(
      Ctx, Exec, Obj, Base + FieldOffset, Layout.LongSize, Caller, Field);
  if (!Value)
    return std::nullopt;
  return static_cast<long>(*Value);
}

static std::vector<uint8_t> storeGuestMqAttr(const struct mq_attr &Host,
                                             const GuestMqAttrLayout &Layout) {
  std::vector<uint8_t> Bytes(Layout.FieldsSize, 0);
  storeUInt(Bytes, Layout.FlagsOffset, Layout.LongSize,
            static_cast<uint64_t>(Host.mq_flags), Layout.LittleEndian);
  storeUInt(Bytes, Layout.MaxMsgOffset, Layout.LongSize,
            static_cast<uint64_t>(Host.mq_maxmsg), Layout.LittleEndian);
  storeUInt(Bytes, Layout.MsgSizeOffset, Layout.LongSize,
            static_cast<uint64_t>(Host.mq_msgsize), Layout.LittleEndian);
  storeUInt(Bytes, Layout.CurMsgsOffset, Layout.LongSize,
            static_cast<uint64_t>(Host.mq_curmsgs), Layout.LittleEndian);
  return Bytes;
}

/// Resolves a guest sem_t pointer to its host state. \p InvalidMemory is set
/// when the pointer itself failed the memory check, so the caller does not add
/// a second diagnostic for an unknown handle.
static SemHandle *findSemHandle(IpcState &State, const AnyValue &Ptr,
                                const TargetABI &ABI, ExecutorBase &Exec,
                                bool IsStore, bool &InvalidMemory) {
  InvalidMemory = false;
  if (!Ptr.isPointer())
    return nullptr;

  uint64_t Address = Ptr.asPointer().address().getZExtValue();
  auto It = State.Sems.find(Address);
  if (It == State.Sems.end())
    return nullptr;

  SemHandle &Handle = It->second;
  uint64_t Size = 1;
  if (!Handle.Named) {
    std::optional<CTypeInfo> Info = guestSemTInfo(ABI);
    if (!Info)
      return nullptr;
    Size = Info->Size;
  }

  // The guest sem_t contents are represented by host state, so only the
  // storage range matters, not the guest alignment.
  auto [Obj, Offset] =
      Exec.verifyMemAccess(Ptr.asPointer(), Size, Align(1), IsStore);
  (void)Offset;
  if (!Obj) {
    InvalidMemory = true;
    return nullptr;
  }
  if (Obj != Handle.Token.get())
    return nullptr;
  return &Handle;
}

static MqHandle *findMqHandle(IpcState &State, int GuestMqd) {
  auto It = State.Queues.find(GuestMqd);
  return It == State.Queues.end() ? nullptr : &It->second;
}

static int registerMq(IpcState &State, mqd_t Host) {
  const int MaxMqd = std::numeric_limits<int>::max();
  int GuestMqd = State.NextMqd;
  while (State.Queues.count(GuestMqd))
    GuestMqd = GuestMqd == MaxMqd ? 1 : GuestMqd + 1;
  State.NextMqd = GuestMqd == MaxMqd ? 1 : GuestMqd + 1;
  State.Queues[GuestMqd] = MqHandle(Host);
  return GuestMqd;
}

#endif // defined(__linux__)

std::optional<llvm::ubi::AnyValue>
Libc::callIpc(llvm::Function &Callee, llvm::CallBase &CB,
              llvm::ArrayRef<llvm::ubi::AnyValue> Args,
              llvm::ubi::ExecutorBase &Exec) {
#if !defined(__linux__)
  (void)Callee;
  (void)CB;
  (void)Args;
  (void)Exec;
  // POSIX semaphores and message queues are only modeled on Linux hosts.
  return std::nullopt;
#else
  if (!ABI)
    return std::nullopt;

  const IpcProto *Proto = nullptr;
  for (const IpcProto &Candidate : IpcProtos)
    if (Candidate.Name == Callee.getName()) {
      Proto = &Candidate;
      break;
    }
  if (!Proto)
    return std::nullopt;

  FunctionType *FT = CB.getFunctionType();
  if (!matchesIpcProto(*ABI, *Proto, Callee.getFunctionType()) ||
      !matchesIpcProto(*ABI, *Proto, FT) || Args.size() < FT->getNumParams())
    return std::nullopt;
  if (!FT->isVarArg() && Args.size() != FT->getNumParams())
    return std::nullopt;

  if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
    return Poison;

  std::optional<CTypeInfo> IntInfo = ABI->getCType(CType::Int);
  std::optional<CTypeInfo> SizeTInfo = ABI->getCType(CType::SizeT);
  unsigned SSizeTBits = getSSizeTBits();
  if (!IntInfo || !SizeTInfo || SSizeTBits == 0) {
    Exec.reportError() << Callee.getName() << ": unsupported target ABI.";
    return AnyValue::poison();
  }
  unsigned IntBits = static_cast<unsigned>(IntInfo->Size * 8);

  IpcState &State = ipcStates()[this];

  auto IntResult = [&](int64_t Value) { return intResult(IntBits, Value); };

  auto GetMq = [&](int GuestMqd) -> MqHandle * {
    MqHandle *Handle = findMqHandle(State, GuestMqd);
    if (!Handle)
      setErrno(ErrnoBadFd);
    return Handle;
  };

  auto LoadTimespec = [&](const AnyValue &Ptr,
                          struct timespec &Timeout) -> bool {
    std::optional<GuestTimespecLayout> Layout = guestTimespecLayout(*ABI);
    if (!Layout) {
      Exec.reportError() << Callee.getName() << ": unsupported target ABI.";
      return false;
    }
    auto [Obj, Offset] =
        Exec.verifyMemAccess(Ptr.asPointer(), Layout->AccessSize,
                             Align(Layout->Align), /*IsStore=*/false);
    if (!Obj)
      return false;
    std::optional<struct timespec> Value =
        loadGuestTimespec(Ctx, Exec, *Obj, Offset, *Layout, Callee.getName());
    if (!Value)
      return false;
    Timeout = *Value;
    return true;
  };

  auto HandleSend = [&](bool Timed) -> std::optional<AnyValue> {
    StringRef Name = Timed ? "mq_timedsend" : "mq_send";
    int GuestMqd = static_cast<int>(Args[0].asInteger().getSExtValue());
    MqHandle *Mq = GetMq(GuestMqd);
    if (!Mq)
      return IntResult(-1);

    uint64_t Len = Args[2].asInteger().getZExtValue();
    if (Len > std::numeric_limits<size_t>::max()) {
      setErrno(EMSGSIZE);
      return IntResult(-1);
    }

    struct mq_attr Attr = {};
    errno = 0;
    if (::mq_getattr(Mq->Host, &Attr) < 0) {
      setErrno(errno);
      return IntResult(-1);
    }
    if (Len > static_cast<uint64_t>(Attr.mq_msgsize)) {
      setErrno(EMSGSIZE);
      return IntResult(-1);
    }

    std::vector<uint8_t> Buffer;
    if (Len != 0) {
      if (!checkNonNullPointer(Args[1], Name, "buffer", Exec, Ctx))
        return AnyValue::poison();
      std::optional<std::vector<uint8_t>> Bytes = loadBytes(Args[1], Len, Exec);
      if (!Bytes)
        return AnyValue::poison();
      Buffer = std::move(*Bytes);
    }

    unsigned Priority =
        static_cast<unsigned>(Args[3].asInteger().getZExtValue());
    if (Priority >= GuestMqPrioMax) {
      setErrno(ErrnoInvalid);
      return IntResult(-1);
    }
    struct timespec Timeout = {};
    const struct timespec *TimeoutPtr = nullptr;
    if (Timed) {
      if (!checkNonNullPointer(Args[4], Name, "abs_timeout", Exec, Ctx))
        return AnyValue::poison();
      if (!LoadTimespec(Args[4], Timeout))
        return AnyValue::poison();
      TimeoutPtr = &Timeout;
    }

    const char *Data =
        Buffer.empty() ? "" : reinterpret_cast<const char *>(Buffer.data());
    errno = 0;
    int Result =
        Timed ? ::mq_timedsend(Mq->Host, Data, static_cast<size_t>(Len),
                               Priority, TimeoutPtr)
              : ::mq_send(Mq->Host, Data, static_cast<size_t>(Len), Priority);
    if (Result < 0) {
      setErrno(errno);
      return IntResult(-1);
    }
    return IntResult(Result);
  };

  auto HandleReceive = [&](bool Timed) -> std::optional<AnyValue> {
    StringRef Name = Timed ? "mq_timedreceive" : "mq_receive";
    int GuestMqd = static_cast<int>(Args[0].asInteger().getSExtValue());
    MqHandle *Mq = GetMq(GuestMqd);
    if (!Mq)
      return intResult(SSizeTBits, -1);

    uint64_t Len = Args[2].asInteger().getZExtValue();
    if (Len > std::numeric_limits<size_t>::max()) {
      setErrno(EMSGSIZE);
      return intResult(SSizeTBits, -1);
    }

    struct mq_attr Attr = {};
    errno = 0;
    if (::mq_getattr(Mq->Host, &Attr) < 0) {
      setErrno(errno);
      return intResult(SSizeTBits, -1);
    }
    if (Len < static_cast<uint64_t>(Attr.mq_msgsize)) {
      setErrno(EMSGSIZE);
      return intResult(SSizeTBits, -1);
    }

    if (!checkNonNullPointer(Args[1], Name, "buffer", Exec, Ctx))
      return AnyValue::poison();
    // The host only stores at most mq_msgsize bytes, so the scratch buffer
    // does not need to cover a larger guest-provided length.
    uint64_t HostLen = static_cast<uint64_t>(Attr.mq_msgsize);
    if (!verifyGuestRange(Exec, Args[1], Len, Align(1), true))
      return AnyValue::poison();

    bool HavePriority = !Args[3].asPointer().isNullPtr(0, Ctx.getDataLayout());
    if (HavePriority && !verifyGuestRange(Exec, Args[3], IntInfo->Size,
                                          Align(IntInfo->Align), true))
      return AnyValue::poison();

    struct timespec Timeout = {};
    if (Timed) {
      if (!checkNonNullPointer(Args[4], Name, "abs_timeout", Exec, Ctx))
        return AnyValue::poison();
      if (!LoadTimespec(Args[4], Timeout))
        return AnyValue::poison();
    }

    std::vector<uint8_t> Buffer(static_cast<size_t>(HostLen ? HostLen : 1));
    unsigned Priority = 0;
    errno = 0;
    ssize_t Result =
        Timed ? ::mq_timedreceive(Mq->Host,
                                  reinterpret_cast<char *>(Buffer.data()),
                                  Buffer.size(), &Priority, &Timeout)
              : ::mq_receive(Mq->Host, reinterpret_cast<char *>(Buffer.data()),
                             Buffer.size(), &Priority);
    if (Result < 0) {
      setErrno(errno);
      return intResult(SSizeTBits, -1);
    }

    if (Result != 0) {
      std::vector<uint8_t> Message(Buffer.begin(), Buffer.begin() + Result);
      if (!storeBytes(Args[1], Message, Exec))
        return AnyValue::poison();
    }

    if (HavePriority) {
      std::vector<uint8_t> Bytes(static_cast<size_t>(IntInfo->Size), 0);
      storeUInt(Bytes, 0, IntInfo->Size, Priority, ABI->isLittleEndian());
      if (!storeBytes(Args[3], Bytes, Exec))
        return AnyValue::poison();
    }
    return intResult(SSizeTBits, Result);
  };

  switch (Proto->Op) {
  case IpcOp::SemOpen: {
    uint32_t Flags = static_cast<uint32_t>(Args[1].asInteger().getZExtValue());
    if (Flags & ~(GuestOCreat | GuestOExcl)) {
      setErrno(ErrnoInvalid);
      return guestNullPointer(Ctx);
    }

    if (!checkNonNullPointer(Args[0], "sem_open", "name", Exec, Ctx))
      return AnyValue::poison();
    std::optional<std::string> Name = Exec.readCString(Args[0].asPointer());
    if (!Name)
      return AnyValue::poison();

    bool Create = (Flags & GuestOCreat) != 0;
    int HostFlags = 0;
    if (Create)
      HostFlags |= O_CREAT;
    if (Flags & GuestOExcl)
      HostFlags |= O_EXCL;

    mode_t Mode = 0;
    unsigned Value = 0;
    if (Create) {
      if (Args.size() < 4 || !Args[2].isInteger() || !Args[3].isInteger()) {
        Exec.reportImmediateUB()
            << "sem_open: missing or invalid mode and value arguments.";
        return AnyValue::poison();
      }
      Mode = static_cast<mode_t>(Args[2].asInteger().getZExtValue());
      Value = static_cast<unsigned>(Args[3].asInteger().getZExtValue());
    }

    errno = 0;
    sem_t *Host = Create ? ::sem_open(Name->c_str(), HostFlags, Mode, Value)
                         : ::sem_open(Name->c_str(), HostFlags);
    if (Host == SEM_FAILED) {
      setErrno(errno);
      return guestNullPointer(Ctx);
    }

    auto Token = Ctx.allocate(1, 1, "sem_open", 0, MemInitKind::Zeroed,
                              MemAllocKind::Malloc);
    if (!Token) {
      ::sem_close(Host);
      setErrno(ErrnoNoMem);
      return guestNullPointer(Ctx);
    }

    std::unique_ptr<sem_t, HostSemDeleter> Handle(Host);
    Handle.get_deleter().Named = true;
    SemHandle &Entry = State.Sems[Token->getAddress()];
    Entry.Host = std::move(Handle);
    Entry.Token = Token;
    Entry.Named = true;
    return AnyValue(Ctx.deriveFromMemoryObject(Token));
  }
  case IpcOp::SemClose: {
    if (!checkNonNullPointer(Args[0], "sem_close", "semaphore", Exec, Ctx))
      return AnyValue::poison();
    bool InvalidMemory = false;
    SemHandle *Handle = findSemHandle(State, Args[0], *ABI, Exec,
                                      /*IsStore=*/false, InvalidMemory);
    if (!Handle) {
      if (!InvalidMemory)
        Exec.reportImmediateUB() << "sem_close: invalid semaphore handle.";
      return AnyValue::poison();
    }
    if (!Handle->Named) {
      setErrno(ErrnoInvalid);
      return IntResult(-1);
    }

    uint64_t Address = Args[0].asPointer().address().getZExtValue();
    sem_t *Host = Handle->Host.release();
    IntrusiveRefCntPtr<MemoryObject> Token = std::move(Handle->Token);
    State.Sems.erase(Address);

    errno = 0;
    int Result = ::sem_close(Host);
    int HostErrno = errno;
    if (!Ctx.free(*Token)) {
      Exec.reportImmediateUB()
          << "sem_close: failed to release semaphore token.";
      return AnyValue::poison();
    }
    if (Result < 0) {
      setErrno(HostErrno);
      return IntResult(-1);
    }
    return IntResult(0);
  }
  case IpcOp::SemUnlink: {
    if (!checkNonNullPointer(Args[0], "sem_unlink", "name", Exec, Ctx))
      return AnyValue::poison();
    std::optional<std::string> Name = Exec.readCString(Args[0].asPointer());
    if (!Name)
      return AnyValue::poison();

    errno = 0;
    int Result = ::sem_unlink(Name->c_str());
    if (Result < 0) {
      setErrno(errno);
      return IntResult(-1);
    }
    return IntResult(0);
  }
  case IpcOp::SemWait:
  case IpcOp::SemTryWait:
  case IpcOp::SemPost: {
    if (!checkNonNullPointer(Args[0], Callee.getName(), "semaphore", Exec, Ctx))
      return AnyValue::poison();
    bool InvalidMemory = false;
    SemHandle *Handle = findSemHandle(State, Args[0], *ABI, Exec,
                                      /*IsStore=*/true, InvalidMemory);
    if (!Handle) {
      if (!InvalidMemory)
        Exec.reportImmediateUB()
            << Callee.getName() << ": invalid semaphore handle.";
      return AnyValue::poison();
    }

    errno = 0;
    int Result;
    switch (Proto->Op) {
    case IpcOp::SemWait:
      Result = ::sem_wait(Handle->Host.get());
      break;
    case IpcOp::SemTryWait:
      Result = ::sem_trywait(Handle->Host.get());
      break;
    case IpcOp::SemPost:
      Result = ::sem_post(Handle->Host.get());
      break;
    default:
      llvm_unreachable("unhandled semaphore operation");
    }
    if (Result < 0) {
      setErrno(errno);
      return IntResult(-1);
    }
    return IntResult(0);
  }
  case IpcOp::SemTimedWait: {
    if (!checkNonNullPointer(Args[0], "sem_timedwait", "semaphore", Exec, Ctx))
      return AnyValue::poison();
    bool InvalidMemory = false;
    SemHandle *Handle = findSemHandle(State, Args[0], *ABI, Exec,
                                      /*IsStore=*/true, InvalidMemory);
    if (!Handle) {
      if (!InvalidMemory)
        Exec.reportImmediateUB() << "sem_timedwait: invalid semaphore handle.";
      return AnyValue::poison();
    }

    if (!checkNonNullPointer(Args[1], "sem_timedwait", "abs_timeout", Exec,
                             Ctx))
      return AnyValue::poison();
    struct timespec Timeout = {};
    if (!LoadTimespec(Args[1], Timeout))
      return AnyValue::poison();

    errno = 0;
    int Result = ::sem_timedwait(Handle->Host.get(), &Timeout);
    if (Result < 0) {
      setErrno(errno);
      return IntResult(-1);
    }
    return IntResult(0);
  }
  case IpcOp::SemGetValue: {
    if (!checkNonNullPointer(Args[0], "sem_getvalue", "semaphore", Exec, Ctx))
      return AnyValue::poison();
    bool InvalidMemory = false;
    SemHandle *Handle = findSemHandle(State, Args[0], *ABI, Exec,
                                      /*IsStore=*/false, InvalidMemory);
    if (!Handle) {
      if (!InvalidMemory)
        Exec.reportImmediateUB() << "sem_getvalue: invalid semaphore handle.";
      return AnyValue::poison();
    }
    if (!checkNonNullPointer(Args[1], "sem_getvalue", "value", Exec, Ctx))
      return AnyValue::poison();
    if (!verifyGuestRange(Exec, Args[1], IntInfo->Size, Align(IntInfo->Align),
                          true))
      return AnyValue::poison();

    int Value = 0;
    errno = 0;
    int Result = ::sem_getvalue(Handle->Host.get(), &Value);
    if (Result < 0) {
      setErrno(errno);
      return IntResult(-1);
    }

    std::vector<uint8_t> Bytes(static_cast<size_t>(IntInfo->Size), 0);
    storeUInt(Bytes, 0, IntInfo->Size, static_cast<uint64_t>(Value),
              ABI->isLittleEndian());
    if (!storeBytes(Args[1], Bytes, Exec))
      return AnyValue::poison();
    return IntResult(0);
  }
  case IpcOp::SemInit: {
    std::optional<CTypeInfo> SemInfo = guestSemTInfo(*ABI);
    if (!SemInfo) {
      Exec.reportError() << "sem_init: unsupported target ABI.";
      return AnyValue::poison();
    }

    if (!checkNonNullPointer(Args[0], "sem_init", "semaphore", Exec, Ctx))
      return AnyValue::poison();
    auto [Obj, Offset] =
        Exec.verifyMemAccess(Args[0].asPointer(), SemInfo->Size, Align(1),
                             /*IsStore=*/true);
    (void)Offset;
    if (!Obj)
      return AnyValue::poison();

    uint64_t Address = Args[0].asPointer().address().getZExtValue();
    if (State.Sems.count(Address)) {
      setErrno(ErrnoInvalid);
      return IntResult(-1);
    }

    int PShared = Args[1].asInteger().getSExtValue() != 0;
    unsigned Value = static_cast<unsigned>(Args[2].asInteger().getZExtValue());
    std::unique_ptr<sem_t, HostSemDeleter> Host(new sem_t);
    errno = 0;
    if (::sem_init(Host.get(), PShared, Value) < 0) {
      int HostErrno = errno;
      sem_t *Raw = Host.release();
      delete Raw;
      setErrno(HostErrno);
      return IntResult(-1);
    }

    SemHandle &Entry = State.Sems[Address];
    Entry.Host = std::move(Host);
    Entry.Token = IntrusiveRefCntPtr<MemoryObject>(Obj);
    Entry.Named = false;
    return IntResult(0);
  }
  case IpcOp::SemDestroy: {
    if (!checkNonNullPointer(Args[0], "sem_destroy", "semaphore", Exec, Ctx))
      return AnyValue::poison();
    bool InvalidMemory = false;
    SemHandle *Handle = findSemHandle(State, Args[0], *ABI, Exec,
                                      /*IsStore=*/true, InvalidMemory);
    if (!Handle) {
      if (!InvalidMemory)
        Exec.reportImmediateUB() << "sem_destroy: invalid semaphore handle.";
      return AnyValue::poison();
    }
    if (Handle->Named) {
      setErrno(ErrnoInvalid);
      return IntResult(-1);
    }

    uint64_t Address = Args[0].asPointer().address().getZExtValue();
    sem_t *Host = Handle->Host.release();
    State.Sems.erase(Address);

    errno = 0;
    int Result = ::sem_destroy(Host);
    int HostErrno = errno;
    delete Host;
    if (Result < 0) {
      setErrno(HostErrno);
      return IntResult(-1);
    }
    return IntResult(0);
  }
  case IpcOp::MqOpen: {
    uint32_t Flags = static_cast<uint32_t>(Args[1].asInteger().getZExtValue());
    if (Flags & ~(GuestOAccMode | GuestOCreat | GuestOExcl | GuestONonBlock |
                  GuestOCloExec)) {
      setErrno(ErrnoInvalid);
      return IntResult(-1);
    }

    int HostFlags = 0;
    switch (Flags & GuestOAccMode) {
    case GuestORdOnly:
      HostFlags |= O_RDONLY;
      break;
    case GuestOWrOnly:
      HostFlags |= O_WRONLY;
      break;
    case GuestORdWr:
      HostFlags |= O_RDWR;
      break;
    default:
      setErrno(ErrnoInvalid);
      return IntResult(-1);
    }
    if (Flags & GuestOCreat)
      HostFlags |= O_CREAT;
    if (Flags & GuestOExcl)
      HostFlags |= O_EXCL;
    if (Flags & GuestONonBlock)
      HostFlags |= O_NONBLOCK;
#ifdef O_CLOEXEC
    if (Flags & GuestOCloExec)
      HostFlags |= O_CLOEXEC;
#endif

    if (!checkNonNullPointer(Args[0], "mq_open", "name", Exec, Ctx))
      return AnyValue::poison();
    std::optional<std::string> Name = Exec.readCString(Args[0].asPointer());
    if (!Name)
      return AnyValue::poison();

    bool Create = (Flags & GuestOCreat) != 0;
    mode_t Mode = 0;
    struct mq_attr HostAttr = {};
    const struct mq_attr *HostAttrPtr = nullptr;
    if (Create) {
      if (Args.size() < 3 || !Args[2].isInteger()) {
        Exec.reportImmediateUB()
            << "mq_open: missing or invalid mode argument.";
        return AnyValue::poison();
      }
      Mode = static_cast<mode_t>(Args[2].asInteger().getZExtValue());

      if (Args.size() >= 4 && !Args[3].isPointer()) {
        Exec.reportImmediateUB() << "mq_open: non-pointer attribute argument.";
        return AnyValue::poison();
      }
      if (Args.size() >= 4 &&
          !Args[3].asPointer().isNullPtr(0, Ctx.getDataLayout())) {
        std::optional<GuestMqAttrLayout> Layout = guestMqAttrLayout(*ABI);
        if (!Layout) {
          Exec.reportError() << "mq_open: unsupported target ABI.";
          return AnyValue::poison();
        }
        auto [Obj, Offset] = Exec.verifyMemAccess(
            Args[3].asPointer(), Layout->FieldsSize, Align(Layout->Align),
            /*IsStore=*/false);
        if (!Obj)
          return AnyValue::poison();
        std::optional<long> MaxMsg =
            loadMqAttrLong(Ctx, Exec, *Obj, Offset, Layout->MaxMsgOffset,
                           *Layout, "mq_open", "mq_maxmsg");
        if (!MaxMsg)
          return AnyValue::poison();
        std::optional<long> MsgSize =
            loadMqAttrLong(Ctx, Exec, *Obj, Offset, Layout->MsgSizeOffset,
                           *Layout, "mq_open", "mq_msgsize");
        if (!MsgSize)
          return AnyValue::poison();
        HostAttr.mq_maxmsg = *MaxMsg;
        HostAttr.mq_msgsize = *MsgSize;
        HostAttrPtr = &HostAttr;
      }
    }

    errno = 0;
    mqd_t Host = Create ? ::mq_open(Name->c_str(), HostFlags, Mode, HostAttrPtr)
                        : ::mq_open(Name->c_str(), HostFlags);
    if (Host == static_cast<mqd_t>(-1)) {
      setErrno(errno);
      return IntResult(-1);
    }
    return IntResult(registerMq(State, Host));
  }
  case IpcOp::MqClose: {
    int GuestMqd = static_cast<int>(Args[0].asInteger().getSExtValue());
    auto It = State.Queues.find(GuestMqd);
    if (It == State.Queues.end()) {
      setErrno(ErrnoBadFd);
      return IntResult(-1);
    }

    mqd_t Host = It->second.Host;
    It->second.Host = -1;
    State.Queues.erase(It);

    errno = 0;
    int Result = ::mq_close(Host);
    if (Result < 0) {
      setErrno(errno);
      return IntResult(-1);
    }
    return IntResult(0);
  }
  case IpcOp::MqUnlink: {
    if (!checkNonNullPointer(Args[0], "mq_unlink", "name", Exec, Ctx))
      return AnyValue::poison();
    std::optional<std::string> Name = Exec.readCString(Args[0].asPointer());
    if (!Name)
      return AnyValue::poison();

    errno = 0;
    int Result = ::mq_unlink(Name->c_str());
    if (Result < 0) {
      setErrno(errno);
      return IntResult(-1);
    }
    return IntResult(0);
  }
  case IpcOp::MqSend:
    return HandleSend(/*Timed=*/false);
  case IpcOp::MqReceive:
    return HandleReceive(/*Timed=*/false);
  case IpcOp::MqTimedSend:
    return HandleSend(/*Timed=*/true);
  case IpcOp::MqTimedReceive:
    return HandleReceive(/*Timed=*/true);
  case IpcOp::MqGetAttr: {
    int GuestMqd = static_cast<int>(Args[0].asInteger().getSExtValue());
    MqHandle *Mq = GetMq(GuestMqd);
    if (!Mq)
      return IntResult(-1);

    std::optional<GuestMqAttrLayout> Layout = guestMqAttrLayout(*ABI);
    if (!Layout) {
      Exec.reportError() << "mq_getattr: unsupported target ABI.";
      return AnyValue::poison();
    }
    if (!checkNonNullPointer(Args[1], "mq_getattr", "attr", Exec, Ctx))
      return AnyValue::poison();
    if (!verifyGuestRange(Exec, Args[1], Layout->FieldsSize,
                          Align(Layout->Align), true))
      return AnyValue::poison();

    struct mq_attr Host = {};
    errno = 0;
    if (::mq_getattr(Mq->Host, &Host) < 0) {
      setErrno(errno);
      return IntResult(-1);
    }

    std::vector<uint8_t> Bytes = storeGuestMqAttr(Host, *Layout);
    if (!storeBytes(Args[1], Bytes, Exec))
      return AnyValue::poison();
    return IntResult(0);
  }
  case IpcOp::MqSetAttr: {
    int GuestMqd = static_cast<int>(Args[0].asInteger().getSExtValue());
    MqHandle *Mq = GetMq(GuestMqd);
    if (!Mq)
      return IntResult(-1);

    std::optional<GuestMqAttrLayout> Layout = guestMqAttrLayout(*ABI);
    if (!Layout) {
      Exec.reportError() << "mq_setattr: unsupported target ABI.";
      return AnyValue::poison();
    }
    if (!checkNonNullPointer(Args[1], "mq_setattr", "attr", Exec, Ctx))
      return AnyValue::poison();
    auto [Obj, Offset] =
        Exec.verifyMemAccess(Args[1].asPointer(), Layout->FieldsSize,
                             Align(Layout->Align), /*IsStore=*/false);
    if (!Obj)
      return AnyValue::poison();
    std::optional<long> Flags =
        loadMqAttrLong(Ctx, Exec, *Obj, Offset, Layout->FlagsOffset, *Layout,
                       "mq_setattr", "mq_flags");
    if (!Flags)
      return AnyValue::poison();
    struct mq_attr NewAttr = {};
    NewAttr.mq_flags = *Flags;

    bool HaveOld = !Args[2].asPointer().isNullPtr(0, Ctx.getDataLayout());
    if (HaveOld && !verifyGuestRange(Exec, Args[2], Layout->FieldsSize,
                                     Align(Layout->Align), true))
      return AnyValue::poison();

    struct mq_attr OldAttr = {};
    errno = 0;
    int Result = ::mq_setattr(Mq->Host, &NewAttr, HaveOld ? &OldAttr : nullptr);
    if (Result < 0) {
      setErrno(errno);
      return IntResult(-1);
    }

    if (HaveOld) {
      std::vector<uint8_t> OldBytes = storeGuestMqAttr(OldAttr, *Layout);
      if (!storeBytes(Args[2], OldBytes, Exec))
        return AnyValue::poison();
    }
    return IntResult(0);
  }
  }

  llvm_unreachable("unhandled IPC function kind");
#endif
}

} // namespace pllvm::ubi
