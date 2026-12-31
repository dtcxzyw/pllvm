// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"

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
#include <arpa/inet.h>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <ifaddrs.h>
#include <limits>
#include <net/if.h>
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

using namespace llvm;
using namespace llvm::ubi;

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
  GetNameInfo,
  GetHostByName,
  GetHostByName2,
  GetHostByAddr,
  GetHostByNameR,
  GetHostByAddrR,
  GetServByName,
  GetServByPort,
  GetServEnt,
  SetServEnt,
  EndServEnt,
  GetProtoByName,
  GetProtoByNumber,
  GetProtoEnt,
  SetProtoEnt,
  EndProtoEnt,
  IfNameToIndex,
  IfIndexToName,
  IfNameIndex,
  IfFreeNameIndex,
  GetIfAddrs,
  FreeIfAddrs,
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

struct HostEntLayout {
  uint64_t NameOffset;
  uint64_t AliasesOffset;
  uint64_t AddrTypeOffset;
  uint64_t LengthOffset;
  uint64_t AddrListOffset;
  uint64_t Size;
};

struct ServEntLayout {
  uint64_t NameOffset;
  uint64_t AliasesOffset;
  uint64_t PortOffset;
  uint64_t ProtoOffset;
  uint64_t Size;
};

struct ProtoEntLayout {
  uint64_t NameOffset;
  uint64_t AliasesOffset;
  uint64_t ProtoOffset;
  uint64_t Size;
};

struct IfNameIndexLayout {
  uint64_t IndexOffset;
  uint64_t NameOffset;
  uint64_t Size;
};

struct IfAddrsLayout {
  uint64_t NextOffset;
  uint64_t NameOffset;
  uint64_t FlagsOffset;
  uint64_t AddrOffset;
  uint64_t NetmaskOffset;
  uint64_t IfuOffset;
  uint64_t DataOffset;
  uint64_t Size;
};

struct HostentData {
  std::string Name;
  std::vector<std::string> Aliases;
  std::vector<std::vector<uint8_t>> Addresses;
  int GuestAddrType = 0;
  int Length = 0;
};

struct ServentData {
  std::string Name;
  std::vector<std::string> Aliases;
  std::string Proto;
  int Port = 0;
};

struct ProtoentData {
  std::string Name;
  std::vector<std::string> Aliases;
  int Proto = 0;
};

} // namespace

static TargetOS getTargetOS(const Module &M) {
  Triple T(M.getTargetTriple());
  if (T.getArch() == Triple::UnknownArch)
    T = Triple(sys::getDefaultTargetTriple());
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

  uint64_t PtrOffset = alignTo(L.AddrLenOffset + L.AddrLenSize, PtrAlign);
  if (OS == TargetOS::Darwin || OS == TargetOS::Windows) {
    L.CanonNameOffset = PtrOffset;
    L.AddrOffset = PtrOffset + PtrSize;
  } else {
    L.AddrOffset = PtrOffset;
    L.CanonNameOffset = PtrOffset + PtrSize;
  }
  L.NextOffset = PtrOffset + 2 * PtrSize;
  L.Size = alignTo(L.NextOffset + PtrSize, PtrAlign);
  return L;
}

static HostEntLayout getHostEntLayout(uint64_t PtrSize, uint64_t PtrAlign) {
  HostEntLayout L{};
  L.NameOffset = 0;
  L.AliasesOffset = PtrSize;
  L.AddrTypeOffset = 2 * PtrSize;
  L.LengthOffset = L.AddrTypeOffset + 4;
  L.AddrListOffset = alignTo(L.LengthOffset + 4, PtrAlign);
  L.Size = alignTo(L.AddrListOffset + PtrSize, PtrAlign);
  return L;
}

static ServEntLayout getServEntLayout(uint64_t PtrSize, uint64_t PtrAlign) {
  ServEntLayout L{};
  L.NameOffset = 0;
  L.AliasesOffset = PtrSize;
  L.PortOffset = 2 * PtrSize;
  L.ProtoOffset = alignTo(L.PortOffset + 4, PtrAlign);
  L.Size = alignTo(L.ProtoOffset + PtrSize, PtrAlign);
  return L;
}

static ProtoEntLayout getProtoEntLayout(uint64_t PtrSize, uint64_t PtrAlign) {
  ProtoEntLayout L{};
  L.NameOffset = 0;
  L.AliasesOffset = PtrSize;
  L.ProtoOffset = 2 * PtrSize;
  L.Size = alignTo(L.ProtoOffset + 4, PtrAlign);
  return L;
}

static IfNameIndexLayout getIfNameIndexLayout(uint64_t PtrSize,
                                              uint64_t PtrAlign) {
  IfNameIndexLayout L{};
  L.IndexOffset = 0;
  L.NameOffset = alignTo(4, PtrAlign);
  L.Size = alignTo(L.NameOffset + PtrSize, PtrAlign);
  return L;
}

static IfAddrsLayout getIfAddrsLayout(uint64_t PtrSize, uint64_t PtrAlign) {
  IfAddrsLayout L{};
  L.NextOffset = 0;
  L.NameOffset = PtrSize;
  L.FlagsOffset = 2 * PtrSize;
  uint64_t Offset = alignTo(L.FlagsOffset + 4, PtrAlign);
  L.AddrOffset = Offset;
  L.NetmaskOffset = Offset + PtrSize;
  L.IfuOffset = Offset + 2 * PtrSize;
  L.DataOffset = Offset + 3 * PtrSize;
  L.Size = alignTo(Offset + 4 * PtrSize, PtrAlign);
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

static uint16_t byteSwap16(uint16_t Value) {
  return static_cast<uint16_t>((Value >> 8) | (Value << 8));
}

static AnyValue addToPointerOffset(const AnyValue &Ptr, uint64_t Offset) {
  const auto &Pointer = Ptr.asPointer();
  APInt Address =
      Pointer.address() + APInt(Pointer.address().getBitWidth(), Offset);
  return AnyValue(Pointer.getWithNewAddr(Address));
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

static socklen_t getHostSockAddrLength(const sockaddr *Host) {
  switch (Host->sa_family) {
  case AF_UNSPEC:
    return sizeof(sa_family_t);
  case AF_UNIX:
    return sizeof(sockaddr_un);
  case AF_INET:
    return sizeof(sockaddr_in);
  case AF_INET6:
    return sizeof(sockaddr_in6);
  default:
    return 0;
  }
}

static IntrusiveRefCntPtr<MemoryObject>
allocateGuestString(Context &Ctx, StringRef Name, StringRef Value) {
  auto Obj = Ctx.allocate(Value.size() + 1, 1, Name, 0, MemInitKind::Zeroed,
                          MemAllocKind::Malloc);
  if (!Obj)
    return IntrusiveRefCntPtr<MemoryObject>();
  Ctx.storeRawBytes(*Obj, 0, Value.data(), Value.size());
  return Obj;
}

static std::optional<HostentData> copyHostent(const hostent *Host,
                                              TargetOS OS) {
  if (!Host || !Host->h_name)
    return std::nullopt;
  std::optional<AddressFamily> Family = getHostAddressFamily(Host->h_addrtype);
  if (!Family)
    return std::nullopt;

  HostentData Data;
  Data.Name = Host->h_name;
  Data.GuestAddrType = getGuestFamilyValue(OS, *Family);
  Data.Length = Host->h_length;
  if (Data.Length <= 0)
    return std::nullopt;
  if (Host->h_aliases)
    for (char **Alias = Host->h_aliases; *Alias; ++Alias)
      Data.Aliases.emplace_back(*Alias);
  if (Host->h_addr_list)
    for (char **Address = Host->h_addr_list; *Address; ++Address) {
      const auto *Bytes = reinterpret_cast<const uint8_t *>(*Address);
      Data.Addresses.emplace_back(Bytes, Bytes + Data.Length);
    }
  return Data;
}

static std::optional<ServentData> copyServent(const servent *Host,
                                              bool TargetLittleEndian) {
  if (!Host || !Host->s_name)
    return std::nullopt;
  ServentData Data;
  Data.Name = Host->s_name;
  if (Host->s_aliases)
    for (char **Alias = Host->s_aliases; *Alias; ++Alias)
      Data.Aliases.emplace_back(*Alias);
  if (Host->s_proto)
    Data.Proto = Host->s_proto;
  uint16_t Port = ntohs(static_cast<uint16_t>(Host->s_port));
  Data.Port = TargetLittleEndian ? byteSwap16(Port) : Port;
  return Data;
}

static std::optional<ProtoentData> copyProtoent(const protoent *Host) {
  if (!Host || !Host->p_name)
    return std::nullopt;
  ProtoentData Data;
  Data.Name = Host->p_name;
  if (Host->p_aliases)
    for (char **Alias = Host->p_aliases; *Alias; ++Alias)
      Data.Aliases.emplace_back(*Alias);
  Data.Proto = Host->p_proto;
  return Data;
}

static int hostentErrorToErrno(int Error) {
  if (Error == HOST_NOT_FOUND)
    return ENOENT;
  if (Error == TRY_AGAIN)
    return EAGAIN;
  if (Error == NO_RECOVERY)
    return EIO;
#ifdef NO_DATA
  if (Error == NO_DATA)
    return ENODATA;
#endif
  return EIO;
}

static IntrusiveRefCntPtr<MemoryObject>
buildGuestHostent(Context &Ctx, const HostentData &Data,
                  const HostEntLayout &Layout, uint64_t PtrSize,
                  uint64_t PtrAlign, unsigned IntBits, Type *IntTy,
                  Type *PtrTy) {
  SmallVector<IntrusiveRefCntPtr<MemoryObject>, 16> Allocations;
  auto Cleanup = [&]() {
    for (IntrusiveRefCntPtr<MemoryObject> &Obj : Allocations)
      Ctx.free(*Obj);
    Allocations.clear();
  };
  auto Allocate = [&](uint64_t Size, uint64_t Align,
                      StringRef Name) -> IntrusiveRefCntPtr<MemoryObject> {
    auto Obj = Ctx.allocate(Size, Align, Name, 0, MemInitKind::Zeroed,
                            MemAllocKind::Malloc);
    if (Obj)
      Allocations.push_back(Obj);
    return Obj;
  };

  auto NameObj = allocateGuestString(Ctx, "gethostbyname name", Data.Name);
  if (!NameObj)
    return IntrusiveRefCntPtr<MemoryObject>();
  Allocations.push_back(NameObj);

  auto AliasesObj = Allocate((Data.Aliases.size() + 1) * PtrSize, PtrAlign,
                             "gethostbyname aliases");
  if (!AliasesObj) {
    Cleanup();
    return IntrusiveRefCntPtr<MemoryObject>();
  }
  for (uint64_t I = 0; I != Data.Aliases.size(); ++I) {
    auto Alias =
        allocateGuestString(Ctx, "gethostbyname alias", Data.Aliases[I]);
    if (!Alias) {
      Cleanup();
      return IntrusiveRefCntPtr<MemoryObject>();
    }
    Allocations.push_back(Alias);
    Ctx.store(*AliasesObj, I * PtrSize,
              AnyValue(Ctx.deriveFromMemoryObject(Alias)), PtrTy);
  }

  auto AddressesObj = Allocate((Data.Addresses.size() + 1) * PtrSize, PtrAlign,
                               "gethostbyname addresses");
  if (!AddressesObj) {
    Cleanup();
    return IntrusiveRefCntPtr<MemoryObject>();
  }
  for (uint64_t I = 0; I != Data.Addresses.size(); ++I) {
    auto Address = Allocate(std::max<uint64_t>(Data.Length, 1), 1,
                            "gethostbyname address");
    if (!Address) {
      Cleanup();
      return IntrusiveRefCntPtr<MemoryObject>();
    }
    Ctx.storeRawBytes(*Address, 0, Data.Addresses[I].data(), Data.Length);
    Ctx.store(*AddressesObj, I * PtrSize,
              AnyValue(Ctx.deriveFromMemoryObject(Address)), PtrTy);
  }

  auto HostObj = Allocate(Layout.Size, PtrAlign, "gethostbyname");
  if (!HostObj) {
    Cleanup();
    return IntrusiveRefCntPtr<MemoryObject>();
  }
  Ctx.store(*HostObj, Layout.NameOffset,
            AnyValue(Ctx.deriveFromMemoryObject(NameObj)), PtrTy);
  Ctx.store(*HostObj, Layout.AliasesOffset,
            AnyValue(Ctx.deriveFromMemoryObject(AliasesObj)), PtrTy);
  Ctx.store(*HostObj, Layout.AddrTypeOffset,
            AnyValue(APInt(IntBits, static_cast<uint64_t>(Data.GuestAddrType),
                           /*isSigned=*/true)),
            IntTy);
  Ctx.store(*HostObj, Layout.LengthOffset,
            AnyValue(APInt(IntBits, static_cast<uint64_t>(Data.Length),
                           /*isSigned=*/true)),
            IntTy);
  Ctx.store(*HostObj, Layout.AddrListOffset,
            AnyValue(Ctx.deriveFromMemoryObject(AddressesObj)), PtrTy);
  return HostObj;
}

static IntrusiveRefCntPtr<MemoryObject>
buildGuestServent(Context &Ctx, const ServentData &Data,
                  const ServEntLayout &Layout, uint64_t PtrSize,
                  uint64_t PtrAlign, unsigned IntBits, Type *IntTy,
                  Type *PtrTy) {
  SmallVector<IntrusiveRefCntPtr<MemoryObject>, 8> Allocations;
  auto Cleanup = [&]() {
    for (IntrusiveRefCntPtr<MemoryObject> &Obj : Allocations)
      Ctx.free(*Obj);
    Allocations.clear();
  };
  auto Allocate = [&](uint64_t Size, uint64_t Align,
                      StringRef Name) -> IntrusiveRefCntPtr<MemoryObject> {
    auto Obj = Ctx.allocate(Size, Align, Name, 0, MemInitKind::Zeroed,
                            MemAllocKind::Malloc);
    if (Obj)
      Allocations.push_back(Obj);
    return Obj;
  };

  auto NameObj = allocateGuestString(Ctx, "getservbyname name", Data.Name);
  if (!NameObj)
    return IntrusiveRefCntPtr<MemoryObject>();
  Allocations.push_back(NameObj);

  auto AliasesObj = Allocate((Data.Aliases.size() + 1) * PtrSize, PtrAlign,
                             "getservbyname aliases");
  if (!AliasesObj) {
    Cleanup();
    return IntrusiveRefCntPtr<MemoryObject>();
  }
  for (uint64_t I = 0; I != Data.Aliases.size(); ++I) {
    auto Alias =
        allocateGuestString(Ctx, "getservbyname alias", Data.Aliases[I]);
    if (!Alias) {
      Cleanup();
      return IntrusiveRefCntPtr<MemoryObject>();
    }
    Allocations.push_back(Alias);
    Ctx.store(*AliasesObj, I * PtrSize,
              AnyValue(Ctx.deriveFromMemoryObject(Alias)), PtrTy);
  }

  auto ProtoObj = allocateGuestString(Ctx, "getservbyname proto", Data.Proto);
  if (!ProtoObj) {
    Cleanup();
    return IntrusiveRefCntPtr<MemoryObject>();
  }
  Allocations.push_back(ProtoObj);

  auto ServObj = Allocate(Layout.Size, PtrAlign, "getservbyname");
  if (!ServObj) {
    Cleanup();
    return IntrusiveRefCntPtr<MemoryObject>();
  }
  Ctx.store(*ServObj, Layout.NameOffset,
            AnyValue(Ctx.deriveFromMemoryObject(NameObj)), PtrTy);
  Ctx.store(*ServObj, Layout.AliasesOffset,
            AnyValue(Ctx.deriveFromMemoryObject(AliasesObj)), PtrTy);
  Ctx.store(*ServObj, Layout.PortOffset,
            AnyValue(APInt(IntBits, static_cast<uint64_t>(Data.Port),
                           /*isSigned=*/true)),
            IntTy);
  Ctx.store(*ServObj, Layout.ProtoOffset,
            AnyValue(Ctx.deriveFromMemoryObject(ProtoObj)), PtrTy);
  return ServObj;
}

static IntrusiveRefCntPtr<MemoryObject>
buildGuestProtoent(Context &Ctx, const ProtoentData &Data,
                   const ProtoEntLayout &Layout, uint64_t PtrSize,
                   uint64_t PtrAlign, unsigned IntBits, Type *IntTy,
                   Type *PtrTy) {
  SmallVector<IntrusiveRefCntPtr<MemoryObject>, 8> Allocations;
  auto Cleanup = [&]() {
    for (IntrusiveRefCntPtr<MemoryObject> &Obj : Allocations)
      Ctx.free(*Obj);
    Allocations.clear();
  };
  auto Allocate = [&](uint64_t Size, uint64_t Align,
                      StringRef Name) -> IntrusiveRefCntPtr<MemoryObject> {
    auto Obj = Ctx.allocate(Size, Align, Name, 0, MemInitKind::Zeroed,
                            MemAllocKind::Malloc);
    if (Obj)
      Allocations.push_back(Obj);
    return Obj;
  };

  auto NameObj = allocateGuestString(Ctx, "getprotobyname name", Data.Name);
  if (!NameObj)
    return IntrusiveRefCntPtr<MemoryObject>();
  Allocations.push_back(NameObj);

  auto AliasesObj = Allocate((Data.Aliases.size() + 1) * PtrSize, PtrAlign,
                             "getprotobyname aliases");
  if (!AliasesObj) {
    Cleanup();
    return IntrusiveRefCntPtr<MemoryObject>();
  }
  for (uint64_t I = 0; I != Data.Aliases.size(); ++I) {
    auto Alias =
        allocateGuestString(Ctx, "getprotobyname alias", Data.Aliases[I]);
    if (!Alias) {
      Cleanup();
      return IntrusiveRefCntPtr<MemoryObject>();
    }
    Allocations.push_back(Alias);
    Ctx.store(*AliasesObj, I * PtrSize,
              AnyValue(Ctx.deriveFromMemoryObject(Alias)), PtrTy);
  }

  auto ProtoObj = Allocate(Layout.Size, PtrAlign, "getprotobyname");
  if (!ProtoObj) {
    Cleanup();
    return IntrusiveRefCntPtr<MemoryObject>();
  }
  Ctx.store(*ProtoObj, Layout.NameOffset,
            AnyValue(Ctx.deriveFromMemoryObject(NameObj)), PtrTy);
  Ctx.store(*ProtoObj, Layout.AliasesOffset,
            AnyValue(Ctx.deriveFromMemoryObject(AliasesObj)), PtrTy);
  Ctx.store(*ProtoObj, Layout.ProtoOffset,
            AnyValue(APInt(IntBits, static_cast<uint64_t>(Data.Proto),
                           /*isSigned=*/true)),
            IntTy);
  return ProtoObj;
}

static IntrusiveRefCntPtr<MemoryObject>
buildGuestIfNameIndex(Context &Ctx, const struct if_nameindex *Host,
                      const IfNameIndexLayout &Layout, uint64_t PtrAlign,
                      unsigned IntBits, Type *IntTy, Type *PtrTy) {
  uint64_t Count = 0;
  while (Host[Count].if_index != 0 || Host[Count].if_name)
    ++Count;

  SmallVector<IntrusiveRefCntPtr<MemoryObject>, 16> Allocations;
  auto Cleanup = [&]() {
    for (IntrusiveRefCntPtr<MemoryObject> &Obj : Allocations)
      Ctx.free(*Obj);
    Allocations.clear();
  };

  auto ArrayObj =
      Ctx.allocate((Count + 1) * Layout.Size, PtrAlign, "if_nameindex", 0,
                   MemInitKind::Zeroed, MemAllocKind::Malloc);
  if (!ArrayObj)
    return IntrusiveRefCntPtr<MemoryObject>();
  Allocations.push_back(ArrayObj);

  for (uint64_t I = 0; I != Count; ++I) {
    auto Name = allocateGuestString(Ctx, "if_nameindex name",
                                    StringRef(Host[I].if_name));
    if (!Name) {
      Cleanup();
      return IntrusiveRefCntPtr<MemoryObject>();
    }
    Allocations.push_back(Name);
    Ctx.store(*ArrayObj, I * Layout.Size + Layout.IndexOffset,
              AnyValue(APInt(IntBits, Host[I].if_index)), IntTy);
    Ctx.store(*ArrayObj, I * Layout.Size + Layout.NameOffset,
              AnyValue(Ctx.deriveFromMemoryObject(Name)), PtrTy);
  }
  return ArrayObj;
}

static IntrusiveRefCntPtr<MemoryObject>
buildGuestIfAddrs(Context &Ctx, const ifaddrs *Host,
                  const IfAddrsLayout &Layout, const SockAddrLayout &SockLayout,
                  TargetOS OS, bool GuestLittleEndian, uint64_t PtrAlign,
                  unsigned IntBits, Type *IntTy, Type *PtrTy) {
  SmallVector<IntrusiveRefCntPtr<MemoryObject>, 32> Allocations;
  auto Cleanup = [&]() {
    for (IntrusiveRefCntPtr<MemoryObject> &Obj : Allocations)
      Ctx.free(*Obj);
    Allocations.clear();
  };
  auto Allocate = [&](uint64_t Size, uint64_t Align,
                      StringRef Name) -> IntrusiveRefCntPtr<MemoryObject> {
    auto Obj = Ctx.allocate(Size, Align, Name, 0, MemInitKind::Zeroed,
                            MemAllocKind::Malloc);
    if (Obj)
      Allocations.push_back(Obj);
    return Obj;
  };

  IntrusiveRefCntPtr<MemoryObject> PreviousNode;
  IntrusiveRefCntPtr<MemoryObject> Root;
  for (const ifaddrs *Current = Host; Current; Current = Current->ifa_next) {
    auto Node = Allocate(Layout.Size, PtrAlign, "getifaddrs");
    if (!Node) {
      Cleanup();
      return IntrusiveRefCntPtr<MemoryObject>();
    }

    auto Name = allocateGuestString(Ctx, "getifaddrs name",
                                    Current->ifa_name ? Current->ifa_name : "");
    if (!Name) {
      Cleanup();
      return IntrusiveRefCntPtr<MemoryObject>();
    }
    Allocations.push_back(Name);
    Ctx.store(*Node, Layout.NameOffset,
              AnyValue(Ctx.deriveFromMemoryObject(Name)), PtrTy);
    Ctx.store(*Node, Layout.FlagsOffset,
              AnyValue(APInt(IntBits, Current->ifa_flags)), IntTy);

    auto AddSockAddr = [&](const sockaddr *Address,
                           uint64_t FieldOffset) -> bool {
      if (!Address)
        return true;
      socklen_t HostLength = getHostSockAddrLength(Address);
      if (HostLength == 0)
        return true;
      std::vector<uint8_t> GuestBytes;
      uint32_t GuestLength = 0;
      int Error = 0;
      if (!hostToGuestSockAddr(Address, HostLength, OS, SockLayout,
                               GuestLittleEndian, GuestBytes, GuestLength,
                               Error))
        return true;
      auto Obj = Allocate(std::max<uint32_t>(GuestLength, 1), 1,
                          "getifaddrs sockaddr");
      if (!Obj)
        return false;
      Ctx.storeRawBytes(*Obj, 0, GuestBytes.data(), GuestLength);
      Ctx.store(*Node, FieldOffset, AnyValue(Ctx.deriveFromMemoryObject(Obj)),
                PtrTy);
      return true;
    };

    if (!AddSockAddr(Current->ifa_addr, Layout.AddrOffset) ||
        !AddSockAddr(Current->ifa_netmask, Layout.NetmaskOffset) ||
        !AddSockAddr(Current->ifa_ifu.ifu_broadaddr, Layout.IfuOffset)) {
      Cleanup();
      return IntrusiveRefCntPtr<MemoryObject>();
    }

    if (PreviousNode)
      Ctx.store(*PreviousNode, Layout.NextOffset,
                AnyValue(Ctx.deriveFromMemoryObject(Node)), PtrTy);
    else
      Root = Node;
    PreviousNode = Node;
  }
  return Root;
}

static bool freeGuestAllocation(Context &Ctx, ExecutorBase &Exec,
                                const AnyValue &Ptr, StringRef What) {
  const auto &Pointer = Ptr.asPointer();
  if (Pointer.isNullPtr(0, Ctx.getDataLayout()))
    return true;
  MemoryObject *Obj =
      Ctx.checkProvenance(Pointer, [](const Provenance &) { return true; });
  if (!Obj || Pointer.address() != Obj->getAddress() ||
      !Obj->isHeapAllocated() || Obj->getState() == MemoryObjectState::Freed) {
    Exec.reportImmediateUB() << "invalid " << What << " pointer.";
    return false;
  }
  if (!Ctx.free(*Obj)) {
    Exec.reportImmediateUB() << "failed to free " << What << ".";
    return false;
  }
  return true;
}

static bool freeGuestIfNameIndex(Context &Ctx, ExecutorBase &Exec,
                                 const AnyValue &Ptr,
                                 const IfNameIndexLayout &Layout, Type *PtrTy) {
  const auto &Pointer = Ptr.asPointer();
  if (Pointer.isNullPtr(0, Ctx.getDataLayout()))
    return true;
  MemoryObject *Array =
      Ctx.checkProvenance(Pointer, [](const Provenance &) { return true; });
  if (!Array || Pointer.address() != Array->getAddress() ||
      !Array->isHeapAllocated() ||
      Array->getState() == MemoryObjectState::Freed) {
    Exec.reportImmediateUB() << "if_freenameindex: invalid pointer.";
    return false;
  }

  uint64_t Count = Array->getSize() / Layout.Size;
  for (uint64_t I = 0; I != Count; ++I) {
    uint64_t Offset = I * Layout.Size;
    AnyValue Name = Ctx.load(*Array, Offset + Layout.NameOffset, PtrTy);
    if (!freeGuestAllocation(Ctx, Exec, Name, "if_nameindex name")) {
      Exec.reportImmediateUB() << "if_freenameindex: invalid name.";
      return false;
    }
  }
  if (!Ctx.free(*Array)) {
    Exec.reportImmediateUB() << "if_freenameindex: failed to free array.";
    return false;
  }
  return true;
}

static bool freeGuestIfAddrs(Context &Ctx, ExecutorBase &Exec,
                             const AnyValue &Ptr, const IfAddrsLayout &Layout,
                             Type *PtrTy) {
  AnyValue Current = Ptr;
  while (!Current.asPointer().isNullPtr(0, Ctx.getDataLayout())) {
    const auto &Pointer = Current.asPointer();
    MemoryObject *Node =
        Ctx.checkProvenance(Pointer, [](const Provenance &) { return true; });
    if (!Node || Pointer.address() != Node->getAddress() ||
        !Node->isHeapAllocated() ||
        Node->getState() == MemoryObjectState::Freed) {
      Exec.reportImmediateUB() << "freeifaddrs: invalid ifaddrs pointer.";
      return false;
    }
    AnyValue Name = Ctx.load(*Node, Layout.NameOffset, PtrTy);
    AnyValue Addr = Ctx.load(*Node, Layout.AddrOffset, PtrTy);
    AnyValue Netmask = Ctx.load(*Node, Layout.NetmaskOffset, PtrTy);
    AnyValue Ifu = Ctx.load(*Node, Layout.IfuOffset, PtrTy);
    AnyValue Next = Ctx.load(*Node, Layout.NextOffset, PtrTy);
    if (!freeGuestAllocation(Ctx, Exec, Name, "ifaddrs name") ||
        !freeGuestAllocation(Ctx, Exec, Addr, "ifaddrs address") ||
        !freeGuestAllocation(Ctx, Exec, Netmask, "ifaddrs netmask") ||
        !freeGuestAllocation(Ctx, Exec, Ifu, "ifaddrs broadcast address"))
      return false;
    if (!Ctx.free(*Node)) {
      Exec.reportImmediateUB() << "freeifaddrs: failed to free node.";
      return false;
    }
    Current = Next;
  }
  return true;
}

static int packGuestHostent(Context &Ctx, ExecutorBase &Exec,
                            const HostentData &Data,
                            const HostEntLayout &Layout, const AnyValue &Ret,
                            const AnyValue &Buf, uint64_t BufLen,
                            const AnyValue &Result, const AnyValue &HErrno,
                            uint64_t PtrSize, uint64_t PtrAlign,
                            unsigned IntBits, Type *IntTy, Type *PtrTy) {
  uint64_t Offset = 0;
  uint64_t NameOffset = Offset;
  Offset += Data.Name.size() + 1;

  std::vector<uint64_t> AliasOffsets;
  AliasOffsets.reserve(Data.Aliases.size());
  for (const std::string &Alias : Data.Aliases) {
    AliasOffsets.push_back(Offset);
    Offset += Alias.size() + 1;
  }

  std::vector<uint64_t> AddressOffsets;
  AddressOffsets.reserve(Data.Addresses.size());
  for (const std::vector<uint8_t> &Address : Data.Addresses) {
    AddressOffsets.push_back(Offset);
    Offset += Address.size();
  }

  Offset = alignTo(Offset, PtrAlign);
  uint64_t AliasesArrayOffset = Offset;
  Offset += (Data.Aliases.size() + 1) * PtrSize;
  Offset = alignTo(Offset, PtrAlign);
  uint64_t AddressesArrayOffset = Offset;
  Offset += (Data.Addresses.size() + 1) * PtrSize;
  uint64_t Required = Offset;

  if (Required > BufLen)
    return ERANGE;

  auto [BufObj, BufOffset] =
      Exec.verifyMemAccess(Buf.asPointer(), Required, Align(1),
                           /*IsStore=*/true);
  if (!BufObj)
    return -1;

  Ctx.storeRawBytes(*BufObj, BufOffset + NameOffset, Data.Name.c_str(),
                    Data.Name.size() + 1);
  for (uint64_t I = 0; I != Data.Aliases.size(); ++I)
    Ctx.storeRawBytes(*BufObj, BufOffset + AliasOffsets[I],
                      Data.Aliases[I].c_str(), Data.Aliases[I].size() + 1);
  for (uint64_t I = 0; I != Data.Addresses.size(); ++I)
    Ctx.storeRawBytes(*BufObj, BufOffset + AddressOffsets[I],
                      Data.Addresses[I].data(), Data.Addresses[I].size());

  AnyValue NullPointer = AnyValue::getNullValue(Ctx, PtrTy);
  for (uint64_t I = 0; I != Data.Aliases.size(); ++I)
    Ctx.store(*BufObj, BufOffset + AliasesArrayOffset + I * PtrSize,
              addToPointerOffset(Buf, AliasOffsets[I]), PtrTy);
  Ctx.store(*BufObj,
            BufOffset + AliasesArrayOffset + Data.Aliases.size() * PtrSize,
            NullPointer, PtrTy);
  for (uint64_t I = 0; I != Data.Addresses.size(); ++I)
    Ctx.store(*BufObj, BufOffset + AddressesArrayOffset + I * PtrSize,
              addToPointerOffset(Buf, AddressOffsets[I]), PtrTy);
  Ctx.store(*BufObj,
            BufOffset + AddressesArrayOffset + Data.Addresses.size() * PtrSize,
            NullPointer, PtrTy);

  auto [RetObj, RetOffset] =
      Exec.verifyMemAccess(Ret.asPointer(), Layout.Size, Align(1),
                           /*IsStore=*/true);
  if (!RetObj)
    return -1;
  Ctx.store(*RetObj, RetOffset + Layout.NameOffset,
            addToPointerOffset(Buf, NameOffset), PtrTy);
  Ctx.store(*RetObj, RetOffset + Layout.AliasesOffset,
            addToPointerOffset(Buf, AliasesArrayOffset), PtrTy);
  Ctx.store(*RetObj, RetOffset + Layout.AddrTypeOffset,
            AnyValue(APInt(IntBits, static_cast<uint64_t>(Data.GuestAddrType),
                           /*isSigned=*/true)),
            IntTy);
  Ctx.store(*RetObj, RetOffset + Layout.LengthOffset,
            AnyValue(APInt(IntBits, static_cast<uint64_t>(Data.Length),
                           /*isSigned=*/true)),
            IntTy);
  Ctx.store(*RetObj, RetOffset + Layout.AddrListOffset,
            addToPointerOffset(Buf, AddressesArrayOffset), PtrTy);

  auto [ResultObj, ResultOffset] =
      Exec.verifyMemAccess(Result.asPointer(), PtrSize, Align(1),
                           /*IsStore=*/true);
  if (!ResultObj)
    return -1;
  Ctx.store(*ResultObj, ResultOffset, Ret, PtrTy);
  if (!HErrno.asPointer().isNullPtr(0, Ctx.getDataLayout())) {
    auto [ErrnoObj, ErrnoOffset] =
        Exec.verifyMemAccess(HErrno.asPointer(), 4, Align(1),
                             /*IsStore=*/true);
    if (!ErrnoObj)
      return -1;
    Ctx.store(*ErrnoObj, ErrnoOffset, AnyValue(APInt(IntBits, 0)), IntTy);
  }
  return 0;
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

std::optional<AnyValue> Libc::callSocket(Function &Callee, CallBase &CB,
                                         ArrayRef<AnyValue> Args,
                                         ExecutorBase &Exec) {
  (void)CB;
  if (!ABI)
    return std::nullopt;

  FunctionType *FT = Callee.getFunctionType();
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
  else if (Name == "getnameinfo" &&
           MatchesSignature(CType::Int,
                            {CType::Ptr, CType::Int, CType::Ptr, CType::Int,
                             CType::Ptr, CType::Int, CType::Int}))
    Call = SocketCall::GetNameInfo;
  else if (Name == "gethostbyname" &&
           MatchesSignature(CType::Ptr, {CType::Ptr}))
    Call = SocketCall::GetHostByName;
  else if (Name == "gethostbyname2" &&
           MatchesSignature(CType::Ptr, {CType::Ptr, CType::Int}))
    Call = SocketCall::GetHostByName2;
  else if (Name == "gethostbyaddr" &&
           MatchesSignature(CType::Ptr, {CType::Ptr, CType::Int, CType::Int}))
    Call = SocketCall::GetHostByAddr;
  else if (Name == "gethostbyname_r" &&
           MatchesSignature(CType::Int, {CType::Ptr, CType::Ptr, CType::Ptr,
                                         CType::SizeT, CType::Ptr, CType::Ptr}))
    Call = SocketCall::GetHostByNameR;
  else if (Name == "gethostbyaddr_r" &&
           MatchesSignature(CType::Int,
                            {CType::Ptr, CType::Int, CType::Int, CType::Ptr,
                             CType::Ptr, CType::SizeT, CType::Ptr, CType::Ptr}))
    Call = SocketCall::GetHostByAddrR;
  else if (Name == "getservbyname" &&
           MatchesSignature(CType::Ptr, {CType::Ptr, CType::Ptr}))
    Call = SocketCall::GetServByName;
  else if (Name == "getservbyport" &&
           MatchesSignature(CType::Ptr, {CType::Int, CType::Ptr}))
    Call = SocketCall::GetServByPort;
  else if (Name == "getservent" && MatchesSignature(CType::Ptr, {}))
    Call = SocketCall::GetServEnt;
  else if (Name == "setservent" && MatchesSignature(CType::Void, {CType::Int}))
    Call = SocketCall::SetServEnt;
  else if (Name == "endservent" && MatchesSignature(CType::Void, {}))
    Call = SocketCall::EndServEnt;
  else if (Name == "getprotobyname" &&
           MatchesSignature(CType::Ptr, {CType::Ptr}))
    Call = SocketCall::GetProtoByName;
  else if (Name == "getprotobynumber" &&
           MatchesSignature(CType::Ptr, {CType::Int}))
    Call = SocketCall::GetProtoByNumber;
  else if (Name == "getprotoent" && MatchesSignature(CType::Ptr, {}))
    Call = SocketCall::GetProtoEnt;
  else if (Name == "setprotoent" && MatchesSignature(CType::Void, {CType::Int}))
    Call = SocketCall::SetProtoEnt;
  else if (Name == "endprotoent" && MatchesSignature(CType::Void, {}))
    Call = SocketCall::EndProtoEnt;
  else if (Name == "if_nametoindex" &&
           MatchesSignature(CType::Int, {CType::Ptr}))
    Call = SocketCall::IfNameToIndex;
  else if (Name == "if_indextoname" &&
           MatchesSignature(CType::Ptr, {CType::Int, CType::Ptr}))
    Call = SocketCall::IfIndexToName;
  else if (Name == "if_nameindex" && MatchesSignature(CType::Ptr, {}))
    Call = SocketCall::IfNameIndex;
  else if (Name == "if_freenameindex" &&
           MatchesSignature(CType::Void, {CType::Ptr}))
    Call = SocketCall::IfFreeNameIndex;
  else if (Name == "getifaddrs" && MatchesSignature(CType::Int, {CType::Ptr}))
    Call = SocketCall::GetIfAddrs;
  else if (Name == "freeifaddrs" && MatchesSignature(CType::Void, {CType::Ptr}))
    Call = SocketCall::FreeIfAddrs;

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
  HostEntLayout HostLayout = getHostEntLayout(PtrInfo->Size, PtrInfo->Align);
  ServEntLayout ServLayout = getServEntLayout(PtrInfo->Size, PtrInfo->Align);
  ProtoEntLayout ProtoLayout = getProtoEntLayout(PtrInfo->Size, PtrInfo->Align);
  IfNameIndexLayout IfNameLayout =
      getIfNameIndexLayout(PtrInfo->Size, PtrInfo->Align);
  IfAddrsLayout IfAddrs = getIfAddrsLayout(PtrInfo->Size, PtrInfo->Align);
  bool GuestLE = ABI->isLittleEndian();
  const DataLayout &DL = Ctx.getDataLayout();
  unsigned IntBits = static_cast<unsigned>(IntInfo->Size * 8);
  Type *IntTy = Type::getIntNTy(Ctx.getContext(), IntBits);
  Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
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
    uint64_t FamilyBytesCount = SockLayout.FamilyOffset + SockLayout.FamilySize;
    if (GuestLength < FamilyBytesCount) {
      setErrno(EINVAL);
      return false;
    }
    auto FamilyBytes =
        loadBytes(addToPointer(Ptr.asPointer(), SockLayout.FamilyOffset),
                  SockLayout.FamilySize, Exec);
    if (!FamilyBytes)
      return std::nullopt;
    uint64_t FamilyValue = SockLayout.FamilySize == 1
                               ? (*FamilyBytes)[0]
                               : readU16(*FamilyBytes, 0, GuestLE);
    auto Family = getGuestAddressFamily(OS, static_cast<int>(FamilyValue));

    std::vector<uint8_t> Bytes;
    if (Family && *Family == AddressFamily::Unix) {
      if (GuestLength < SockLayout.UnixPathOffset) {
        setErrno(EINVAL);
        return false;
      }
      uint64_t Available =
          std::min<uint64_t>(GuestLength, SockLayout.UnixSize) -
          SockLayout.UnixPathOffset;
      uint64_t PathCapacity =
          std::min<uint64_t>(Available, SockLayout.UnixPathCapacity);
      std::vector<uint8_t> PathBytes;
      if (PathCapacity != 0) {
        auto First = loadBytes(
            addToPointer(Ptr.asPointer(), SockLayout.UnixPathOffset), 1, Exec);
        if (!First)
          return std::nullopt;
        if ((*First)[0] == 0) {
          // Abstract names use every byte up to the supplied length.
          auto Abstract = loadBytes(
              addToPointer(Ptr.asPointer(), SockLayout.UnixPathOffset),
              PathCapacity, Exec);
          if (!Abstract)
            return std::nullopt;
          PathBytes = std::move(*Abstract);
        } else {
          // Pathname sockets ignore bytes after the terminating null.
          PathBytes.reserve(static_cast<size_t>(PathCapacity));
          for (uint64_t I = 0; I != PathCapacity; ++I) {
            auto Byte = loadBytes(
                addToPointer(Ptr.asPointer(), SockLayout.UnixPathOffset + I), 1,
                Exec);
            if (!Byte)
              return std::nullopt;
            PathBytes.push_back((*Byte)[0]);
            if ((*Byte)[0] == 0)
              break;
          }
        }
      }
      Bytes.assign(
          static_cast<size_t>(SockLayout.UnixPathOffset + PathBytes.size()), 0);
      std::memcpy(Bytes.data() + SockLayout.FamilyOffset, FamilyBytes->data(),
                  FamilyBytes->size());
      if (!PathBytes.empty())
        std::memcpy(Bytes.data() + SockLayout.UnixPathOffset, PathBytes.data(),
                    PathBytes.size());
    } else {
      uint64_t LoadSize = FamilyBytesCount;
      if (Family && *Family == AddressFamily::Inet)
        LoadSize = SockLayout.InetSize;
      else if (Family && *Family == AddressFamily::Inet6)
        LoadSize = SockLayout.Inet6Size;
      if (GuestLength < LoadSize) {
        setErrno(EINVAL);
        return false;
      }
      auto Loaded = loadBytes(Ptr, LoadSize, Exec);
      if (!Loaded)
        return std::nullopt;
      Bytes = std::move(*Loaded);
    }

    int Error = 0;
    if (!guestToHostSockAddr(Bytes, OS, SockLayout, GuestLE, Storage, Length,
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
    auto [LengthObj, LengthOffset] = Exec.verifyMemAccess(
        LengthPtr.asPointer(), 4, Align(1), /*IsStore=*/true);
    (void)LengthOffset;
    if (!LengthObj)
      return false;
    Capacity = *Value;
    uint64_t Check = std::min<uint64_t>(Capacity, 128);
    if (Check != 0) {
      auto [Obj, Offset] = Exec.verifyMemAccess(AddrPtr.asPointer(), Check,
                                                Align(1), /*IsStore=*/true);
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
    MemoryObject *Obj =
        Ctx.checkProvenance(Pointer, [](const Provenance &) { return true; });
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
  auto ValidateWritable = [&](const AnyValue &Ptr, uint64_t Size) {
    if (IsNull(Ptr))
      return false;
    auto [Obj, Offset] = Exec.verifyMemAccess(Ptr.asPointer(), Size, Align(1),
                                              /*IsStore=*/true);
    (void)Offset;
    return Obj != nullptr;
  };
  auto StoreNullResult = [&](const AnyValue &ResultPtr) {
    Exec.store(ResultPtr, Align(1), AnyValue::getNullValue(Ctx, PtrTy), PtrTy);
  };
  auto StoreHErrno = [&](const AnyValue &HErrnoPtr, int Value) {
    if (IsNull(HErrnoPtr))
      return;
    Exec.store(HErrnoPtr, Align(1),
               AnyValue(APInt(IntBits, static_cast<uint64_t>(Value),
                              /*isSigned=*/true)),
               IntTy);
  };
  auto RunHostentR = [&](const hostent *Host, int HostError,
                         const AnyValue &RetPtr, const AnyValue &BufPtr,
                         uint64_t BufLen, const AnyValue &ResultPtr,
                         const AnyValue &HErrnoPtr) -> std::optional<AnyValue> {
    if (!Host) {
      if (errno != 0)
        setErrno(errno);
      else
        setErrno(hostentErrorToErrno(HostError));
      StoreNullResult(ResultPtr);
      StoreHErrno(HErrnoPtr, HostError);
      return IntValue(0);
    }
    std::optional<HostentData> Data = copyHostent(Host, OS);
    if (!Data) {
      StoreNullResult(ResultPtr);
      StoreHErrno(HErrnoPtr, NO_RECOVERY);
      setErrno(EAFNOSUPPORT);
      return IntValue(0);
    }
    int Status = packGuestHostent(Ctx, Exec, *Data, HostLayout, RetPtr, BufPtr,
                                  BufLen, ResultPtr, HErrnoPtr, PtrSize,
                                  PtrAlign, IntBits, IntTy, PtrTy);
    if (Status == 0)
      return IntValue(0);
    if (Status == ERANGE) {
      StoreNullResult(ResultPtr);
      StoreHErrno(HErrnoPtr, ERANGE);
      setErrno(ERANGE);
      return IntValue(ERANGE);
    }
    return AnyValue::poison();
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

    if (!checkNonNullPointer(Args[3], "socketpair", "sv", Exec, Ctx))
      return AnyValue::poison();
    auto [Obj, Offset] =
        Exec.verifyMemAccess(Args[3].asPointer(), IntInfo->Size * 2,
                             Align(IntInfo->Align), /*IsStore=*/true);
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
    if (!checkNonNullPointer(Args[1], Name, "address", Exec, Ctx))
      return AnyValue::poison();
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
      if (!checkNonNullPointer(Args[2], Name, "address length", Exec, Ctx))
        return AnyValue::poison();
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
        if (!checkNonNullPointer(Args[1], Name, "buffer", Exec, Ctx))
          return AnyValue::poison();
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
    if (!checkNonNullPointer(Args[1], Name, "buffer", Exec, Ctx))
      return AnyValue::poison();
    auto [Obj, Offset] =
        Exec.verifyMemAccess(Args[1].asPointer(), Count, Align(1),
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
        if (!checkNonNullPointer(Args[1], Name, "buffer", Exec, Ctx))
          return AnyValue::poison();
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
      if (!checkNonNullPointer(Args[1], Name, "buffer", Exec, Ctx))
        return AnyValue::poison();
      auto [Obj, Offset] =
          Exec.verifyMemAccess(Args[1].asPointer(), Count, Align(1),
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
      if (!checkNonNullPointer(Args[5], Name, "address length", Exec, Ctx))
        return AnyValue::poison();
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
    if (!checkNonNullPointer(Args[1], Name, "address", Exec, Ctx) ||
        !checkNonNullPointer(Args[2], Name, "address length", Exec, Ctx))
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
    if (!checkNonNullPointer(Args[3], Name, "value", Exec, Ctx) ||
        !checkNonNullPointer(Args[4], Name, "length", Exec, Ctx))
      return AnyValue::poison();
    if (!ValidateWritable(Args[4], 4))
      return AnyValue::poison();
    auto Capacity = LoadU32At(Args[4]);
    if (!Capacity)
      return AnyValue::poison();
    if (*Capacity < 4) {
      setErrno(EINVAL);
      return IntValue(-1);
    }
    auto [Obj, Offset] =
        Exec.verifyMemAccess(Args[3].asPointer(), 4, Align(IntInfo->Align),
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
    uint64_t Length = Args[4].asInteger().getZExtValue();
    if (Length != 0 && !checkNonNullPointer(Args[3], Name, "value", Exec, Ctx))
      return AnyValue::poison();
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

    if (!checkNonNullPointer(Args[3], Name, "result", Exec, Ctx))
      return AnyValue::poison();
    auto [ResObj, ResOffset] =
        Exec.verifyMemAccess(Args[3].asPointer(), PtrSize, Align(PtrAlign),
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

    SmallVector<IntrusiveRefCntPtr<MemoryObject>, 8> Allocations;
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
        AddrObj =
            Ctx.allocate(GuestAddrLength, getMaxAlign(), "getaddrinfo addr", 0,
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
          consumeError(Canon.takeError());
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
      MemoryObject *Node =
          Ctx.checkProvenance(Pointer, [](const Provenance &) { return true; });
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
      consumeError(Str.takeError());
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return AnyValue(Ctx.deriveFromMemoryObject(*Str));
  }
  case SocketCall::GetNameInfo: {
    sockaddr_storage Storage{};
    socklen_t HostLength = 0;
    std::optional<bool> Loaded = LoadSockAddr(
        Args[0], Args[1], /*AllowNull=*/false, Storage, HostLength);
    if (!Loaded)
      return AnyValue::poison();
    if (!*Loaded)
      return IntValue(guestGaiError(
          OS, errno == EAFNOSUPPORT ? GaiError::Family : GaiError::Fail));

    int GuestFlags = static_cast<int>(Args[6].asInteger().getSExtValue());
    int Flags = 0;
    if (GuestFlags & 1)
      Flags |= NI_NUMERICHOST;
    if (GuestFlags & 2)
      Flags |= NI_NUMERICSERV;
    if (GuestFlags & 4)
      Flags |= NI_NOFQDN;
    if (GuestFlags & 8)
      Flags |= NI_NAMEREQD;
    if (GuestFlags & 16)
      Flags |= NI_DGRAM;

    std::vector<char> HostName;
    std::vector<char> HostService;
    char *NamePtr = nullptr;
    socklen_t NameLen = 0;
    if (!IsNull(Args[2])) {
      uint64_t Len = Args[3].asInteger().getZExtValue();
      if (Len > (1u << 20))
        return IntValue(guestGaiError(OS, GaiError::Overflow));
      NameLen = static_cast<socklen_t>(Len);
      HostName.resize(NameLen + 1);
      NamePtr = HostName.data();
    }
    char *ServicePtr = nullptr;
    socklen_t ServiceLen = 0;
    if (!IsNull(Args[4])) {
      uint64_t Len = Args[5].asInteger().getZExtValue();
      if (Len > (1u << 20))
        return IntValue(guestGaiError(OS, GaiError::Overflow));
      ServiceLen = static_cast<socklen_t>(Len);
      HostService.resize(ServiceLen + 1);
      ServicePtr = HostService.data();
    }

    errno = 0;
    int HostResult =
        ::getnameinfo(reinterpret_cast<const sockaddr *>(&Storage), HostLength,
                      NamePtr, NameLen, ServicePtr, ServiceLen, Flags);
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
    if (NamePtr) {
      size_t Size = ::strlen(NamePtr) + 1;
      if (!storeBytes(
              Args[2],
              ArrayRef<uint8_t>(reinterpret_cast<uint8_t *>(NamePtr), Size),
              Exec))
        return AnyValue::poison();
    }
    if (ServicePtr) {
      size_t Size = ::strlen(ServicePtr) + 1;
      if (!storeBytes(
              Args[4],
              ArrayRef<uint8_t>(reinterpret_cast<uint8_t *>(ServicePtr), Size),
              Exec))
        return AnyValue::poison();
    }
    return IntValue(0);
  }
  case SocketCall::GetHostByName:
  case SocketCall::GetHostByName2: {
    if (!checkNonNullPointer(Args[0], Name, "name", Exec, Ctx))
      return AnyValue::poison();
    auto Name = Exec.readCString(Args[0].asPointer());
    if (!Name)
      return AnyValue::poison();

    int HostFamily = AF_INET;
    if (*Call == SocketCall::GetHostByName2) {
      int GuestFamily = static_cast<int>(Args[1].asInteger().getSExtValue());
      std::optional<AddressFamily> Family =
          getGuestAddressFamily(OS, GuestFamily);
      if (!Family) {
        setErrno(EAFNOSUPPORT);
        return nullPointer();
      }
      HostFamily = getHostFamily(*Family);
    }

    errno = 0;
    hostent *Host = *Call == SocketCall::GetHostByName
                        ? ::gethostbyname(Name->c_str())
                        : ::gethostbyname2(Name->c_str(), HostFamily);
    if (!Host) {
      if (errno != 0)
        setErrno(errno);
      else
        setErrno(hostentErrorToErrno(h_errno));
      return nullPointer();
    }
    std::optional<HostentData> Data = copyHostent(Host, OS);
    if (!Data) {
      setErrno(EAFNOSUPPORT);
      return nullPointer();
    }
    auto Obj = buildGuestHostent(Ctx, *Data, HostLayout, PtrSize, PtrAlign,
                                 IntBits, IntTy, PtrTy);
    if (!Obj) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return AnyValue(Ctx.deriveFromMemoryObject(std::move(Obj)));
  }
  case SocketCall::GetHostByAddr: {
    if (!checkNonNullPointer(Args[0], Name, "address", Exec, Ctx))
      return AnyValue::poison();
    uint64_t Length = Args[1].asInteger().getZExtValue();
    if (Length > 128) {
      setErrno(EINVAL);
      return nullPointer();
    }
    auto Bytes = loadBytes(Args[0], Length, Exec);
    if (!Bytes)
      return AnyValue::poison();
    int GuestFamily = static_cast<int>(Args[2].asInteger().getSExtValue());
    std::optional<AddressFamily> Family =
        getGuestAddressFamily(OS, GuestFamily);
    if (!Family) {
      setErrno(EAFNOSUPPORT);
      return nullPointer();
    }

    errno = 0;
    hostent *Host = ::gethostbyaddr(
        Bytes->data(), static_cast<socklen_t>(Length), getHostFamily(*Family));
    if (!Host) {
      if (errno != 0)
        setErrno(errno);
      else
        setErrno(hostentErrorToErrno(h_errno));
      return nullPointer();
    }
    std::optional<HostentData> Data = copyHostent(Host, OS);
    if (!Data) {
      setErrno(EAFNOSUPPORT);
      return nullPointer();
    }
    auto Obj = buildGuestHostent(Ctx, *Data, HostLayout, PtrSize, PtrAlign,
                                 IntBits, IntTy, PtrTy);
    if (!Obj) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return AnyValue(Ctx.deriveFromMemoryObject(std::move(Obj)));
  }
  case SocketCall::GetHostByNameR: {
    if (!checkNonNullPointer(Args[0], Name, "name", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], Name, "hostent", Exec, Ctx) ||
        !checkNonNullPointer(Args[2], Name, "buffer", Exec, Ctx) ||
        !checkNonNullPointer(Args[4], Name, "result", Exec, Ctx))
      return AnyValue::poison();
    if (!ValidateWritable(Args[1], HostLayout.Size) ||
        !ValidateWritable(Args[4], PtrSize) ||
        (!IsNull(Args[5]) && !ValidateWritable(Args[5], 4)))
      return AnyValue::poison();
    auto Name = Exec.readCString(Args[0].asPointer());
    if (!Name)
      return AnyValue::poison();

    uint64_t BufLen = Args[3].asInteger().getZExtValue();
    errno = 0;
    hostent *Host = ::gethostbyname(Name->c_str());
    int HostError = h_errno;
    return RunHostentR(Host, HostError, Args[1], Args[2], BufLen, Args[4],
                       Args[5]);
  }
  case SocketCall::GetHostByAddrR: {
    if (!checkNonNullPointer(Args[0], Name, "address", Exec, Ctx) ||
        !checkNonNullPointer(Args[3], Name, "hostent", Exec, Ctx) ||
        !checkNonNullPointer(Args[4], Name, "buffer", Exec, Ctx) ||
        !checkNonNullPointer(Args[6], Name, "result", Exec, Ctx))
      return AnyValue::poison();
    if (!ValidateWritable(Args[3], HostLayout.Size) ||
        !ValidateWritable(Args[6], PtrSize) ||
        (!IsNull(Args[7]) && !ValidateWritable(Args[7], 4)))
      return AnyValue::poison();
    uint64_t Length = Args[1].asInteger().getZExtValue();
    if (Length > 128) {
      setErrno(EINVAL);
      return IntValue(EINVAL);
    }
    auto Bytes = loadBytes(Args[0], Length, Exec);
    if (!Bytes)
      return AnyValue::poison();
    int GuestFamily = static_cast<int>(Args[2].asInteger().getSExtValue());
    std::optional<AddressFamily> Family =
        getGuestAddressFamily(OS, GuestFamily);
    if (!Family) {
      StoreNullResult(Args[6]);
      StoreHErrno(Args[7], NO_RECOVERY);
      setErrno(EAFNOSUPPORT);
      return IntValue(0);
    }

    uint64_t BufLen = Args[5].asInteger().getZExtValue();
    errno = 0;
    hostent *Host = ::gethostbyaddr(
        Bytes->data(), static_cast<socklen_t>(Length), getHostFamily(*Family));
    int HostError = h_errno;
    return RunHostentR(Host, HostError, Args[3], Args[4], BufLen, Args[6],
                       Args[7]);
  }
  case SocketCall::GetServByName: {
    if (!checkNonNullPointer(Args[0], Name, "name", Exec, Ctx))
      return AnyValue::poison();
    auto Name = Exec.readCString(Args[0].asPointer());
    if (!Name)
      return AnyValue::poison();
    std::string ProtoStorage;
    const char *Proto = nullptr;
    if (!IsNull(Args[1])) {
      auto Value = Exec.readCString(Args[1].asPointer());
      if (!Value)
        return AnyValue::poison();
      ProtoStorage = std::move(*Value);
      Proto = ProtoStorage.c_str();
    }

    errno = 0;
    servent *Host = ::getservbyname(Name->c_str(), Proto);
    if (!Host) {
      if (errno != 0)
        setErrno(errno);
      else
        setErrno(ENOENT);
      return nullPointer();
    }
    std::optional<ServentData> Data = copyServent(Host, GuestLE);
    if (!Data) {
      setErrno(EAFNOSUPPORT);
      return nullPointer();
    }
    auto Obj = buildGuestServent(Ctx, *Data, ServLayout, PtrSize, PtrAlign,
                                 IntBits, IntTy, PtrTy);
    if (!Obj) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return AnyValue(Ctx.deriveFromMemoryObject(std::move(Obj)));
  }
  case SocketCall::GetServByPort: {
    uint16_t NetworkPort =
        static_cast<uint16_t>(Args[0].asInteger().getZExtValue());
    uint16_t Port = GuestLE ? byteSwap16(NetworkPort) : NetworkPort;
    std::string ProtoStorage;
    const char *Proto = nullptr;
    if (!IsNull(Args[1])) {
      auto Value = Exec.readCString(Args[1].asPointer());
      if (!Value)
        return AnyValue::poison();
      ProtoStorage = std::move(*Value);
      Proto = ProtoStorage.c_str();
    }

    errno = 0;
    servent *Host = ::getservbyport(static_cast<int>(htons(Port)), Proto);
    if (!Host) {
      if (errno != 0)
        setErrno(errno);
      else
        setErrno(ENOENT);
      return nullPointer();
    }
    std::optional<ServentData> Data = copyServent(Host, GuestLE);
    if (!Data) {
      setErrno(EAFNOSUPPORT);
      return nullPointer();
    }
    auto Obj = buildGuestServent(Ctx, *Data, ServLayout, PtrSize, PtrAlign,
                                 IntBits, IntTy, PtrTy);
    if (!Obj) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return AnyValue(Ctx.deriveFromMemoryObject(std::move(Obj)));
  }
  case SocketCall::GetServEnt: {
    errno = 0;
    servent *Host = ::getservent();
    if (!Host) {
      if (errno != 0)
        setErrno(errno);
      return nullPointer();
    }
    std::optional<ServentData> Data = copyServent(Host, GuestLE);
    if (!Data) {
      setErrno(EAFNOSUPPORT);
      return nullPointer();
    }
    auto Obj = buildGuestServent(Ctx, *Data, ServLayout, PtrSize, PtrAlign,
                                 IntBits, IntTy, PtrTy);
    if (!Obj) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return AnyValue(Ctx.deriveFromMemoryObject(std::move(Obj)));
  }
  case SocketCall::SetServEnt: {
    ::setservent(static_cast<int>(Args[0].asInteger().getSExtValue()));
    return AnyValue();
  }
  case SocketCall::EndServEnt: {
    ::endservent();
    return AnyValue();
  }
  case SocketCall::GetProtoByName: {
    if (!checkNonNullPointer(Args[0], Name, "name", Exec, Ctx))
      return AnyValue::poison();
    auto Name = Exec.readCString(Args[0].asPointer());
    if (!Name)
      return AnyValue::poison();

    errno = 0;
    protoent *Host = ::getprotobyname(Name->c_str());
    if (!Host) {
      if (errno != 0)
        setErrno(errno);
      else
        setErrno(ENOENT);
      return nullPointer();
    }
    std::optional<ProtoentData> Data = copyProtoent(Host);
    if (!Data) {
      setErrno(EAFNOSUPPORT);
      return nullPointer();
    }
    auto Obj = buildGuestProtoent(Ctx, *Data, ProtoLayout, PtrSize, PtrAlign,
                                  IntBits, IntTy, PtrTy);
    if (!Obj) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return AnyValue(Ctx.deriveFromMemoryObject(std::move(Obj)));
  }
  case SocketCall::GetProtoByNumber: {
    int Proto = static_cast<int>(Args[0].asInteger().getSExtValue());
    errno = 0;
    protoent *Host = ::getprotobynumber(Proto);
    if (!Host) {
      if (errno != 0)
        setErrno(errno);
      else
        setErrno(ENOENT);
      return nullPointer();
    }
    std::optional<ProtoentData> Data = copyProtoent(Host);
    if (!Data) {
      setErrno(EAFNOSUPPORT);
      return nullPointer();
    }
    auto Obj = buildGuestProtoent(Ctx, *Data, ProtoLayout, PtrSize, PtrAlign,
                                  IntBits, IntTy, PtrTy);
    if (!Obj) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return AnyValue(Ctx.deriveFromMemoryObject(std::move(Obj)));
  }
  case SocketCall::GetProtoEnt: {
    errno = 0;
    protoent *Host = ::getprotoent();
    if (!Host) {
      if (errno != 0)
        setErrno(errno);
      return nullPointer();
    }
    std::optional<ProtoentData> Data = copyProtoent(Host);
    if (!Data) {
      setErrno(EAFNOSUPPORT);
      return nullPointer();
    }
    auto Obj = buildGuestProtoent(Ctx, *Data, ProtoLayout, PtrSize, PtrAlign,
                                  IntBits, IntTy, PtrTy);
    if (!Obj) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return AnyValue(Ctx.deriveFromMemoryObject(std::move(Obj)));
  }
  case SocketCall::SetProtoEnt: {
    ::setprotoent(static_cast<int>(Args[0].asInteger().getSExtValue()));
    return AnyValue();
  }
  case SocketCall::EndProtoEnt: {
    ::endprotoent();
    return AnyValue();
  }
  case SocketCall::IfNameToIndex: {
    if (!checkNonNullPointer(Args[0], Name, "name", Exec, Ctx))
      return AnyValue::poison();
    auto Name = Exec.readCString(Args[0].asPointer());
    if (!Name)
      return AnyValue::poison();
    errno = 0;
    unsigned int Index = ::if_nametoindex(Name->c_str());
    if (Index == 0) {
      if (errno != 0)
        setErrno(errno);
      return IntValue(0);
    }
    return IntValue(Index);
  }
  case SocketCall::IfIndexToName: {
    if (!checkNonNullPointer(Args[1], Name, "name", Exec, Ctx))
      return AnyValue::poison();
    unsigned int Index =
        static_cast<unsigned int>(Args[0].asInteger().getZExtValue());
    char Name[IF_NAMESIZE];
    errno = 0;
    if (!::if_indextoname(Index, Name)) {
      if (errno != 0)
        setErrno(errno);
      return nullPointer();
    }
    size_t Length = std::strlen(Name) + 1;
    if (!storeBytes(
            Args[1],
            ArrayRef<uint8_t>(reinterpret_cast<const uint8_t *>(Name), Length),
            Exec))
      return AnyValue::poison();
    return Args[1];
  }
  case SocketCall::IfNameIndex: {
    errno = 0;
    struct if_nameindex *Host = ::if_nameindex();
    if (!Host) {
      if (errno != 0)
        setErrno(errno);
      return nullPointer();
    }
    auto Obj = buildGuestIfNameIndex(Ctx, Host, IfNameLayout, PtrAlign, IntBits,
                                     IntTy, PtrTy);
    ::if_freenameindex(Host);
    if (!Obj) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return AnyValue(Ctx.deriveFromMemoryObject(std::move(Obj)));
  }
  case SocketCall::IfFreeNameIndex: {
    if (!freeGuestIfNameIndex(Ctx, Exec, Args[0], IfNameLayout, PtrTy))
      return AnyValue::poison();
    return AnyValue();
  }
  case SocketCall::GetIfAddrs: {
    if (!checkNonNullPointer(Args[0], Name, "result", Exec, Ctx))
      return AnyValue::poison();
    auto [ResultObj, ResultOffset] =
        Exec.verifyMemAccess(Args[0].asPointer(), PtrSize, Align(1),
                             /*IsStore=*/true);
    if (!ResultObj)
      return AnyValue::poison();
    Ctx.store(*ResultObj, ResultOffset, AnyValue::getNullValue(Ctx, PtrTy),
              PtrTy);

    errno = 0;
    ifaddrs *Host = nullptr;
    if (::getifaddrs(&Host) != 0) {
      if (errno != 0)
        setErrno(errno);
      return IntValue(-1);
    }
    bool HadHost = Host != nullptr;
    auto Root = buildGuestIfAddrs(Ctx, Host, IfAddrs, SockLayout, OS, GuestLE,
                                  PtrAlign, IntBits, IntTy, PtrTy);
    ::freeifaddrs(Host);
    if (!Root) {
      if (HadHost) {
        setErrno(ErrnoNoMem);
        return IntValue(-1);
      }
      return IntValue(0);
    }
    Ctx.store(*ResultObj, ResultOffset,
              AnyValue(Ctx.deriveFromMemoryObject(Root)), PtrTy);
    return IntValue(0);
  }
  case SocketCall::FreeIfAddrs: {
    if (!freeGuestIfAddrs(Ctx, Exec, Args[0], IfAddrs, PtrTy))
      return AnyValue::poison();
    return AnyValue();
  }
  }
  llvm_unreachable("unhandled socket call");
}

} // namespace pllvm::ubi
