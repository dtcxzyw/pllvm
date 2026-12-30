// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <optional>
#include <string>
#include <sys/types.h>
#include <unistd.h>
#include <vector>

#if defined(__linux__)
#include <sys/sendfile.h>
#include <sys/xattr.h>
#endif

#if !defined(_WIN32)
#include <sys/file.h>
#include <sys/uio.h>
#endif

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

namespace {

enum class UioKind {
  ReadV,
  WriteV,
  PreReadV,
  PreWriteV,
  SendFile,
  Splice,
  Tee,
  Xattr,
  Flock,
  Fallocate,
  PosixFadvise,
};

enum class XattrKind { Get, Set, List, Remove };

enum class XattrSubject { Path, Link, Fd };

struct XattrEntry {
  const char *Name;
  XattrKind Kind;
  XattrSubject Subject;
};

constexpr XattrEntry XattrEntries[] = {
    {"getxattr", XattrKind::Get, XattrSubject::Path},
    {"lgetxattr", XattrKind::Get, XattrSubject::Link},
    {"fgetxattr", XattrKind::Get, XattrSubject::Fd},
    {"setxattr", XattrKind::Set, XattrSubject::Path},
    {"lsetxattr", XattrKind::Set, XattrSubject::Link},
    {"fsetxattr", XattrKind::Set, XattrSubject::Fd},
    {"listxattr", XattrKind::List, XattrSubject::Path},
    {"llistxattr", XattrKind::List, XattrSubject::Link},
    {"flistxattr", XattrKind::List, XattrSubject::Fd},
    {"removexattr", XattrKind::Remove, XattrSubject::Path},
    {"lremovexattr", XattrKind::Remove, XattrSubject::Link},
    {"fremovexattr", XattrKind::Remove, XattrSubject::Fd},
};

} // namespace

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

static const XattrEntry *lookupXattr(StringRef Name) {
  for (const XattrEntry &Entry : XattrEntries)
    if (Name == Entry.Name)
      return &Entry;
  return nullptr;
}

static bool matchesXattrProto(const TargetABI &ABI, const XattrEntry &Entry,
                              FunctionType *FT) {
  CType Return = Entry.Kind == XattrKind::Get || Entry.Kind == XattrKind::List
                     ? CType::SSizeT
                     : CType::Int;
  SmallVector<CType, 5> Params;
  Params.push_back(Entry.Subject == XattrSubject::Fd ? CType::Int : CType::Ptr);
  if (Entry.Kind != XattrKind::List)
    Params.push_back(CType::Ptr);
  if (Entry.Kind != XattrKind::Remove)
    Params.push_back(CType::Ptr);
  if (Entry.Kind != XattrKind::Remove)
    Params.push_back(CType::SizeT);
  if (Entry.Kind == XattrKind::Set)
    Params.push_back(CType::Int);
  return matchesSignature(ABI, FT, Return, Params);
}

static long maxIovCount() {
#if defined(_WIN32)
  return 1024;
#else
  long Count = ::sysconf(_SC_IOV_MAX);
  return Count > 0 ? Count : 1024;
#endif
}

std::optional<AnyValue> Libc::callUio(Function &Callee, CallBase &CB,
                                      ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  StringRef Name = Callee.getName();
  FunctionType *FT = Callee.getFunctionType();
  FunctionType *CallFT = CB.getFunctionType();
  if (!FT || !CallFT || Args.size() != CallFT->getNumParams())
    return std::nullopt;

  auto Matches = [&](CType Return, ArrayRef<CType> Params) {
    return matchesSignature(*ABI, FT, Return, Params) &&
           matchesSignature(*ABI, CallFT, Return, Params);
  };

  std::optional<UioKind> Kind;
  const XattrEntry *Xattr = nullptr;

  if (Name == "readv") {
    if (Matches(CType::SSizeT, {CType::Int, CType::Ptr, CType::Int}))
      Kind = UioKind::ReadV;
  } else if (Name == "writev") {
    if (Matches(CType::SSizeT, {CType::Int, CType::Ptr, CType::Int}))
      Kind = UioKind::WriteV;
  } else if (Name == "preadv") {
    if (Matches(CType::SSizeT,
                {CType::Int, CType::Ptr, CType::Int, CType::OffT}))
      Kind = UioKind::PreReadV;
  } else if (Name == "pwritev") {
    if (Matches(CType::SSizeT,
                {CType::Int, CType::Ptr, CType::Int, CType::OffT}))
      Kind = UioKind::PreWriteV;
  } else if (Name == "sendfile") {
    if (Matches(CType::SSizeT,
                {CType::Int, CType::Int, CType::Ptr, CType::SizeT}))
      Kind = UioKind::SendFile;
  } else if (Name == "splice") {
    if (Matches(CType::SSizeT, {CType::Int, CType::Ptr, CType::Int, CType::Ptr,
                                CType::SizeT, CType::Int}))
      Kind = UioKind::Splice;
  } else if (Name == "tee") {
    if (Matches(CType::SSizeT,
                {CType::Int, CType::Int, CType::SizeT, CType::Int}))
      Kind = UioKind::Tee;
  } else if (Name == "flock") {
    if (Matches(CType::Int, {CType::Int, CType::Int}))
      Kind = UioKind::Flock;
  } else if (Name == "fallocate") {
    if (Matches(CType::Int, {CType::Int, CType::Int, CType::OffT, CType::OffT}))
      Kind = UioKind::Fallocate;
  } else if (Name == "posix_fadvise") {
    if (Matches(CType::Int, {CType::Int, CType::OffT, CType::OffT, CType::Int}))
      Kind = UioKind::PosixFadvise;
  } else if (const XattrEntry *Entry = lookupXattr(Name)) {
    if (matchesXattrProto(*ABI, *Entry, FT) &&
        matchesXattrProto(*ABI, *Entry, CallFT)) {
      Kind = UioKind::Xattr;
      Xattr = Entry;
    }
  }

  if (!Kind)
    return std::nullopt;

  for (auto [I, Arg] : enumerate(Args)) {
    if (!Arg.isPoison())
      continue;
    Exec.reportImmediateUB()
        << "Poison argument passed to a library call at argument index " << I
        << ".";
    return AnyValue::poison();
  }

  auto IntResult = [&](int64_t Value) {
    return AnyValue(
        APInt(Exec.getIntSize(), static_cast<uint64_t>(Value), true));
  };
  auto SsizeResult = [&](int64_t Value) {
    return AnyValue(APInt(getSSizeTBits(), static_cast<uint64_t>(Value), true));
  };
  auto GetFdArg = [&](unsigned Arg) {
    return getHostFd(static_cast<int>(Args[Arg].asInteger().getSExtValue()),
                     Exec);
  };

  auto StoreOffT = [&](unsigned Arg, const CTypeInfo &Info, Type *Ty,
                       off_t Value) {
    Exec.store(Args[Arg], Align(Info.Align),
               AnyValue(APInt(static_cast<unsigned>(Info.Size * 8),
                              static_cast<uint64_t>(Value), true)),
               Ty);
  };

  auto StoreXattrResult = [&](unsigned Arg, const std::vector<uint8_t> &Buffer,
                              ssize_t Result) {
    if (Result <= 0)
      return true;
    if (static_cast<uint64_t>(Result) > Buffer.size()) {
      Exec.reportError() << Name << ": host returned an oversized xattr value.";
      return false;
    }
    return storeBytes(
        Args[Arg],
        ArrayRef<uint8_t>(Buffer).slice(0, static_cast<uint64_t>(Result)),
        Exec);
  };

  auto HandleVectorIo = [&](bool IsWrite,
                            bool IsPositioned) -> std::optional<AnyValue> {
    std::optional<int> HostFd = GetFdArg(0);
    if (!HostFd)
      return SsizeResult(-1);

    int IovCnt = static_cast<int>(Args[2].asInteger().getSExtValue());
    if (IovCnt < 0 || IovCnt > maxIovCount()) {
      setErrno(ErrnoInvalid);
      return SsizeResult(-1);
    }
    if (IovCnt == 0)
      return SsizeResult(0);
    if (!checkNonNullArray(Args[1], Name, "iovec array", Exec, Ctx))
      return AnyValue::poison();

    std::optional<CStructLayout> Layout =
        ABI->layout({CType::Ptr, CType::SizeT});
    std::optional<CTypeInfo> PtrInfo = ABI->getCType(CType::Ptr);
    std::optional<CTypeInfo> SizeInfo = ABI->getCType(CType::SizeT);
    if (!Layout || !PtrInfo || !SizeInfo) {
      Exec.reportError() << Name << ": unsupported target ABI.";
      return AnyValue::poison();
    }

    uint64_t ArrayBytes = Layout->Size * static_cast<uint64_t>(IovCnt);
    auto [ArrayObj, ArrayOffset] = Exec.verifyMemAccess(
        Args[1].asPointer(), ArrayBytes, Align(Layout->Align), false);
    if (!ArrayObj)
      return AnyValue::poison();

    Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
    Type *SizeTy = Type::getIntNTy(Ctx.getContext(),
                                   static_cast<unsigned>(SizeInfo->Size * 8));

    struct GuestIov {
      AnyValue Base;
      uint64_t Len;
    };
    SmallVector<GuestIov, 8> Iovs;
    Iovs.reserve(IovCnt);
    uint64_t Total = 0;
    for (int I = 0; I != IovCnt; ++I) {
      uint64_t Offset = Layout->Size * static_cast<uint64_t>(I);
      AnyValue Base = Exec.load(
          addToPointer(Args[1].asPointer(), Offset + Layout->Fields[0].Offset),
          Align(PtrInfo->Align), PtrTy, true);
      if (Base.isPoison())
        return AnyValue::poison();
      AnyValue Len = Exec.load(
          addToPointer(Args[1].asPointer(), Offset + Layout->Fields[1].Offset),
          Align(SizeInfo->Align), SizeTy, true);
      if (Len.isPoison())
        return AnyValue::poison();

      uint64_t Length = Len.asInteger().getZExtValue();
      if (Length > std::numeric_limits<uint64_t>::max() - Total) {
        setErrno(ErrnoInvalid);
        return SsizeResult(-1);
      }
      Total += Length;
      Iovs.push_back({std::move(Base), Length});
    }

    if (Total == 0)
      return SsizeResult(0);
    if (Total > static_cast<uint64_t>(std::numeric_limits<ssize_t>::max())) {
      setErrno(ErrnoInvalid);
      return SsizeResult(-1);
    }

    for (const GuestIov &Entry : Iovs) {
      if (Entry.Len == 0)
        continue;
      if (!checkNonNullPointer(Entry.Base, Name, "iovec base", Exec, Ctx))
        return AnyValue::poison();
      auto [BufObj, BufOffset] = Exec.verifyMemAccess(
          Entry.Base.asPointer(), Entry.Len, Align(1), /*IsStore=*/!IsWrite);
      if (!BufObj)
        return AnyValue::poison();
    }

    AlignedByteBuffer Data(static_cast<size_t>(Total));
    if (!Data.valid()) {
      setErrno(ErrnoNoMem);
      return SsizeResult(-1);
    }
    std::vector<struct iovec> HostIovs(static_cast<size_t>(IovCnt));
    uint64_t Cursor = 0;
    for (int I = 0; I != IovCnt; ++I) {
      const GuestIov &Entry = Iovs[I];
      HostIovs[I].iov_base = Data.data() + Cursor;
      HostIovs[I].iov_len = static_cast<size_t>(Entry.Len);
      if (IsWrite && Entry.Len != 0) {
        std::optional<std::vector<uint8_t>> Bytes =
            loadBytes(Entry.Base, Entry.Len, Exec);
        if (!Bytes)
          return AnyValue::poison();
        std::memcpy(Data.data() + Cursor, Bytes->data(),
                    static_cast<size_t>(Entry.Len));
      }
      Cursor += Entry.Len;
    }

    ssize_t Result = 0;
    off_t WriteOffset = 0;
    bool TrackWriteOffset = false;
    errno = 0;
#if defined(_WIN32)
    (void)HostIovs;
    setErrno(ENOSYS);
    return SsizeResult(-1);
#else
    if (IsPositioned) {
      off_t Offset = static_cast<off_t>(Args[3].asInteger().getSExtValue());
      if (IsWrite) {
        WriteOffset = Offset;
        TrackWriteOffset = true;
        Result = ::pwritev(*HostFd, HostIovs.data(), IovCnt, Offset);
      } else {
        Result = ::preadv(*HostFd, HostIovs.data(), IovCnt, Offset);
      }
    } else if (IsWrite) {
      if (!MmapRegions.empty())
        WriteOffset = ::lseek(*HostFd, 0, SEEK_CUR);
      TrackWriteOffset = true;
      Result = ::writev(*HostFd, HostIovs.data(), IovCnt);
    } else {
      Result = ::readv(*HostFd, HostIovs.data(), IovCnt);
    }
#endif
    if (Result < 0) {
      setErrno(errno);
      return SsizeResult(-1);
    }

    if (IsWrite && Result > 0 && TrackWriteOffset && WriteOffset >= 0)
      updateFileMappings(*HostFd, static_cast<uint64_t>(WriteOffset),
                         ArrayRef<uint8_t>(Data.data(), Result));

    if (!IsWrite) {
      uint64_t Remaining = static_cast<uint64_t>(Result);
      uint64_t Offset = 0;
      for (const GuestIov &Entry : Iovs) {
        uint64_t Chunk = std::min(Remaining, Entry.Len);
        if (Chunk != 0 &&
            !storeBytes(
                Entry.Base,
                ArrayRef<uint8_t>(Data.data(), Result).slice(Offset, Chunk),
                Exec))
          return AnyValue::poison();
        Offset += Entry.Len;
        Remaining -= Chunk;
      }
    }
    return SsizeResult(static_cast<int64_t>(Result));
  };

  auto HandleSendFile = [&]() -> std::optional<AnyValue> {
    std::optional<int> OutFd = GetFdArg(0);
    if (!OutFd)
      return SsizeResult(-1);
    std::optional<int> InFd = GetFdArg(1);
    if (!InFd)
      return SsizeResult(-1);

    std::optional<CTypeInfo> OffInfo = ABI->getCType(CType::OffT);
    if (!OffInfo) {
      Exec.reportError() << Name << ": unsupported target ABI.";
      return AnyValue::poison();
    }
    Type *OffTy = Type::getIntNTy(Ctx.getContext(),
                                  static_cast<unsigned>(OffInfo->Size * 8));

    bool HaveOffset = !Args[2].asPointer().isNullPtr(0, Ctx.getDataLayout());
    off_t HostOffset = 0;
    off_t *HostOffsetPtr = nullptr;
    if (HaveOffset) {
      auto [Obj, Offset] = Exec.verifyMemAccess(
          Args[2].asPointer(), OffInfo->Size, Align(OffInfo->Align), true);
      if (!Obj)
        return AnyValue::poison();
      AnyValue Value = Exec.load(Args[2], Align(OffInfo->Align), OffTy, true);
      if (Value.isPoison())
        return AnyValue::poison();
      HostOffset = static_cast<off_t>(Value.asInteger().getSExtValue());
      HostOffsetPtr = &HostOffset;
    }

    uint64_t Count = Args[3].asInteger().getZExtValue();
    if (Count > std::numeric_limits<size_t>::max()) {
      setErrno(ErrnoInvalid);
      return SsizeResult(-1);
    }

    ssize_t Result = 0;
    errno = 0;
#if defined(__linux__)
    Result =
        ::sendfile(*OutFd, *InFd, HostOffsetPtr, static_cast<size_t>(Count));
#else
    setErrno(ENOSYS);
    return SsizeResult(-1);
#endif
    if (Result < 0) {
      setErrno(errno);
      return SsizeResult(-1);
    }
    if (HaveOffset)
      StoreOffT(2, *OffInfo, OffTy, HostOffset);
    return SsizeResult(static_cast<int64_t>(Result));
  };

  auto HandleSplice = [&]() -> std::optional<AnyValue> {
    std::optional<int> InFd = GetFdArg(0);
    if (!InFd)
      return SsizeResult(-1);
    std::optional<int> OutFd = GetFdArg(2);
    if (!OutFd)
      return SsizeResult(-1);

    std::optional<CTypeInfo> OffInfo = ABI->getCType(CType::OffT);
    if (!OffInfo) {
      Exec.reportError() << Name << ": unsupported target ABI.";
      return AnyValue::poison();
    }
    Type *OffTy = Type::getIntNTy(Ctx.getContext(),
                                  static_cast<unsigned>(OffInfo->Size * 8));

    auto LoadOffset = [&](unsigned Arg, off_t &Storage, off_t *&Ptr) -> bool {
      if (Args[Arg].asPointer().isNullPtr(0, Ctx.getDataLayout())) {
        Ptr = nullptr;
        return true;
      }
      auto [Obj, Offset] = Exec.verifyMemAccess(
          Args[Arg].asPointer(), OffInfo->Size, Align(OffInfo->Align), true);
      if (!Obj)
        return false;
      AnyValue Value = Exec.load(Args[Arg], Align(OffInfo->Align), OffTy, true);
      if (Value.isPoison())
        return false;
      Storage = static_cast<off_t>(Value.asInteger().getSExtValue());
      Ptr = &Storage;
      return true;
    };

    off_t InOffset = 0;
    off_t OutOffset = 0;
    off_t *InOffsetPtr = nullptr;
    off_t *OutOffsetPtr = nullptr;
    if (!LoadOffset(1, InOffset, InOffsetPtr) ||
        !LoadOffset(3, OutOffset, OutOffsetPtr))
      return AnyValue::poison();

    uint64_t Length = Args[4].asInteger().getZExtValue();
    if (Length > std::numeric_limits<size_t>::max()) {
      setErrno(ErrnoInvalid);
      return SsizeResult(-1);
    }
    unsigned Flags = static_cast<unsigned>(Args[5].asInteger().getZExtValue());

    ssize_t Result = 0;
    errno = 0;
#if defined(__linux__)
    Result = ::splice(*InFd, InOffsetPtr, *OutFd, OutOffsetPtr,
                      static_cast<size_t>(Length), Flags);
#else
    setErrno(ENOSYS);
    return SsizeResult(-1);
#endif
    if (Result < 0) {
      setErrno(errno);
      return SsizeResult(-1);
    }
    if (InOffsetPtr)
      StoreOffT(1, *OffInfo, OffTy, InOffset);
    if (OutOffsetPtr)
      StoreOffT(3, *OffInfo, OffTy, OutOffset);
    return SsizeResult(static_cast<int64_t>(Result));
  };

  auto HandleTee = [&]() -> std::optional<AnyValue> {
    std::optional<int> InFd = GetFdArg(0);
    if (!InFd)
      return SsizeResult(-1);
    std::optional<int> OutFd = GetFdArg(1);
    if (!OutFd)
      return SsizeResult(-1);

    uint64_t Length = Args[2].asInteger().getZExtValue();
    if (Length > std::numeric_limits<size_t>::max()) {
      setErrno(ErrnoInvalid);
      return SsizeResult(-1);
    }
    unsigned Flags = static_cast<unsigned>(Args[3].asInteger().getZExtValue());

    ssize_t Result = 0;
    errno = 0;
#if defined(__linux__)
    Result = ::tee(*InFd, *OutFd, static_cast<size_t>(Length), Flags);
#else
    setErrno(ENOSYS);
    return SsizeResult(-1);
#endif
    if (Result < 0) {
      setErrno(errno);
      return SsizeResult(-1);
    }
    return SsizeResult(static_cast<int64_t>(Result));
  };

  auto HandleXattr = [&](const XattrEntry &Entry) -> std::optional<AnyValue> {
    bool IsSizeResult =
        Entry.Kind == XattrKind::Get || Entry.Kind == XattrKind::List;

    std::optional<int> HostFd;
    std::optional<std::string> Path;
    unsigned ArgIndex = 1;
    if (Entry.Subject == XattrSubject::Fd) {
      HostFd = GetFdArg(0);
      if (!HostFd)
        return IsSizeResult ? SsizeResult(-1) : IntResult(-1);
    } else {
      if (!checkNonNullPointer(Args[0], Name, "path", Exec, Ctx))
        return AnyValue::poison();
      Path = Exec.readCString(Args[0].asPointer());
      if (!Path)
        return AnyValue::poison();
    }

    std::optional<std::string> AttrName;
    if (Entry.Kind != XattrKind::List) {
      if (!checkNonNullPointer(Args[ArgIndex], Name, "name", Exec, Ctx))
        return AnyValue::poison();
      AttrName = Exec.readCString(Args[ArgIndex].asPointer());
      if (!AttrName)
        return AnyValue::poison();
      ++ArgIndex;
    }

    if (Entry.Kind == XattrKind::Get || Entry.Kind == XattrKind::List) {
      uint64_t Size = Args[ArgIndex + 1].asInteger().getZExtValue();
      if (Size > std::numeric_limits<size_t>::max()) {
        setErrno(ErrnoInvalid);
        return SsizeResult(-1);
      }
      if (Size != 0) {
        StringRef Description = Entry.Kind == XattrKind::Get ? "value" : "list";
        if (!checkNonNullPointer(Args[ArgIndex], Name, Description, Exec, Ctx))
          return AnyValue::poison();
        auto [Obj, Offset] = Exec.verifyMemAccess(Args[ArgIndex].asPointer(),
                                                  Size, Align(1), true);
        if (!Obj)
          return AnyValue::poison();
      }

      std::vector<uint8_t> Buffer(static_cast<size_t>(Size));
      void *HostValue = Size == 0 ? nullptr : Buffer.data();
      ssize_t Result = 0;
      errno = 0;
#if defined(__linux__)
      if (Entry.Kind == XattrKind::Get) {
        if (Entry.Subject == XattrSubject::Path)
          Result = ::getxattr(Path->c_str(), AttrName->c_str(), HostValue,
                              static_cast<size_t>(Size));
        else if (Entry.Subject == XattrSubject::Link)
          Result = ::lgetxattr(Path->c_str(), AttrName->c_str(), HostValue,
                               static_cast<size_t>(Size));
        else
          Result = ::fgetxattr(*HostFd, AttrName->c_str(), HostValue,
                               static_cast<size_t>(Size));
      } else {
        if (Entry.Subject == XattrSubject::Path)
          Result = ::listxattr(Path->c_str(), static_cast<char *>(HostValue),
                               static_cast<size_t>(Size));
        else if (Entry.Subject == XattrSubject::Link)
          Result = ::llistxattr(Path->c_str(), static_cast<char *>(HostValue),
                                static_cast<size_t>(Size));
        else
          Result = ::flistxattr(*HostFd, static_cast<char *>(HostValue),
                                static_cast<size_t>(Size));
      }
#else
      setErrno(ENOSYS);
      return SsizeResult(-1);
#endif
      if (Result < 0) {
        setErrno(errno);
        return SsizeResult(-1);
      }
      // A zero-size query only reports the required buffer size.
      if (Size != 0 && !StoreXattrResult(ArgIndex, Buffer, Result))
        return AnyValue::poison();
      return SsizeResult(static_cast<int64_t>(Result));
    }

    if (Entry.Kind == XattrKind::Set) {
      uint64_t Size = Args[ArgIndex + 1].asInteger().getZExtValue();
      if (Size > std::numeric_limits<size_t>::max()) {
        setErrno(ErrnoInvalid);
        return IntResult(-1);
      }
      std::optional<std::vector<uint8_t>> Value;
      if (Size != 0) {
        if (!checkNonNullPointer(Args[ArgIndex], Name, "value", Exec, Ctx))
          return AnyValue::poison();
        Value = loadBytes(Args[ArgIndex], Size, Exec);
        if (!Value)
          return AnyValue::poison();
      }
      int Flags =
          static_cast<int>(Args[ArgIndex + 2].asInteger().getSExtValue());
      const void *HostValue = Size == 0 ? nullptr : Value->data();

      int Result = 0;
      errno = 0;
#if defined(__linux__)
      if (Entry.Subject == XattrSubject::Path)
        Result = ::setxattr(Path->c_str(), AttrName->c_str(), HostValue,
                            static_cast<size_t>(Size), Flags);
      else if (Entry.Subject == XattrSubject::Link)
        Result = ::lsetxattr(Path->c_str(), AttrName->c_str(), HostValue,
                             static_cast<size_t>(Size), Flags);
      else
        Result = ::fsetxattr(*HostFd, AttrName->c_str(), HostValue,
                             static_cast<size_t>(Size), Flags);
#else
      setErrno(ENOSYS);
      return IntResult(-1);
#endif
      if (Result < 0) {
        setErrno(errno);
        return IntResult(-1);
      }
      return IntResult(Result);
    }

    int Result = 0;
    errno = 0;
#if defined(__linux__)
    if (Entry.Subject == XattrSubject::Path)
      Result = ::removexattr(Path->c_str(), AttrName->c_str());
    else if (Entry.Subject == XattrSubject::Link)
      Result = ::lremovexattr(Path->c_str(), AttrName->c_str());
    else
      Result = ::fremovexattr(*HostFd, AttrName->c_str());
#else
    setErrno(ENOSYS);
    return IntResult(-1);
#endif
    if (Result < 0) {
      setErrno(errno);
      return IntResult(-1);
    }
    return IntResult(Result);
  };

  switch (*Kind) {
  case UioKind::ReadV:
    return HandleVectorIo(/*IsWrite=*/false, /*IsPositioned=*/false);
  case UioKind::WriteV:
    return HandleVectorIo(/*IsWrite=*/true, /*IsPositioned=*/false);
  case UioKind::PreReadV:
    return HandleVectorIo(/*IsWrite=*/false, /*IsPositioned=*/true);
  case UioKind::PreWriteV:
    return HandleVectorIo(/*IsWrite=*/true, /*IsPositioned=*/true);
  case UioKind::SendFile:
    return HandleSendFile();
  case UioKind::Splice:
    return HandleSplice();
  case UioKind::Tee:
    return HandleTee();
  case UioKind::Xattr:
    return HandleXattr(*Xattr);
  case UioKind::Flock: {
    std::optional<int> HostFd = GetFdArg(0);
    if (!HostFd)
      return IntResult(-1);
    int Operation = static_cast<int>(Args[1].asInteger().getSExtValue());
    int Result = 0;
    errno = 0;
#if defined(_WIN32)
    setErrno(ENOSYS);
    return IntResult(-1);
#else
    Result = ::flock(*HostFd, Operation);
#endif
    if (Result < 0) {
      setErrno(errno);
      return IntResult(-1);
    }
    return IntResult(Result);
  }
  case UioKind::Fallocate: {
    std::optional<int> HostFd = GetFdArg(0);
    if (!HostFd)
      return IntResult(-1);
    int Mode = static_cast<int>(Args[1].asInteger().getSExtValue());
    off_t Offset = static_cast<off_t>(Args[2].asInteger().getSExtValue());
    off_t Length = static_cast<off_t>(Args[3].asInteger().getSExtValue());
    int Result = 0;
    errno = 0;
#if defined(__linux__)
    Result = ::fallocate(*HostFd, Mode, Offset, Length);
#else
    setErrno(ENOSYS);
    return IntResult(-1);
#endif
    if (Result < 0) {
      setErrno(errno);
      return IntResult(-1);
    }
    return IntResult(Result);
  }
  case UioKind::PosixFadvise: {
    int GuestFd = static_cast<int>(Args[0].asInteger().getSExtValue());
    auto It = Fds.find(GuestFd);
    if (It == Fds.end())
      return IntResult(ErrnoBadFd);
    off_t Offset = static_cast<off_t>(Args[1].asInteger().getSExtValue());
    off_t Length = static_cast<off_t>(Args[2].asInteger().getSExtValue());
    int Advice = static_cast<int>(Args[3].asInteger().getSExtValue());
#if defined(_WIN32)
    return IntResult(ENOSYS);
#else
    // posix_fadvise returns its error code directly and leaves errno alone.
    return IntResult(::posix_fadvise(It->second, Offset, Length, Advice));
#endif
  }
  }
  llvm_unreachable("unhandled uio function");
}

} // namespace pllvm::ubi
