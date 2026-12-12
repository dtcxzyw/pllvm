// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <netdb.h>
#include <netinet/in.h>
#include <optional>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pllvm::ubi {

using llvm::APInt;
using llvm::ArrayRef;
using llvm::IntrusiveRefCntPtr;
using llvm::MutableArrayRef;
using llvm::StringRef;
using llvm::Type;
using llvm::ubi::AnyValue;
using llvm::ubi::ExecutorBase;
using llvm::ubi::MemAllocKind;
using llvm::ubi::MemInitKind;
using llvm::ubi::MemoryObject;
using llvm::ubi::MemoryObjectState;

namespace {

enum class TargetOS { Linux, Darwin, Windows };

enum class AddressFamily { Unspec, Unix, Inet, Inet6 };

enum class SocketCall {
  Socket,
  SocketPair,
  Bind,
  Connect,
  Listen,
  Accept,
  Accept4,
  Shutdown,
  Send,
  Recv,
  SendTo,
  RecvFrom,
  GetSockName,
  GetPeerName,
  GetSockOpt,
  SetSockOpt,
  GetAddrInfo,
  FreeAddrInfo,
  GaiStrError,
};

enum class GaiError {
  BadFlags,
  AddrFamily,
  Again,
  Fail,
  Family,
  Memory,
  NoData,
  NoName,
  Service,
  SockType,
  System,
  Overflow,
};

/// The layout of the guest's sockaddr records. Linux and Windows use a
/// 16-bit family field, while Darwin and the BSDs prefix every record with a
/// length byte and use an 8-bit family field.
struct SockAddrLayout {
  unsigned FamilyOffset;
  unsigned FamilySize;
  bool HasLength;
  unsigned UnixPathOffset;
  unsigned UnixPathCapacity;
  unsigned InetSize;
  unsigned Inet6Size;
  unsigned UnixSize;
};

struct AddrInfoLayout {
  uint64_t FlagsOffset;
  uint64_t FamilyOffset;
  uint64_t SockTypeOffset;
  uint64_t ProtocolOffset;
  uint64_t AddrLenOffset;
  uint64_t AddrOffset;
  uint64_t CanonNameOffset;
  uint64_t NextOffset;
  unsigned AddrLenSize;
  uint64_t Size;
};

} // namespace

static TargetOS getTargetOS(const llvm::Module &M) {
  llvm::Triple T(M.getTargetTriple());
  if (T.getArch() == llvm::Triple::UnknownArch)
    T = llvm::Triple(llvm::sys::getDefaultTargetTriple());
  if (T.isOSDarwin())
    return TargetOS::Darwin;
  if (T.isOSWindows())
    return TargetOS::Windows;
  return TargetOS::Linux;
}

static SockAddrLayout getSockAddrLayout(TargetOS OS) {
  if (OS == TargetOS::Darwin)
    return SockAddrLayout{
        /*FamilyOffset=*/1,       /*FamilySize=*/1,
        /*HasLength=*/true,       /*UnixPathOffset=*/2,
        /*UnixPathCapacity=*/104, /*InetSize=*/16,
        /*Inet6Size=*/28,         /*UnixSize=*/106};
  return SockAddrLayout{
      /*FamilyOffset=*/0,       /*FamilySize=*/2,
      /*HasLength=*/false,      /*UnixPathOffset=*/2,
      /*UnixPathCapacity=*/108, /*InetSize=*/16,
      /*Inet6Size=*/28,         /*UnixSize=*/110};
}

static AddrInfoLayout getAddrInfoLayout(TargetOS OS, uint64_t PtrSize,
                                        uint64_t PtrAlign) {
  AddrInfoLayout L{};
  L.FlagsOffset = 0;
  L.FamilyOffset = 4;
  L.SockTypeOffset = 8;
  L.ProtocolOffset = 12;
  L.AddrLenOffset = 16;
  L.AddrLenSize = OS == TargetOS::Windows ? PtrSize : 4;

  uint64_t PtrOffset = llvm::alignTo(L.AddrLenOffset + L.AddrLenSize, PtrAlign);
  if (OS == TargetOS::Darwin || OS == TargetOS::Windows) {
    L.CanonNameOffset = PtrOffset;
    L.AddrOffset = PtrOffset + PtrSize;
  } else {
    L.AddrOffset = PtrOffset;
    L.CanonNameOffset = PtrOffset + PtrSize;
  }
  L.NextOffset = PtrOffset + 2 * PtrSize;
  L.Size = llvm::alignTo(L.NextOffset + PtrSize, PtrAlign);
  return L;
}

static std::optional<AddressFamily> getGuestAddressFamily(TargetOS OS,
                                                          int Family) {
  if (Family == 0)
    return AddressFamily::Unspec;
  if (Family == 1)
    return AddressFamily::Unix;
  if (Family == 2)
    return AddressFamily::Inet;
  int Inet6 = OS == TargetOS::Linux ? 10 : OS == TargetOS::Darwin ? 30 : 23;
  if (Family == Inet6)
    return AddressFamily::Inet6;
  return std::nullopt;
}

static int getGuestFamilyValue(TargetOS OS, AddressFamily Family) {
  switch (Family) {
  case AddressFamily::Unspec:
    return 0;
  case AddressFamily::Unix:
    return 1;
  case AddressFamily::Inet:
    return 2;
  case AddressFamily::Inet6:
    return OS == TargetOS::Linux ? 10 : OS == TargetOS::Darwin ? 30 : 23;
  }
  llvm_unreachable("unknown address family");
}

static std::optional<AddressFamily> getHostAddressFamily(int Family) {
  if (Family == AF_UNSPEC)
    return AddressFamily::Unspec;
  if (Family == AF_UNIX)
    return AddressFamily::Unix;
  if (Family == AF_INET)
    return AddressFamily::Inet;
  if (Family == AF_INET6)
    return AddressFamily::Inet6;
  return std::nullopt;
}

static int getHostFamily(AddressFamily Family) {
  switch (Family) {
  case AddressFamily::Unspec:
    return AF_UNSPEC;
  case AddressFamily::Unix:
    return AF_UNIX;
  case AddressFamily::Inet:
    return AF_INET;
  case AddressFamily::Inet6:
    return AF_INET6;
  }
  llvm_unreachable("unknown address family");
}

static uint16_t readU16(ArrayRef<uint8_t> Bytes, uint64_t Offset,
                        bool LittleEndian) {
  assert(Offset + 2 <= Bytes.size() && "short 16-bit field");
  if (LittleEndian)
    return static_cast<uint16_t>(
        Bytes[Offset] | (static_cast<uint16_t>(Bytes[Offset + 1]) << 8));
  return static_cast<uint16_t>((static_cast<uint16_t>(Bytes[Offset]) << 8) |
                               Bytes[Offset + 1]);
}

static uint32_t readU32(ArrayRef<uint8_t> Bytes, uint64_t Offset,
                        bool LittleEndian) {
  assert(Offset + 4 <= Bytes.size() && "short 32-bit field");
  uint32_t Result = 0;
  if (LittleEndian) {
    for (unsigned I = 0; I != 4; ++I)
      Result |= static_cast<uint32_t>(Bytes[Offset + I]) << (8 * I);
  } else {
    for (unsigned I = 0; I != 4; ++I)
      Result = (Result << 8) | Bytes[Offset + I];
  }
  return Result;
}

static void writeU16(MutableArrayRef<uint8_t> Bytes, uint64_t Offset,
                     uint16_t Value, bool LittleEndian) {
  assert(Offset + 2 <= Bytes.size() && "short 16-bit field");
  if (LittleEndian) {
    Bytes[Offset] = static_cast<uint8_t>(Value);
    Bytes[Offset + 1] = static_cast<uint8_t>(Value >> 8);
  } else {
    Bytes[Offset] = static_cast<uint8_t>(Value >> 8);
    Bytes[Offset + 1] = static_cast<uint8_t>(Value);
  }
}

static void writeU32(MutableArrayRef<uint8_t> Bytes, uint64_t Offset,
                     uint32_t Value, bool LittleEndian) {
  assert(Offset + 4 <= Bytes.size() && "short 32-bit field");
  if (LittleEndian) {
    for (unsigned I = 0; I != 4; ++I)
      Bytes[Offset + I] = static_cast<uint8_t>(Value >> (8 * I));
  } else {
    for (unsigned I = 0; I != 4; ++I)
      Bytes[Offset + I] = static_cast<uint8_t>(Value >> (8 * (3 - I)));
  }
}

static uint64_t readGuestFamily(ArrayRef<uint8_t> Bytes,
                                const SockAddrLayout &Layout,
                                bool LittleEndian) {
  if (Layout.FamilySize == 1)
    return Bytes[Layout.FamilyOffset];
  return readU16(Bytes, Layout.FamilyOffset, LittleEndian);
}

static void writeGuestFamily(MutableArrayRef<uint8_t> Bytes,
                             const SockAddrLayout &Layout, int Family,
                             bool LittleEndian) {
  if (Layout.FamilySize == 1)
    Bytes[Layout.FamilyOffset] = static_cast<uint8_t>(Family);
  else
    writeU16(Bytes, Layout.FamilyOffset, static_cast<uint16_t>(Family),
             LittleEndian);
}

static void setGuestLength(MutableArrayRef<uint8_t> Bytes,
                           const SockAddrLayout &Layout, uint32_t Length) {
  if (Layout.HasLength)
    Bytes[0] = static_cast<uint8_t>(Length);
}

static bool guestToHostSockAddr(ArrayRef<uint8_t> Guest, TargetOS OS,
                                const SockAddrLayout &Layout, bool LittleEndian,
                                sockaddr_storage &Storage, socklen_t &Length,
                                int &Error) {
  if (Guest.size() <
      static_cast<uint64_t>(Layout.FamilyOffset + Layout.FamilySize)) {
    Error = EINVAL;
    return false;
  }

  std::optional<AddressFamily> Family = getGuestAddressFamily(
      OS, static_cast<int>(readGuestFamily(Guest, Layout, LittleEndian)));
  if (!Family) {
    Error = EAFNOSUPPORT;
    return false;
  }

  std::memset(&Storage, 0, sizeof(Storage));
  switch (*Family) {
  case AddressFamily::Unspec: {
    auto *Sa = reinterpret_cast<sockaddr *>(&Storage);
    Sa->sa_family = AF_UNSPEC;
    Length = sizeof(sa_family_t);
    return true;
  }
  case AddressFamily::Unix: {
    if (Guest.size() < Layout.UnixPathOffset) {
      Error = EINVAL;
      return false;
    }
    uint64_t Available = std::min<uint64_t>(Guest.size(), Layout.UnixSize) -
                         Layout.UnixPathOffset;
    uint64_t PathLength =
        std::min<uint64_t>(Available, Layout.UnixPathCapacity);
    auto *Sun = reinterpret_cast<sockaddr_un *>(&Storage);
    Sun->sun_family = AF_UNIX;
    std::memcpy(Sun->sun_path, Guest.data() + Layout.UnixPathOffset,
                static_cast<size_t>(PathLength));
    Length =
        static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + PathLength);
    return true;
  }
  case AddressFamily::Inet: {
    if (Guest.size() < Layout.InetSize) {
      Error = EINVAL;
      return false;
    }
    auto *Sin = reinterpret_cast<sockaddr_in *>(&Storage);
    Sin->sin_family = AF_INET;
    std::memcpy(&Sin->sin_port, Guest.data() + 2, 2);
    std::memcpy(&Sin->sin_addr, Guest.data() + 4, 4);
    Length = sizeof(sockaddr_in);
    return true;
  }
  case AddressFamily::Inet6: {
    if (Guest.size() < Layout.Inet6Size) {
      Error = EINVAL;
      return false;
    }
    auto *Sin6 = reinterpret_cast<sockaddr_in6 *>(&Storage);
    Sin6->sin6_family = AF_INET6;
    std::memcpy(&Sin6->sin6_port, Guest.data() + 2, 2);
    std::memcpy(&Sin6->sin6_flowinfo, Guest.data() + 4, 4);
    std::memcpy(&Sin6->sin6_addr, Guest.data() + 8, 16);
    Sin6->sin6_scope_id = readU32(Guest, 24, LittleEndian);
    Length = sizeof(sockaddr_in6);
    return true;
  }
  }
  llvm_unreachable("unhandled address family");
}

static bool hostToGuestSockAddr(const sockaddr *Host, socklen_t HostLength,
                                TargetOS OS, const SockAddrLayout &Layout,
                                bool LittleEndian, std::vector<uint8_t> &Guest,
                                uint32_t &GuestLength, int &Error) {
  if (HostLength == 0) {
    Guest.clear();
    GuestLength = 0;
    return true;
  }
  if (HostLength < static_cast<socklen_t>(sizeof(sa_family_t))) {
    Error = EINVAL;
    return false;
  }

  std::optional<AddressFamily> Family =
      getHostAddressFamily(static_cast<int>(Host->sa_family));
  if (!Family) {
    Error = EAFNOSUPPORT;
    return false;
  }

  switch (*Family) {
  case AddressFamily::Unspec: {
    GuestLength = Layout.FamilyOffset + Layout.FamilySize;
    Guest.assign(GuestLength, 0);
    writeGuestFamily(Guest, Layout, getGuestFamilyValue(OS, *Family),
                     LittleEndian);
    setGuestLength(Guest, Layout, GuestLength);
    return true;
  }
  case AddressFamily::Unix: {
    uint64_t PathLength = 0;
    if (HostLength > static_cast<socklen_t>(offsetof(sockaddr_un, sun_path)))
      PathLength =
          std::min<uint64_t>(HostLength - offsetof(sockaddr_un, sun_path),
                             Layout.UnixPathCapacity);
    auto *Sun = reinterpret_cast<const sockaddr_un *>(Host);
    GuestLength = Layout.UnixPathOffset + static_cast<uint32_t>(PathLength);
    Guest.assign(Layout.UnixSize, 0);
    std::memcpy(Guest.data() + Layout.UnixPathOffset, Sun->sun_path,
                static_cast<size_t>(PathLength));
    writeGuestFamily(Guest, Layout, getGuestFamilyValue(OS, *Family),
                     LittleEndian);
    setGuestLength(Guest, Layout, GuestLength);
    return true;
  }
  case AddressFamily::Inet: {
    auto *Sin = reinterpret_cast<const sockaddr_in *>(Host);
    Guest.assign(Layout.InetSize, 0);
    GuestLength = Layout.InetSize;
    writeGuestFamily(Guest, Layout, getGuestFamilyValue(OS, *Family),
                     LittleEndian);
    std::memcpy(Guest.data() + 2, &Sin->sin_port, 2);
    std::memcpy(Guest.data() + 4, &Sin->sin_addr, 4);
    setGuestLength(Guest, Layout, GuestLength);
    return true;
  }
  case AddressFamily::Inet6: {
    auto *Sin6 = reinterpret_cast<const sockaddr_in6 *>(Host);
    Guest.assign(Layout.Inet6Size, 0);
    GuestLength = Layout.Inet6Size;
    writeGuestFamily(Guest, Layout, getGuestFamilyValue(OS, *Family),
                     LittleEndian);
    std::memcpy(Guest.data() + 2, &Sin6->sin6_port, 2);
    std::memcpy(Guest.data() + 4, &Sin6->sin6_flowinfo, 4);
    std::memcpy(Guest.data() + 8, &Sin6->sin6_addr, 16);
    writeU32(Guest, 24, Sin6->sin6_scope_id, LittleEndian);
    setGuestLength(Guest, Layout, GuestLength);
    return true;
  }
  }
  llvm_unreachable("unhandled address family");
}

static bool translateSocketOption(TargetOS OS, int Level, int Option,
                                  int &HostLevel, int &HostOption) {
  int GuestLevel = OS == TargetOS::Linux ? 1 : 0xFFFF;
  if (Level != GuestLevel)
    return false;

  int ReuseAddr = OS == TargetOS::Linux ? 2 : 4;
  int KeepAlive = OS == TargetOS::Linux ? 9 : 8;
  int SendBuf = OS == TargetOS::Linux ? 7 : 0x1001;
  int RecvBuf = OS == TargetOS::Linux ? 8 : 0x1002;
  int Error = OS == TargetOS::Linux ? 4 : 0x1007;
  int Type = OS == TargetOS::Linux ? 3 : 0x1008;

  HostLevel = SOL_SOCKET;
  if (Option == ReuseAddr)
    HostOption = SO_REUSEADDR;
  else if (Option == KeepAlive)
    HostOption = SO_KEEPALIVE;
  else if (Option == SendBuf)
    HostOption = SO_SNDBUF;
  else if (Option == RecvBuf)
    HostOption = SO_RCVBUF;
  else if (Option == Error)
    HostOption = SO_ERROR;
  else if (Option == Type)
    HostOption = SO_TYPE;
  else
    return false;
  return true;
}

static bool translateGuestAddrInfoFlags(TargetOS OS, int Guest, int &Host) {
  int Passive = 0x1;
  int CanonName = 0x2;
  int NumericHost = 0x4;
  int NumericService;
  int V4Mapped;
  int All;
  int AddrConfig;
  if (OS == TargetOS::Linux) {
    NumericService = 0x400;
    V4Mapped = 0x8;
    All = 0x10;
    AddrConfig = 0x20;
  } else if (OS == TargetOS::Darwin) {
    NumericService = 0x1000;
    V4Mapped = 0x800;
    All = 0x100;
    AddrConfig = 0x400;
  } else {
    NumericService = 0x8;
    V4Mapped = 0x800;
    All = 0x100;
    AddrConfig = 0x400;
  }

  int Known = Passive | CanonName | NumericHost | NumericService | V4Mapped |
              All | AddrConfig;
  if (Guest & ~Known)
    return false;

  Host = 0;
  if (Guest & Passive)
    Host |= AI_PASSIVE;
  if (Guest & CanonName)
    Host |= AI_CANONNAME;
#ifdef AI_NUMERICHOST
  if (Guest & NumericHost)
    Host |= AI_NUMERICHOST;
#endif
#ifdef AI_NUMERICSERV
  if (Guest & NumericService)
    Host |= AI_NUMERICSERV;
#endif
#ifdef AI_V4MAPPED
  if (Guest & V4Mapped)
    Host |= AI_V4MAPPED;
#endif
#ifdef AI_ALL
  if (Guest & All)
    Host |= AI_ALL;
#endif
#ifdef AI_ADDRCONFIG
  if (Guest & AddrConfig)
    Host |= AI_ADDRCONFIG;
#endif
  return true;
}

static int hostAddrInfoFlagsToGuest(TargetOS OS, int Host) {
  int Passive = 0x1;
  int CanonName = 0x2;
  int NumericHost = 0x4;
  int NumericService;
  int V4Mapped;
  int All;
  int AddrConfig;
  if (OS == TargetOS::Linux) {
    NumericService = 0x400;
    V4Mapped = 0x8;
    All = 0x10;
    AddrConfig = 0x20;
  } else if (OS == TargetOS::Darwin) {
    NumericService = 0x1000;
    V4Mapped = 0x800;
    All = 0x100;
    AddrConfig = 0x400;
  } else {
    NumericService = 0x8;
    V4Mapped = 0x800;
    All = 0x100;
    AddrConfig = 0x400;
  }

  int Guest = 0;
  if (Host & AI_PASSIVE)
    Guest |= Passive;
  if (Host & AI_CANONNAME)
    Guest |= CanonName;
#ifdef AI_NUMERICHOST
  if (Host & AI_NUMERICHOST)
    Guest |= NumericHost;
#endif
#ifdef AI_NUMERICSERV
  if (Host & AI_NUMERICSERV)
    Guest |= NumericService;
#endif
#ifdef AI_V4MAPPED
  if (Host & AI_V4MAPPED)
    Guest |= V4Mapped;
#endif
#ifdef AI_ALL
  if (Host & AI_ALL)
    Guest |= All;
#endif
#ifdef AI_ADDRCONFIG
  if (Host & AI_ADDRCONFIG)
    Guest |= AddrConfig;
#endif
  return Guest;
}

static int guestGaiError(TargetOS OS, GaiError Error) {
  if (OS == TargetOS::Linux) {
    switch (Error) {
    case GaiError::BadFlags:
      return -1;
    case GaiError::AddrFamily:
      return -9;
    case GaiError::Again:
      return -3;
    case GaiError::Fail:
      return -4;
    case GaiError::Family:
      return -6;
    case GaiError::Memory:
      return -10;
    case GaiError::NoData:
      return -5;
    case GaiError::NoName:
      return -2;
    case GaiError::Service:
      return -8;
    case GaiError::SockType:
      return -7;
    case GaiError::System:
      return -11;
    case GaiError::Overflow:
      return -12;
    }
  } else if (OS == TargetOS::Darwin) {
    switch (Error) {
    case GaiError::AddrFamily:
      return 1;
    case GaiError::Again:
      return 2;
    case GaiError::BadFlags:
      return 3;
    case GaiError::Fail:
      return 4;
    case GaiError::Family:
      return 5;
    case GaiError::Memory:
      return 6;
    case GaiError::NoData:
      return 7;
    case GaiError::NoName:
      return 8;
    case GaiError::Service:
      return 9;
    case GaiError::SockType:
      return 10;
    case GaiError::System:
      return 11;
    case GaiError::Overflow:
      return 14;
    }
  } else {
    switch (Error) {
    case GaiError::BadFlags:
      return 10022;
    case GaiError::AddrFamily:
      return 10047;
    case GaiError::Again:
      return 11002;
    case GaiError::Fail:
      return 11003;
    case GaiError::Family:
      return 10047;
    case GaiError::Memory:
      return 8;
    case GaiError::NoData:
      return 11004;
    case GaiError::NoName:
      return 11001;
    case GaiError::Service:
      return 10109;
    case GaiError::SockType:
      return 10044;
    case GaiError::System:
      return -1;
    case GaiError::Overflow:
      return 10055;
    }
  }
  llvm_unreachable("unknown gai error");
}

static std::optional<GaiError> hostGaiToSemantic(int Error) {
#ifdef EAI_BADFLAGS
  if (Error == EAI_BADFLAGS)
    return GaiError::BadFlags;
#endif
#ifdef EAI_ADDRFAMILY
  if (Error == EAI_ADDRFAMILY)
    return GaiError::AddrFamily;
#endif
#ifdef EAI_AGAIN
  if (Error == EAI_AGAIN)
    return GaiError::Again;
#endif
#ifdef EAI_FAIL
  if (Error == EAI_FAIL)
    return GaiError::Fail;
#endif
#ifdef EAI_FAMILY
  if (Error == EAI_FAMILY)
    return GaiError::Family;
#endif
#ifdef EAI_MEMORY
  if (Error == EAI_MEMORY)
    return GaiError::Memory;
#endif
#ifdef EAI_NODATA
  if (Error == EAI_NODATA)
    return GaiError::NoData;
#endif
#ifdef EAI_NONAME
  if (Error == EAI_NONAME)
    return GaiError::NoName;
#endif
#ifdef EAI_SERVICE
  if (Error == EAI_SERVICE)
    return GaiError::Service;
#endif
#ifdef EAI_SOCKTYPE
  if (Error == EAI_SOCKTYPE)
    return GaiError::SockType;
#endif
#ifdef EAI_SYSTEM
  if (Error == EAI_SYSTEM)
    return GaiError::System;
#endif
#ifdef EAI_OVERFLOW
  if (Error == EAI_OVERFLOW)
    return GaiError::Overflow;
#endif
  return std::nullopt;
}

static std::optional<GaiError> guestGaiToSemantic(TargetOS OS, int Error) {
  static constexpr GaiError All[] = {
      GaiError::BadFlags, GaiError::AddrFamily, GaiError::Again,
      GaiError::Fail,     GaiError::Family,     GaiError::Memory,
      GaiError::NoData,   GaiError::NoName,     GaiError::Service,
      GaiError::SockType, GaiError::System,     GaiError::Overflow};
  for (GaiError Candidate : All)
    if (guestGaiError(OS, Candidate) == Error)
      return Candidate;
  return std::nullopt;
}

static int hostGaiError(GaiError Error) {
  switch (Error) {
  case GaiError::BadFlags:
    return EAI_BADFLAGS;
  case GaiError::AddrFamily:
#ifdef EAI_ADDRFAMILY
    return EAI_ADDRFAMILY;
#else
    return EAI_FAMILY;
#endif
  case GaiError::Again:
    return EAI_AGAIN;
  case GaiError::Fail:
    return EAI_FAIL;
  case GaiError::Family:
    return EAI_FAMILY;
  case GaiError::Memory:
    return EAI_MEMORY;
  case GaiError::NoData:
#ifdef EAI_NODATA
    return EAI_NODATA;
#else
    return EAI_NONAME;
#endif
  case GaiError::NoName:
    return EAI_NONAME;
  case GaiError::Service:
    return EAI_SERVICE;
  case GaiError::SockType:
    return EAI_SOCKTYPE;
  case GaiError::System:
#ifdef EAI_SYSTEM
    return EAI_SYSTEM;
#else
    return EAI_FAIL;
#endif
  case GaiError::Overflow:
#ifdef EAI_OVERFLOW
    return EAI_OVERFLOW;
#else
    return EAI_FAIL;
#endif
  }
  llvm_unreachable("unknown gai error");
}

std::optional<llvm::ubi::AnyValue>
Libc::callSocket(llvm::Function &Callee, llvm::CallBase &CB,
                 llvm::ArrayRef<llvm::ubi::AnyValue> Args,
                 llvm::ubi::ExecutorBase &Exec) {
  (void)CB;
  if (!ABI)
    return std::nullopt;

  llvm::FunctionType *FT = Callee.getFunctionType();
  StringRef Name = Callee.getName();

  auto MatchesSignature = [&](CType Return, ArrayRef<CType> Params) {
    if (!ABI->matches(Return, FT->getReturnType()) || FT->isVarArg() ||
        FT->getNumParams() != Params.size())
      return false;
    for (unsigned I = 0; I != Params.size(); ++I)
      if (!ABI->matches(Params[I], FT->getParamType(I)))
        return false;
    return true;
  };

  std::optional<SocketCall> Call;
  if (Name == "socket" &&
      MatchesSignature(CType::Int, {CType::Int, CType::Int, CType::Int}))
    Call = SocketCall::Socket;
  else if (Name == "socketpair" &&
           MatchesSignature(CType::Int,
                            {CType::Int, CType::Int, CType::Int, CType::Ptr}))
    Call = SocketCall::SocketPair;
  else if (Name == "bind" &&
           MatchesSignature(CType::Int, {CType::Int, CType::Ptr, CType::Int}))
    Call = SocketCall::Bind;
  else if (Name == "connect" &&
           MatchesSignature(CType::Int, {CType::Int, CType::Ptr, CType::Int}))
    Call = SocketCall::Connect;
  else if (Name == "listen" &&
           MatchesSignature(CType::Int, {CType::Int, CType::Int}))
    Call = SocketCall::Listen;
  else if (Name == "accept" &&
           MatchesSignature(CType::Int, {CType::Int, CType::Ptr, CType::Ptr}))
    Call = SocketCall::Accept;
  else if (Name == "accept4" &&
           MatchesSignature(CType::Int,
                            {CType::Int, CType::Ptr, CType::Ptr, CType::Int}))
    Call = SocketCall::Accept4;
  else if (Name == "shutdown" &&
           MatchesSignature(CType::Int, {CType::Int, CType::Int}))
    Call = SocketCall::Shutdown;
  else if (Name == "send" &&
           MatchesSignature(CType::SSizeT,
                            {CType::Int, CType::Ptr, CType::SizeT, CType::Int}))
    Call = SocketCall::Send;
  else if (Name == "recv" &&
           MatchesSignature(CType::SSizeT,
                            {CType::Int, CType::Ptr, CType::SizeT, CType::Int}))
    Call = SocketCall::Recv;
  else if (Name == "sendto" &&
           MatchesSignature(CType::SSizeT,
                            {CType::Int, CType::Ptr, CType::SizeT, CType::Int,
                             CType::Ptr, CType::Int}))
    Call = SocketCall::SendTo;
  else if (Name == "recvfrom" &&
           MatchesSignature(CType::SSizeT,
                            {CType::Int, CType::Ptr, CType::SizeT, CType::Int,
                             CType::Ptr, CType::Ptr}))
    Call = SocketCall::RecvFrom;
  else if (Name == "getsockname" &&
           MatchesSignature(CType::Int, {CType::Int, CType::Ptr, CType::Ptr}))
    Call = SocketCall::GetSockName;
  else if (Name == "getpeername" &&
           MatchesSignature(CType::Int, {CType::Int, CType::Ptr, CType::Ptr}))
    Call = SocketCall::GetPeerName;
  else if (Name == "getsockopt" &&
           MatchesSignature(CType::Int, {CType::Int, CType::Int, CType::Int,
                                         CType::Ptr, CType::Ptr}))
    Call = SocketCall::GetSockOpt;
  else if (Name == "setsockopt" &&
           MatchesSignature(CType::Int, {CType::Int, CType::Int, CType::Int,
                                         CType::Ptr, CType::Int}))
    Call = SocketCall::SetSockOpt;
  else if (Name == "getaddrinfo" &&
           MatchesSignature(CType::Int,
                            {CType::Ptr, CType::Ptr, CType::Ptr, CType::Ptr}))
    Call = SocketCall::GetAddrInfo;
  else if (Name == "freeaddrinfo" &&
           MatchesSignature(CType::Void, {CType::Ptr}))
    Call = SocketCall::FreeAddrInfo;
  else if (Name == "gai_strerror" && MatchesSignature(CType::Ptr, {CType::Int}))
    Call = SocketCall::GaiStrError;

  if (!Call)
    return std::nullopt;

  std::optional<CTypeInfo> IntInfo = ABI->getCType(CType::Int);
  std::optional<CTypeInfo> PtrInfo = ABI->getCType(CType::Ptr);
  if (!IntInfo || !PtrInfo || IntInfo->Size != 4)
    return std::nullopt;

  for (unsigned I = 0; I != Args.size(); ++I) {
    if (Args[I].isPoison()) {
      Exec.reportImmediateUB()
          << "Poison argument passed to a library call at argument index " << I
          << ".";
      return AnyValue::poison();
    }
  }

  TargetOS OS = getTargetOS(Ctx.getModule());
  SockAddrLayout SockLayout = getSockAddrLayout(OS);
  AddrInfoLayout InfoLayout =
      getAddrInfoLayout(OS, PtrInfo->Size, PtrInfo->Align);
  bool GuestLE = ABI->isLittleEndian();
  const llvm::DataLayout &DL = Ctx.getDataLayout();
  unsigned IntBits = static_cast<unsigned>(IntInfo->Size * 8);
  Type *IntTy = Type::getIntNTy(Ctx.getContext(), IntBits);
  Type *PtrTy = llvm::PointerType::get(Ctx.getContext(), 0);
  uint64_t PtrSize = PtrInfo->Size;
  uint64_t PtrAlign = PtrInfo->Align;

  auto IntValue = [&](int64_t Value) {
    return AnyValue(
        APInt(IntBits, static_cast<uint64_t>(Value), /*isSigned=*/true));
  };
  auto SsizeValue = [&](int64_t Value) {
    return AnyValue(APInt(getSSizeTBits(), static_cast<uint64_t>(Value),
                          /*isSigned=*/true));
  };
  auto IsNull = [&](const AnyValue &Arg) {
    return Arg.asPointer().isNullPtr(0, DL);
  };
  auto GetHostFdArg = [&](const AnyValue &Arg) -> std::optional<int> {
    return getHostFd(static_cast<int>(Arg.asInteger().getSExtValue()), Exec);
  };
  auto LoadU32At = [&](const AnyValue &Ptr) -> std::optional<uint32_t> {
    auto Bytes = loadBytes(Ptr, 4, Exec);
    if (!Bytes)
      return std::nullopt;
    return readU32(*Bytes, 0, GuestLE);
  };
  auto StoreU32At = [&](const AnyValue &Ptr, uint32_t Value) {
    uint8_t Bytes[4];
    writeU32(Bytes, 0, Value, GuestLE);
    return storeBytes(Ptr, ArrayRef<uint8_t>(Bytes, 4), Exec);
  };
  auto LoadSockAddr = [&](const AnyValue &Ptr, const AnyValue &LengthArg,
                          bool AllowNull, sockaddr_storage &Storage,
                          socklen_t &Length) -> std::optional<bool> {
    if (IsNull(Ptr)) {
      if (!AllowNull)
        return std::nullopt;
      Length = 0;
      return true;
    }

    uint64_t GuestLength = LengthArg.asInteger().getZExtValue();
    if (GuestLength > 128) {
      setErrno(EINVAL);
      return false;
    }
    auto Bytes = loadBytes(Ptr, GuestLength, Exec);
    if (!Bytes)
      return std::nullopt;
    int Error = 0;
    if (!guestToHostSockAddr(*Bytes, OS, SockLayout, GuestLE, Storage, Length,
                             Error)) {
      setErrno(Error);
      return false;
    }
    return true;
  };
  auto ValidateSockAddrOutput = [&](const AnyValue &AddrPtr,
                                    const AnyValue &LengthPtr,
                                    uint32_t &Capacity) {
    auto Value = LoadU32At(LengthPtr);
    if (!Value)
      return false;
    Capacity = *Value;
    uint64_t Check = std::min<uint64_t>(Capacity, 128);
    if (Check != 0) {
      auto [Obj, Offset] = Exec.verifyMemAccess(
          AddrPtr.asPointer(), Check, llvm::Align(1), /*IsStore=*/true);
      (void)Offset;
      if (!Obj)
        return false;
    }
    return true;
  };
  auto WriteSockAddr = [&](const AnyValue &AddrPtr, const AnyValue &LengthPtr,
                           uint32_t Capacity, const sockaddr *Host,
                           socklen_t HostLength) -> int {
    std::vector<uint8_t> GuestBytes;
    uint32_t GuestLength = 0;
    int Error = 0;
    if (!hostToGuestSockAddr(Host, HostLength, OS, SockLayout, GuestLE,
                             GuestBytes, GuestLength, Error)) {
      setErrno(Error);
      return 0;
    }
    uint64_t StoreLength = std::min<uint64_t>(Capacity, GuestLength);
    StoreLength = std::min<uint64_t>(StoreLength, GuestBytes.size());
    if (StoreLength != 0 &&
        !storeBytes(AddrPtr,
                    ArrayRef<uint8_t>(GuestBytes).take_front(StoreLength),
                    Exec))
      return -1;
    if (!StoreU32At(LengthPtr, GuestLength))
      return -1;
    return 1;
  };
  auto ApplyAcceptFlags = [&](int HostFd, int Flags) {
#ifdef SOCK_CLOEXEC
    if (Flags & SOCK_CLOEXEC) {
      int Old = ::fcntl(HostFd, F_GETFD);
      if (Old < 0 || ::fcntl(HostFd, F_SETFD, Old | FD_CLOEXEC) < 0)
        return false;
    }
#endif
#ifdef SOCK_NONBLOCK
    if (Flags & SOCK_NONBLOCK) {
      int Old = ::fcntl(HostFd, F_GETFL);
      if (Old < 0 || ::fcntl(HostFd, F_SETFL, Old | O_NONBLOCK) < 0)
        return false;
    }
#endif
    return true;
  };
  auto FreeGuestObject = [&](const AnyValue &Ptr, StringRef What) {
    if (IsNull(Ptr))
      return true;
    const auto &Pointer = Ptr.asPointer();
    MemoryObject *Obj = Ctx.checkProvenance(
        Pointer, [](const llvm::ubi::Provenance &) { return true; });
    if (!Obj || Pointer.address() != Obj->getAddress() ||
        !Obj->isHeapAllocated() ||
        Obj->getState() == MemoryObjectState::Freed) {
      Exec.reportImmediateUB()
          << "freeaddrinfo: invalid " << What << " pointer.";
      return false;
    }
    if (!Ctx.free(*Obj)) {
      Exec.reportImmediateUB()
          << "freeaddrinfo: failed to free " << What << ".";
      return false;
    }
    return true;
  };

  switch (*Call) {
  case SocketCall::Socket: {
    int GuestDomain = static_cast<int>(Args[0].asInteger().getSExtValue());
    std::optional<AddressFamily> Family =
        getGuestAddressFamily(OS, GuestDomain);
    if (!Family) {
      setErrno(EAFNOSUPPORT);
      return IntValue(-1);
    }
    int Type = static_cast<int>(Args[1].asInteger().getSExtValue());
    int Protocol = static_cast<int>(Args[2].asInteger().getSExtValue());
    errno = 0;
    int HostFd = ::socket(getHostFamily(*Family), Type, Protocol);
    if (HostFd < 0) {
      setErrno(errno);
      return IntValue(-1);
    }
    return IntValue(registerFd(HostFd));
  }
  case SocketCall::SocketPair: {
    int GuestDomain = static_cast<int>(Args[0].asInteger().getSExtValue());
    std::optional<AddressFamily> Family =
        getGuestAddressFamily(OS, GuestDomain);
    if (!Family) {
      setErrno(EAFNOSUPPORT);
      return IntValue(-1);
    }
    int Type = static_cast<int>(Args[1].asInteger().getSExtValue());
    int Protocol = static_cast<int>(Args[2].asInteger().getSExtValue());

    if (IsNull(Args[3]))
      return AnyValue::poison();
    auto [Obj, Offset] =
        Exec.verifyMemAccess(Args[3].asPointer(), IntInfo->Size * 2,
                             llvm::Align(IntInfo->Align), /*IsStore=*/true);
    (void)Offset;
    if (!Obj)
      return AnyValue::poison();

    int HostFds[2];
    errno = 0;
    if (::socketpair(getHostFamily(*Family), Type, Protocol, HostFds) < 0) {
      setErrno(errno);
      return IntValue(-1);
    }
    int GuestFds[2] = {registerFd(HostFds[0]), registerFd(HostFds[1])};
    uint8_t FdBytes[2 * 4];
    writeU32(FdBytes, 0, static_cast<uint32_t>(GuestFds[0]), GuestLE);
    writeU32(FdBytes, 4, static_cast<uint32_t>(GuestFds[1]), GuestLE);
    if (!storeBytes(Args[3], FdBytes, Exec)) {
      Fds.erase(GuestFds[0]);
      Fds.erase(GuestFds[1]);
      ::close(HostFds[0]);
      ::close(HostFds[1]);
      return AnyValue::poison();
    }
    return IntValue(0);
  }
  case SocketCall::Bind:
  case SocketCall::Connect: {
    std::optional<int> HostFd = GetHostFdArg(Args[0]);
    if (!HostFd)
      return IntValue(-1);
    sockaddr_storage Storage{};
    socklen_t Length = 0;
    auto Loaded =
        LoadSockAddr(Args[1], Args[2], /*AllowNull=*/false, Storage, Length);
    if (!Loaded)
      return AnyValue::poison();
    if (!*Loaded)
      return IntValue(-1);

    errno = 0;
    int Result =
        *Call == SocketCall::Bind
            ? ::bind(*HostFd, reinterpret_cast<sockaddr *>(&Storage), Length)
            : ::connect(*HostFd, reinterpret_cast<sockaddr *>(&Storage),
                        Length);
    if (Result < 0) {
      setErrno(errno);
      return IntValue(-1);
    }
    return IntValue(0);
  }
  case SocketCall::Listen: {
    std::optional<int> HostFd = GetHostFdArg(Args[0]);
    if (!HostFd)
      return IntValue(-1);
    int Backlog = static_cast<int>(Args[1].asInteger().getSExtValue());
    errno = 0;
    if (::listen(*HostFd, Backlog) < 0) {
      setErrno(errno);
      return IntValue(-1);
    }
    return IntValue(0);
  }
  case SocketCall::Accept:
  case SocketCall::Accept4: {
    std::optional<int> HostFd = GetHostFdArg(Args[0]);
    if (!HostFd)
      return IntValue(-1);

    int Flags = 0;
    if (*Call == SocketCall::Accept4) {
      Flags = static_cast<int>(Args[3].asInteger().getSExtValue());
      int KnownFlags = 0;
#ifdef SOCK_CLOEXEC
      KnownFlags |= SOCK_CLOEXEC;
#endif
#ifdef SOCK_NONBLOCK
      KnownFlags |= SOCK_NONBLOCK;
#endif
      if (Flags & ~KnownFlags) {
        setErrno(EINVAL);
        return IntValue(-1);
      }
    }

    sockaddr_storage Storage{};
    socklen_t HostLength = sizeof(Storage);
    sockaddr *HostAddr = nullptr;
    socklen_t *HostLengthPtr = nullptr;
    uint32_t Capacity = 0;
    bool WantAddress = !IsNull(Args[1]);
    if (WantAddress) {
      if (IsNull(Args[2])) {
        setErrno(EINVAL);
        return IntValue(-1);
      }
      if (!ValidateSockAddrOutput(Args[1], Args[2], Capacity))
        return AnyValue::poison();
      HostAddr = reinterpret_cast<sockaddr *>(&Storage);
      HostLengthPtr = &HostLength;
    }

    errno = 0;
    int HostFdNew = ::accept(*HostFd, HostAddr, HostLengthPtr);
    if (HostFdNew < 0) {
      setErrno(errno);
      return IntValue(-1);
    }
    if (Flags != 0 && !ApplyAcceptFlags(HostFdNew, Flags)) {
      int Error = errno;
      ::close(HostFdNew);
      setErrno(Error);
      return IntValue(-1);
    }

    int GuestFd = registerFd(HostFdNew);
    if (WantAddress) {
      int Result =
          WriteSockAddr(Args[1], Args[2], Capacity,
                        reinterpret_cast<sockaddr *>(&Storage), HostLength);
      if (Result <= 0) {
        Fds.erase(GuestFd);
        ::close(HostFdNew);
        if (Result < 0)
          return AnyValue::poison();
        return IntValue(-1);
      }
    }
    return IntValue(GuestFd);
  }
  case SocketCall::Shutdown: {
    std::optional<int> HostFd = GetHostFdArg(Args[0]);
    if (!HostFd)
      return IntValue(-1);
    int How = static_cast<int>(Args[1].asInteger().getSExtValue());
    errno = 0;
    if (::shutdown(*HostFd, How) < 0) {
      setErrno(errno);
      return IntValue(-1);
    }
    return IntValue(0);
  }
  case SocketCall::Send:
  case SocketCall::Recv: {
    std::optional<int> HostFd = GetHostFdArg(Args[0]);
    if (!HostFd)
      return SsizeValue(-1);

    uint64_t Count = Args[2].asInteger().getZExtValue();
    if (Count > std::numeric_limits<size_t>::max()) {
      setErrno(EINVAL);
      return SsizeValue(-1);
    }
    int Flags = static_cast<int>(Args[3].asInteger().getSExtValue());

    if (*Call == SocketCall::Send) {
      std::vector<uint8_t> Data;
      if (Count != 0) {
        auto Bytes = loadBytes(Args[1], Count, Exec);
        if (!Bytes)
          return AnyValue::poison();
        Data = std::move(*Bytes);
      }
      errno = 0;
      ssize_t Result = ::send(*HostFd, Count != 0 ? Data.data() : nullptr,
                              static_cast<size_t>(Count), Flags);
      if (Result < 0) {
        setErrno(errno);
        return SsizeValue(-1);
      }
      return SsizeValue(Result);
    }

    if (Count == 0)
      return SsizeValue(0);
    auto [Obj, Offset] =
        Exec.verifyMemAccess(Args[1].asPointer(), Count, llvm::Align(1),
                             /*IsStore=*/true);
    (void)Offset;
    if (!Obj)
      return AnyValue::poison();
    std::vector<uint8_t> Data(static_cast<size_t>(Count));
    errno = 0;
    ssize_t Result =
        ::recv(*HostFd, Data.data(), static_cast<size_t>(Count), Flags);
    if (Result < 0) {
      setErrno(errno);
      return SsizeValue(-1);
    }
    if (Result != 0) {
      Data.resize(static_cast<size_t>(Result));
      if (!storeBytes(Args[1], Data, Exec))
        return AnyValue::poison();
    }
    return SsizeValue(Result);
  }
  case SocketCall::SendTo:
  case SocketCall::RecvFrom: {
    std::optional<int> HostFd = GetHostFdArg(Args[0]);
    if (!HostFd)
      return *Call == SocketCall::SendTo ? SsizeValue(-1) : SsizeValue(-1);

    uint64_t Count = Args[2].asInteger().getZExtValue();
    if (Count > std::numeric_limits<size_t>::max()) {
      setErrno(EINVAL);
      return SsizeValue(-1);
    }
    int Flags = static_cast<int>(Args[3].asInteger().getSExtValue());

    if (*Call == SocketCall::SendTo) {
      std::vector<uint8_t> Data;
      if (Count != 0) {
        auto Bytes = loadBytes(Args[1], Count, Exec);
        if (!Bytes)
          return AnyValue::poison();
        Data = std::move(*Bytes);
      }

      sockaddr_storage Storage{};
      socklen_t Length = 0;
      sockaddr *HostAddr = nullptr;
      if (!IsNull(Args[4])) {
        auto Loaded = LoadSockAddr(Args[4], Args[5], /*AllowNull=*/false,
                                   Storage, Length);
        if (!Loaded)
          return AnyValue::poison();
        if (!*Loaded)
          return SsizeValue(-1);
        HostAddr = reinterpret_cast<sockaddr *>(&Storage);
      }

      errno = 0;
      ssize_t Result =
          ::sendto(*HostFd, Count != 0 ? Data.data() : nullptr,
                   static_cast<size_t>(Count), Flags, HostAddr, Length);
      if (Result < 0) {
        setErrno(errno);
        return SsizeValue(-1);
      }
      return SsizeValue(Result);
    }

    if (Count != 0) {
      auto [Obj, Offset] =
          Exec.verifyMemAccess(Args[1].asPointer(), Count, llvm::Align(1),
                               /*IsStore=*/true);
      (void)Offset;
      if (!Obj)
        return AnyValue::poison();
    }

    sockaddr_storage Storage{};
    socklen_t HostLength = sizeof(Storage);
    sockaddr *HostAddr = nullptr;
    socklen_t *HostLengthPtr = nullptr;
    uint32_t Capacity = 0;
    bool WantAddress = !IsNull(Args[4]);
    if (WantAddress) {
      if (IsNull(Args[5])) {
        setErrno(EINVAL);
        return SsizeValue(-1);
      }
      if (!ValidateSockAddrOutput(Args[4], Args[5], Capacity))
        return AnyValue::poison();
      HostAddr = reinterpret_cast<sockaddr *>(&Storage);
      HostLengthPtr = &HostLength;
    }

    std::vector<uint8_t> Data(static_cast<size_t>(Count));
    errno = 0;
    ssize_t Result =
        ::recvfrom(*HostFd, Count != 0 ? Data.data() : nullptr,
                   static_cast<size_t>(Count), Flags, HostAddr, HostLengthPtr);
    if (Result < 0) {
      setErrno(errno);
      return SsizeValue(-1);
    }
    if (Result != 0) {
      Data.resize(static_cast<size_t>(Result));
      if (!storeBytes(Args[1], Data, Exec))
        return AnyValue::poison();
    }
    if (WantAddress) {
      int WriteResult =
          WriteSockAddr(Args[4], Args[5], Capacity,
                        reinterpret_cast<sockaddr *>(&Storage), HostLength);
      if (WriteResult < 0)
        return AnyValue::poison();
      if (WriteResult == 0)
        return SsizeValue(-1);
    }
    return SsizeValue(Result);
  }
  case SocketCall::GetSockName:
  case SocketCall::GetPeerName: {
    std::optional<int> HostFd = GetHostFdArg(Args[0]);
    if (!HostFd)
      return IntValue(-1);
    if (IsNull(Args[1]) || IsNull(Args[2]))
      return AnyValue::poison();
    uint32_t Capacity = 0;
    if (!ValidateSockAddrOutput(Args[1], Args[2], Capacity))
      return AnyValue::poison();

    sockaddr_storage Storage{};
    socklen_t HostLength = sizeof(Storage);
    errno = 0;
    int Result =
        *Call == SocketCall::GetSockName
            ? ::getsockname(*HostFd, reinterpret_cast<sockaddr *>(&Storage),
                            &HostLength)
            : ::getpeername(*HostFd, reinterpret_cast<sockaddr *>(&Storage),
                            &HostLength);
    if (Result < 0) {
      setErrno(errno);
      return IntValue(-1);
    }
    int WriteResult =
        WriteSockAddr(Args[1], Args[2], Capacity,
                      reinterpret_cast<sockaddr *>(&Storage), HostLength);
    if (WriteResult < 0)
      return AnyValue::poison();
    if (WriteResult == 0)
      return IntValue(-1);
    return IntValue(0);
  }
  case SocketCall::GetSockOpt: {
    std::optional<int> HostFd = GetHostFdArg(Args[0]);
    if (!HostFd)
      return IntValue(-1);
    int Level = static_cast<int>(Args[1].asInteger().getSExtValue());
    int Option = static_cast<int>(Args[2].asInteger().getSExtValue());
    int HostLevel = 0;
    int HostOption = 0;
    if (!translateSocketOption(OS, Level, Option, HostLevel, HostOption)) {
      setErrno(EINVAL);
      return IntValue(-1);
    }
    if (IsNull(Args[3]) || IsNull(Args[4]))
      return AnyValue::poison();
    auto Capacity = LoadU32At(Args[4]);
    if (!Capacity)
      return AnyValue::poison();
    if (*Capacity < 4) {
      setErrno(EINVAL);
      return IntValue(-1);
    }
    auto [Obj, Offset] = Exec.verifyMemAccess(Args[3].asPointer(), 4,
                                              llvm::Align(IntInfo->Align),
                                              /*IsStore=*/true);
    (void)Offset;
    if (!Obj)
      return AnyValue::poison();

    int Value = 0;
    socklen_t HostLength = sizeof(Value);
    errno = 0;
    if (::getsockopt(*HostFd, HostLevel, HostOption, &Value, &HostLength) < 0) {
      setErrno(errno);
      return IntValue(-1);
    }
    uint8_t Bytes[4];
    writeU32(Bytes, 0, static_cast<uint32_t>(Value), GuestLE);
    if (!storeBytes(Args[3], Bytes, Exec))
      return AnyValue::poison();
    if (!StoreU32At(Args[4], sizeof(Value)))
      return AnyValue::poison();
    return IntValue(0);
  }
  case SocketCall::SetSockOpt: {
    std::optional<int> HostFd = GetHostFdArg(Args[0]);
    if (!HostFd)
      return IntValue(-1);
    int Level = static_cast<int>(Args[1].asInteger().getSExtValue());
    int Option = static_cast<int>(Args[2].asInteger().getSExtValue());
    int HostLevel = 0;
    int HostOption = 0;
    if (!translateSocketOption(OS, Level, Option, HostLevel, HostOption)) {
      setErrno(EINVAL);
      return IntValue(-1);
    }
    if (IsNull(Args[3]))
      return AnyValue::poison();
    uint64_t Length = Args[4].asInteger().getZExtValue();
    if (Length != 4) {
      setErrno(EINVAL);
      return IntValue(-1);
    }
    auto Bytes = loadBytes(Args[3], 4, Exec);
    if (!Bytes)
      return AnyValue::poison();
    int Value = static_cast<int>(readU32(*Bytes, 0, GuestLE));
    errno = 0;
    if (::setsockopt(*HostFd, HostLevel, HostOption, &Value, sizeof(Value)) <
        0) {
      setErrno(errno);
      return IntValue(-1);
    }
    return IntValue(0);
  }
  case SocketCall::GetAddrInfo: {
    std::string NodeStorage;
    std::string ServiceStorage;
    const char *Node = nullptr;
    const char *Service = nullptr;
    if (!IsNull(Args[0])) {
      auto Value = Exec.readCString(Args[0].asPointer());
      if (!Value)
        return AnyValue::poison();
      NodeStorage = std::move(*Value);
      Node = NodeStorage.c_str();
    }
    if (!IsNull(Args[1])) {
      auto Value = Exec.readCString(Args[1].asPointer());
      if (!Value)
        return AnyValue::poison();
      ServiceStorage = std::move(*Value);
      Service = ServiceStorage.c_str();
    }

    addrinfo HostHints{};
    const addrinfo *HostHintsPtr = nullptr;
    if (!IsNull(Args[2])) {
      auto ReadInt = [&](uint64_t Offset) -> std::optional<int> {
        auto Bytes =
            loadBytes(addToPointer(Args[2].asPointer(), Offset), 4, Exec);
        if (!Bytes)
          return std::nullopt;
        return static_cast<int>(readU32(*Bytes, 0, GuestLE));
      };
      auto GuestFlags = ReadInt(InfoLayout.FlagsOffset);
      auto GuestFamily = ReadInt(InfoLayout.FamilyOffset);
      auto GuestSockType = ReadInt(InfoLayout.SockTypeOffset);
      auto GuestProtocol = ReadInt(InfoLayout.ProtocolOffset);
      if (!GuestFlags || !GuestFamily || !GuestSockType || !GuestProtocol)
        return AnyValue::poison();

      std::optional<AddressFamily> Family =
          getGuestAddressFamily(OS, *GuestFamily);
      if (!Family)
        return IntValue(guestGaiError(OS, GaiError::Family));
      int HostFlags = 0;
      if (!translateGuestAddrInfoFlags(OS, *GuestFlags, HostFlags))
        return IntValue(guestGaiError(OS, GaiError::BadFlags));

      HostHints.ai_flags = HostFlags;
      HostHints.ai_family = getHostFamily(*Family);
      HostHints.ai_socktype = *GuestSockType;
      HostHints.ai_protocol = *GuestProtocol;
      HostHintsPtr = &HostHints;
    }

    if (IsNull(Args[3]))
      return AnyValue::poison();
    auto [ResObj, ResOffset] = Exec.verifyMemAccess(
        Args[3].asPointer(), PtrSize, llvm::Align(PtrAlign),
        /*IsStore=*/true);
    if (!ResObj)
      return AnyValue::poison();
    AnyValue NullPointer = AnyValue::getNullValue(Ctx, PtrTy);
    Ctx.store(*ResObj, ResOffset, NullPointer, PtrTy);

    addrinfo *HostRes = nullptr;
    errno = 0;
    int HostResult = ::getaddrinfo(Node, Service, HostHintsPtr, &HostRes);
    if (HostResult != 0) {
#ifdef EAI_SYSTEM
      if (HostResult == EAI_SYSTEM)
        setErrno(errno);
#endif
      std::optional<GaiError> Semantic = hostGaiToSemantic(HostResult);
      if (!Semantic)
        return IntValue(guestGaiError(OS, GaiError::Fail));
      return IntValue(guestGaiError(OS, *Semantic));
    }

    llvm::SmallVector<IntrusiveRefCntPtr<MemoryObject>, 8> Allocations;
    auto Cleanup = [&]() {
      for (IntrusiveRefCntPtr<MemoryObject> &Obj : Allocations)
        Ctx.free(*Obj);
      Allocations.clear();
    };
    auto Fail = [&](GaiError Error) {
      Cleanup();
      ::freeaddrinfo(HostRes);
      return IntValue(guestGaiError(OS, Error));
    };

    IntrusiveRefCntPtr<MemoryObject> PreviousNode;
    AnyValue Root;
    for (addrinfo *Host = HostRes; Host; Host = Host->ai_next) {
      IntrusiveRefCntPtr<MemoryObject> AddrObj;
      uint32_t GuestAddrLength = 0;
      if (Host->ai_addr && Host->ai_addrlen != 0) {
        std::vector<uint8_t> GuestAddrBytes;
        int Error = 0;
        if (!hostToGuestSockAddr(Host->ai_addr, Host->ai_addrlen, OS,
                                 SockLayout, GuestLE, GuestAddrBytes,
                                 GuestAddrLength, Error)) {
          return Fail(Error == EAFNOSUPPORT ? GaiError::Family
                                            : GaiError::Fail);
        }
        AddrObj = Ctx.allocate(GuestAddrLength, 1, "getaddrinfo addr", 0,
                               MemInitKind::Zeroed, MemAllocKind::Malloc);
        if (!AddrObj)
          return Fail(GaiError::Memory);
        Ctx.storeRawBytes(*AddrObj, 0, GuestAddrBytes.data(), GuestAddrLength);
        Allocations.push_back(AddrObj);
      }

      auto NodeObj = Ctx.allocate(InfoLayout.Size, PtrAlign, "getaddrinfo", 0,
                                  MemInitKind::Zeroed, MemAllocKind::Malloc);
      if (!NodeObj)
        return Fail(GaiError::Memory);
      Allocations.push_back(NodeObj);
      Ctx.store(*NodeObj, InfoLayout.NextOffset, NullPointer, PtrTy);

      IntrusiveRefCntPtr<MemoryObject> CanonObj;
      if (Host->ai_canonname) {
        auto Canon =
            allocateString("getaddrinfo canonname", Host->ai_canonname);
        if (!Canon) {
          llvm::consumeError(Canon.takeError());
          return Fail(GaiError::Memory);
        }
        CanonObj = std::move(*Canon);
        Allocations.push_back(CanonObj);
      }

      std::optional<AddressFamily> Family =
          getHostAddressFamily(Host->ai_family);
      if (!Family)
        return Fail(GaiError::Family);
      int GuestFamily = getGuestFamilyValue(OS, *Family);

      auto StoreInt = [&](uint64_t Offset, int Value) {
        Ctx.store(*NodeObj, Offset,
                  AnyValue(APInt(IntBits, static_cast<uint64_t>(Value),
                                 /*isSigned=*/true)),
                  IntTy);
      };
      StoreInt(InfoLayout.FlagsOffset,
               hostAddrInfoFlagsToGuest(OS, Host->ai_flags));
      StoreInt(InfoLayout.FamilyOffset, GuestFamily);
      StoreInt(InfoLayout.SockTypeOffset, Host->ai_socktype);
      StoreInt(InfoLayout.ProtocolOffset, Host->ai_protocol);
      unsigned AddrLenBits = InfoLayout.AddrLenSize * 8;
      Ctx.store(*NodeObj, InfoLayout.AddrLenOffset,
                AnyValue(APInt(AddrLenBits, GuestAddrLength)),
                Type::getIntNTy(Ctx.getContext(), AddrLenBits));
      if (AddrObj)
        Ctx.store(*NodeObj, InfoLayout.AddrOffset,
                  AnyValue(Ctx.deriveFromMemoryObject(AddrObj)), PtrTy);
      if (CanonObj)
        Ctx.store(*NodeObj, InfoLayout.CanonNameOffset,
                  AnyValue(Ctx.deriveFromMemoryObject(CanonObj)), PtrTy);

      if (PreviousNode)
        Ctx.store(*PreviousNode, InfoLayout.NextOffset,
                  AnyValue(Ctx.deriveFromMemoryObject(NodeObj)), PtrTy);
      else
        Root = AnyValue(Ctx.deriveFromMemoryObject(NodeObj));
      PreviousNode = NodeObj;
    }

    ::freeaddrinfo(HostRes);
    if (!PreviousNode) {
      Cleanup();
      return IntValue(guestGaiError(OS, GaiError::Fail));
    }
    Ctx.store(*ResObj, ResOffset, Root, PtrTy);
    return IntValue(0);
  }
  case SocketCall::FreeAddrInfo: {
    if (IsNull(Args[0]))
      return AnyValue();
    AnyValue Current = Args[0];
    while (!IsNull(Current)) {
      const auto &Pointer = Current.asPointer();
      MemoryObject *Node = Ctx.checkProvenance(
          Pointer, [](const llvm::ubi::Provenance &) { return true; });
      if (!Node || Pointer.address() != Node->getAddress() ||
          !Node->isHeapAllocated() ||
          Node->getState() == MemoryObjectState::Freed) {
        Exec.reportImmediateUB() << "freeaddrinfo: invalid addrinfo pointer.";
        return AnyValue::poison();
      }
      AnyValue Addr = Ctx.load(*Node, InfoLayout.AddrOffset, PtrTy);
      AnyValue Canon = Ctx.load(*Node, InfoLayout.CanonNameOffset, PtrTy);
      AnyValue Next = Ctx.load(*Node, InfoLayout.NextOffset, PtrTy);
      if (!FreeGuestObject(Addr, "ai_addr") ||
          !FreeGuestObject(Canon, "ai_canonname"))
        return AnyValue::poison();
      if (!Ctx.free(*Node)) {
        Exec.reportImmediateUB()
            << "freeaddrinfo: failed to free addrinfo node.";
        return AnyValue::poison();
      }
      Current = Next;
    }
    return AnyValue();
  }
  case SocketCall::GaiStrError: {
    int Code = static_cast<int>(Args[0].asInteger().getSExtValue());
    const char *Message = nullptr;
    if (std::optional<GaiError> Semantic = guestGaiToSemantic(OS, Code))
      Message = ::gai_strerror(hostGaiError(*Semantic));
    else
      Message = ::gai_strerror(Code);
    if (!Message)
      Message = "Unknown error";
    auto Str = allocateString("gai_strerror", Message);
    if (!Str) {
      llvm::consumeError(Str.takeError());
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return AnyValue(Ctx.deriveFromMemoryObject(*Str));
  }
  }
  llvm_unreachable("unhandled socket call");
}

} // namespace pllvm::ubi
