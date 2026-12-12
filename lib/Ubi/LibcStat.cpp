// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

namespace {

/// The guest-visible fields that the stat shims fill in.
enum class StatField {
  Dev,
  Ino,
  /// The legacy 32-bit inode field that 32-bit musl keeps in the kernel
  /// stat64 prefix of struct stat.
  InoTruncated,
  Mode,
  Nlink,
  Uid,
  Gid,
  Rdev,
  Size,
  Blksize,
  Blocks,
  ATimSec,
  ATimNsec,
  MTimSec,
  MTimNsec,
  CTimSec,
  CTimNsec,
  /// The legacy 32-bit timestamp fields kept by musl on ILP32 targets.
  ATim32Sec,
  ATim32Nsec,
  MTim32Sec,
  MTim32Nsec,
  CTim32Sec,
  CTim32Nsec,
};

struct StatFieldSlot {
  StatField Field;
  uint64_t Offset;
  uint64_t Bits;
};

struct StatLayout {
  uint64_t Size;
  uint64_t Align;
  unsigned PointerBits;
  unsigned LongBits;
  unsigned TimeBits;
  ArrayRef<StatFieldSlot> Fields;
};

// Linux struct stat layouts.
//
// The layout is ABI data, so it is selected from the guest triple, never from
// the host struct. The tables follow glibc's bits/struct_stat.h and musl's
// arch/*/bits/stat.h. Offsets are in bytes; the shim writes the listed fields
// after zeroing the whole guest record, so explicit padding and reserved
// fields read back as zero.
//
// x86_64 (glibc and musl):
//   0 dev, 8 ino, 16 nlink, 24 mode, 28 uid, 32 gid, 36 pad, 40 rdev,
//   48 size, 56 blksize, 64 blocks, 72/88/104 atim/mtim/ctim,
//   120 reserved[3]; size 144, align 8.
constexpr StatFieldSlot X8664Fields[] = {
    {StatField::Dev, 0, 64},       {StatField::Ino, 8, 64},
    {StatField::Nlink, 16, 64},    {StatField::Mode, 24, 32},
    {StatField::Uid, 28, 32},      {StatField::Gid, 32, 32},
    {StatField::Rdev, 40, 64},     {StatField::Size, 48, 64},
    {StatField::Blksize, 56, 64},  {StatField::Blocks, 64, 64},
    {StatField::ATimSec, 72, 64},  {StatField::ATimNsec, 80, 64},
    {StatField::MTimSec, 88, 64},  {StatField::MTimNsec, 96, 64},
    {StatField::CTimSec, 104, 64}, {StatField::CTimNsec, 112, 64},
};
constexpr StatLayout X8664Layout = {144, 8, 64, 64, 64, X8664Fields};

// i386 glibc, legacy 32-bit ino_t, off_t, and time_t:
//   0 dev, 8 pad1, 12 ino, 16 mode, 20 nlink, 24 uid, 28 gid, 32 rdev,
//   40 pad2, 44 size, 48 blksize, 52 blocks, 56/64/72 atim/mtim/ctim,
//   80 reserved[2]; size 88, align 4.
constexpr StatFieldSlot I386GlibcFields[] = {
    {StatField::Dev, 0, 64},      {StatField::Ino, 12, 32},
    {StatField::Mode, 16, 32},    {StatField::Nlink, 20, 32},
    {StatField::Uid, 24, 32},     {StatField::Gid, 28, 32},
    {StatField::Rdev, 32, 64},    {StatField::Size, 44, 32},
    {StatField::Blksize, 48, 32}, {StatField::Blocks, 52, 32},
    {StatField::ATimSec, 56, 32}, {StatField::ATimNsec, 60, 32},
    {StatField::MTimSec, 64, 32}, {StatField::MTimNsec, 68, 32},
    {StatField::CTimSec, 72, 32}, {StatField::CTimNsec, 76, 32},
};
constexpr StatLayout I386GlibcLayout = {88, 4, 32, 32, 32, I386GlibcFields};

// i386 musl, 64-bit ino_t, off_t, and time_t:
//   0 dev, 8 dev padding, 12 ino_truncated, 16 mode, 20 nlink, 24 uid,
//   28 gid, 32 rdev, 40 rdev padding, 44 size, 52 blksize, 56 blocks,
//   64/72/80 legacy 32-bit timestamps, 88 ino, 96/112/128 timestamps;
//   size 144, align 4.
constexpr StatFieldSlot I386MuslFields[] = {
    {StatField::Dev, 0, 64},        {StatField::InoTruncated, 12, 32},
    {StatField::Mode, 16, 32},      {StatField::Nlink, 20, 32},
    {StatField::Uid, 24, 32},       {StatField::Gid, 28, 32},
    {StatField::Rdev, 32, 64},      {StatField::Size, 44, 64},
    {StatField::Blksize, 52, 32},   {StatField::Blocks, 56, 64},
    {StatField::ATim32Sec, 64, 32}, {StatField::ATim32Nsec, 68, 32},
    {StatField::MTim32Sec, 72, 32}, {StatField::MTim32Nsec, 76, 32},
    {StatField::CTim32Sec, 80, 32}, {StatField::CTim32Nsec, 84, 32},
    {StatField::Ino, 88, 64},       {StatField::ATimSec, 96, 64},
    {StatField::ATimNsec, 104, 32}, {StatField::MTimSec, 112, 64},
    {StatField::MTimNsec, 120, 32}, {StatField::CTimSec, 128, 64},
    {StatField::CTimNsec, 136, 32},
};
constexpr StatLayout I386MuslLayout = {144, 4, 32, 32, 64, I386MuslFields};

// aarch64 and riscv64 (glibc and musl), asm-generic layout:
//   0 dev, 8 ino, 16 mode, 20 nlink, 24 uid, 28 gid, 32 rdev, 40 pad,
//   48 size, 56 blksize, 60 pad, 64 blocks, 72/88/104 atim/mtim/ctim,
//   120 reserved[2]; size 128, align 8.
constexpr StatFieldSlot AArch64Fields[] = {
    {StatField::Dev, 0, 64},       {StatField::Ino, 8, 64},
    {StatField::Mode, 16, 32},     {StatField::Nlink, 20, 32},
    {StatField::Uid, 24, 32},      {StatField::Gid, 28, 32},
    {StatField::Rdev, 32, 64},     {StatField::Size, 48, 64},
    {StatField::Blksize, 56, 32},  {StatField::Blocks, 64, 64},
    {StatField::ATimSec, 72, 64},  {StatField::ATimNsec, 80, 64},
    {StatField::MTimSec, 88, 64},  {StatField::MTimNsec, 96, 64},
    {StatField::CTimSec, 104, 64}, {StatField::CTimNsec, 112, 64},
};
constexpr StatLayout AArch64Layout = {128, 8, 64, 64, 64, AArch64Fields};

// powerpc (32-bit) glibc, legacy 32-bit ino_t, off_t, and time_t:
//   0 dev, 8 pad1, 12 ino, 16 mode, 20 nlink, 24 uid, 28 gid, 32 rdev,
//   40 pad2, 44 size, 48 blksize, 52 blocks, 56/64/72 atim/mtim/ctim,
//   80 reserved[2]; size 88, align 8.
constexpr StatLayout PowerPCGlibcLayout = {88, 8, 32, 32, 32, I386GlibcFields};

// powerpc (32-bit) musl, 64-bit ino_t, off_t, and time_t:
//   0 dev, 8 ino, 16 mode, 20 nlink, 24 uid, 28 gid, 32 rdev,
//   40 rdev padding, 48 size, 56 blksize, 64 blocks,
//   72/80/88 legacy 32-bit timestamps, 96 unused[2], 104/120/136 timestamps;
//   size 152, align 8. The big-endian 64-bit time_t puts tv_nsec at offset
//   12 inside each timespec.
constexpr StatFieldSlot PowerPCMuslFields[] = {
    {StatField::Dev, 0, 64},        {StatField::Ino, 8, 64},
    {StatField::Mode, 16, 32},      {StatField::Nlink, 20, 32},
    {StatField::Uid, 24, 32},       {StatField::Gid, 28, 32},
    {StatField::Rdev, 32, 64},      {StatField::Size, 48, 64},
    {StatField::Blksize, 56, 32},   {StatField::Blocks, 64, 64},
    {StatField::ATim32Sec, 72, 32}, {StatField::ATim32Nsec, 76, 32},
    {StatField::MTim32Sec, 80, 32}, {StatField::MTim32Nsec, 84, 32},
    {StatField::CTim32Sec, 88, 32}, {StatField::CTim32Nsec, 92, 32},
    {StatField::ATimSec, 104, 64},  {StatField::ATimNsec, 116, 32},
    {StatField::MTimSec, 120, 64},  {StatField::MTimNsec, 132, 32},
    {StatField::CTimSec, 136, 64},  {StatField::CTimNsec, 148, 32},
};
constexpr StatLayout PowerPCMuslLayout = {152, 8,  32,
                                          32,  64, PowerPCMuslFields};

enum class StatFunc { Stat, LStat, FStat, FStatAt };

} // namespace

static std::optional<StatFunc> lookupStatFunc(StringRef Name) {
  if (Name == "stat" || Name == "stat64")
    return StatFunc::Stat;
  if (Name == "lstat" || Name == "lstat64")
    return StatFunc::LStat;
  if (Name == "fstat" || Name == "fstat64")
    return StatFunc::FStat;
  if (Name == "fstatat" || Name == "fstatat64")
    return StatFunc::FStatAt;
  return std::nullopt;
}

static bool matchesStatProto(const TargetABI &ABI, StatFunc Func,
                             FunctionType *FT) {
  if (!ABI.matches(CType::Int, FT->getReturnType()) || FT->isVarArg())
    return false;
  switch (Func) {
  case StatFunc::Stat:
  case StatFunc::LStat:
    return FT->getNumParams() == 2 &&
           ABI.matches(CType::Ptr, FT->getParamType(0)) &&
           ABI.matches(CType::Ptr, FT->getParamType(1));
  case StatFunc::FStat:
    return FT->getNumParams() == 2 &&
           ABI.matches(CType::Int, FT->getParamType(0)) &&
           ABI.matches(CType::Ptr, FT->getParamType(1));
  case StatFunc::FStatAt:
    return FT->getNumParams() == 4 &&
           ABI.matches(CType::Int, FT->getParamType(0)) &&
           ABI.matches(CType::Ptr, FT->getParamType(1)) &&
           ABI.matches(CType::Ptr, FT->getParamType(2)) &&
           ABI.matches(CType::Int, FT->getParamType(3));
  }
  llvm_unreachable("unhandled stat function");
}

static bool validateLayout(const StatLayout &Layout, const TargetABI &ABI) {
  std::optional<CTypeInfo> Ptr = ABI.getCType(CType::Ptr);
  std::optional<CTypeInfo> Long = ABI.getCType(CType::Long);
  std::optional<CTypeInfo> Time = ABI.getCType(CType::TimeT);
  return Ptr && Long && Time && Ptr->Size * 8 == Layout.PointerBits &&
         Long->Size * 8 == Layout.LongBits && Time->Size * 8 == Layout.TimeBits;
}

static const StatLayout *selectLayout(StringRef Name, const Module &M,
                                      const TargetABI &ABI,
                                      ExecutorBase &Exec) {
  Triple T(M.getTargetTriple());
  if (T.getArch() == Triple::UnknownArch)
    T = Triple(sys::getDefaultTargetTriple());

  if (Name.ends_with("64")) {
    std::optional<CTypeInfo> Ptr = ABI.getCType(CType::Ptr);
    if (!Ptr || Ptr->Size != 8) {
      Exec.reportError() << Name << ": unsupported target ABI for " << T.str()
                         << ".";
      return nullptr;
    }
  }

  const StatLayout *Layout = nullptr;
  if (T.isOSLinux() && !T.isAndroid() && T.getEnvironment() != Triple::GNUX32) {
    switch (T.getArch()) {
    case Triple::x86_64:
      Layout = &X8664Layout;
      break;
    case Triple::x86:
      Layout = T.isMusl() ? &I386MuslLayout : &I386GlibcLayout;
      break;
    case Triple::aarch64:
    case Triple::aarch64_be:
      Layout = &AArch64Layout;
      break;
    case Triple::riscv64:
      Layout = &AArch64Layout;
      break;
    case Triple::ppc:
      Layout = T.isMusl() ? &PowerPCMuslLayout : &PowerPCGlibcLayout;
      break;
    default:
      break;
    }
  }

  if (!Layout || !validateLayout(*Layout, ABI)) {
    Exec.reportError() << Name << ": unsupported target ABI for " << T.str()
                       << ".";
    return nullptr;
  }
  return Layout;
}

/// Enforce the libcall-wide no-poison rule for the extension hook, mirroring
/// the check that Libc::call performs for TableGen entries.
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

namespace {

struct StatValues {
  uint64_t Dev = 0;
  uint64_t Ino = 0;
  uint64_t Nlink = 0;
  uint64_t Rdev = 0;
  uint32_t Mode = 0;
  uint32_t Uid = 0;
  uint32_t Gid = 0;
  int64_t Size = 0;
  int64_t Blksize = 0;
  int64_t Blocks = 0;
  int64_t ATimSec = 0;
  int64_t ATimNsec = 0;
  int64_t MTimSec = 0;
  int64_t MTimNsec = 0;
  int64_t CTimSec = 0;
  int64_t CTimNsec = 0;
};

} // namespace

static StatValues getStatValues(const struct stat &HostStat) {
  StatValues Values;
  Values.Dev = static_cast<uint64_t>(HostStat.st_dev);
  Values.Ino = static_cast<uint64_t>(HostStat.st_ino);
  Values.Nlink = static_cast<uint64_t>(HostStat.st_nlink);
  Values.Rdev = static_cast<uint64_t>(HostStat.st_rdev);
  Values.Mode = static_cast<uint32_t>(HostStat.st_mode);
  Values.Uid = static_cast<uint32_t>(HostStat.st_uid);
  Values.Gid = static_cast<uint32_t>(HostStat.st_gid);
  Values.Size = static_cast<int64_t>(HostStat.st_size);
  Values.Blksize = static_cast<int64_t>(HostStat.st_blksize);
  Values.Blocks = static_cast<int64_t>(HostStat.st_blocks);
#if defined(__APPLE__)
  Values.ATimSec = static_cast<int64_t>(HostStat.st_atimespec.tv_sec);
  Values.ATimNsec = static_cast<int64_t>(HostStat.st_atimespec.tv_nsec);
  Values.MTimSec = static_cast<int64_t>(HostStat.st_mtimespec.tv_sec);
  Values.MTimNsec = static_cast<int64_t>(HostStat.st_mtimespec.tv_nsec);
  Values.CTimSec = static_cast<int64_t>(HostStat.st_ctimespec.tv_sec);
  Values.CTimNsec = static_cast<int64_t>(HostStat.st_ctimespec.tv_nsec);
#else
  Values.ATimSec = static_cast<int64_t>(HostStat.st_atim.tv_sec);
  Values.ATimNsec = static_cast<int64_t>(HostStat.st_atim.tv_nsec);
  Values.MTimSec = static_cast<int64_t>(HostStat.st_mtim.tv_sec);
  Values.MTimNsec = static_cast<int64_t>(HostStat.st_mtim.tv_nsec);
  Values.CTimSec = static_cast<int64_t>(HostStat.st_ctim.tv_sec);
  Values.CTimNsec = static_cast<int64_t>(HostStat.st_ctim.tv_nsec);
#endif
  return Values;
}

static uint64_t getStatFieldValue(StatField Field, const StatValues &Values) {
  switch (Field) {
  case StatField::Dev:
    return Values.Dev;
  case StatField::Ino:
  case StatField::InoTruncated:
    return Values.Ino;
  case StatField::Mode:
    return Values.Mode;
  case StatField::Nlink:
    return Values.Nlink;
  case StatField::Uid:
    return Values.Uid;
  case StatField::Gid:
    return Values.Gid;
  case StatField::Rdev:
    return Values.Rdev;
  case StatField::Size:
    return static_cast<uint64_t>(Values.Size);
  case StatField::Blksize:
    return static_cast<uint64_t>(Values.Blksize);
  case StatField::Blocks:
    return static_cast<uint64_t>(Values.Blocks);
  case StatField::ATimSec:
  case StatField::ATim32Sec:
    return static_cast<uint64_t>(Values.ATimSec);
  case StatField::ATimNsec:
  case StatField::ATim32Nsec:
    return static_cast<uint64_t>(Values.ATimNsec);
  case StatField::MTimSec:
  case StatField::MTim32Sec:
    return static_cast<uint64_t>(Values.MTimSec);
  case StatField::MTimNsec:
  case StatField::MTim32Nsec:
    return static_cast<uint64_t>(Values.MTimNsec);
  case StatField::CTimSec:
  case StatField::CTim32Sec:
    return static_cast<uint64_t>(Values.CTimSec);
  case StatField::CTimNsec:
  case StatField::CTim32Nsec:
    return static_cast<uint64_t>(Values.CTimNsec);
  }
  llvm_unreachable("unhandled stat field");
}

/// Returns true if a visible guest field cannot represent the host value.
/// The legacy 32-bit fields that musl keeps for kernel compatibility are
/// deliberately truncated rather than diagnosed, matching musl.
static bool statFieldOverflows(const StatFieldSlot &Slot,
                               const StatValues &Values) {
  switch (Slot.Field) {
  case StatField::Ino:
    return !isUIntN(Slot.Bits, Values.Ino);
  case StatField::Nlink:
    return !isUIntN(Slot.Bits, Values.Nlink);
  case StatField::Size:
    return !isIntN(Slot.Bits, Values.Size);
  case StatField::Blksize:
    return !isIntN(Slot.Bits, Values.Blksize);
  case StatField::Blocks:
    return !isIntN(Slot.Bits, Values.Blocks);
  case StatField::ATimSec:
    return !isIntN(Slot.Bits, Values.ATimSec);
  case StatField::ATimNsec:
    return !isIntN(Slot.Bits, Values.ATimNsec);
  case StatField::MTimSec:
    return !isIntN(Slot.Bits, Values.MTimSec);
  case StatField::MTimNsec:
    return !isIntN(Slot.Bits, Values.MTimNsec);
  case StatField::CTimSec:
    return !isIntN(Slot.Bits, Values.CTimSec);
  case StatField::CTimNsec:
    return !isIntN(Slot.Bits, Values.CTimNsec);
  case StatField::Dev:
  case StatField::InoTruncated:
  case StatField::Mode:
  case StatField::Uid:
  case StatField::Gid:
  case StatField::Rdev:
  case StatField::ATim32Sec:
  case StatField::ATim32Nsec:
  case StatField::MTim32Sec:
  case StatField::MTim32Nsec:
  case StatField::CTim32Sec:
  case StatField::CTim32Nsec:
    return false;
  }
  llvm_unreachable("unhandled stat field");
}

std::optional<AnyValue> Libc::callStat(Function &Callee, CallBase &CB,
                                       ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  StringRef Name = Callee.getName();
  std::optional<StatFunc> Func = lookupStatFunc(Name);
  if (!Func)
    return std::nullopt;

  // Validate both the declaration and the call operand type so a bitcast call
  // with unexpected argument types cannot reach asPointer()/asInteger().
  FunctionType *FT = Callee.getFunctionType();
  if (!ABI || !matchesStatProto(*ABI, *Func, FT) ||
      !matchesStatProto(*ABI, *Func, CB.getFunctionType()) ||
      Args.size() != FT->getNumParams())
    return std::nullopt;

  if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
    return Poison;

  const StatLayout *Layout = selectLayout(Name, Ctx.getModule(), *ABI, Exec);
  if (!Layout)
    return AnyValue::poison();

  std::optional<std::string> Path;
  if (*Func != StatFunc::FStat) {
    unsigned PathArg = *Func == StatFunc::FStatAt ? 1 : 0;
    if (!checkNonNullPointer(Args[PathArg], Name, "path", Exec, Ctx))
      return AnyValue::poison();
    Path = Exec.readCString(Args[PathArg].asPointer());
    if (!Path)
      return AnyValue::poison();
  }

  unsigned OutArg = *Func == StatFunc::FStatAt ? 2 : 1;
  if (!checkNonNullPointer(Args[OutArg], Name, "buffer", Exec, Ctx))
    return AnyValue::poison();
  auto [Obj, Offset] = Exec.verifyMemAccess(
      Args[OutArg].asPointer(), Layout->Size, Align(Layout->Align), true);
  if (!Obj)
    return AnyValue::poison();

  std::optional<int> GuestFd;
  if (*Func == StatFunc::FStat || *Func == StatFunc::FStatAt) {
    int DirFd = static_cast<int>(Args[0].asInteger().getSExtValue());
    if (*Func == StatFunc::FStat || DirFd != AT_FDCWD) {
      GuestFd = getHostFd(DirFd, Exec);
      if (!GuestFd)
        return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
    }
  }

  struct stat HostStat;
  int Result = 0;
  errno = 0;
  switch (*Func) {
  case StatFunc::Stat:
    Result = ::stat(Path->c_str(), &HostStat);
    break;
  case StatFunc::LStat:
    Result = ::lstat(Path->c_str(), &HostStat);
    break;
  case StatFunc::FStat:
    Result = ::fstat(*GuestFd, &HostStat);
    break;
  case StatFunc::FStatAt: {
    int DirFd = GuestFd ? *GuestFd : AT_FDCWD;
    int Flags = static_cast<int>(Args[3].asInteger().getSExtValue());
    Result = ::fstatat(DirFd, Path->c_str(), &HostStat, Flags);
    break;
  }
  }
  if (Result < 0) {
    setErrno(errno);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }

  StatValues Values = getStatValues(HostStat);
  for (const StatFieldSlot &Slot : Layout->Fields) {
    if (!statFieldOverflows(Slot, Values)) {
      continue;
    }
    setErrno(ErrnoOverflow);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }

  // Fill padding and reserved fields deterministically before writing the
  // guest-visible fields one at a time. The host struct is never copied.
  std::vector<uint8_t> Zero(Layout->Size, 0);
  Ctx.storeRawBytes(*Obj, Offset, Zero.data(), Zero.size());
  for (const StatFieldSlot &Slot : Layout->Fields) {
    unsigned Bits = static_cast<unsigned>(Slot.Bits);
    Type *Ty = Type::getIntNTy(Ctx.getContext(), Bits);
    Ctx.store(*Obj, Offset + Slot.Offset,
              AnyValue(APInt(Bits, getStatFieldValue(Slot.Field, Values))), Ty);
  }
  return AnyValue(APInt(Exec.getIntSize(), 0));
}

} // namespace pllvm::ubi
