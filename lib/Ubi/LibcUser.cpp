// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <grp.h>
#include <pwd.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace pllvm::ubi {

using llvm::Align;
using llvm::APInt;
using llvm::ArrayRef;
using llvm::CallBase;
using llvm::Function;
using llvm::FunctionType;
using llvm::IntrusiveRefCntPtr;
using llvm::PointerType;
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

#if defined(_WIN32)

std::optional<AnyValue> Libc::callUser(Function &Callee, CallBase &CB,
                                       ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  (void)Callee;
  (void)CB;
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

#else

namespace {

enum class UserOp {
  GetPwNam,
  GetPwUid,
  GetPwNamR,
  GetPwUidR,
  GetGrNam,
  GetGrGid,
  GetGrNamR,
  GetGrGidR,
  SetPwEnt,
  GetPwEnt,
  EndPwEnt,
  SetGrEnt,
  GetGrEnt,
  EndGrEnt,
  GetGroups,
  SetGroups,
  InitGroups,
};

struct UserProto {
  StringLiteral Name;
  UserOp Op;
  CType Return;
  ArrayRef<CType> Params = {};
};

static const CType PtrParam[] = {CType::Ptr};
static const CType IntParam[] = {CType::Int};
static const CType PwNameRParams[] = {CType::Ptr, CType::Ptr, CType::Ptr,
                                      CType::SizeT, CType::Ptr};
static const CType PwUidRParams[] = {CType::Int, CType::Ptr, CType::Ptr,
                                     CType::SizeT, CType::Ptr};
static const CType GetGroupsParams[] = {CType::Int, CType::Ptr};
static const CType SetGroupsParams[] = {CType::SizeT, CType::Ptr};
static const CType InitGroupsParams[] = {CType::Ptr, CType::Int};

static const UserProto UserProtos[] = {
    {"getpwnam", UserOp::GetPwNam, CType::Ptr, PtrParam},
    {"getpwuid", UserOp::GetPwUid, CType::Ptr, IntParam},
    {"getpwnam_r", UserOp::GetPwNamR, CType::Int, PwNameRParams},
    {"getpwuid_r", UserOp::GetPwUidR, CType::Int, PwUidRParams},
    {"getgrnam", UserOp::GetGrNam, CType::Ptr, PtrParam},
    {"getgrgid", UserOp::GetGrGid, CType::Ptr, IntParam},
    {"getgrnam_r", UserOp::GetGrNamR, CType::Int, PwNameRParams},
    {"getgrgid_r", UserOp::GetGrGidR, CType::Int, PwUidRParams},
    {"setpwent", UserOp::SetPwEnt, CType::Void},
    {"getpwent", UserOp::GetPwEnt, CType::Ptr},
    {"endpwent", UserOp::EndPwEnt, CType::Void},
    {"setgrent", UserOp::SetGrEnt, CType::Void},
    {"getgrent", UserOp::GetGrEnt, CType::Ptr},
    {"endgrent", UserOp::EndGrEnt, CType::Void},
    {"getgroups", UserOp::GetGroups, CType::Int, GetGroupsParams},
    {"setgroups", UserOp::SetGroups, CType::Int, SetGroupsParams},
    {"initgroups", UserOp::InitGroups, CType::Int, InitGroupsParams},
};

// Linux struct passwd: two leading char pointers, the 32-bit uid_t and gid_t,
// then three more char pointers.
static const CType PasswdFieldTypes[] = {CType::Ptr, CType::Ptr, CType::Int,
                                         CType::Int, CType::Ptr, CType::Ptr,
                                         CType::Ptr};

// Linux struct group: two char pointers, gid_t, and a char ** member array.
static const CType GroupFieldTypes[] = {CType::Ptr, CType::Ptr, CType::Int,
                                        CType::Ptr};

struct PasswdLayout {
  CStructLayout Record;
  unsigned IntBits = 0;
};

struct GroupLayout {
  CStructLayout Record;
  unsigned IntBits = 0;
  uint64_t PtrSize = 0;
  uint64_t PtrAlign = 1;
};

struct HostPasswd {
  std::string Name;
  std::string Passwd;
  std::string Gecos;
  std::string Dir;
  std::string Shell;
  uint64_t Uid = 0;
  uint64_t Gid = 0;
};

struct HostGroup {
  std::string Name;
  std::string Passwd;
  uint64_t Gid = 0;
  std::vector<std::string> Members;
};

struct UserState {
  IntrusiveRefCntPtr<MemoryObject> PasswdRecord;
  IntrusiveRefCntPtr<MemoryObject> PasswdBuffer;
  IntrusiveRefCntPtr<MemoryObject> GroupRecord;
  IntrusiveRefCntPtr<MemoryObject> GroupBuffer;
};

/// Guest buffer that holds the strings of one struct passwd.
struct PasswdBuffer {
  std::vector<uint8_t> Bytes;
  uint64_t Name = 0;
  uint64_t Passwd = 0;
  uint64_t Gecos = 0;
  uint64_t Dir = 0;
  uint64_t Shell = 0;
};

/// Guest buffer that holds the strings and the member vector of one
/// struct group.
struct GroupBuffer {
  std::vector<uint8_t> Bytes;
  uint64_t Name = 0;
  uint64_t Passwd = 0;
  uint64_t Members = 0;
  std::vector<uint64_t> MemberOffsets;
};

constexpr int LookupNotFound = -1;
constexpr int GuestRangeError = 34;
constexpr size_t InitialHostEntryBuffer = 1024;
constexpr size_t MaxHostEntryBuffer = 1 << 20;
constexpr uint64_t MaxGroups = 65536;

} // namespace

static bool matchesProto(const TargetABI &ABI, const UserProto &Proto,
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

static UserState &getUserState(Context &Ctx) {
  static llvm::DenseMap<const Context *, UserState> States;
  return States[&Ctx];
}

static std::optional<PasswdLayout>
getPasswdLayout(const TargetABI &ABI, StringRef Caller, ExecutorBase &Exec) {
  std::optional<CStructLayout> Record = ABI.layout(PasswdFieldTypes);
  std::optional<CTypeInfo> IntInfo = ABI.getCType(CType::Int);
  if (!Record || !IntInfo || IntInfo->Size == 0 ||
      Record->Fields.size() != std::size(PasswdFieldTypes)) {
    Exec.reportError() << Caller << ": unsupported target ABI.";
    return std::nullopt;
  }
  return PasswdLayout{std::move(*Record),
                      static_cast<unsigned>(IntInfo->Size * 8)};
}

static std::optional<GroupLayout>
getGroupLayout(const TargetABI &ABI, StringRef Caller, ExecutorBase &Exec) {
  std::optional<CStructLayout> Record = ABI.layout(GroupFieldTypes);
  std::optional<CTypeInfo> IntInfo = ABI.getCType(CType::Int);
  std::optional<CTypeInfo> PtrInfo = ABI.getCType(CType::Ptr);
  if (!Record || !IntInfo || !PtrInfo || IntInfo->Size == 0 ||
      PtrInfo->Size == 0 ||
      Record->Fields.size() != std::size(GroupFieldTypes)) {
    Exec.reportError() << Caller << ": unsupported target ABI.";
    return std::nullopt;
  }
  return GroupLayout{std::move(*Record),
                     static_cast<unsigned>(IntInfo->Size * 8), PtrInfo->Size,
                     PtrInfo->Align};
}

static uint64_t appendString(std::vector<uint8_t> &Bytes, StringRef Value) {
  uint64_t Offset = Bytes.size();
  Bytes.insert(Bytes.end(), Value.begin(), Value.end());
  Bytes.push_back(0);
  return Offset;
}

static PasswdBuffer buildPasswdBuffer(const HostPasswd &Entry) {
  PasswdBuffer Buffer;
  Buffer.Name = appendString(Buffer.Bytes, Entry.Name);
  Buffer.Passwd = appendString(Buffer.Bytes, Entry.Passwd);
  Buffer.Gecos = appendString(Buffer.Bytes, Entry.Gecos);
  Buffer.Dir = appendString(Buffer.Bytes, Entry.Dir);
  Buffer.Shell = appendString(Buffer.Bytes, Entry.Shell);
  return Buffer;
}

static GroupBuffer buildGroupBuffer(const HostGroup &Entry, uint64_t PtrSize) {
  GroupBuffer Buffer;
  Buffer.Name = appendString(Buffer.Bytes, Entry.Name);
  Buffer.Passwd = appendString(Buffer.Bytes, Entry.Passwd);
  Buffer.MemberOffsets.reserve(Entry.Members.size());
  for (const std::string &Member : Entry.Members)
    Buffer.MemberOffsets.push_back(appendString(Buffer.Bytes, Member));
  uint64_t MembersOffset = llvm::alignTo(Buffer.Bytes.size(), PtrSize);
  Buffer.Bytes.resize(MembersOffset + (Entry.Members.size() + 1) * PtrSize, 0);
  Buffer.Members = MembersOffset;
  return Buffer;
}

static AnyValue addPointerOffset(const AnyValue &Ptr, uint64_t Offset) {
  const auto &Pointer = Ptr.asPointer();
  APInt Address =
      Pointer.address() + APInt(Pointer.address().getBitWidth(), Offset);
  return AnyValue(Pointer.getWithNewAddr(Address));
}

static AnyValue intResult(ExecutorBase &Exec, int Value) {
  return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(Value),
                        /*isSigned=*/true));
}

static void storePasswdRecord(Context &Ctx, MemoryObject &Record,
                              uint64_t RecordOffset, const PasswdLayout &Layout,
                              const HostPasswd &Entry,
                              const AnyValue &BufferBase,
                              const PasswdBuffer &Buffer) {
  Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
  Type *IntTy = Type::getIntNTy(Ctx.getContext(), Layout.IntBits);
  const uint64_t StringOffsets[] = {Buffer.Name, Buffer.Passwd, Buffer.Gecos,
                                    Buffer.Dir, Buffer.Shell};
  const unsigned PointerFields[] = {0, 1, 4, 5, 6};
  for (unsigned I = 0; I != std::size(PointerFields); ++I)
    Ctx.store(Record,
              RecordOffset + Layout.Record.Fields[PointerFields[I]].Offset,
              addPointerOffset(BufferBase, StringOffsets[I]), PtrTy);
  Ctx.store(Record, RecordOffset + Layout.Record.Fields[2].Offset,
            AnyValue(APInt(Layout.IntBits, Entry.Uid)), IntTy);
  Ctx.store(Record, RecordOffset + Layout.Record.Fields[3].Offset,
            AnyValue(APInt(Layout.IntBits, Entry.Gid)), IntTy);
}

static void storeGroupRecord(Context &Ctx, MemoryObject &Record,
                             uint64_t RecordOffset, const GroupLayout &Layout,
                             const HostGroup &Entry, const AnyValue &BufferBase,
                             const GroupBuffer &Buffer) {
  Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
  Type *IntTy = Type::getIntNTy(Ctx.getContext(), Layout.IntBits);
  Ctx.store(Record, RecordOffset + Layout.Record.Fields[0].Offset,
            addPointerOffset(BufferBase, Buffer.Name), PtrTy);
  Ctx.store(Record, RecordOffset + Layout.Record.Fields[1].Offset,
            addPointerOffset(BufferBase, Buffer.Passwd), PtrTy);
  Ctx.store(Record, RecordOffset + Layout.Record.Fields[2].Offset,
            AnyValue(APInt(Layout.IntBits, Entry.Gid)), IntTy);
  Ctx.store(Record, RecordOffset + Layout.Record.Fields[3].Offset,
            addPointerOffset(BufferBase, Buffer.Members), PtrTy);
}

static void storeGroupMembers(Context &Ctx, MemoryObject &BufferObj,
                              uint64_t BufferOffset, const AnyValue &BufferBase,
                              const GroupLayout &Layout,
                              const GroupBuffer &Buffer) {
  Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
  for (auto [I, MemberOffset] : llvm::enumerate(Buffer.MemberOffsets))
    Ctx.store(BufferObj, BufferOffset + Buffer.Members + I * Layout.PtrSize,
              addPointerOffset(BufferBase, MemberOffset), PtrTy);
  Ctx.store(BufferObj,
            BufferOffset + Buffer.Members +
                Buffer.MemberOffsets.size() * Layout.PtrSize,
            AnyValue::getNullValue(Ctx, PtrTy), PtrTy);
}

static MemoryObject *ensureGuestObject(Context &Ctx,
                                       IntrusiveRefCntPtr<MemoryObject> &Slot,
                                       uint64_t Size, uint64_t Align,
                                       StringRef Name) {
  if (!Slot || Slot->getSize() < Size) {
    auto Obj = Ctx.allocate(Size, Align, Name, 0, MemInitKind::Zeroed,
                            MemAllocKind::Global);
    if (!Obj)
      return nullptr;
    Slot = std::move(Obj);
  }
  return Slot.get();
}

static void readHostPasswd(const struct passwd &Entry, HostPasswd &Out) {
  Out.Name = Entry.pw_name ? Entry.pw_name : "";
  Out.Passwd = Entry.pw_passwd ? Entry.pw_passwd : "";
  Out.Gecos = Entry.pw_gecos ? Entry.pw_gecos : "";
  Out.Dir = Entry.pw_dir ? Entry.pw_dir : "";
  Out.Shell = Entry.pw_shell ? Entry.pw_shell : "";
  Out.Uid = static_cast<uint64_t>(Entry.pw_uid);
  Out.Gid = static_cast<uint64_t>(Entry.pw_gid);
}

static void readHostGroup(const struct group &Entry, HostGroup &Out) {
  Out.Name = Entry.gr_name ? Entry.gr_name : "";
  Out.Passwd = Entry.gr_passwd ? Entry.gr_passwd : "";
  Out.Gid = static_cast<uint64_t>(Entry.gr_gid);
  Out.Members.clear();
  if (!Entry.gr_mem)
    return;
  for (char **Member = Entry.gr_mem; *Member; ++Member)
    Out.Members.emplace_back(*Member);
}

static std::optional<AnyValue> fillCachedPasswd(Context &Ctx,
                                                const PasswdLayout &Layout,
                                                const HostPasswd &Entry) {
  PasswdBuffer Buffer = buildPasswdBuffer(Entry);
  UserState &State = getUserState(Ctx);
  MemoryObject *Record =
      ensureGuestObject(Ctx, State.PasswdRecord, Layout.Record.Size,
                        Layout.Record.Align, "getpwnam");
  MemoryObject *StringBuffer = ensureGuestObject(
      Ctx, State.PasswdBuffer, Buffer.Bytes.size(), 1, "getpwnam");
  if (!Record || !StringBuffer)
    return std::nullopt;

  Ctx.storeRawBytes(*StringBuffer, 0, Buffer.Bytes.data(), Buffer.Bytes.size());
  AnyValue Base = AnyValue(Ctx.deriveFromMemoryObject(State.PasswdBuffer));
  storePasswdRecord(Ctx, *Record, 0, Layout, Entry, Base, Buffer);
  return AnyValue(Ctx.deriveFromMemoryObject(State.PasswdRecord));
}

static std::optional<AnyValue> fillCachedGroup(Context &Ctx,
                                               const GroupLayout &Layout,
                                               const HostGroup &Entry) {
  GroupBuffer Buffer = buildGroupBuffer(Entry, Layout.PtrSize);
  UserState &State = getUserState(Ctx);
  MemoryObject *Record =
      ensureGuestObject(Ctx, State.GroupRecord, Layout.Record.Size,
                        Layout.Record.Align, "getgrgid");
  MemoryObject *StringBuffer = ensureGuestObject(
      Ctx, State.GroupBuffer, Buffer.Bytes.size(), Layout.PtrAlign, "getgrgid");
  if (!Record || !StringBuffer)
    return std::nullopt;

  Ctx.storeRawBytes(*StringBuffer, 0, Buffer.Bytes.data(), Buffer.Bytes.size());
  AnyValue Base = AnyValue(Ctx.deriveFromMemoryObject(State.GroupBuffer));
  storeGroupMembers(Ctx, *StringBuffer, 0, Base, Layout, Buffer);
  storeGroupRecord(Ctx, *Record, 0, Layout, Entry, Base, Buffer);
  return AnyValue(Ctx.deriveFromMemoryObject(State.GroupRecord));
}

/// Runs a host getpwnam_r-style lookup and grows the host buffer on ERANGE.
template <typename Getter>
static int lookupHostPasswd(Getter Lookup, HostPasswd &Out) {
  std::vector<char> Buffer(InitialHostEntryBuffer);
  for (;;) {
    struct passwd Entry;
    struct passwd *Result = nullptr;
    int Error = Lookup(&Entry, Buffer.data(), Buffer.size(), &Result);
    if (Result) {
      readHostPasswd(Entry, Out);
      return 0;
    }
    if (Error == 0 || Error == ENOENT)
      return LookupNotFound;
    if (Error == ERANGE && Buffer.size() < MaxHostEntryBuffer) {
      Buffer.resize(std::min(MaxHostEntryBuffer, Buffer.size() * 2));
      continue;
    }
    return Error;
  }
}

template <typename Getter>
static int lookupHostGroup(Getter Lookup, HostGroup &Out) {
  std::vector<char> Buffer(InitialHostEntryBuffer);
  for (;;) {
    struct group Entry;
    struct group *Result = nullptr;
    int Error = Lookup(&Entry, Buffer.data(), Buffer.size(), &Result);
    if (Result) {
      readHostGroup(Entry, Out);
      return 0;
    }
    if (Error == 0 || Error == ENOENT)
      return LookupNotFound;
    if (Error == ERANGE && Buffer.size() < MaxHostEntryBuffer) {
      Buffer.resize(std::min(MaxHostEntryBuffer, Buffer.size() * 2));
      continue;
    }
    return Error;
  }
}

static int lookupPasswdByName(StringRef Name, HostPasswd &Out) {
  std::string NameStr = Name.str();
  return lookupHostPasswd(
      [&](struct passwd *Entry, char *Buffer, size_t Size,
          struct passwd **Result) {
        return ::getpwnam_r(NameStr.c_str(), Entry, Buffer, Size, Result);
      },
      Out);
}

static int lookupPasswdByUid(uint64_t Uid, HostPasswd &Out) {
  uid_t HostUid = static_cast<uid_t>(Uid);
  return lookupHostPasswd(
      [&](struct passwd *Entry, char *Buffer, size_t Size,
          struct passwd **Result) {
        return ::getpwuid_r(HostUid, Entry, Buffer, Size, Result);
      },
      Out);
}

static int lookupGroupByName(StringRef Name, HostGroup &Out) {
  std::string NameStr = Name.str();
  return lookupHostGroup(
      [&](struct group *Entry, char *Buffer, size_t Size,
          struct group **Result) {
        return ::getgrnam_r(NameStr.c_str(), Entry, Buffer, Size, Result);
      },
      Out);
}

static int lookupGroupByGid(uint64_t Gid, HostGroup &Out) {
  gid_t HostGid = static_cast<gid_t>(Gid);
  return lookupHostGroup(
      [&](struct group *Entry, char *Buffer, size_t Size,
          struct group **Result) {
        return ::getgrgid_r(HostGid, Entry, Buffer, Size, Result);
      },
      Out);
}

static int lookupNextPasswd(HostPasswd &Out) {
  errno = 0;
  struct passwd *Entry = ::getpwent();
  if (!Entry) {
    int Error = errno;
    return Error ? Error : LookupNotFound;
  }
  readHostPasswd(*Entry, Out);
  return 0;
}

static int lookupNextGroup(HostGroup &Out) {
  errno = 0;
  struct group *Entry = ::getgrent();
  if (!Entry) {
    int Error = errno;
    return Error ? Error : LookupNotFound;
  }
  readHostGroup(*Entry, Out);
  return 0;
}

static AnyValue finishPasswdR(Context &Ctx, ExecutorBase &Exec,
                              const PasswdLayout &Layout, int Status,
                              const HostPasswd &Entry, ArrayRef<AnyValue> Args,
                              StringRef Caller) {
  const llvm::DataLayout &DL = Ctx.getDataLayout();
  Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
  if (!checkNonNullPointer(Args[4], Caller, "result", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], Caller, "pwd", Exec, Ctx))
    return AnyValue::poison();
  auto [ResultObj, ResultOffset] =
      Exec.verifyMemAccess(Args[4].asPointer(), DL.getPointerSize(0),
                           DL.getPointerABIAlignment(0), /*IsStore=*/true);
  if (!ResultObj)
    return AnyValue::poison();
  auto [TypeObj, TypeOffset] =
      Exec.verifyMemAccess(Args[1].asPointer(), Layout.Record.Size,
                           Align(Layout.Record.Align), /*IsStore=*/true);
  if (!TypeObj)
    return AnyValue::poison();

  if (Status == LookupNotFound || Status > 0) {
    Ctx.store(*ResultObj, ResultOffset, AnyValue::getNullValue(Ctx, PtrTy),
              PtrTy);
    return intResult(Exec, Status == LookupNotFound ? 0 : Status);
  }

  PasswdBuffer Buffer = buildPasswdBuffer(Entry);
  if (Buffer.Bytes.size() > Args[3].asInteger().getZExtValue()) {
    Ctx.store(*ResultObj, ResultOffset, AnyValue::getNullValue(Ctx, PtrTy),
              PtrTy);
    return intResult(Exec, GuestRangeError);
  }

  if (!checkNonNullPointer(Args[2], Caller, "buffer", Exec, Ctx))
    return AnyValue::poison();
  auto [BufferObj, BufferOffset] =
      Exec.verifyMemAccess(Args[2].asPointer(), Buffer.Bytes.size(), Align(1),
                           /*IsStore=*/true);
  if (!BufferObj)
    return AnyValue::poison();
  Ctx.storeRawBytes(*BufferObj, BufferOffset, Buffer.Bytes.data(),
                    Buffer.Bytes.size());
  storePasswdRecord(Ctx, *TypeObj, TypeOffset, Layout, Entry, Args[2], Buffer);
  Ctx.store(*ResultObj, ResultOffset, Args[1], PtrTy);
  return intResult(Exec, 0);
}

static AnyValue finishGroupR(Context &Ctx, ExecutorBase &Exec,
                             const GroupLayout &Layout, int Status,
                             const HostGroup &Entry, ArrayRef<AnyValue> Args,
                             StringRef Caller) {
  const llvm::DataLayout &DL = Ctx.getDataLayout();
  Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
  if (!checkNonNullPointer(Args[4], Caller, "result", Exec, Ctx) ||
      !checkNonNullPointer(Args[1], Caller, "grp", Exec, Ctx))
    return AnyValue::poison();
  auto [ResultObj, ResultOffset] =
      Exec.verifyMemAccess(Args[4].asPointer(), DL.getPointerSize(0),
                           DL.getPointerABIAlignment(0), /*IsStore=*/true);
  if (!ResultObj)
    return AnyValue::poison();
  auto [TypeObj, TypeOffset] =
      Exec.verifyMemAccess(Args[1].asPointer(), Layout.Record.Size,
                           Align(Layout.Record.Align), /*IsStore=*/true);
  if (!TypeObj)
    return AnyValue::poison();

  if (Status == LookupNotFound || Status > 0) {
    Ctx.store(*ResultObj, ResultOffset, AnyValue::getNullValue(Ctx, PtrTy),
              PtrTy);
    return intResult(Exec, Status == LookupNotFound ? 0 : Status);
  }

  GroupBuffer Buffer = buildGroupBuffer(Entry, Layout.PtrSize);
  if (Buffer.Bytes.size() > Args[3].asInteger().getZExtValue()) {
    Ctx.store(*ResultObj, ResultOffset, AnyValue::getNullValue(Ctx, PtrTy),
              PtrTy);
    return intResult(Exec, GuestRangeError);
  }

  if (!checkNonNullPointer(Args[2], Caller, "buffer", Exec, Ctx))
    return AnyValue::poison();
  auto [BufferObj, BufferOffset] =
      Exec.verifyMemAccess(Args[2].asPointer(), Buffer.Bytes.size(), Align(1),
                           /*IsStore=*/true);
  if (!BufferObj)
    return AnyValue::poison();
  Ctx.storeRawBytes(*BufferObj, BufferOffset, Buffer.Bytes.data(),
                    Buffer.Bytes.size());
  storeGroupMembers(Ctx, *BufferObj, BufferOffset, Args[2], Layout, Buffer);
  storeGroupRecord(Ctx, *TypeObj, TypeOffset, Layout, Entry, Args[2], Buffer);
  Ctx.store(*ResultObj, ResultOffset, Args[1], PtrTy);
  return intResult(Exec, 0);
}

std::optional<AnyValue> Libc::callUser(Function &Callee, CallBase &CB,
                                       ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  (void)CB;

  const UserProto *Proto = nullptr;
  for (const UserProto &Candidate : UserProtos)
    if (Candidate.Name == Callee.getName()) {
      Proto = &Candidate;
      break;
    }
  if (!Proto || !ABI)
    return std::nullopt;

  if (!matchesProto(*ABI, *Proto, Callee.getFunctionType()))
    return std::nullopt;

  if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
    return Poison;

  Triple Target = Ctx.getTargetTriple();
  if (Target.getArch() == Triple::UnknownArch)
    Target = Triple(llvm::sys::getDefaultTargetTriple());
  if (!Target.isOSLinux()) {
    Exec.reportError() << Callee.getName() << ": unsupported target ABI.";
    return AnyValue::poison();
  }

  switch (Proto->Op) {
  case UserOp::GetPwNam: {
    if (!checkNonNullPointer(Args[0], Callee.getName(), "name", Exec, Ctx))
      return AnyValue::poison();
    auto Name = Exec.readCString(Args[0].asPointer());
    if (!Name)
      return AnyValue::poison();
    std::optional<PasswdLayout> Layout =
        getPasswdLayout(*ABI, Callee.getName(), Exec);
    if (!Layout)
      return AnyValue::poison();
    HostPasswd Entry;
    int Status = lookupPasswdByName(*Name, Entry);
    if (Status == LookupNotFound)
      return nullPointer();
    if (Status > 0) {
      setErrno(Status);
      return nullPointer();
    }
    std::optional<AnyValue> Result = fillCachedPasswd(Ctx, *Layout, Entry);
    if (!Result) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return *Result;
  }
  case UserOp::GetPwUid: {
    std::optional<PasswdLayout> Layout =
        getPasswdLayout(*ABI, Callee.getName(), Exec);
    if (!Layout)
      return AnyValue::poison();
    HostPasswd Entry;
    int Status = lookupPasswdByUid(Args[0].asInteger().getZExtValue(), Entry);
    if (Status == LookupNotFound)
      return nullPointer();
    if (Status > 0) {
      setErrno(Status);
      return nullPointer();
    }
    std::optional<AnyValue> Result = fillCachedPasswd(Ctx, *Layout, Entry);
    if (!Result) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return *Result;
  }
  case UserOp::GetPwNamR: {
    if (!checkNonNullPointer(Args[0], Callee.getName(), "name", Exec, Ctx))
      return AnyValue::poison();
    auto Name = Exec.readCString(Args[0].asPointer());
    if (!Name)
      return AnyValue::poison();
    std::optional<PasswdLayout> Layout =
        getPasswdLayout(*ABI, Callee.getName(), Exec);
    if (!Layout)
      return AnyValue::poison();
    HostPasswd Entry;
    int Status = lookupPasswdByName(*Name, Entry);
    return finishPasswdR(Ctx, Exec, *Layout, Status, Entry, Args,
                         Callee.getName());
  }
  case UserOp::GetPwUidR: {
    std::optional<PasswdLayout> Layout =
        getPasswdLayout(*ABI, Callee.getName(), Exec);
    if (!Layout)
      return AnyValue::poison();
    HostPasswd Entry;
    int Status = lookupPasswdByUid(Args[0].asInteger().getZExtValue(), Entry);
    return finishPasswdR(Ctx, Exec, *Layout, Status, Entry, Args,
                         Callee.getName());
  }
  case UserOp::GetGrNam: {
    if (!checkNonNullPointer(Args[0], Callee.getName(), "name", Exec, Ctx))
      return AnyValue::poison();
    auto Name = Exec.readCString(Args[0].asPointer());
    if (!Name)
      return AnyValue::poison();
    std::optional<GroupLayout> Layout =
        getGroupLayout(*ABI, Callee.getName(), Exec);
    if (!Layout)
      return AnyValue::poison();
    HostGroup Entry;
    int Status = lookupGroupByName(*Name, Entry);
    if (Status == LookupNotFound)
      return nullPointer();
    if (Status > 0) {
      setErrno(Status);
      return nullPointer();
    }
    std::optional<AnyValue> Result = fillCachedGroup(Ctx, *Layout, Entry);
    if (!Result) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return *Result;
  }
  case UserOp::GetGrGid: {
    std::optional<GroupLayout> Layout =
        getGroupLayout(*ABI, Callee.getName(), Exec);
    if (!Layout)
      return AnyValue::poison();
    HostGroup Entry;
    int Status = lookupGroupByGid(Args[0].asInteger().getZExtValue(), Entry);
    if (Status == LookupNotFound)
      return nullPointer();
    if (Status > 0) {
      setErrno(Status);
      return nullPointer();
    }
    std::optional<AnyValue> Result = fillCachedGroup(Ctx, *Layout, Entry);
    if (!Result) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return *Result;
  }
  case UserOp::GetGrNamR: {
    if (!checkNonNullPointer(Args[0], Callee.getName(), "name", Exec, Ctx))
      return AnyValue::poison();
    auto Name = Exec.readCString(Args[0].asPointer());
    if (!Name)
      return AnyValue::poison();
    std::optional<GroupLayout> Layout =
        getGroupLayout(*ABI, Callee.getName(), Exec);
    if (!Layout)
      return AnyValue::poison();
    HostGroup Entry;
    int Status = lookupGroupByName(*Name, Entry);
    return finishGroupR(Ctx, Exec, *Layout, Status, Entry, Args,
                        Callee.getName());
  }
  case UserOp::GetGrGidR: {
    std::optional<GroupLayout> Layout =
        getGroupLayout(*ABI, Callee.getName(), Exec);
    if (!Layout)
      return AnyValue::poison();
    HostGroup Entry;
    int Status = lookupGroupByGid(Args[0].asInteger().getZExtValue(), Entry);
    return finishGroupR(Ctx, Exec, *Layout, Status, Entry, Args,
                        Callee.getName());
  }
  case UserOp::SetPwEnt:
    ::setpwent();
    return AnyValue();
  case UserOp::GetPwEnt: {
    std::optional<PasswdLayout> Layout =
        getPasswdLayout(*ABI, Callee.getName(), Exec);
    if (!Layout)
      return AnyValue::poison();
    HostPasswd Entry;
    int Status = lookupNextPasswd(Entry);
    if (Status == LookupNotFound)
      return nullPointer();
    if (Status > 0) {
      setErrno(Status);
      return nullPointer();
    }
    std::optional<AnyValue> Result = fillCachedPasswd(Ctx, *Layout, Entry);
    if (!Result) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return *Result;
  }
  case UserOp::EndPwEnt:
    ::endpwent();
    return AnyValue();
  case UserOp::SetGrEnt:
    ::setgrent();
    return AnyValue();
  case UserOp::GetGrEnt: {
    std::optional<GroupLayout> Layout =
        getGroupLayout(*ABI, Callee.getName(), Exec);
    if (!Layout)
      return AnyValue::poison();
    HostGroup Entry;
    int Status = lookupNextGroup(Entry);
    if (Status == LookupNotFound)
      return nullPointer();
    if (Status > 0) {
      setErrno(Status);
      return nullPointer();
    }
    std::optional<AnyValue> Result = fillCachedGroup(Ctx, *Layout, Entry);
    if (!Result) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return *Result;
  }
  case UserOp::EndGrEnt:
    ::endgrent();
    return AnyValue();
  case UserOp::GetGroups: {
    std::optional<CTypeInfo> IntInfo = ABI->getCType(CType::Int);
    if (!IntInfo || IntInfo->Size == 0) {
      Exec.reportError() << "getgroups: unsupported target ABI.";
      return AnyValue::poison();
    }
    int Size = static_cast<int>(Args[0].asInteger().getSExtValue());
    if (Size < 0) {
      setErrno(ErrnoInvalid);
      return intResult(Exec, -1);
    }
    if (Size == 0) {
      errno = 0;
      int Result = ::getgroups(0, nullptr);
      if (Result < 0) {
        setErrno(errno);
        return intResult(Exec, -1);
      }
      return intResult(Exec, Result);
    }
    if (static_cast<uint64_t>(Size) > MaxGroups) {
      setErrno(ErrnoInvalid);
      return intResult(Exec, -1);
    }
    if (!checkNonNullPointer(Args[1], "getgroups", "list", Exec, Ctx))
      return AnyValue::poison();

    unsigned Bits = static_cast<unsigned>(IntInfo->Size * 8);
    uint64_t Bytes = static_cast<uint64_t>(Size) * IntInfo->Size;
    auto [Obj, Offset] =
        Exec.verifyMemAccess(Args[1].asPointer(), Bytes, Align(IntInfo->Align),
                             /*IsStore=*/true);
    if (!Obj)
      return AnyValue::poison();

    std::vector<gid_t> HostList(static_cast<size_t>(Size));
    errno = 0;
    int Result = ::getgroups(Size, HostList.data());
    if (Result < 0) {
      setErrno(errno);
      return intResult(Exec, -1);
    }
    Type *IntTy = Type::getIntNTy(Ctx.getContext(), Bits);
    for (int I = 0; I != Result; ++I)
      Ctx.store(*Obj, Offset + static_cast<uint64_t>(I) * IntInfo->Size,
                AnyValue(APInt(Bits, static_cast<uint64_t>(HostList[I]))),
                IntTy);
    return intResult(Exec, Result);
  }
  case UserOp::SetGroups: {
    std::optional<CTypeInfo> IntInfo = ABI->getCType(CType::Int);
    if (!IntInfo || IntInfo->Size == 0) {
      Exec.reportError() << "setgroups: unsupported target ABI.";
      return AnyValue::poison();
    }
    uint64_t Size = Args[0].asInteger().getZExtValue();
    if (Size > MaxGroups) {
      setErrno(ErrnoInvalid);
      return intResult(Exec, -1);
    }
    if (Size == 0) {
      errno = 0;
      if (::setgroups(0, nullptr) < 0) {
        setErrno(errno);
        return intResult(Exec, -1);
      }
      return intResult(Exec, 0);
    }
    if (!checkNonNullPointer(Args[1], "setgroups", "list", Exec, Ctx))
      return AnyValue::poison();

    unsigned Bits = static_cast<unsigned>(IntInfo->Size * 8);
    uint64_t Bytes = Size * IntInfo->Size;
    auto [Obj, Offset] =
        Exec.verifyMemAccess(Args[1].asPointer(), Bytes, Align(IntInfo->Align),
                             /*IsStore=*/false);
    if (!Obj)
      return AnyValue::poison();

    std::vector<gid_t> HostList(static_cast<size_t>(Size));
    Type *IntTy = Type::getIntNTy(Ctx.getContext(), Bits);
    for (uint64_t I = 0; I != Size; ++I) {
      bool Undef = false;
      AnyValue Value =
          Ctx.load(*Obj, Offset + I * IntInfo->Size, IntTy, &Undef);
      if (Undef || !Value.isInteger()) {
        Exec.reportImmediateUB() << "setgroups: uninitialized list entry.";
        return AnyValue::poison();
      }
      HostList[static_cast<size_t>(I)] =
          static_cast<gid_t>(Value.asInteger().getZExtValue());
    }

    errno = 0;
    if (::setgroups(static_cast<size_t>(Size), HostList.data()) < 0) {
      setErrno(errno);
      return intResult(Exec, -1);
    }
    return intResult(Exec, 0);
  }
  case UserOp::InitGroups: {
    if (!checkNonNullPointer(Args[0], "initgroups", "name", Exec, Ctx))
      return AnyValue::poison();
    std::optional<std::string> Name = Exec.readCString(Args[0].asPointer());
    if (!Name)
      return AnyValue::poison();
    gid_t Group = static_cast<gid_t>(Args[1].asInteger().getZExtValue());
    errno = 0;
    if (::initgroups(Name->c_str(), Group) < 0) {
      setErrno(errno);
      return intResult(Exec, -1);
    }
    return intResult(Exec, 0);
  }
  }
  llvm_unreachable("unhandled user function");
}

#endif // !defined(_WIN32)

} // namespace pllvm::ubi
