// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <optional>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#include <vector>

namespace pllvm::ubi {

using llvm::APInt;
using llvm::ArrayRef;
using llvm::CallBase;
using llvm::Function;
using llvm::FunctionType;
using llvm::StringRef;
using llvm::ubi::AnyValue;
using llvm::ubi::ExecutorBase;

namespace {

// Linux struct termios layout:
//
//   unsigned int c_iflag, c_oflag, c_cflag, c_lflag;
//   unsigned char c_line;
//   unsigned char c_cc[32];
//   unsigned int c_ispeed, c_ospeed;
//
// The speed fields are aligned to the alignment of unsigned int, so the
// 32-byte c_cc array is followed by padding up to that alignment. On targets
// whose int is four-byte aligned, the record is 60 bytes; m68k aligns int to
// two bytes, which makes the record 58 bytes.
constexpr uint64_t GuestTermiosSize = 60;
constexpr uint64_t GuestTermiosSizeIntAlign2 = 58;
constexpr uint64_t GuestTermiosNCCS = 32;

// Linux termios flag bits used by cfmakeraw.
constexpr uint32_t GuestIGNBRK = 0x0001;
constexpr uint32_t GuestBRKINT = 0x0002;
constexpr uint32_t GuestPARMRK = 0x0008;
constexpr uint32_t GuestISTRIP = 0x0020;
constexpr uint32_t GuestINLCR = 0x0040;
constexpr uint32_t GuestIGNCR = 0x0080;
constexpr uint32_t GuestICRNL = 0x0100;
constexpr uint32_t GuestIXON = 0x0400;
constexpr uint32_t GuestOPOST = 0x0001;
constexpr uint32_t GuestECHO = 0x0008;
constexpr uint32_t GuestECHONL = 0x0040;
constexpr uint32_t GuestICANON = 0x0002;
constexpr uint32_t GuestISIG = 0x0001;
constexpr uint32_t GuestIEXTEN = 0x8000;
constexpr uint32_t GuestCSIZE = 0x0030;
constexpr uint32_t GuestPARENB = 0x0100;
constexpr uint32_t GuestCS8 = 0x0030;

// Linux c_cc indices used by cfmakeraw.
constexpr size_t GuestVTIME = 5;
constexpr size_t GuestVMIN = 6;

// Linux tcsetattr optional actions, tcflush queue selectors, and tcflow
// actions. These values are part of the Linux ABI and must not be confused
// with host values from a non-Linux libc.
constexpr int GuestTCSANOW = 0;
constexpr int GuestTCSADRAIN = 1;
constexpr int GuestTCSAFLUSH = 2;
constexpr int GuestTCIFLUSH = 0;
constexpr int GuestTCOFLUSH = 1;
constexpr int GuestTCIOFLUSH = 2;
constexpr int GuestTCOOFF = 0;
constexpr int GuestTCOON = 1;
constexpr int GuestTCIOFF = 2;
constexpr int GuestTCION = 3;

// Linux ioctl requests for the glibc/musl struct termios.
constexpr uint64_t LinuxTCGETS = 0x5401;
constexpr uint64_t LinuxTCSETS = 0x5402;
constexpr uint64_t LinuxTCSETSW = 0x5403;
constexpr uint64_t LinuxTCSETSF = 0x5404;

constexpr int ErrnoNotTy = 25;

struct GuestTermiosLayout {
  uint64_t Size = 0;
  uint64_t Align = 1;
  uint64_t IFlag = 0;
  uint64_t OFlag = 0;
  uint64_t CFlag = 0;
  uint64_t LFlag = 0;
  uint64_t Line = 0;
  uint64_t CC = 0;
  uint64_t ISpeed = 0;
  uint64_t OSpeed = 0;
};

struct GuestTermios {
  uint32_t IFlag = 0;
  uint32_t OFlag = 0;
  uint32_t CFlag = 0;
  uint32_t LFlag = 0;
  uint8_t Line = 0;
  std::array<uint8_t, GuestTermiosNCCS> CC{};
  uint32_t ISpeed = 0;
  uint32_t OSpeed = 0;
};

} // namespace

static std::optional<GuestTermiosLayout>
getGuestTermiosLayout(const TargetABI &ABI) {
  std::optional<CTypeInfo> Int = ABI.getCType(CType::Int);
  if (!Int || Int->Size != 4)
    return std::nullopt;
  if (Int->Align != 4 && Int->Align != 2)
    return std::nullopt;

  GuestTermiosLayout Layout;
  Layout.Align = Int->Align;
  Layout.IFlag = 0;
  Layout.OFlag = Layout.IFlag + Int->Size;
  Layout.CFlag = Layout.OFlag + Int->Size;
  Layout.LFlag = Layout.CFlag + Int->Size;
  Layout.Line = Layout.LFlag + Int->Size;
  Layout.CC = Layout.Line + 1;
  Layout.ISpeed = llvm::alignTo(Layout.CC + GuestTermiosNCCS, Int->Align);
  Layout.OSpeed = Layout.ISpeed + Int->Size;
  Layout.Size = llvm::alignTo(Layout.OSpeed + Int->Size, Layout.Align);

  // Besides the total size, pin the offsets that the Linux libc ABI defines
  // for the line discipline byte and the speed fields.
  uint64_t ExpectedSize =
      Int->Align == 4 ? GuestTermiosSize : GuestTermiosSizeIntAlign2;
  uint64_t ExpectedISpeed = Int->Align == 4 ? 52 : 50;
  if (Layout.Size != ExpectedSize || Layout.Line != 16 || Layout.CC != 17 ||
      Layout.ISpeed != ExpectedISpeed ||
      Layout.OSpeed != ExpectedISpeed + Int->Size)
    return std::nullopt;
  return Layout;
}

static uint32_t readU32(ArrayRef<uint8_t> Bytes, uint64_t Offset,
                        bool LittleEndian) {
  if (LittleEndian)
    return static_cast<uint32_t>(Bytes[Offset]) |
           (static_cast<uint32_t>(Bytes[Offset + 1]) << 8) |
           (static_cast<uint32_t>(Bytes[Offset + 2]) << 16) |
           (static_cast<uint32_t>(Bytes[Offset + 3]) << 24);
  return (static_cast<uint32_t>(Bytes[Offset]) << 24) |
         (static_cast<uint32_t>(Bytes[Offset + 1]) << 16) |
         (static_cast<uint32_t>(Bytes[Offset + 2]) << 8) |
         static_cast<uint32_t>(Bytes[Offset + 3]);
}

static void writeU32(llvm::MutableArrayRef<uint8_t> Bytes, uint64_t Offset,
                     uint32_t Value, bool LittleEndian) {
  if (LittleEndian) {
    Bytes[Offset] = static_cast<uint8_t>(Value);
    Bytes[Offset + 1] = static_cast<uint8_t>(Value >> 8);
    Bytes[Offset + 2] = static_cast<uint8_t>(Value >> 16);
    Bytes[Offset + 3] = static_cast<uint8_t>(Value >> 24);
    return;
  }
  Bytes[Offset] = static_cast<uint8_t>(Value >> 24);
  Bytes[Offset + 1] = static_cast<uint8_t>(Value >> 16);
  Bytes[Offset + 2] = static_cast<uint8_t>(Value >> 8);
  Bytes[Offset + 3] = static_cast<uint8_t>(Value);
}

static GuestTermios hostToGuestTermios(const struct termios &Host) {
  GuestTermios Guest;
  Guest.IFlag = static_cast<uint32_t>(Host.c_iflag);
  Guest.OFlag = static_cast<uint32_t>(Host.c_oflag);
  Guest.CFlag = static_cast<uint32_t>(Host.c_cflag);
  Guest.LFlag = static_cast<uint32_t>(Host.c_lflag);
#if defined(__linux__)
  Guest.Line = static_cast<uint8_t>(Host.c_line);
#endif
  constexpr size_t HostNCCS = sizeof(Host.c_cc) / sizeof(Host.c_cc[0]);
  std::memcpy(Guest.CC.data(), Host.c_cc,
              std::min<size_t>(GuestTermiosNCCS, HostNCCS));
  Guest.ISpeed = static_cast<uint32_t>(::cfgetispeed(&Host));
  Guest.OSpeed = static_cast<uint32_t>(::cfgetospeed(&Host));
  return Guest;
}

static bool guestToHostTermios(const GuestTermios &Guest,
                               struct termios &Host) {
  Host.c_iflag = static_cast<tcflag_t>(Guest.IFlag);
  Host.c_oflag = static_cast<tcflag_t>(Guest.OFlag);
  Host.c_cflag = static_cast<tcflag_t>(Guest.CFlag);
  Host.c_lflag = static_cast<tcflag_t>(Guest.LFlag);
#if defined(__linux__)
  Host.c_line = Guest.Line;
#endif
  std::memset(Host.c_cc, 0, sizeof(Host.c_cc));
  constexpr size_t HostNCCS = sizeof(Host.c_cc) / sizeof(Host.c_cc[0]);
  std::memcpy(Host.c_cc, Guest.CC.data(),
              std::min<size_t>(GuestTermiosNCCS, HostNCCS));
  if (::cfsetispeed(&Host, static_cast<speed_t>(Guest.ISpeed)) != 0)
    return false;
  if (::cfsetospeed(&Host, static_cast<speed_t>(Guest.OSpeed)) != 0)
    return false;
  return true;
}

std::optional<AnyValue> Libc::callTermios(Function &Callee, CallBase &CB,
                                          ArrayRef<AnyValue> Args,
                                          ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  StringRef Name = Callee.getName();
  FunctionType *FT = CB.getFunctionType();

  auto Matches = [&](CType Return, ArrayRef<CType> Params) {
    if (!ABI->matches(Return, FT->getReturnType()))
      return false;
    if (FT->isVarArg() || FT->getNumParams() != Params.size())
      return false;
    for (unsigned I = 0; I != Params.size(); ++I)
      if (!ABI->matches(Params[I], FT->getParamType(I)))
        return false;
    return true;
  };

  enum class Op {
    TcGetAttr,
    TcSetAttr,
    TcDrain,
    TcFlow,
    TcFlush,
    TcGetPgrp,
    TcSetPgrp,
    CfGetISpeed,
    CfGetOSpeed,
    CfSetISpeed,
    CfSetOSpeed,
    CfMakeRaw,
    Ioctl,
  };

  std::optional<Op> Operation;
  if (Name == "tcgetattr" && Matches(CType::Int, {CType::Int, CType::Ptr}))
    Operation = Op::TcGetAttr;
  else if (Name == "tcsetattr" &&
           Matches(CType::Int, {CType::Int, CType::Int, CType::Ptr}))
    Operation = Op::TcSetAttr;
  else if (Name == "tcdrain" && Matches(CType::Int, {CType::Int}))
    Operation = Op::TcDrain;
  else if (Name == "tcflow" && Matches(CType::Int, {CType::Int, CType::Int}))
    Operation = Op::TcFlow;
  else if (Name == "tcflush" && Matches(CType::Int, {CType::Int, CType::Int}))
    Operation = Op::TcFlush;
  else if (Name == "tcgetpgrp" && Matches(CType::Int, {CType::Int}))
    Operation = Op::TcGetPgrp;
  else if (Name == "tcsetpgrp" && Matches(CType::Int, {CType::Int, CType::Int}))
    Operation = Op::TcSetPgrp;
  else if (Name == "cfgetispeed" && Matches(CType::Int, {CType::Ptr}))
    Operation = Op::CfGetISpeed;
  else if (Name == "cfgetospeed" && Matches(CType::Int, {CType::Ptr}))
    Operation = Op::CfGetOSpeed;
  else if (Name == "cfsetispeed" &&
           Matches(CType::Int, {CType::Ptr, CType::Int}))
    Operation = Op::CfSetISpeed;
  else if (Name == "cfsetospeed" &&
           Matches(CType::Int, {CType::Ptr, CType::Int}))
    Operation = Op::CfSetOSpeed;
  else if (Name == "cfmakeraw" && Matches(CType::Void, {CType::Ptr}))
    Operation = Op::CfMakeRaw;
  else if (Name == "ioctl" && FT->isVarArg() && FT->getNumParams() == 2 &&
           ABI->matches(CType::Int, FT->getReturnType()) &&
           ABI->matches(CType::Int, FT->getParamType(0)) &&
           (ABI->matches(CType::Int, FT->getParamType(1)) ||
            ABI->matches(CType::Long, FT->getParamType(1))))
    Operation = Op::Ioctl;

  if (!Operation)
    return std::nullopt;

  // The shim implements the Linux struct termios ABI. Other guest targets have
  // a different layout and would silently misinterpret the guest memory.
  llvm::Triple T(Ctx.getModule().getTargetTriple());
  if (T.getArch() == llvm::Triple::UnknownArch)
    T = llvm::Triple(llvm::sys::getDefaultTargetTriple());
  if (!T.isOSLinux())
    return std::nullopt;

  for (const AnyValue &Arg : Args)
    if (Arg.isPoison())
      return AnyValue::poison();

  std::optional<GuestTermiosLayout> Layout = getGuestTermiosLayout(*ABI);
  if (!Layout) {
    Exec.reportError() << "termios: unsupported target ABI.";
    return AnyValue::poison();
  }
  const GuestTermiosLayout &L = *Layout;
  const bool LittleEndian = ABI->isLittleEndian();

  auto IntResult = [&](int64_t Value) {
    return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(Value),
                          /*isSigned=*/true));
  };

  auto LoadTermios = [&](const AnyValue &Ptr) -> std::optional<GuestTermios> {
    std::optional<std::vector<uint8_t>> Bytes = loadBytes(Ptr, L.Size, Exec);
    if (!Bytes)
      return std::nullopt;
    GuestTermios Guest;
    Guest.IFlag = readU32(*Bytes, L.IFlag, LittleEndian);
    Guest.OFlag = readU32(*Bytes, L.OFlag, LittleEndian);
    Guest.CFlag = readU32(*Bytes, L.CFlag, LittleEndian);
    Guest.LFlag = readU32(*Bytes, L.LFlag, LittleEndian);
    Guest.Line = (*Bytes)[L.Line];
    std::memcpy(Guest.CC.data(), Bytes->data() + L.CC, GuestTermiosNCCS);
    Guest.ISpeed = readU32(*Bytes, L.ISpeed, LittleEndian);
    Guest.OSpeed = readU32(*Bytes, L.OSpeed, LittleEndian);
    return Guest;
  };

  auto StoreTermios = [&](const AnyValue &Ptr, const GuestTermios &Guest) {
    std::vector<uint8_t> Bytes(L.Size, 0);
    writeU32(llvm::MutableArrayRef<uint8_t>(Bytes), L.IFlag, Guest.IFlag,
             LittleEndian);
    writeU32(llvm::MutableArrayRef<uint8_t>(Bytes), L.OFlag, Guest.OFlag,
             LittleEndian);
    writeU32(llvm::MutableArrayRef<uint8_t>(Bytes), L.CFlag, Guest.CFlag,
             LittleEndian);
    writeU32(llvm::MutableArrayRef<uint8_t>(Bytes), L.LFlag, Guest.LFlag,
             LittleEndian);
    Bytes[L.Line] = Guest.Line;
    std::memcpy(Bytes.data() + L.CC, Guest.CC.data(), GuestTermiosNCCS);
    writeU32(llvm::MutableArrayRef<uint8_t>(Bytes), L.ISpeed, Guest.ISpeed,
             LittleEndian);
    writeU32(llvm::MutableArrayRef<uint8_t>(Bytes), L.OSpeed, Guest.OSpeed,
             LittleEndian);
    return storeBytes(Ptr, Bytes, Exec);
  };

  auto TcGetAttr = [&](int HostFd,
                       const AnyValue &Ptr) -> std::optional<AnyValue> {
    struct termios Host{};
    errno = 0;
    if (::tcgetattr(HostFd, &Host) < 0) {
      setErrno(errno);
      return IntResult(-1);
    }
    if (!StoreTermios(Ptr, hostToGuestTermios(Host)))
      return AnyValue::poison();
    return IntResult(0);
  };

  auto TcSetAttr = [&](int HostFd, int HostAction,
                       const AnyValue &Ptr) -> std::optional<AnyValue> {
    std::optional<GuestTermios> Guest = LoadTermios(Ptr);
    if (!Guest)
      return AnyValue::poison();
    struct termios Host{};
    if (!guestToHostTermios(*Guest, Host)) {
      setErrno(ErrnoInvalid);
      return IntResult(-1);
    }
    errno = 0;
    if (::tcsetattr(HostFd, HostAction, &Host) < 0) {
      setErrno(errno);
      return IntResult(-1);
    }
    return IntResult(0);
  };

  auto GuestFd = [&](unsigned Index) {
    return static_cast<int>(Args[Index].asInteger().getSExtValue());
  };

  switch (*Operation) {
  case Op::TcGetAttr: {
    if (!checkNonNullPointer(Args[1], "tcgetattr", "termios", Exec, Ctx))
      return AnyValue::poison();
    std::optional<int> HostFd = getHostFd(GuestFd(0), Exec);
    if (!HostFd)
      return IntResult(-1);
    return TcGetAttr(*HostFd, Args[1]);
  }
  case Op::TcSetAttr: {
    int Action;
    switch (GuestFd(1)) {
    case GuestTCSANOW:
      Action = TCSANOW;
      break;
    case GuestTCSADRAIN:
      Action = TCSADRAIN;
      break;
    case GuestTCSAFLUSH:
      Action = TCSAFLUSH;
      break;
    default:
      setErrno(ErrnoInvalid);
      return IntResult(-1);
    }
    if (!checkNonNullPointer(Args[2], "tcsetattr", "termios", Exec, Ctx))
      return AnyValue::poison();
    std::optional<int> HostFd = getHostFd(GuestFd(0), Exec);
    if (!HostFd)
      return IntResult(-1);
    return TcSetAttr(*HostFd, Action, Args[2]);
  }
  case Op::TcDrain: {
    std::optional<int> HostFd = getHostFd(GuestFd(0), Exec);
    if (!HostFd)
      return IntResult(-1);
    errno = 0;
    if (::tcdrain(*HostFd) < 0) {
      setErrno(errno);
      return IntResult(-1);
    }
    return IntResult(0);
  }
  case Op::TcFlow: {
    int HostAction;
    switch (GuestFd(1)) {
    case GuestTCOOFF:
      HostAction = TCOOFF;
      break;
    case GuestTCOON:
      HostAction = TCOON;
      break;
    case GuestTCIOFF:
      HostAction = TCIOFF;
      break;
    case GuestTCION:
      HostAction = TCION;
      break;
    default:
      setErrno(ErrnoInvalid);
      return IntResult(-1);
    }
    std::optional<int> HostFd = getHostFd(GuestFd(0), Exec);
    if (!HostFd)
      return IntResult(-1);
    errno = 0;
    if (::tcflow(*HostFd, HostAction) < 0) {
      setErrno(errno);
      return IntResult(-1);
    }
    return IntResult(0);
  }
  case Op::TcFlush: {
    int HostSelector;
    switch (GuestFd(1)) {
    case GuestTCIFLUSH:
      HostSelector = TCIFLUSH;
      break;
    case GuestTCOFLUSH:
      HostSelector = TCOFLUSH;
      break;
    case GuestTCIOFLUSH:
      HostSelector = TCIOFLUSH;
      break;
    default:
      setErrno(ErrnoInvalid);
      return IntResult(-1);
    }
    std::optional<int> HostFd = getHostFd(GuestFd(0), Exec);
    if (!HostFd)
      return IntResult(-1);
    errno = 0;
    if (::tcflush(*HostFd, HostSelector) < 0) {
      setErrno(errno);
      return IntResult(-1);
    }
    return IntResult(0);
  }
  case Op::TcGetPgrp: {
    std::optional<int> HostFd = getHostFd(GuestFd(0), Exec);
    if (!HostFd)
      return IntResult(-1);
    errno = 0;
    pid_t Pgrp = ::tcgetpgrp(*HostFd);
    if (Pgrp < 0) {
      setErrno(errno);
      return IntResult(-1);
    }
    return IntResult(Pgrp);
  }
  case Op::TcSetPgrp: {
    std::optional<int> HostFd = getHostFd(GuestFd(0), Exec);
    if (!HostFd)
      return IntResult(-1);
    pid_t Pgrp = static_cast<pid_t>(GuestFd(1));
    errno = 0;
    if (::tcsetpgrp(*HostFd, Pgrp) < 0) {
      setErrno(errno);
      return IntResult(-1);
    }
    return IntResult(0);
  }
  case Op::CfGetISpeed: {
    if (!checkNonNullPointer(Args[0], "cfgetispeed", "termios", Exec, Ctx))
      return AnyValue::poison();
    std::optional<GuestTermios> Guest = LoadTermios(Args[0]);
    if (!Guest)
      return AnyValue::poison();
    return AnyValue(APInt(Exec.getIntSize(), Guest->ISpeed));
  }
  case Op::CfGetOSpeed: {
    if (!checkNonNullPointer(Args[0], "cfgetospeed", "termios", Exec, Ctx))
      return AnyValue::poison();
    std::optional<GuestTermios> Guest = LoadTermios(Args[0]);
    if (!Guest)
      return AnyValue::poison();
    return AnyValue(APInt(Exec.getIntSize(), Guest->OSpeed));
  }
  case Op::CfSetISpeed: {
    if (!checkNonNullPointer(Args[0], "cfsetispeed", "termios", Exec, Ctx))
      return AnyValue::poison();
    std::optional<GuestTermios> Guest = LoadTermios(Args[0]);
    if (!Guest)
      return AnyValue::poison();
    Guest->ISpeed = static_cast<uint32_t>(Args[1].asInteger().getZExtValue());
    if (!StoreTermios(Args[0], *Guest))
      return AnyValue::poison();
    return IntResult(0);
  }
  case Op::CfSetOSpeed: {
    if (!checkNonNullPointer(Args[0], "cfsetospeed", "termios", Exec, Ctx))
      return AnyValue::poison();
    std::optional<GuestTermios> Guest = LoadTermios(Args[0]);
    if (!Guest)
      return AnyValue::poison();
    Guest->OSpeed = static_cast<uint32_t>(Args[1].asInteger().getZExtValue());
    if (!StoreTermios(Args[0], *Guest))
      return AnyValue::poison();
    return IntResult(0);
  }
  case Op::CfMakeRaw: {
    if (!checkNonNullPointer(Args[0], "cfmakeraw", "termios", Exec, Ctx))
      return AnyValue::poison();
    std::optional<GuestTermios> Guest = LoadTermios(Args[0]);
    if (!Guest)
      return AnyValue::poison();
    Guest->IFlag &= ~(GuestIGNBRK | GuestBRKINT | GuestPARMRK | GuestISTRIP |
                      GuestINLCR | GuestIGNCR | GuestICRNL | GuestIXON);
    Guest->OFlag &= ~GuestOPOST;
    Guest->LFlag &=
        ~(GuestECHO | GuestECHONL | GuestICANON | GuestISIG | GuestIEXTEN);
    Guest->CFlag &= ~(GuestCSIZE | GuestPARENB);
    Guest->CFlag |= GuestCS8;
    Guest->CC[GuestVTIME] = 0;
    Guest->CC[GuestVMIN] = 1;
    if (!StoreTermios(Args[0], *Guest))
      return AnyValue::poison();
    return AnyValue();
  }
  case Op::Ioctl: {
    uint64_t Request = Args[1].asInteger().getZExtValue();
    switch (Request) {
    case LinuxTCGETS:
    case LinuxTCSETS:
    case LinuxTCSETSW:
    case LinuxTCSETSF: {
      if (Args.size() < 3) {
        setErrno(ErrnoInvalid);
        return IntResult(-1);
      }
      if (!checkNonNullPointer(Args[2], "ioctl", "termios", Exec, Ctx))
        return AnyValue::poison();
      std::optional<int> HostFd = getHostFd(GuestFd(0), Exec);
      if (!HostFd)
        return IntResult(-1);
      switch (Request) {
      case LinuxTCGETS:
        return TcGetAttr(*HostFd, Args[2]);
      case LinuxTCSETS:
        return TcSetAttr(*HostFd, TCSANOW, Args[2]);
      case LinuxTCSETSW:
        return TcSetAttr(*HostFd, TCSADRAIN, Args[2]);
      case LinuxTCSETSF:
        return TcSetAttr(*HostFd, TCSAFLUSH, Args[2]);
      }
      llvm_unreachable("unhandled termios ioctl request");
    }
    default: {
      std::optional<int> HostFd = getHostFd(GuestFd(0), Exec);
      if (!HostFd)
        return IntResult(-1);
      setErrno(ErrnoNotTy);
      return IntResult(-1);
    }
    }
  }
  }
  llvm_unreachable("unhandled termios operation");
}

} // namespace pllvm::ubi
