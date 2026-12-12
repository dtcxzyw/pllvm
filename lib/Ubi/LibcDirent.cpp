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
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <optional>
#include <vector>

namespace pllvm::ubi {

using llvm::Align;
using llvm::APInt;
using llvm::ArrayRef;
using llvm::CallBase;
using llvm::Function;
using llvm::FunctionType;
using llvm::StringLiteral;
using llvm::StringRef;
using llvm::Triple;
using llvm::Type;
using llvm::ubi::AnyValue;
using llvm::ubi::ExecutorBase;
using llvm::ubi::MemAllocKind;
using llvm::ubi::MemInitKind;

namespace {

enum class DirentOp {
  OpenDir,
  FdOpenDir,
  ReadDir,
  ReadDirR,
  CloseDir,
  RewindDir,
  TellDir,
  SeekDir,
};

struct DirentProto {
  StringLiteral Name;
  DirentOp Op;
  CType Return;
  ArrayRef<CType> Params;
};

/// The guest layout of Linux struct dirent.
///
/// d_ino and d_off are 64-bit on LP64 and on 32-bit libcs that use 64-bit
/// inode and file offsets. glibc keeps both 32-bit on ILP32 targets.
struct DirentLayout {
  uint64_t InoOffset = 0;
  uint64_t OffOffset = 0;
  uint64_t ReclenOffset = 0;
  uint64_t TypeOffset = 0;
  uint64_t NameOffset = 0;
  uint64_t Size = 0;
  uint64_t Align = 1;
  uint64_t InoSize = 0;
  uint64_t OffSize = 0;
};

static const CType DirPtrParam[] = {CType::Ptr};
static const CType FdParam[] = {CType::Int};
static const CType ReadDirRParams[] = {CType::Ptr, CType::Ptr, CType::Ptr};
static const CType SeekDirParams[] = {CType::Ptr, CType::Long};

static const DirentProto DirentProtos[] = {
    {"opendir", DirentOp::OpenDir, CType::Ptr, DirPtrParam},
    {"fdopendir", DirentOp::FdOpenDir, CType::Ptr, FdParam},
    {"readdir", DirentOp::ReadDir, CType::Ptr, DirPtrParam},
    {"readdir_r", DirentOp::ReadDirR, CType::Int, ReadDirRParams},
    {"closedir", DirentOp::CloseDir, CType::Int, DirPtrParam},
    {"rewinddir", DirentOp::RewindDir, CType::Void, DirPtrParam},
    {"telldir", DirentOp::TellDir, CType::Long, DirPtrParam},
    {"seekdir", DirentOp::SeekDir, CType::Void, SeekDirParams},
};

} // namespace

static bool matchesProto(const TargetABI &ABI, const DirentProto &Proto,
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

static std::optional<DirentLayout> getDirentLayout(const TargetABI &ABI,
                                                   const Triple &Target,
                                                   StringRef Name,
                                                   ExecutorBase &Exec) {
  if (!Target.isOSLinux()) {
    Exec.reportError() << Name << ": unsupported target ABI.";
    return std::nullopt;
  }

  std::optional<CTypeInfo> PtrInfo = ABI.getCType(CType::Ptr);
  if (!PtrInfo) {
    Exec.reportError() << Name << ": unsupported target ABI.";
    return std::nullopt;
  }

  uint64_t InoSize;
  uint64_t OffSize;
  switch (PtrInfo->Size) {
  case 8:
    InoSize = OffSize = 8;
    break;
  case 4:
    if (Target.isGNUEnvironment() &&
        Target.getEnvironment() != Triple::GNUX32) {
      InoSize = OffSize = 4;
    } else if (Target.isMusl() || Target.isAndroid()) {
      // musl and bionic use 64-bit ino_t and off_t even on ILP32.
      InoSize = OffSize = 8;
    } else {
      Exec.reportError() << Name << ": unsupported target ABI.";
      return std::nullopt;
    }
    break;
  default:
    Exec.reportError() << Name << ": unsupported target ABI.";
    return std::nullopt;
  }

  DirentLayout Layout;
  Layout.InoSize = InoSize;
  Layout.OffSize = OffSize;
  uint64_t Offset = 0;
  Layout.InoOffset = Offset;
  Offset += InoSize;
  Offset = llvm::alignTo(Offset, OffSize);
  Layout.OffOffset = Offset;
  Offset += OffSize;
  Offset = llvm::alignTo(Offset, 2);
  Layout.ReclenOffset = Offset;
  Offset += 2;
  Layout.TypeOffset = Offset;
  Offset += 1;
  Layout.NameOffset = Offset;
  Offset += 256;
  Layout.Align = std::max(InoSize, OffSize);
  Layout.Size = llvm::alignTo(Offset, Layout.Align);
  return Layout;
}

static void writeInteger(std::vector<uint8_t> &Bytes, uint64_t Offset,
                         uint64_t Value, uint64_t Size, bool LittleEndian) {
  for (uint64_t I = 0; I != Size; ++I) {
    uint64_t Shift = 8 * (LittleEndian ? I : Size - 1 - I);
    Bytes[Offset + I] = static_cast<uint8_t>(Value >> Shift);
  }
}

static std::vector<uint8_t> buildDirent(const DirentLayout &Layout,
                                        const struct dirent &Entry,
                                        bool LittleEndian) {
  std::vector<uint8_t> Bytes(Layout.Size, 0);
  writeInteger(Bytes, Layout.InoOffset, static_cast<uint64_t>(Entry.d_ino),
               Layout.InoSize, LittleEndian);
  writeInteger(Bytes, Layout.OffOffset, static_cast<uint64_t>(Entry.d_off),
               Layout.OffSize, LittleEndian);
  writeInteger(Bytes, Layout.ReclenOffset, Layout.Size, 2, LittleEndian);
  writeInteger(Bytes, Layout.TypeOffset, Entry.d_type, 1, LittleEndian);
  uint64_t NameLen = 0;
  while (NameLen != 255 && Entry.d_name[NameLen] != '\0')
    ++NameLen;
  std::memcpy(Bytes.data() + Layout.NameOffset, Entry.d_name,
              static_cast<size_t>(NameLen));
  return Bytes;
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

std::optional<AnyValue> Libc::callDirent(Function &Callee, CallBase &CB,
                                         ArrayRef<AnyValue> Args,
                                         ExecutorBase &Exec) {
  (void)CB;

  const DirentProto *Proto = nullptr;
  for (const DirentProto &Candidate : DirentProtos)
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

  std::optional<DirentLayout> Layout =
      getDirentLayout(*ABI, Target, Callee.getName(), Exec);
  if (!Layout)
    return AnyValue::poison();

  const llvm::DataLayout &DL = Ctx.getDataLayout();
  Type *PtrTy = llvm::PointerType::get(Ctx.getContext(), 0);
  Align PtrAlign(DL.getPointerABIAlignment(0));
  uint64_t PtrSize = DL.getPointerSize(0);

  auto ResolveDir = [&](const AnyValue &Arg, StringRef Name) -> DIR * {
    if (!checkNonNullPointer(Arg, Name, "directory", Exec, Ctx))
      return nullptr;
    const auto &Ptr = Arg.asPointer();
    auto It = Dirs.find(Ptr.address().getZExtValue());
    if (It == Dirs.end()) {
      Exec.reportImmediateUB() << Name << ": unknown directory handle.";
      return nullptr;
    }
    return static_cast<DIR *>(It->second);
  };

  auto RegisterDir = [&](DIR *HostDir,
                         StringRef Name) -> std::optional<AnyValue> {
    auto Token =
        Ctx.allocate(1, 1, Name, 0, MemInitKind::Zeroed, MemAllocKind::Global);
    if (!Token) {
      ::closedir(HostDir);
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    Dirs[Token->getAddress()] = HostDir;
    return AnyValue(Ctx.deriveFromMemoryObject(Token));
  };

  auto StorePointer = [&](const AnyValue &Slot, const AnyValue &Value) {
    auto [Obj, Offset] = Exec.verifyMemAccess(Slot.asPointer(), PtrSize,
                                              PtrAlign, /*IsStore=*/true);
    if (!Obj)
      return false;
    Ctx.store(*Obj, Offset, Value, PtrTy);
    return true;
  };

  switch (Proto->Op) {
  case DirentOp::OpenDir: {
    if (!checkNonNullPointer(Args[0], Proto->Name, "path", Exec, Ctx))
      return AnyValue::poison();
    auto Path = Exec.readCString(Args[0].asPointer());
    if (!Path)
      return AnyValue::poison();

    errno = 0;
    DIR *HostDir = ::opendir(Path->c_str());
    if (!HostDir) {
      setErrno(errno);
      return nullPointer();
    }

    std::optional<AnyValue> Token = RegisterDir(HostDir, "opendir");
    return Token ? *Token : AnyValue::poison();
  }
  case DirentOp::FdOpenDir: {
    int GuestFd = static_cast<int>(Args[0].asInteger().getSExtValue());
    std::optional<int> HostFd = getHostFd(GuestFd, Exec);
    if (!HostFd)
      return nullPointer();

    errno = 0;
    DIR *HostDir = ::fdopendir(*HostFd);
    if (!HostDir) {
      setErrno(errno);
      return nullPointer();
    }
    // The host DIR now owns the descriptor.
    Fds.erase(GuestFd);

    std::optional<AnyValue> Token = RegisterDir(HostDir, "fdopendir");
    return Token ? *Token : AnyValue::poison();
  }
  case DirentOp::ReadDir: {
    DIR *HostDir = ResolveDir(Args[0], Proto->Name);
    if (!HostDir)
      return AnyValue::poison();

    errno = 0;
    struct dirent *Entry = ::readdir(HostDir);
    if (!Entry) {
      if (errno != 0)
        setErrno(errno);
      return nullPointer();
    }

    if (!DirentBuf || DirentBuf->getSize() < Layout->Size) {
      auto Buffer = Ctx.allocate(512, Layout->Align, "readdir", 0,
                                 MemInitKind::Zeroed, MemAllocKind::Malloc);
      if (!Buffer) {
        setErrno(ErrnoNoMem);
        return nullPointer();
      }
      DirentBuf = std::move(Buffer);
    }

    std::vector<uint8_t> Bytes =
        buildDirent(*Layout, *Entry, DL.isLittleEndian());
    Ctx.storeRawBytes(*DirentBuf, 0, Bytes.data(), Bytes.size());
    return AnyValue(Ctx.deriveFromMemoryObject(DirentBuf));
  }
  case DirentOp::ReadDirR: {
    DIR *HostDir = ResolveDir(Args[0], Proto->Name);
    if (!HostDir)
      return AnyValue::poison();

    if (!checkNonNullPointer(Args[1], Proto->Name, "entry", Exec, Ctx) ||
        !checkNonNullPointer(Args[2], Proto->Name, "result", Exec, Ctx))
      return AnyValue::poison();
    auto [EntryObj, EntryOffset] =
        Exec.verifyMemAccess(Args[1].asPointer(), Layout->Size,
                             Align(Layout->Align), /*IsStore=*/true);
    if (!EntryObj)
      return AnyValue::poison();

    errno = 0;
    struct dirent *Entry = ::readdir(HostDir);
    if (!Entry) {
      int Error = errno;
      if (Error != 0) {
        setErrno(Error);
        return AnyValue(
            APInt(Exec.getIntSize(), static_cast<uint64_t>(Error), true));
      }
      if (!StorePointer(Args[2], nullPointer()))
        return AnyValue::poison();
      return AnyValue(APInt(Exec.getIntSize(), 0));
    }

    std::vector<uint8_t> Bytes =
        buildDirent(*Layout, *Entry, DL.isLittleEndian());
    Ctx.storeRawBytes(*EntryObj, EntryOffset, Bytes.data(), Bytes.size());

    if (!StorePointer(Args[2], Args[1]))
      return AnyValue::poison();
    return AnyValue(APInt(Exec.getIntSize(), 0));
  }
  case DirentOp::CloseDir: {
    DIR *HostDir = ResolveDir(Args[0], Proto->Name);
    if (!HostDir)
      return AnyValue::poison();

    errno = 0;
    int Result = ::closedir(HostDir);
    Dirs.erase(Args[0].asPointer().address().getZExtValue());
    if (Result != 0 && errno != 0)
      setErrno(errno);
    return AnyValue(
        APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
  }
  case DirentOp::RewindDir: {
    DIR *HostDir = ResolveDir(Args[0], Proto->Name);
    if (!HostDir)
      return AnyValue::poison();

    errno = 0;
    ::rewinddir(HostDir);
    if (errno != 0)
      setErrno(errno);
    return AnyValue();
  }
  case DirentOp::TellDir: {
    DIR *HostDir = ResolveDir(Args[0], Proto->Name);
    if (!HostDir)
      return AnyValue::poison();

    std::optional<CTypeInfo> LongInfo = ABI->getCType(CType::Long);
    if (!LongInfo) {
      Exec.reportError() << "telldir: unsupported target ABI.";
      return AnyValue::poison();
    }

    errno = 0;
    long Result = ::telldir(HostDir);
    if (Result == -1 && errno != 0)
      setErrno(errno);
    unsigned Bits = static_cast<unsigned>(LongInfo->Size * 8);
    return AnyValue(APInt(Bits, static_cast<uint64_t>(Result), true));
  }
  case DirentOp::SeekDir: {
    DIR *HostDir = ResolveDir(Args[0], Proto->Name);
    if (!HostDir)
      return AnyValue::poison();

    errno = 0;
    ::seekdir(HostDir, static_cast<long>(Args[1].asInteger().getSExtValue()));
    if (errno != 0)
      setErrno(errno);
    return AnyValue();
  }
  }
  llvm_unreachable("unhandled dirent function");
}

} // namespace pllvm::ubi
