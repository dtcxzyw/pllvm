// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"

#include <array>
#include <cerrno>
#include <cstdint>
#include <optional>
#include <vector>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

namespace {

enum class SignalOp {
  Signal,
  Sigaction,
  Sigaltstack,
  Sigemptyset,
  Sigfillset,
  Sigaddset,
  Sigdelset,
  Sigismember,
  Sigprocmask,
  Alarm,
};

struct SignalProto {
  StringLiteral Name;
  SignalOp Op;
  CType Return;
  ArrayRef<CType> Params;
};

static const CType IntPtrParams[] = {CType::Int, CType::Ptr};
static const CType IntPtrPtrParams[] = {CType::Int, CType::Ptr, CType::Ptr};
static const CType PtrParam[] = {CType::Ptr};
static const CType PtrIntParams[] = {CType::Ptr, CType::Int};
static const CType PtrPtrParams[] = {CType::Ptr, CType::Ptr};
static const CType IntParams[] = {CType::Int};

static const SignalProto SignalProtos[] = {
    {"signal", SignalOp::Signal, CType::Ptr, IntPtrParams},
    {"__sysv_signal", SignalOp::Signal, CType::Ptr, IntPtrParams},
    {"sigaction", SignalOp::Sigaction, CType::Int, IntPtrPtrParams},
    {"sigaltstack", SignalOp::Sigaltstack, CType::Int, PtrPtrParams},
    {"sigemptyset", SignalOp::Sigemptyset, CType::Int, PtrParam},
    {"sigfillset", SignalOp::Sigfillset, CType::Int, PtrParam},
    {"sigaddset", SignalOp::Sigaddset, CType::Int, PtrIntParams},
    {"sigdelset", SignalOp::Sigdelset, CType::Int, PtrIntParams},
    {"sigismember", SignalOp::Sigismember, CType::Int, PtrIntParams},
    {"sigprocmask", SignalOp::Sigprocmask, CType::Int, IntPtrPtrParams},
    {"alarm", SignalOp::Alarm, CType::Int, IntParams},
};

} // namespace

static bool matchesProto(const TargetABI &ABI, const SignalProto &Proto,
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

static AnyValue intResult(int64_t Value, ExecutorBase &Exec) {
  return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(Value), true));
}

/// Linux signal numbers are 1..64 and glibc's sigset_t holds 1024 bits.
constexpr int GuestSignalMax = 64;
constexpr uint64_t GuestSigSetSize = 128;

/// Returns the byte holding \p Sig in a glibc sigset_t for the guest ABI.
static std::optional<uint64_t> sigByteIndex(unsigned Sig, unsigned LongBytes,
                                            bool LittleEndian) {
  if (Sig == 0 || Sig > GuestSignalMax)
    return std::nullopt;
  unsigned Bit = Sig - 1;
  unsigned WordBits = LongBytes * 8;
  unsigned Word = Bit / WordBits;
  unsigned BitInWord = Bit % WordBits;
  unsigned ByteInWord = BitInWord / 8;
  if (!LittleEndian)
    ByteInWord = LongBytes - 1 - ByteInWord;
  return Word * LongBytes + ByteInWord;
}

std::optional<AnyValue> Libc::callSignal(Function &Callee, CallBase &CB,
                                         ArrayRef<AnyValue> Args,
                                         ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  const SignalProto *Proto = nullptr;
  for (const SignalProto &Candidate : SignalProtos) {
    if (Candidate.Name != Callee.getName())
      continue;
    if (matchesProto(*ABI, Candidate, Callee.getFunctionType()) &&
        matchesProto(*ABI, Candidate, CB.getFunctionType())) {
      Proto = &Candidate;
      break;
    }
  }
  if (!Proto)
    return std::nullopt;

  if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
    return Poison;

  // Signal handlers are guest function pointers, which the host callback layer
  // cannot invoke. Keep registration successful and do not deliver signals;
  // this is the same trade-off as llubi's other stubbed host callbacks.
  switch (Proto->Op) {
  case SignalOp::Signal:
    return nullPointer();
  case SignalOp::Sigaction:
  case SignalOp::Sigaltstack:
  case SignalOp::Sigprocmask:
  case SignalOp::Alarm:
    return intResult(0, Exec);
  case SignalOp::Sigemptyset:
  case SignalOp::Sigfillset: {
    if (!checkNonNullPointer(Args[0], Proto->Name, "set", Exec, Ctx))
      return AnyValue::poison();
    std::array<uint8_t, GuestSigSetSize> Bytes;
    Bytes.fill(Proto->Op == SignalOp::Sigfillset ? 0xff : 0);
    if (!storeBytes(Args[0], Bytes, Exec))
      return AnyValue::poison();
    return intResult(0, Exec);
  }
  case SignalOp::Sigaddset:
  case SignalOp::Sigdelset:
  case SignalOp::Sigismember: {
    if (!checkNonNullPointer(Args[0], Proto->Name, "set", Exec, Ctx))
      return AnyValue::poison();
    unsigned Sig = static_cast<unsigned>(Args[1].asInteger().getZExtValue());
    std::optional<CTypeInfo> LongInfo = ABI->getCType(CType::Long);
    if (!LongInfo)
      return std::nullopt;
    std::optional<uint64_t> Byte =
        sigByteIndex(Sig, static_cast<unsigned>(LongInfo->Size),
                     Ctx.getDataLayout().isLittleEndian());
    if (!Byte) {
      setErrno(ErrnoInvalid);
      return intResult(-1, Exec);
    }

    std::optional<std::vector<uint8_t>> Bytes =
        loadBytes(Args[0], GuestSigSetSize, Exec);
    if (!Bytes)
      return AnyValue::poison();
    uint8_t Mask = static_cast<uint8_t>(1u << (Sig - 1) % 8);
    uint8_t &Value = (*Bytes)[*Byte];
    if (Proto->Op == SignalOp::Sigaddset)
      Value |= Mask;
    else if (Proto->Op == SignalOp::Sigdelset)
      Value &= static_cast<uint8_t>(~Mask);
    else
      return intResult((Value & Mask) != 0, Exec);

    if (!storeBytes(Args[0], *Bytes, Exec))
      return AnyValue::poison();
    return intResult(0, Exec);
  }
  }
  llvm_unreachable("unhandled signal function");
}

} // namespace pllvm::ubi
