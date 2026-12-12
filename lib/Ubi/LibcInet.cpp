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
#include "llvm/IR/Function.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace pllvm::ubi {

using llvm::Align;
using llvm::APInt;
using llvm::ArrayRef;
using llvm::CallBase;
using llvm::DenseMap;
using llvm::Function;
using llvm::FunctionType;
using llvm::IntrusiveRefCntPtr;
using llvm::StringLiteral;
using llvm::StringRef;
using llvm::Triple;
using llvm::Type;
using llvm::ubi::AnyValue;
using llvm::ubi::Context;
using llvm::ubi::ExecutorBase;
using llvm::ubi::MemAllocKind;
using llvm::ubi::MemInitKind;
using llvm::ubi::MemoryObject;

namespace {

enum class InetOp {
  Aton,
  Addr,
  Ntoa,
  Pton,
  Ntop,
  Htonl,
  Htons,
  Ntohl,
  Ntohs,
};

/// Parameter kinds that have no CType spelling. uint16_t is fixed at 16 bits,
/// and inet_ntop takes a socklen_t on POSIX but a size_t on Windows.
enum class InetType { Int, Short, Ptr, SizeOrInt };

struct InetProto {
  StringLiteral Name;
  InetOp Op;
  InetType Return;
  ArrayRef<InetType> Params;
};

static const InetType PtrParams[] = {InetType::Ptr};
static const InetType PtrPtrParams[] = {InetType::Ptr, InetType::Ptr};
static const InetType IntParams[] = {InetType::Int};
static const InetType IntPtrPtrParams[] = {InetType::Int, InetType::Ptr,
                                           InetType::Ptr};
static const InetType NtopParams[] = {InetType::Int, InetType::Ptr,
                                      InetType::Ptr, InetType::SizeOrInt};
static const InetType ShortParams[] = {InetType::Short};

static const InetProto InetProtos[] = {
    {"inet_aton", InetOp::Aton, InetType::Int, PtrPtrParams},
    {"inet_addr", InetOp::Addr, InetType::Int, PtrParams},
    {"inet_ntoa", InetOp::Ntoa, InetType::Ptr, IntParams},
    {"inet_pton", InetOp::Pton, InetType::Int, IntPtrPtrParams},
    {"inet_ntop", InetOp::Ntop, InetType::Ptr, NtopParams},
    {"htonl", InetOp::Htonl, InetType::Int, IntParams},
    {"htons", InetOp::Htons, InetType::Short, ShortParams},
    {"ntohl", InetOp::Ntohl, InetType::Int, IntParams},
    {"ntohs", InetOp::Ntohs, InetType::Short, ShortParams},
};

constexpr uint64_t InetAddrSize = 4;
constexpr uint64_t Inet6AddrSize = 16;
constexpr uint64_t InetNtoaBufferSize = 16;
constexpr uint32_t InAddrNone = 0xFFFFFFFFu;

struct InetState {
  IntrusiveRefCntPtr<MemoryObject> NtoaBuffer;
};

} // namespace

/// IPv4 addresses are handled as raw network-order bytes, so the host and the
/// guest layout only disagree on the interpretation of an integer s_addr.
static InetState &getInetState(Context &Ctx) {
  static DenseMap<const Context *, InetState> States;
  return States[&Ctx];
}

static bool matchesInetType(const TargetABI &ABI, InetType T, Type *Ty) {
  switch (T) {
  case InetType::Int:
    return ABI.matches(CType::Int, Ty);
  case InetType::Short:
    return Ty->isIntegerTy(16);
  case InetType::Ptr:
    return ABI.matches(CType::Ptr, Ty);
  case InetType::SizeOrInt:
    return ABI.matches(CType::SizeT, Ty) || ABI.matches(CType::Int, Ty);
  }
  llvm_unreachable("unknown inet parameter kind");
}

static bool matchesInetProto(const TargetABI &ABI, const InetProto &Proto,
                             FunctionType *FT) {
  if (!matchesInetType(ABI, Proto.Return, FT->getReturnType()))
    return false;
  if (FT->isVarArg() || FT->getNumParams() != Proto.Params.size())
    return false;
  for (auto [I, Param] : llvm::enumerate(Proto.Params))
    if (!matchesInetType(ABI, Param, FT->getParamType(I)))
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

/// Parse the historical inet_aton syntax: one to four dot-separated parts in
/// decimal, octal, or hexadecimal. The result is in host byte order.
static bool parseIPv4(StringRef Text, uint32_t &Value) {
  llvm::SmallVector<uint32_t, 4> Parts;
  size_t Pos = 0;
  while (true) {
    unsigned Base = 10;
    bool HasDigit = false;
    if (Pos < Text.size() && Text[Pos] == '0') {
      ++Pos;
      HasDigit = true;
      if (Pos < Text.size() && (Text[Pos] == 'x' || Text[Pos] == 'X')) {
        Base = 16;
        ++Pos;
        HasDigit = false;
      } else {
        Base = 8;
      }
    }

    uint64_t Accum = 0;
    while (Pos < Text.size()) {
      char C = Text[Pos];
      unsigned Digit;
      if (C >= '0' && C <= '9')
        Digit = C - '0';
      else if (Base == 16 && C >= 'a' && C <= 'f')
        Digit = C - 'a' + 10;
      else if (Base == 16 && C >= 'A' && C <= 'F')
        Digit = C - 'A' + 10;
      else
        break;
      if (Digit >= Base)
        return false;
      if (Accum > (0xFFFFFFFFull - Digit) / Base)
        return false;
      Accum = Accum * Base + Digit;
      HasDigit = true;
      ++Pos;
    }
    if (!HasDigit)
      return false;

    Parts.push_back(static_cast<uint32_t>(Accum));
    if (Parts.size() > 4)
      return false;
    if (Pos == Text.size())
      break;
    if (Text[Pos] != '.')
      return false;
    ++Pos;
    if (Pos == Text.size())
      return false;
  }

  switch (Parts.size()) {
  case 1:
    Value = Parts[0];
    return true;
  case 2:
    if (Parts[0] > 0xFF || Parts[1] > 0xFFFFFF)
      return false;
    Value = (Parts[0] << 24) | Parts[1];
    return true;
  case 3:
    if (Parts[0] > 0xFF || Parts[1] > 0xFF || Parts[2] > 0xFFFF)
      return false;
    Value = (Parts[0] << 24) | (Parts[1] << 16) | Parts[2];
    return true;
  case 4:
    for (uint32_t Part : Parts)
      if (Part > 0xFF)
        return false;
    Value = (Parts[0] << 24) | (Parts[1] << 16) | (Parts[2] << 8) | Parts[3];
    return true;
  default:
    return false;
  }
}

/// Return the network-order bytes of an address in host byte order.
static std::array<uint8_t, 4> toNetworkBytes(uint32_t Value) {
  return {static_cast<uint8_t>(Value >> 24), static_cast<uint8_t>(Value >> 16),
          static_cast<uint8_t>(Value >> 8), static_cast<uint8_t>(Value)};
}

/// Return the bytes that an s_addr value has in guest memory.
static std::array<uint8_t, 4> toTargetBytes(uint32_t Value, bool LittleEndian) {
  if (LittleEndian)
    return {static_cast<uint8_t>(Value), static_cast<uint8_t>(Value >> 8),
            static_cast<uint8_t>(Value >> 16),
            static_cast<uint8_t>(Value >> 24)};
  return toNetworkBytes(Value);
}

static int getGuestInet6Family(const Context &Ctx) {
  Triple T = Ctx.getTargetTriple();
  if (T.getArch() == Triple::UnknownArch)
    T = Triple(llvm::sys::getDefaultTargetTriple());
  if (T.isOSWindows())
    return 23;
  if (T.isOSDarwin())
    return 30;
  if (T.isOSFreeBSD() || T.isOSDragonFly())
    return 28;
  if (T.isOSNetBSD() || T.isOSOpenBSD())
    return 24;
  if (T.isOSSolaris())
    return 26;
  return 10;
}

/// Map the guest's address-family constant to the host family. AF_INET is 2
/// on every target pllvm models; AF_INET6 differs between operating systems.
static std::optional<int> getHostFamily(const Context &Ctx, int GuestFamily) {
  if (GuestFamily == 2)
    return AF_INET;
  if (GuestFamily == getGuestInet6Family(Ctx))
    return AF_INET6;
  return std::nullopt;
}

#if defined(_WIN32)
static int hostInetPton(int Family, const char *Src, void *Dst) {
  return ::InetPtonA(Family, Src, Dst);
}

static const char *hostInetNtop(int Family, const void *Src, char *Dst,
                                size_t Size) {
  return ::InetNtopA(Family, Src, Dst, static_cast<DWORD>(Size));
}

static int getInetHostError() {
  switch (::WSAGetLastError()) {
  case WSAEAFNOSUPPORT:
    return EAFNOSUPPORT;
  case WSAENOSPC:
    return ENOSPC;
  default:
    return EINVAL;
  }
}
#else
static int hostInetPton(int Family, const char *Src, void *Dst) {
  return ::inet_pton(Family, Src, Dst);
}

static const char *hostInetNtop(int Family, const void *Src, char *Dst,
                                size_t Size) {
  return ::inet_ntop(Family, Src, Dst, Size);
}

static int getInetHostError() { return errno != 0 ? errno : EINVAL; }
#endif

std::optional<AnyValue> Libc::callInet(Function &Callee, CallBase &CB,
                                       ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  (void)CB;

  const InetProto *Proto = nullptr;
  for (const InetProto &Candidate : InetProtos)
    if (Candidate.Name == Callee.getName()) {
      Proto = &Candidate;
      break;
    }
  if (!Proto || !ABI)
    return std::nullopt;

  if (!matchesInetProto(*ABI, *Proto, Callee.getFunctionType()))
    return std::nullopt;

  if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
    return Poison;

  std::optional<CTypeInfo> IntInfo = ABI->getCType(CType::Int);
  if (!IntInfo) {
    Exec.reportError() << Callee.getName() << ": unsupported target ABI.";
    return AnyValue::poison();
  }
  unsigned IntBits = static_cast<unsigned>(IntInfo->Size * 8);

  auto IntResult = [&](int64_t Value) {
    return AnyValue(
        APInt(IntBits, static_cast<uint64_t>(Value), /*isSigned=*/true));
  };

  switch (Proto->Op) {
  case InetOp::Aton: {
    if (!checkNonNullPointer(Args[0], "inet_aton", "string", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "inet_aton", "address", Exec, Ctx))
      return AnyValue::poison();
    std::optional<std::string> Text = Exec.readCString(Args[0].asPointer());
    if (!Text)
      return AnyValue::poison();
    uint32_t Value;
    if (!parseIPv4(*Text, Value))
      return IntResult(0);
    if (!storeBytes(Args[1], toNetworkBytes(Value), Exec))
      return AnyValue::poison();
    return IntResult(1);
  }
  case InetOp::Addr: {
    if (!checkNonNullPointer(Args[0], "inet_addr", "string", Exec, Ctx))
      return AnyValue::poison();
    std::optional<std::string> Text = Exec.readCString(Args[0].asPointer());
    if (!Text)
      return AnyValue::poison();
    uint32_t Value;
    if (!parseIPv4(*Text, Value))
      Value = InAddrNone;
    else if (ABI->isLittleEndian())
      Value = llvm::byteswap(Value);
    return AnyValue(APInt(IntBits, Value));
  }
  case InetOp::Ntoa: {
    uint32_t Value = static_cast<uint32_t>(Args[0].asInteger().getZExtValue());
    std::array<uint8_t, 4> Bytes = toTargetBytes(Value, ABI->isLittleEndian());
    struct in_addr Host;
    std::memcpy(&Host, Bytes.data(), Bytes.size());
    const char *Str = ::inet_ntoa(Host);
    if (!Str) {
      Exec.reportError() << "inet_ntoa: host conversion failed.";
      return AnyValue::poison();
    }

    InetState &State = getInetState(Ctx);
    if (!State.NtoaBuffer) {
      auto Obj = Ctx.allocate(InetNtoaBufferSize, 1, "inet_ntoa", 0,
                              MemInitKind::Uninitialized, MemAllocKind::Global);
      if (!Obj) {
        setErrno(ErrnoNoMem);
        return nullPointer();
      }
      State.NtoaBuffer = std::move(Obj);
    }
    uint64_t Length = std::strlen(Str) + 1;
    Ctx.storeRawBytes(*State.NtoaBuffer, 0, Str, Length);
    return AnyValue(Ctx.deriveFromMemoryObject(State.NtoaBuffer));
  }
  case InetOp::Pton: {
    int GuestFamily = static_cast<int>(Args[0].asInteger().getSExtValue());
    std::optional<int> Family = getHostFamily(Ctx, GuestFamily);
    if (!Family) {
      setErrno(EAFNOSUPPORT);
      return IntResult(-1);
    }

    if (!checkNonNullPointer(Args[1], "inet_pton", "src", Exec, Ctx) ||
        !checkNonNullPointer(Args[2], "inet_pton", "dst", Exec, Ctx))
      return AnyValue::poison();

    uint64_t Size = *Family == AF_INET ? InetAddrSize : Inet6AddrSize;
    if (!Exec.verifyMemAccess(Args[2].asPointer(), Size, Align(1),
                              /*IsStore=*/true)
             .first)
      return AnyValue::poison();

    std::optional<std::string> Text = Exec.readCString(Args[1].asPointer());
    if (!Text)
      return AnyValue::poison();

    uint8_t Buffer[Inet6AddrSize] = {};
    errno = 0;
    int Result = hostInetPton(*Family, Text->c_str(), Buffer);
    if (Result < 0) {
      setErrno(getInetHostError());
      return IntResult(-1);
    }
    if (Result == 0)
      return IntResult(0);
    if (!storeBytes(Args[2], ArrayRef<uint8_t>(Buffer, Size), Exec))
      return AnyValue::poison();
    return IntResult(1);
  }
  case InetOp::Ntop: {
    int GuestFamily = static_cast<int>(Args[0].asInteger().getSExtValue());
    std::optional<int> Family = getHostFamily(Ctx, GuestFamily);
    if (!Family) {
      setErrno(EAFNOSUPPORT);
      return nullPointer();
    }

    if (!checkNonNullPointer(Args[1], "inet_ntop", "src", Exec, Ctx) ||
        !checkNonNullPointer(Args[2], "inet_ntop", "dst", Exec, Ctx))
      return AnyValue::poison();

    uint64_t Size = *Family == AF_INET ? InetAddrSize : Inet6AddrSize;
    std::optional<std::vector<uint8_t>> Source = loadBytes(Args[1], Size, Exec);
    if (!Source)
      return AnyValue::poison();

    uint64_t GuestSize = Args[3].asInteger().getZExtValue();
    size_t HostSize =
        static_cast<size_t>(std::min<uint64_t>(GuestSize, INET6_ADDRSTRLEN));
    if (HostSize != 0 &&
        !Exec.verifyMemAccess(Args[2].asPointer(), HostSize, Align(1),
                              /*IsStore=*/true)
             .first)
      return AnyValue::poison();

    char Buffer[INET6_ADDRSTRLEN];
    errno = 0;
    const char *Result =
        hostInetNtop(*Family, Source->data(), Buffer, HostSize);
    if (!Result) {
      setErrno(getInetHostError());
      return nullPointer();
    }

    uint64_t Length = std::strlen(Buffer) + 1;
    if (!storeBytes(Args[2],
                    ArrayRef<uint8_t>(reinterpret_cast<const uint8_t *>(Buffer),
                                      Length),
                    Exec))
      return AnyValue::poison();
    return Args[2];
  }
  case InetOp::Htonl:
  case InetOp::Ntohl:
  case InetOp::Htons:
  case InetOp::Ntohs: {
    APInt Value = Args[0].asInteger();
    if (ABI->isLittleEndian())
      Value = Value.byteSwap();
    return AnyValue(std::move(Value));
  }
  }
  llvm_unreachable("unhandled inet function");
}

} // namespace pllvm::ubi
