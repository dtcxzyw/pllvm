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
#include "llvm/Support/Error.h"
#include "llvm/Support/ErrorHandling.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

namespace {

enum class MiscOp {
  Realpath,
  Mkstemp,
  Mkstemps,
  Mkdtemp,
  Mkfifo,
  Mknod,
  Basename,
  XpgBasename,
  Dirname,
  Strsignal,
  StrerrorRGnu,
  StrerrorRXsi,
  Getsubopt,
  Getpagesize,
  Getdtablesize,
  Sync,
  Syncfs,
  ArgzCreate,
  ArgzCreateSep,
  ArgzAppend,
  ArgzAdd,
  ArgzAddSep,
  ArgzCount,
  ArgzExtract,
  ArgzStringify,
  ArgzDelete,
  ArgzInsert,
  ArgzReplace,
  ArgzNext,
  EnvzEntry,
  EnvzGet,
  EnvzAdd,
  EnvzRemove,
  EnvzMerge,
  EnvzStrip,
  Fmtmsg,
  Catopen,
  Catclose,
  Catgets,
};

struct MiscProto {
  StringLiteral Name;
  MiscOp Op;
  CType Return;
  ArrayRef<CType> Params;
};

static const CType PtrParam[] = {CType::Ptr};
static const CType PtrIntParam[] = {CType::Ptr, CType::Int};
static const CType PtrIntLongParam[] = {CType::Ptr, CType::Int, CType::Long};
static const CType PtrIntLongLongParam[] = {CType::Ptr, CType::Int,
                                            CType::LongLong};
static const CType RealpathParams[] = {CType::Ptr, CType::Ptr};
static const CType IntPtrSizeParams[] = {CType::Int, CType::Ptr, CType::SizeT};
static const CType GetSuboptParams[] = {CType::Ptr, CType::Ptr, CType::Ptr};
static const CType IntParam[] = {CType::Int};
static const CType ArgzCreateParams[] = {CType::Ptr, CType::Ptr, CType::Ptr};
static const CType ArgzCreateSepParams[] = {CType::Ptr, CType::Int, CType::Ptr,
                                            CType::Ptr};
static const CType ArgzAppendParams[] = {CType::Ptr, CType::Ptr, CType::Ptr,
                                         CType::SizeT};
static const CType ArgzAddSepParams[] = {CType::Ptr, CType::Ptr, CType::Ptr,
                                         CType::Int};
static const CType ArgzCountParams[] = {CType::Ptr, CType::SizeT};
static const CType ArgzExtractParams[] = {CType::Ptr, CType::SizeT, CType::Ptr};
static const CType ArgzStringifyParams[] = {CType::Ptr, CType::SizeT,
                                            CType::Int};
static const CType ArgzDeleteParams[] = {CType::Ptr, CType::Ptr, CType::Ptr};
static const CType ArgzInsertParams[] = {CType::Ptr, CType::Ptr, CType::Ptr,
                                         CType::Ptr};
static const CType ArgzReplaceParams[] = {CType::Ptr, CType::Ptr, CType::Ptr,
                                          CType::Ptr, CType::Ptr};
static const CType ArgzNextParams[] = {CType::Ptr, CType::SizeT, CType::Ptr};
static const CType EnvzEntryParams[] = {CType::Ptr, CType::SizeT, CType::Ptr};
static const CType EnvzAddParams[] = {CType::Ptr, CType::Ptr, CType::Ptr,
                                      CType::Ptr};
static const CType EnvzRemoveParams[] = {CType::Ptr, CType::Ptr, CType::Ptr};
static const CType EnvzMergeParams[] = {CType::Ptr, CType::Ptr, CType::Ptr,
                                        CType::SizeT, CType::Int};
static const CType EnvzStripParams[] = {CType::Ptr, CType::Ptr};
static const CType FmtmsgParams[] = {CType::Long, CType::Ptr, CType::Int,
                                     CType::Ptr,  CType::Ptr, CType::Ptr};
static const CType CatopenParams[] = {CType::Ptr, CType::Int};
static const CType CatgetsParams[] = {CType::Ptr, CType::Int, CType::Int,
                                      CType::Ptr};

static const MiscProto MiscProtos[] = {
    {"realpath", MiscOp::Realpath, CType::Ptr, RealpathParams},
    {"mkstemp", MiscOp::Mkstemp, CType::Int, PtrParam},
    {"mkstemps", MiscOp::Mkstemps, CType::Int, PtrIntParam},
    {"mkdtemp", MiscOp::Mkdtemp, CType::Ptr, PtrParam},
    {"mkfifo", MiscOp::Mkfifo, CType::Int, PtrIntParam},
    {"mknod", MiscOp::Mknod, CType::Int, PtrIntLongParam},
    {"mknod", MiscOp::Mknod, CType::Int, PtrIntLongLongParam},
    {"basename", MiscOp::Basename, CType::Ptr, PtrParam},
    {"__xpg_basename", MiscOp::XpgBasename, CType::Ptr, PtrParam},
    {"dirname", MiscOp::Dirname, CType::Ptr, PtrParam},
    {"strsignal", MiscOp::Strsignal, CType::Ptr, IntParam},
    {"strerror_r", MiscOp::StrerrorRGnu, CType::Ptr, IntPtrSizeParams},
    {"strerror_r", MiscOp::StrerrorRXsi, CType::Int, IntPtrSizeParams},
    {"getsubopt", MiscOp::Getsubopt, CType::Int, GetSuboptParams},
    {"getpagesize", MiscOp::Getpagesize, CType::Int, {}},
    {"getdtablesize", MiscOp::Getdtablesize, CType::Int, {}},
    {"sync", MiscOp::Sync, CType::Void, {}},
    {"syncfs", MiscOp::Syncfs, CType::Int, IntParam},
    {"argz_create", MiscOp::ArgzCreate, CType::Int, ArgzCreateParams},
    {"argz_create_sep", MiscOp::ArgzCreateSep, CType::Int, ArgzCreateSepParams},
    {"argz_append", MiscOp::ArgzAppend, CType::Int, ArgzAppendParams},
    {"argz_add", MiscOp::ArgzAdd, CType::Int, ArgzCreateParams},
    {"argz_add_sep", MiscOp::ArgzAddSep, CType::Int, ArgzAddSepParams},
    {"argz_count", MiscOp::ArgzCount, CType::SizeT, ArgzCountParams},
    {"argz_extract", MiscOp::ArgzExtract, CType::Void, ArgzExtractParams},
    {"argz_stringify", MiscOp::ArgzStringify, CType::Void, ArgzStringifyParams},
    {"argz_delete", MiscOp::ArgzDelete, CType::Void, ArgzDeleteParams},
    {"argz_insert", MiscOp::ArgzInsert, CType::Int, ArgzInsertParams},
    {"argz_replace", MiscOp::ArgzReplace, CType::Int, ArgzReplaceParams},
    {"argz_next", MiscOp::ArgzNext, CType::Ptr, ArgzNextParams},
    {"envz_entry", MiscOp::EnvzEntry, CType::Ptr, EnvzEntryParams},
    {"envz_get", MiscOp::EnvzGet, CType::Ptr, EnvzEntryParams},
    {"envz_add", MiscOp::EnvzAdd, CType::Int, EnvzAddParams},
    {"envz_remove", MiscOp::EnvzRemove, CType::Void, EnvzRemoveParams},
    {"envz_merge", MiscOp::EnvzMerge, CType::Int, EnvzMergeParams},
    {"envz_strip", MiscOp::EnvzStrip, CType::Void, EnvzStripParams},
    {"fmtmsg", MiscOp::Fmtmsg, CType::Int, FmtmsgParams},
    {"catopen", MiscOp::Catopen, CType::Ptr, CatopenParams},
    {"catclose", MiscOp::Catclose, CType::Int, PtrParam},
    {"catgets", MiscOp::Catgets, CType::Ptr, CatgetsParams},
};

/// The textual result of a path operation, plus where it came from.
///
/// A result that ends at the NUL terminator of the input can be returned as a
/// pointer into that input. A result that has to be trimmed of trailing
/// slashes or chosen from outside the input needs a separate guest string.
struct PathComponent {
  StringRef Text;
  uint64_t Offset = 0;
  bool NeedsCopy = false;
};

} // namespace

static PathComponent getBasename(StringRef Path) {
  if (Path.empty())
    return {".", 0, true};

  size_t End = Path.size();
  while (End != 0 && Path[End - 1] == '/')
    --End;
  if (End == 0)
    return {"/", 0, true};

  size_t Start = Path.rfind('/', End - 1);
  Start = Start == StringRef::npos ? 0 : Start + 1;
  return {Path.slice(Start, End), Start, End != Path.size()};
}

static PathComponent getDirname(StringRef Path) {
  if (Path.empty())
    return {".", 0, true};

  size_t End = Path.size();
  while (End != 0 && Path[End - 1] == '/')
    --End;
  if (End == 0)
    return {"/", 0, true};

  size_t Slash = Path.rfind('/', End - 1);
  if (Slash == StringRef::npos)
    return {".", 0, true};

  // The directory is the prefix that precedes the final component. The
  // prefix is not NUL-terminated in the input, so it always needs a copy.
  size_t PrefixEnd = Slash;
  while (PrefixEnd > 1 && Path[PrefixEnd - 1] == '/')
    --PrefixEnd;
  if (PrefixEnd == 0)
    PrefixEnd = 1;
  return {Path.slice(0, PrefixEnd), 0, true};
}

/// Returns true if Message is the host libc message for an unknown error
/// number. glibc formats it as "Unknown error <errnum>".
static bool isUnknownError(int Errnum, StringRef Message) {
  constexpr StringLiteral Prefix = "Unknown error ";
  if (!Message.consume_front(Prefix))
    return false;
  return Message == std::to_string(Errnum);
}

static bool matchesProto(const TargetABI &ABI, const MiscProto &Proto,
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

/// Returns the offset of the NUL terminating the entry starting at From.
static size_t findNul(ArrayRef<uint8_t> Bytes, size_t From) {
  size_t I = From;
  while (I < Bytes.size() && Bytes[I] != 0)
    ++I;
  return I;
}

/// Returns the starting offsets of all entries in an argz vector.
static std::vector<uint64_t> argzEntryOffsets(ArrayRef<uint8_t> Bytes) {
  std::vector<uint64_t> Offsets;
  size_t Offset = 0;
  while (Offset < Bytes.size()) {
    Offsets.push_back(Offset);
    size_t Nul = findNul(Bytes, Offset);
    if (Nul == Bytes.size())
      break;
    Offset = Nul + 1;
  }
  return Offsets;
}

/// Appends the SEP-separated entries in String to an argz vector.
///
/// This mirrors argz_add_sep(): leading separators and separator runs produce
/// no empty entries, but a trailing separator produces one empty entry.
static void appendArgzSep(std::vector<uint8_t> &Out, StringRef String,
                          int Sep) {
  for (size_t I = 0; I <= String.size(); ++I) {
    char C = I == String.size() ? '\0' : String[I];
    if (C == static_cast<char>(Sep)) {
      if (!Out.empty() && Out.back() != 0)
        Out.push_back(0);
      continue;
    }
    Out.push_back(static_cast<uint8_t>(C));
  }
}

/// Severity strings used by fmtmsg, indexed by MM_* severity.
static const char *const FmtmsgSeverityNames[] = {"", "HALT", "ERROR",
                                                  "WARNING", "INFO"};

/// Returns the offset of the envz entry matching Name, or nullopt.
///
/// Only the portion of Name before '=' participates in the comparison, and
/// entries without '=' are matched as null entries.
static std::optional<uint64_t> findEnvzEntry(ArrayRef<uint8_t> Envz,
                                             StringRef Name) {
  StringRef Query = Name.split('=').first;
  size_t Offset = 0;
  while (Offset < Envz.size()) {
    size_t Nul = findNul(Envz, Offset);
    StringRef Entry(reinterpret_cast<const char *>(Envz.data() + Offset),
                    Nul - Offset);
    if (Entry.split('=').first == Query)
      return Offset;
    if (Nul == Envz.size())
      break;
    Offset = Nul + 1;
  }
  return std::nullopt;
}

std::optional<AnyValue> Libc::callMisc(Function &Callee, CallBase &CB,
                                       ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  (void)CB;

  if (!ABI)
    return std::nullopt;

  const MiscProto *Proto = nullptr;
  for (const MiscProto &Candidate : MiscProtos) {
    if (Candidate.Name != Callee.getName())
      continue;
    if (matchesProto(*ABI, Candidate, Callee.getFunctionType())) {
      Proto = &Candidate;
      break;
    }
  }
  if (!Proto)
    return std::nullopt;

  if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
    return Poison;

  const DataLayout &DL = Ctx.getDataLayout();
  Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
  Align PtrAlign(DL.getPointerABIAlignment(0));
  uint64_t PtrSize = DL.getPointerSize(0);

  auto MakeString = [&](StringRef Name, StringRef Value) -> AnyValue {
    auto Obj = allocateString(Name, Value);
    if (!Obj) {
      consumeError(Obj.takeError());
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return AnyValue(Ctx.deriveFromMemoryObject(*Obj));
  };

  std::optional<CTypeInfo> SizeInfo = ABI->getCType(CType::SizeT);
  unsigned SizeBits = SizeInfo ? static_cast<unsigned>(SizeInfo->Size * 8) : 0;
  Type *SizeTy =
      SizeBits ? Type::getIntNTy(Ctx.getContext(), SizeBits) : nullptr;
  Align SizeAlign(SizeInfo ? SizeInfo->Align : 1);

  auto RequireSizeType = [&]() -> bool {
    if (SizeInfo)
      return true;
    Exec.reportError() << Proto->Name << ": unsupported target ABI.";
    return false;
  };

  auto LoadGuestBytes =
      [&](const AnyValue &Ptr,
          uint64_t Size) -> std::optional<std::vector<uint8_t>> {
    if (Size == 0)
      return std::vector<uint8_t>();
    return loadBytes(Ptr, Size, Exec);
  };

  auto LoadPointerSlot = [&](const AnyValue &Slot) -> std::optional<AnyValue> {
    AnyValue Value = Exec.load(Slot, PtrAlign, PtrTy, /*NoUndef=*/true);
    if (!Value.isPointer())
      return std::nullopt;
    return Value;
  };

  auto StorePointerSlot = [&](const AnyValue &Slot,
                              const AnyValue &Value) -> bool {
    auto [Obj, Offset] = Exec.verifyMemAccess(Slot.asPointer(), PtrSize,
                                              PtrAlign, /*IsStore=*/true);
    if (!Obj)
      return false;
    Ctx.store(*Obj, Offset, Value, PtrTy);
    return true;
  };

  auto LoadSizeSlot = [&](const AnyValue &Slot) -> std::optional<uint64_t> {
    AnyValue Value = Exec.load(Slot, SizeAlign, SizeTy, /*NoUndef=*/true);
    if (!Value.isInteger())
      return std::nullopt;
    return Value.asInteger().getZExtValue();
  };

  auto StoreSizeSlot = [&](const AnyValue &Slot, uint64_t Value) -> bool {
    auto [Obj, Offset] =
        Exec.verifyMemAccess(Slot.asPointer(), SizeInfo->Size, SizeAlign,
                             /*IsStore=*/true);
    if (!Obj)
      return false;
    Ctx.store(*Obj, Offset, AnyValue(APInt(SizeBits, Value)), SizeTy);
    return true;
  };

  auto ReleaseArgz = [&](const AnyValue &Ptr) {
    const auto &Pointer = Ptr.asPointer();
    MemoryObject *Obj = Pointer.provenance().getMemoryObject();
    if (!Obj || Pointer.address() != Obj->getAddress() ||
        !Obj->isHeapAllocated() || Obj->getState() == MemoryObjectState::Freed)
      return;
    Ctx.free(*Obj);
  };

  auto WriteArgz = [&](const AnyValue &PtrSlot, const AnyValue &LenSlot,
                       const AnyValue &OldPtr,
                       ArrayRef<uint8_t> Bytes) -> std::optional<int> {
    auto Obj = Ctx.allocate(Bytes.size(), getMaxAlign(), "argz", 0,
                            MemInitKind::Uninitialized, MemAllocKind::Malloc);
    if (!Obj) {
      setErrno(ErrnoNoMem);
      return ErrnoNoMem;
    }
    Ctx.storeRawBytes(*Obj, 0, Bytes.data(), Bytes.size());
    if (!StorePointerSlot(PtrSlot, AnyValue(Ctx.deriveFromMemoryObject(Obj))) ||
        !StoreSizeSlot(LenSlot, Bytes.size()))
      return std::nullopt;
    ReleaseArgz(OldPtr);
    return 0;
  };

  switch (Proto->Op) {
  case MiscOp::Realpath: {
    if (!checkNonNullPointer(Args[0], "realpath", "path", Exec, Ctx))
      return AnyValue::poison();
    auto Path = Exec.readCString(Args[0].asPointer());
    if (!Path)
      return AnyValue::poison();

    errno = 0;
    char *HostPath = ::realpath(Path->c_str(), nullptr);
    if (!HostPath) {
      setErrno(errno);
      return nullPointer();
    }

    StringRef Result(HostPath);
    AnyValue GuestResult;
    if (!Args[1].asPointer().isNullPtr(0, DL)) {
      std::vector<uint8_t> Bytes(Result.begin(), Result.end());
      Bytes.push_back(0);
      std::free(HostPath);
      if (!storeBytes(Args[1], Bytes, Exec))
        return AnyValue::poison();
      GuestResult = Args[1];
    } else {
      GuestResult = MakeString("realpath", Result);
      std::free(HostPath);
      if (GuestResult.isPoison() || GuestResult.asPointer().isNullPtr(0, DL))
        return GuestResult;
    }
    return GuestResult;
  }
  case MiscOp::Mkfifo: {
    if (!checkNonNullPointer(Args[0], "mkfifo", "path", Exec, Ctx))
      return AnyValue::poison();
    auto Path = Exec.readCString(Args[0].asPointer());
    if (!Path)
      return AnyValue::poison();
    mode_t Mode = static_cast<mode_t>(Args[1].asInteger().getZExtValue());
    errno = 0;
    int Result = ::mkfifo(Path->c_str(), Mode);
    if (Result != 0) {
      setErrno(errno);
      return AnyValue(
          APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
    }
    return AnyValue(APInt(Exec.getIntSize(), 0));
  }
  case MiscOp::Mknod: {
    if (!checkNonNullPointer(Args[0], "mknod", "path", Exec, Ctx))
      return AnyValue::poison();
    auto Path = Exec.readCString(Args[0].asPointer());
    if (!Path)
      return AnyValue::poison();
    mode_t Mode = static_cast<mode_t>(Args[1].asInteger().getZExtValue());
    dev_t Dev = static_cast<dev_t>(Args[2].asInteger().getZExtValue());
    errno = 0;
    int Result = ::mknod(Path->c_str(), Mode, Dev);
    if (Result != 0) {
      setErrno(errno);
      return AnyValue(
          APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
    }
    return AnyValue(APInt(Exec.getIntSize(), 0));
  }
  case MiscOp::Mkstemp:
  case MiscOp::Mkstemps:
  case MiscOp::Mkdtemp: {
    if (!checkNonNullPointer(Args[0], Proto->Name, "template", Exec, Ctx))
      return AnyValue::poison();
    auto Template = Exec.readCString(Args[0].asPointer());
    if (!Template)
      return AnyValue::poison();
    int SuffixLen = 0;
    if (Proto->Op == MiscOp::Mkstemps) {
      SuffixLen = static_cast<int>(Args[1].asInteger().getSExtValue());
      if (SuffixLen < 0 ||
          Template->size() < static_cast<size_t>(SuffixLen) + 6 ||
          Template->compare(Template->size() - SuffixLen - 6, 6, "XXXXXX") !=
              0) {
        Exec.reportImmediateUB()
            << Proto->Name
            << ": template does not contain XXXXXX before the suffix.";
        return AnyValue::poison();
      }
    } else if (!StringRef(*Template).ends_with("XXXXXX")) {
      Exec.reportImmediateUB()
          << Proto->Name << ": template does not end in XXXXXX.";
      return AnyValue::poison();
    }

    std::vector<char> Buffer(Template->begin(), Template->end());
    Buffer.push_back('\0');
    auto [Obj, Offset] = Exec.verifyMemAccess(
        Args[0].asPointer(), Buffer.size(), Align(1), /*IsStore=*/true);
    if (!Obj)
      return AnyValue::poison();

    errno = 0;
    if (Proto->Op == MiscOp::Mkstemp || Proto->Op == MiscOp::Mkstemps) {
      int HostFd = Proto->Op == MiscOp::Mkstemp
                       ? ::mkstemp(Buffer.data())
                       : ::mkstemps(Buffer.data(), SuffixLen);
      if (HostFd < 0) {
        setErrno(errno);
        return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
      }
      Ctx.storeRawBytes(*Obj, Offset, Buffer.data(), Buffer.size());
      return AnyValue(APInt(Exec.getIntSize(), registerFd(HostFd)));
    }

    char *HostPath = ::mkdtemp(Buffer.data());
    if (!HostPath) {
      setErrno(errno);
      return nullPointer();
    }
    Ctx.storeRawBytes(*Obj, Offset, Buffer.data(), Buffer.size());
    return Args[0];
  }
  case MiscOp::XpgBasename: {
    if (!checkNonNullPointer(Args[0], Proto->Name, "path", Exec, Ctx))
      return AnyValue::poison();
    auto Path = Exec.readCString(Args[0].asPointer());
    if (!Path)
      return AnyValue::poison();
    if (Path->empty())
      return MakeString(Proto->Name, ".");

    size_t End = Path->size();
    while (End != 0 && (*Path)[End - 1] == '/')
      --End;
    if (End == 0)
      return addToPointer(Args[0].asPointer(), Path->size() - 1);
    if (End != Path->size()) {
      uint8_t Zero = 0;
      if (!storeBytes(addToPointer(Args[0].asPointer(), End),
                      ArrayRef<uint8_t>(&Zero, 1), Exec))
        return AnyValue::poison();
    }
    size_t Start = Path->rfind('/', End - 1);
    Start = Start == std::string::npos ? 0 : Start + 1;
    return addToPointer(Args[0].asPointer(), Start);
  }
  case MiscOp::Basename:
  case MiscOp::Dirname: {
    if (!checkNonNullPointer(Args[0], Proto->Name, "path", Exec, Ctx))
      return AnyValue::poison();
    auto Path = Exec.readCString(Args[0].asPointer());
    if (!Path)
      return AnyValue::poison();

    PathComponent Result =
        Proto->Op == MiscOp::Basename ? getBasename(*Path) : getDirname(*Path);
    if (!Result.NeedsCopy)
      return addToPointer(Args[0].asPointer(), Result.Offset);
    return MakeString(Proto->Name, Result.Text);
  }
  case MiscOp::Strsignal: {
    int Signal = static_cast<int>(Args[0].asInteger().getSExtValue());
    const char *HostMessage = ::strsignal(Signal);
    std::string Message =
        HostMessage ? HostMessage : "Unknown signal " + std::to_string(Signal);
    return MakeString("strsignal", Message);
  }
  case MiscOp::StrerrorRGnu:
  case MiscOp::StrerrorRXsi: {
    bool Gnu = Proto->Op == MiscOp::StrerrorRGnu;
    int Errnum = static_cast<int>(Args[0].asInteger().getSExtValue());
    uint64_t Size = Args[2].asInteger().getZExtValue();

    if (Size != 0 &&
        !checkNonNullPointer(Args[1], "strerror_r", "buffer", Exec, Ctx))
      return AnyValue::poison();

    const char *HostMessage = std::strerror(Errnum);
    std::string Message =
        HostMessage ? HostMessage : "Unknown error " + std::to_string(Errnum);
    bool Unknown = isUnknownError(Errnum, Message);

    auto StaticString = [&]() -> AnyValue {
      auto It = StrErrorCache.find(Errnum);
      if (It != StrErrorCache.end())
        return AnyValue(Ctx.deriveFromMemoryObject(It->second));
      auto Obj = allocateString("strerror_r", Message);
      if (!Obj) {
        consumeError(Obj.takeError());
        setErrno(ErrnoNoMem);
        return nullPointer();
      }
      StrErrorCache.try_emplace(Errnum, *Obj);
      return AnyValue(Ctx.deriveFromMemoryObject(*Obj));
    };

    if (Size == 0)
      return Gnu ? StaticString()
                 : AnyValue(APInt(Exec.getIntSize(), ErrnoRange));

    bool Fits = Message.size() + 1 <= Size;
    if (!Fits && Gnu && !Unknown)
      return StaticString();

    uint64_t Room = Size - 1;
    uint64_t CopySize = std::min<uint64_t>(Room, Message.size());
    uint64_t WriteSize = std::min<uint64_t>(Size, Message.size() + 1);
    auto [Obj, Offset] =
        Exec.verifyMemAccess(Args[1].asPointer(), WriteSize, Align(1),
                             /*IsStore=*/true);
    if (!Obj)
      return AnyValue::poison();

    std::vector<uint8_t> Bytes(Message.begin(),
                               Message.begin() + static_cast<size_t>(CopySize));
    Bytes.push_back(0);
    Ctx.storeRawBytes(*Obj, Offset, Bytes.data(), Bytes.size());

    if (Gnu)
      return Args[1];
    if (Unknown)
      return AnyValue(APInt(Exec.getIntSize(), ErrnoInvalid));
    if (!Fits)
      return AnyValue(APInt(Exec.getIntSize(), ErrnoRange));
    return AnyValue(APInt(Exec.getIntSize(), 0));
  }
  case MiscOp::Getsubopt: {
    if (!checkNonNullPointer(Args[0], "getsubopt", "option", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "getsubopt", "token array", Exec, Ctx) ||
        !checkNonNullPointer(Args[2], "getsubopt", "value", Exec, Ctx))
      return AnyValue::poison();

    auto [OptObj, OptOffset] =
        Exec.verifyMemAccess(Args[0].asPointer(), PtrSize, PtrAlign,
                             /*IsStore=*/true);
    if (!OptObj)
      return AnyValue::poison();
    auto [ValObj, ValOffset] =
        Exec.verifyMemAccess(Args[2].asPointer(), PtrSize, PtrAlign,
                             /*IsStore=*/true);
    if (!ValObj)
      return AnyValue::poison();

    AnyValue Current = Exec.load(Args[0], PtrAlign, PtrTy, /*NoUndef=*/true);
    if (!Current.isPointer())
      return AnyValue::poison();
    if (!checkNonNullPointer(Current, "getsubopt", "option", Exec, Ctx))
      return AnyValue::poison();

    auto Option = Exec.readCString(Current.asPointer());
    if (!Option)
      return AnyValue::poison();

    // An empty option list terminates parsing without changing either slot.
    if (Option->empty())
      return AnyValue(APInt::getAllOnes(Exec.getIntSize()));

    size_t Comma = Option->find(',');
    size_t End = Comma == std::string::npos ? Option->size() : Comma;
    size_t Equals = Option->find('=');
    bool HasValue = Equals != std::string::npos && Equals < End;
    StringRef Name(*Option);
    Name = Name.slice(0, HasValue ? Equals : End);

    // getsubopt isolates the suboption by terminating it at the comma. The
    // value string handed back through valuep relies on that NUL.
    if (Comma != std::string::npos) {
      auto [SepObj, SepOffset] = Exec.verifyMemAccess(
          addToPointer(Current.asPointer(), Comma).asPointer(), 1, Align(1),
          /*IsStore=*/true);
      if (!SepObj)
        return AnyValue::poison();
      uint8_t Zero = 0;
      Ctx.storeRawBytes(*SepObj, SepOffset, &Zero, 1);
    }

    int Index = -1;
    for (uint64_t I = 0;; ++I) {
      if (I > UINT64_MAX / PtrSize) {
        Exec.reportImmediateUB() << "getsubopt: token array overflow.";
        return AnyValue::poison();
      }
      AnyValue TokenPtr =
          Exec.load(addToPointer(Args[1].asPointer(), I * PtrSize), PtrAlign,
                    PtrTy, /*NoUndef=*/true);
      if (!TokenPtr.isPointer())
        return AnyValue::poison();
      if (TokenPtr.asPointer().isNullPtr(0, DL))
        break;
      auto Token = Exec.readCString(TokenPtr.asPointer());
      if (!Token)
        return AnyValue::poison();
      if (StringRef(*Token) == Name) {
        Index = static_cast<int>(I);
        break;
      }
    }

    AnyValue ValuePtr;
    if (Index >= 0 && HasValue)
      ValuePtr = addToPointer(Current.asPointer(), Equals + 1);
    else if (Index >= 0)
      ValuePtr = nullPointer();
    else
      ValuePtr = Current;

    AnyValue Next = addToPointer(Current.asPointer(),
                                 Comma == std::string::npos ? End : End + 1);
    Ctx.store(*ValObj, ValOffset, ValuePtr, PtrTy);
    Ctx.store(*OptObj, OptOffset, Next, PtrTy);
    return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(Index),
                          /*isSigned=*/true));
  }
  case MiscOp::Getpagesize:
    return AnyValue(APInt(Exec.getIntSize(), ::getpagesize()));
  case MiscOp::Getdtablesize:
    return AnyValue(APInt(Exec.getIntSize(), ::getdtablesize()));
  case MiscOp::Sync:
    ::sync();
    return AnyValue();
  case MiscOp::Syncfs: {
    int GuestFd = static_cast<int>(Args[0].asInteger().getSExtValue());
    std::optional<int> HostFd = getHostFd(GuestFd, Exec);
    if (!HostFd)
      return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
#if defined(__linux__)
    errno = 0;
    int Result = ::syncfs(*HostFd);
    if (Result < 0)
      setErrno(errno);
    return AnyValue(
        APInt(Exec.getIntSize(), static_cast<uint64_t>(Result), true));
#else
    Exec.reportError() << "syncfs: unsupported host platform.";
    return AnyValue::poison();
#endif
  }
  case MiscOp::ArgzCreate: {
    if (!RequireSizeType())
      return AnyValue::poison();
    if (!checkNonNullPointer(Args[0], "argz_create", "argv", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "argz_create", "argz", Exec, Ctx) ||
        !checkNonNullPointer(Args[2], "argz_create", "argz length", Exec, Ctx))
      return AnyValue::poison();

    std::vector<uint8_t> Bytes;
    for (uint64_t I = 0;; ++I) {
      if (I > UINT64_MAX / PtrSize) {
        Exec.reportImmediateUB() << "argz_create: argv overflow.";
        return AnyValue::poison();
      }
      AnyValue Item = Exec.load(addToPointer(Args[0].asPointer(), I * PtrSize),
                                PtrAlign, PtrTy, /*NoUndef=*/true);
      if (!Item.isPointer())
        return AnyValue::poison();
      if (Item.asPointer().isNullPtr(0, DL))
        break;
      auto Str = Exec.readCString(Item.asPointer());
      if (!Str)
        return AnyValue::poison();
      Bytes.insert(Bytes.end(), Str->begin(), Str->end());
      Bytes.push_back(0);
    }

    if (Bytes.empty()) {
      if (!StorePointerSlot(Args[1], nullPointer()) ||
          !StoreSizeSlot(Args[2], 0))
        return AnyValue::poison();
      return AnyValue(APInt(Exec.getIntSize(), 0));
    }

    std::optional<int> Result =
        WriteArgz(Args[1], Args[2], nullPointer(), Bytes);
    if (!Result)
      return AnyValue::poison();
    return AnyValue(APInt(Exec.getIntSize(), *Result, true));
  }
  case MiscOp::ArgzCreateSep: {
    if (!RequireSizeType())
      return AnyValue::poison();
    if (!checkNonNullPointer(Args[0], "argz_create_sep", "string", Exec, Ctx) ||
        !checkNonNullPointer(Args[2], "argz_create_sep", "argz", Exec, Ctx) ||
        !checkNonNullPointer(Args[3], "argz_create_sep", "argz length", Exec,
                             Ctx))
      return AnyValue::poison();
    auto String = Exec.readCString(Args[0].asPointer());
    if (!String)
      return AnyValue::poison();

    if (String->empty()) {
      if (!StorePointerSlot(Args[2], nullPointer()) ||
          !StoreSizeSlot(Args[3], 0))
        return AnyValue::poison();
      return AnyValue(APInt(Exec.getIntSize(), 0));
    }

    std::vector<uint8_t> Bytes;
    appendArgzSep(Bytes, *String,
                  static_cast<int>(Args[1].asInteger().getSExtValue()));
    std::optional<int> Result =
        WriteArgz(Args[2], Args[3], nullPointer(), Bytes);
    if (!Result)
      return AnyValue::poison();
    return AnyValue(APInt(Exec.getIntSize(), *Result, true));
  }
  case MiscOp::ArgzAppend: {
    if (!RequireSizeType())
      return AnyValue::poison();
    if (!checkNonNullPointer(Args[0], "argz_append", "argz", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "argz_append", "argz length", Exec, Ctx))
      return AnyValue::poison();
    auto OldPtr = LoadPointerSlot(Args[0]);
    auto OldLen = LoadSizeSlot(Args[1]);
    if (!OldPtr || !OldLen)
      return AnyValue::poison();
    auto Bytes = LoadGuestBytes(*OldPtr, *OldLen);
    if (!Bytes)
      return AnyValue::poison();

    uint64_t BufLen = Args[3].asInteger().getZExtValue();
    if (BufLen != 0 &&
        !checkNonNullPointer(Args[2], "argz_append", "buffer", Exec, Ctx))
      return AnyValue::poison();
    auto Buf = LoadGuestBytes(Args[2], BufLen);
    if (!Buf)
      return AnyValue::poison();
    if (BufLen == 0)
      return AnyValue(APInt(Exec.getIntSize(), 0));

    Bytes->insert(Bytes->end(), Buf->begin(), Buf->end());
    std::optional<int> Result = WriteArgz(Args[0], Args[1], *OldPtr, *Bytes);
    if (!Result)
      return AnyValue::poison();
    return AnyValue(APInt(Exec.getIntSize(), *Result, true));
  }
  case MiscOp::ArgzAdd: {
    if (!RequireSizeType())
      return AnyValue::poison();
    if (!checkNonNullPointer(Args[0], "argz_add", "argz", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "argz_add", "argz length", Exec, Ctx) ||
        !checkNonNullPointer(Args[2], "argz_add", "string", Exec, Ctx))
      return AnyValue::poison();
    auto OldPtr = LoadPointerSlot(Args[0]);
    auto OldLen = LoadSizeSlot(Args[1]);
    if (!OldPtr || !OldLen)
      return AnyValue::poison();
    auto Bytes = LoadGuestBytes(*OldPtr, *OldLen);
    if (!Bytes)
      return AnyValue::poison();
    auto Str = Exec.readCString(Args[2].asPointer());
    if (!Str)
      return AnyValue::poison();

    Bytes->insert(Bytes->end(), Str->begin(), Str->end());
    Bytes->push_back(0);
    std::optional<int> Result = WriteArgz(Args[0], Args[1], *OldPtr, *Bytes);
    if (!Result)
      return AnyValue::poison();
    return AnyValue(APInt(Exec.getIntSize(), *Result, true));
  }
  case MiscOp::ArgzAddSep: {
    if (!RequireSizeType())
      return AnyValue::poison();
    if (!checkNonNullPointer(Args[0], "argz_add_sep", "argz", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "argz_add_sep", "argz length", Exec,
                             Ctx) ||
        !checkNonNullPointer(Args[2], "argz_add_sep", "string", Exec, Ctx))
      return AnyValue::poison();
    auto OldPtr = LoadPointerSlot(Args[0]);
    auto OldLen = LoadSizeSlot(Args[1]);
    if (!OldPtr || !OldLen)
      return AnyValue::poison();
    auto Bytes = LoadGuestBytes(*OldPtr, *OldLen);
    if (!Bytes)
      return AnyValue::poison();
    auto String = Exec.readCString(Args[2].asPointer());
    if (!String)
      return AnyValue::poison();
    if (String->empty())
      return AnyValue(APInt(Exec.getIntSize(), 0));

    appendArgzSep(*Bytes, *String,
                  static_cast<int>(Args[3].asInteger().getSExtValue()));
    std::optional<int> Result = WriteArgz(Args[0], Args[1], *OldPtr, *Bytes);
    if (!Result)
      return AnyValue::poison();
    return AnyValue(APInt(Exec.getIntSize(), *Result, true));
  }
  case MiscOp::ArgzCount: {
    if (!RequireSizeType())
      return AnyValue::poison();
    uint64_t Len = Args[1].asInteger().getZExtValue();
    if (Len != 0 &&
        !checkNonNullPointer(Args[0], "argz_count", "argz", Exec, Ctx))
      return AnyValue::poison();
    auto Bytes = LoadGuestBytes(Args[0], Len);
    if (!Bytes)
      return AnyValue::poison();
    return AnyValue(APInt(SizeBits, argzEntryOffsets(*Bytes).size()));
  }
  case MiscOp::ArgzExtract: {
    if (!RequireSizeType())
      return AnyValue::poison();
    uint64_t Len = Args[1].asInteger().getZExtValue();
    if (Len != 0 &&
        !checkNonNullPointer(Args[0], "argz_extract", "argz", Exec, Ctx))
      return AnyValue::poison();
    if (!checkNonNullPointer(Args[2], "argz_extract", "argv", Exec, Ctx))
      return AnyValue::poison();
    auto Bytes = LoadGuestBytes(Args[0], Len);
    if (!Bytes)
      return AnyValue::poison();

    std::vector<uint64_t> Offsets = argzEntryOffsets(*Bytes);
    if (Offsets.size() >= UINT64_MAX / PtrSize) {
      Exec.reportImmediateUB() << "argz_extract: argv overflow.";
      return AnyValue::poison();
    }
    uint64_t Total = (Offsets.size() + 1) * PtrSize;
    auto [Obj, Offset] =
        Exec.verifyMemAccess(Args[2].asPointer(), Total, PtrAlign,
                             /*IsStore=*/true);
    if (!Obj)
      return AnyValue::poison();
    for (auto [I, EntryOffset] : enumerate(Offsets))
      Ctx.store(*Obj, Offset + I * PtrSize,
                addToPointer(Args[0].asPointer(), EntryOffset), PtrTy);
    Ctx.store(*Obj, Offset + Offsets.size() * PtrSize, nullPointer(), PtrTy);
    return AnyValue();
  }
  case MiscOp::ArgzStringify: {
    if (!RequireSizeType())
      return AnyValue::poison();
    uint64_t Len = Args[1].asInteger().getZExtValue();
    if (Len == 0)
      return AnyValue();
    if (!checkNonNullPointer(Args[0], "argz_stringify", "argz", Exec, Ctx))
      return AnyValue::poison();
    auto Bytes = LoadGuestBytes(Args[0], Len);
    if (!Bytes)
      return AnyValue::poison();

    int Sep = static_cast<int>(Args[2].asInteger().getSExtValue());
    bool Changed = false;
    for (size_t I = 0; I + 1 < Bytes->size(); ++I)
      if ((*Bytes)[I] == 0) {
        (*Bytes)[I] = static_cast<uint8_t>(Sep);
        Changed = true;
      }
    if (Changed && !storeBytes(Args[0], *Bytes, Exec))
      return AnyValue::poison();
    return AnyValue();
  }
  case MiscOp::ArgzDelete: {
    if (!RequireSizeType())
      return AnyValue::poison();
    if (!checkNonNullPointer(Args[0], "argz_delete", "argz", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "argz_delete", "argz length", Exec, Ctx))
      return AnyValue::poison();
    if (Args[2].asPointer().isNullPtr(0, DL))
      return AnyValue();

    auto OldPtr = LoadPointerSlot(Args[0]);
    auto OldLen = LoadSizeSlot(Args[1]);
    if (!OldPtr || !OldLen)
      return AnyValue::poison();
    auto Bytes = LoadGuestBytes(*OldPtr, *OldLen);
    if (!Bytes)
      return AnyValue::poison();

    const APInt &Base = OldPtr->asPointer().address();
    APInt End = Base + APInt(Base.getBitWidth(), *OldLen);
    const APInt &Entry = Args[2].asPointer().address();
    if (Entry.ult(Base) || Entry.ugt(End)) {
      Exec.reportImmediateUB() << "argz_delete: entry is outside argz.";
      return AnyValue::poison();
    }
    uint64_t Offset = (Entry - Base).getZExtValue();
    if (Offset >= *OldLen) {
      Exec.reportImmediateUB() << "argz_delete: entry is not in argz.";
      return AnyValue::poison();
    }
    size_t Nul = findNul(*Bytes, Offset);
    if (Nul == Bytes->size()) {
      Exec.reportImmediateUB() << "argz_delete: unterminated entry.";
      return AnyValue::poison();
    }
    uint64_t EntryLen = Nul - Offset + 1;

    std::vector<uint8_t> New(Bytes->begin(), Bytes->begin() + Offset);
    New.insert(New.end(), Bytes->begin() + Offset + EntryLen, Bytes->end());
    if (New.empty()) {
      if (!StorePointerSlot(Args[0], nullPointer()) ||
          !StoreSizeSlot(Args[1], 0))
        return AnyValue::poison();
      ReleaseArgz(*OldPtr);
      return AnyValue();
    }
    if (!storeBytes(*OldPtr, New, Exec) || !StoreSizeSlot(Args[1], New.size()))
      return AnyValue::poison();
    return AnyValue();
  }
  case MiscOp::ArgzInsert: {
    if (!RequireSizeType())
      return AnyValue::poison();
    if (!checkNonNullPointer(Args[0], "argz_insert", "argz", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "argz_insert", "argz length", Exec,
                             Ctx) ||
        !checkNonNullPointer(Args[3], "argz_insert", "entry", Exec, Ctx))
      return AnyValue::poison();
    auto OldPtr = LoadPointerSlot(Args[0]);
    auto OldLen = LoadSizeSlot(Args[1]);
    if (!OldPtr || !OldLen)
      return AnyValue::poison();
    auto Bytes = LoadGuestBytes(*OldPtr, *OldLen);
    if (!Bytes)
      return AnyValue::poison();
    auto Entry = Exec.readCString(Args[3].asPointer());
    if (!Entry)
      return AnyValue::poison();

    std::vector<uint8_t> New;
    if (!Args[2].asPointer().isNullPtr(0, DL)) {
      const APInt &Base = OldPtr->asPointer().address();
      APInt End = Base + APInt(Base.getBitWidth(), *OldLen);
      const APInt &Before = Args[2].asPointer().address();
      if (Before.ult(Base) || Before.uge(End))
        return AnyValue(APInt(Exec.getIntSize(), ErrnoInvalid));
      uint64_t Offset = (Before - Base).getZExtValue();
      while (Offset > 0 && (*Bytes)[Offset - 1] != 0)
        --Offset;
      New.insert(New.end(), Bytes->begin(), Bytes->begin() + Offset);
      New.insert(New.end(), Entry->begin(), Entry->end());
      New.push_back(0);
      New.insert(New.end(), Bytes->begin() + Offset, Bytes->end());
    } else {
      New = *Bytes;
      New.insert(New.end(), Entry->begin(), Entry->end());
      New.push_back(0);
    }

    std::optional<int> Result = WriteArgz(Args[0], Args[1], *OldPtr, New);
    if (!Result)
      return AnyValue::poison();
    return AnyValue(APInt(Exec.getIntSize(), *Result, true));
  }
  case MiscOp::ArgzReplace: {
    if (!RequireSizeType())
      return AnyValue::poison();
    if (!checkNonNullPointer(Args[0], "argz_replace", "argz", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "argz_replace", "argz length", Exec, Ctx))
      return AnyValue::poison();
    auto OldPtr = LoadPointerSlot(Args[0]);
    auto OldLen = LoadSizeSlot(Args[1]);
    if (!OldPtr || !OldLen)
      return AnyValue::poison();
    auto Bytes = LoadGuestBytes(*OldPtr, *OldLen);
    if (!Bytes)
      return AnyValue::poison();

    if (Args[2].asPointer().isNullPtr(0, DL))
      return AnyValue(APInt(Exec.getIntSize(), 0));
    auto Str = Exec.readCString(Args[2].asPointer());
    if (!Str)
      return AnyValue::poison();
    if (Str->empty())
      return AnyValue(APInt(Exec.getIntSize(), 0));
    if (!checkNonNullPointer(Args[3], "argz_replace", "replacement", Exec, Ctx))
      return AnyValue::poison();
    auto With = Exec.readCString(Args[3].asPointer());
    if (!With)
      return AnyValue::poison();

    bool HaveCount = !Args[4].asPointer().isNullPtr(0, DL);
    Type *IntTy = Type::getIntNTy(Ctx.getContext(), Exec.getIntSize());
    Align IntAlign(Ctx.getDataLayout().getABITypeAlign(IntTy));
    uint32_t OldCount = 0;
    if (HaveCount) {
      AnyValue Value = Exec.load(Args[4], IntAlign, IntTy, /*NoUndef=*/true);
      if (!Value.isInteger())
        return AnyValue::poison();
      OldCount = static_cast<uint32_t>(Value.asInteger().getZExtValue());
    }

    StringRef StrRef(*Str);
    StringRef WithRef(*With);
    std::vector<uint8_t> New;
    unsigned ReplacedEntries = 0;
    for (uint64_t EntryOffset : argzEntryOffsets(*Bytes)) {
      size_t Nul = findNul(*Bytes, EntryOffset);
      StringRef Entry(
          reinterpret_cast<const char *>(Bytes->data() + EntryOffset),
          Nul - EntryOffset);
      size_t Pos = Entry.find(StrRef);
      if (Pos == StringRef::npos) {
        New.insert(New.end(), Bytes->begin() + EntryOffset,
                   Bytes->begin() + Nul + 1);
        continue;
      }
      ++ReplacedEntries;
      size_t Start = 0;
      while (Pos != StringRef::npos) {
        StringRef Prefix = Entry.slice(Start, Pos);
        New.insert(New.end(), Prefix.begin(), Prefix.end());
        New.insert(New.end(), WithRef.begin(), WithRef.end());
        Start = Pos + StrRef.size();
        Pos = Entry.find(StrRef, Start);
      }
      StringRef Tail = Entry.substr(Start);
      New.insert(New.end(), Tail.begin(), Tail.end());
      New.push_back(0);
    }

    if (ReplacedEntries == 0)
      return AnyValue(APInt(Exec.getIntSize(), 0));
    std::optional<int> Result = WriteArgz(Args[0], Args[1], *OldPtr, New);
    if (!Result)
      return AnyValue::poison();
    if (*Result != 0)
      return AnyValue(APInt(Exec.getIntSize(), *Result, true));
    if (HaveCount) {
      uint32_t NewCount = OldCount + ReplacedEntries;
      auto [Obj, Offset] =
          Exec.verifyMemAccess(Args[4].asPointer(), Exec.getIntSize() / 8,
                               IntAlign, /*IsStore=*/true);
      if (!Obj)
        return AnyValue::poison();
      Ctx.store(*Obj, Offset, AnyValue(APInt(Exec.getIntSize(), NewCount)),
                IntTy);
    }
    return AnyValue(APInt(Exec.getIntSize(), 0));
  }
  case MiscOp::ArgzNext: {
    if (!RequireSizeType())
      return AnyValue::poison();
    uint64_t Len = Args[1].asInteger().getZExtValue();
    if (Len == 0)
      return nullPointer();
    if (!checkNonNullPointer(Args[0], "argz_next", "argz", Exec, Ctx))
      return AnyValue::poison();
    auto Bytes = LoadGuestBytes(Args[0], Len);
    if (!Bytes)
      return AnyValue::poison();
    if (Args[2].asPointer().isNullPtr(0, DL))
      return Args[0];

    const APInt &Base = Args[0].asPointer().address();
    APInt End = Base + APInt(Base.getBitWidth(), Len);
    const APInt &Entry = Args[2].asPointer().address();
    if (Entry.ult(Base)) {
      Exec.reportImmediateUB() << "argz_next: entry is before argz.";
      return AnyValue::poison();
    }
    if (Entry.uge(End))
      return nullPointer();
    uint64_t Offset = (Entry - Base).getZExtValue();
    size_t Nul = findNul(*Bytes, Offset);
    if (Nul == Bytes->size())
      return nullPointer();
    uint64_t Next = Nul + 1;
    if (Next >= Len)
      return nullPointer();
    return addToPointer(Args[0].asPointer(), Next);
  }
  case MiscOp::EnvzEntry:
  case MiscOp::EnvzGet: {
    if (!RequireSizeType())
      return AnyValue::poison();
    uint64_t Len = Args[1].asInteger().getZExtValue();
    if (Len != 0 &&
        !checkNonNullPointer(Args[0], Proto->Name, "envz", Exec, Ctx))
      return AnyValue::poison();
    if (!checkNonNullPointer(Args[2], Proto->Name, "name", Exec, Ctx))
      return AnyValue::poison();
    auto Bytes = LoadGuestBytes(Args[0], Len);
    if (!Bytes)
      return AnyValue::poison();
    auto Name = Exec.readCString(Args[2].asPointer());
    if (!Name)
      return AnyValue::poison();

    std::optional<uint64_t> Offset = findEnvzEntry(*Bytes, *Name);
    if (!Offset)
      return nullPointer();
    if (Proto->Op == MiscOp::EnvzEntry)
      return addToPointer(Args[0].asPointer(), *Offset);

    size_t Nul = findNul(*Bytes, *Offset);
    size_t Equals = *Offset;
    while (Equals < Nul && (*Bytes)[Equals] != '=')
      ++Equals;
    if (Equals == Nul)
      return nullPointer();
    return addToPointer(Args[0].asPointer(), Equals + 1);
  }
  case MiscOp::EnvzAdd: {
    if (!RequireSizeType())
      return AnyValue::poison();
    if (!checkNonNullPointer(Args[0], "envz_add", "envz", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "envz_add", "envz length", Exec, Ctx) ||
        !checkNonNullPointer(Args[2], "envz_add", "name", Exec, Ctx))
      return AnyValue::poison();
    auto OldPtr = LoadPointerSlot(Args[0]);
    auto OldLen = LoadSizeSlot(Args[1]);
    if (!OldPtr || !OldLen)
      return AnyValue::poison();
    auto Bytes = LoadGuestBytes(*OldPtr, *OldLen);
    if (!Bytes)
      return AnyValue::poison();
    auto Name = Exec.readCString(Args[2].asPointer());
    if (!Name)
      return AnyValue::poison();
    std::optional<std::string> Value;
    if (!Args[3].asPointer().isNullPtr(0, DL)) {
      Value = Exec.readCString(Args[3].asPointer());
      if (!Value)
        return AnyValue::poison();
    }

    std::vector<uint8_t> New;
    std::optional<uint64_t> Existing = findEnvzEntry(*Bytes, *Name);
    if (Existing) {
      size_t Nul = findNul(*Bytes, *Existing);
      if (Nul == Bytes->size()) {
        Exec.reportImmediateUB() << "envz_add: unterminated entry.";
        return AnyValue::poison();
      }
      New.insert(New.end(), Bytes->begin(), Bytes->begin() + *Existing);
      New.insert(New.end(), Bytes->begin() + Nul + 1, Bytes->end());
    } else {
      New = *Bytes;
    }
    New.insert(New.end(), Name->begin(), Name->end());
    if (Value) {
      New.push_back('=');
      New.insert(New.end(), Value->begin(), Value->end());
    }
    New.push_back(0);

    std::optional<int> Result = WriteArgz(Args[0], Args[1], *OldPtr, New);
    if (!Result)
      return AnyValue::poison();
    return AnyValue(APInt(Exec.getIntSize(), *Result, true));
  }
  case MiscOp::EnvzRemove: {
    if (!RequireSizeType())
      return AnyValue::poison();
    if (!checkNonNullPointer(Args[0], "envz_remove", "envz", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "envz_remove", "envz length", Exec,
                             Ctx) ||
        !checkNonNullPointer(Args[2], "envz_remove", "name", Exec, Ctx))
      return AnyValue::poison();
    auto OldPtr = LoadPointerSlot(Args[0]);
    auto OldLen = LoadSizeSlot(Args[1]);
    if (!OldPtr || !OldLen)
      return AnyValue::poison();
    auto Bytes = LoadGuestBytes(*OldPtr, *OldLen);
    if (!Bytes)
      return AnyValue::poison();
    auto Name = Exec.readCString(Args[2].asPointer());
    if (!Name)
      return AnyValue::poison();

    std::optional<uint64_t> Existing = findEnvzEntry(*Bytes, *Name);
    if (!Existing)
      return AnyValue();
    size_t Nul = findNul(*Bytes, *Existing);
    if (Nul == Bytes->size()) {
      Exec.reportImmediateUB() << "envz_remove: unterminated entry.";
      return AnyValue::poison();
    }
    std::vector<uint8_t> New(Bytes->begin(), Bytes->begin() + *Existing);
    New.insert(New.end(), Bytes->begin() + Nul + 1, Bytes->end());
    if (New.empty()) {
      if (!StorePointerSlot(Args[0], nullPointer()) ||
          !StoreSizeSlot(Args[1], 0))
        return AnyValue::poison();
      ReleaseArgz(*OldPtr);
      return AnyValue();
    }
    if (!storeBytes(*OldPtr, New, Exec) || !StoreSizeSlot(Args[1], New.size()))
      return AnyValue::poison();
    return AnyValue();
  }
  case MiscOp::EnvzMerge: {
    if (!RequireSizeType())
      return AnyValue::poison();
    if (!checkNonNullPointer(Args[0], "envz_merge", "envz", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "envz_merge", "envz length", Exec, Ctx))
      return AnyValue::poison();
    auto OldPtr = LoadPointerSlot(Args[0]);
    auto OldLen = LoadSizeSlot(Args[1]);
    if (!OldPtr || !OldLen)
      return AnyValue::poison();
    auto Bytes = LoadGuestBytes(*OldPtr, *OldLen);
    if (!Bytes)
      return AnyValue::poison();
    uint64_t OtherLen = Args[3].asInteger().getZExtValue();
    if (OtherLen != 0 &&
        !checkNonNullPointer(Args[2], "envz_merge", "other envz", Exec, Ctx))
      return AnyValue::poison();
    auto Other = LoadGuestBytes(Args[2], OtherLen);
    if (!Other)
      return AnyValue::poison();
    if (OtherLen == 0)
      return AnyValue(APInt(Exec.getIntSize(), 0));
    bool Override = Args[4].asInteger().getSExtValue() != 0;

    std::vector<uint8_t> New = *Bytes;
    bool Changed = false;
    size_t Offset = 0;
    while (Offset < Other->size()) {
      size_t Nul = findNul(*Other, Offset);
      if (Nul == Other->size()) {
        Exec.reportImmediateUB() << "envz_merge: unterminated entry.";
        return AnyValue::poison();
      }
      StringRef Entry(reinterpret_cast<const char *>(Other->data() + Offset),
                      Nul - Offset);
      StringRef Name = Entry.split('=').first;
      std::optional<uint64_t> Existing = findEnvzEntry(New, Name);
      if (Existing) {
        if (!Override) {
          Offset = Nul + 1;
          continue;
        }
        size_t ExistingNul = findNul(New, *Existing);
        if (ExistingNul == New.size()) {
          Exec.reportImmediateUB() << "envz_merge: unterminated entry.";
          return AnyValue::poison();
        }
        New.erase(New.begin() + *Existing, New.begin() + ExistingNul + 1);
        Changed = true;
      }
      New.insert(New.end(), Other->begin() + Offset, Other->begin() + Nul + 1);
      Changed = true;
      Offset = Nul + 1;
    }
    if (!Changed)
      return AnyValue(APInt(Exec.getIntSize(), 0));

    std::optional<int> Result = WriteArgz(Args[0], Args[1], *OldPtr, New);
    if (!Result)
      return AnyValue::poison();
    return AnyValue(APInt(Exec.getIntSize(), *Result, true));
  }
  case MiscOp::EnvzStrip: {
    if (!RequireSizeType())
      return AnyValue::poison();
    if (!checkNonNullPointer(Args[0], "envz_strip", "envz", Exec, Ctx) ||
        !checkNonNullPointer(Args[1], "envz_strip", "envz length", Exec, Ctx))
      return AnyValue::poison();
    auto OldPtr = LoadPointerSlot(Args[0]);
    auto OldLen = LoadSizeSlot(Args[1]);
    if (!OldPtr || !OldLen)
      return AnyValue::poison();
    auto Bytes = LoadGuestBytes(*OldPtr, *OldLen);
    if (!Bytes)
      return AnyValue::poison();

    std::vector<uint8_t> New;
    for (uint64_t EntryOffset : argzEntryOffsets(*Bytes)) {
      size_t Nul = findNul(*Bytes, EntryOffset);
      StringRef Entry(
          reinterpret_cast<const char *>(Bytes->data() + EntryOffset),
          Nul - EntryOffset);
      if (Entry.contains('='))
        New.insert(New.end(), Bytes->begin() + EntryOffset,
                   Bytes->begin() + Nul + 1);
    }
    if (New.size() != Bytes->size() && !New.empty() &&
        !storeBytes(*OldPtr, New, Exec))
      return AnyValue::poison();
    if (!StoreSizeSlot(Args[1], New.size()))
      return AnyValue::poison();
    return AnyValue();
  }
  case MiscOp::Fmtmsg: {
    long Classification = static_cast<long>(Args[0].asInteger().getSExtValue());
    int Severity = static_cast<int>(Args[2].asInteger().getSExtValue());
    std::optional<std::string> Label;
    std::optional<std::string> Text;
    std::optional<std::string> Action;
    std::optional<std::string> Tag;
    auto ReadField = [&](const AnyValue &Arg,
                         std::optional<std::string> &Out) -> bool {
      if (Arg.asPointer().isNullPtr(0, DL))
        return true;
      auto Str = Exec.readCString(Arg.asPointer());
      if (!Str)
        return false;
      Out = std::move(*Str);
      return true;
    };

    if (!ReadField(Args[1], Label) || !ReadField(Args[3], Text) ||
        !ReadField(Args[4], Action) || !ReadField(Args[5], Tag))
      return AnyValue::poison();

    constexpr unsigned long MMClassificationMask = 0x3ff;
    if ((static_cast<unsigned long>(Classification) & ~MMClassificationMask) !=
        0) {
      Exec.reportImmediateUB() << "fmtmsg: invalid classification.";
      return AnyValue::poison();
    }
    constexpr int MMNoMsg = 1;
    constexpr long MMPrint = 0x100;
    if (Severity < 0 || Severity > 4) {
      Exec.reportImmediateUB() << "fmtmsg: invalid severity.";
      return AnyValue::poison();
    }
    if (Label) {
      size_t Colon = Label->find(':');
      if (Colon > 10 || Label->size() - Colon - 1 > 14)
        return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
    }
    if ((Classification & MMPrint) == 0)
      return AnyValue(APInt(Exec.getIntSize(), 0));

    bool DoLabel = Label.has_value();
    bool DoSeverity = Severity != 0;
    bool DoText = Text.has_value();
    bool DoAction = Action.has_value();
    bool DoTag = Tag.has_value();
    bool NeedColon = DoLabel && (DoSeverity || DoText || DoAction || DoTag);

    std::string Out;
    if (DoLabel)
      Out += *Label;
    if (NeedColon)
      Out += ": ";
    if (DoSeverity)
      Out += FmtmsgSeverityNames[Severity];
    if (DoSeverity && (DoText || DoAction || DoTag))
      Out += ": ";
    if (DoText)
      Out += *Text;
    if (DoText && (DoAction || DoTag))
      Out += '\n';
    if (DoAction)
      Out += "TO FIX: ";
    if (DoAction)
      Out += *Action;
    if (DoAction && DoTag)
      Out += "  ";
    if (DoTag)
      Out += *Tag;
    Out += '\n';

    if (std::fwrite(Out.data(), 1, Out.size(), stderr) != Out.size())
      return AnyValue(APInt(Exec.getIntSize(), MMNoMsg));
    std::fflush(stderr);
    return AnyValue(APInt(Exec.getIntSize(), 0));
  }
  case MiscOp::Catopen: {
    if (!checkNonNullPointer(Args[0], "catopen", "name", Exec, Ctx))
      return AnyValue::poison();
    auto Name = Exec.readCString(Args[0].asPointer());
    if (!Name)
      return AnyValue::poison();
    (void)Name;
    // The C locale has no translations, so every name resolves to the
    // synthetic default catalog.
    auto Obj = Ctx.allocate(1, 1, "catopen", 0, MemInitKind::Zeroed,
                            MemAllocKind::Malloc);
    if (!Obj) {
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return AnyValue(Ctx.deriveFromMemoryObject(Obj));
  }
  case MiscOp::Catclose: {
    const auto &Ptr = Args[0].asPointer();
    if (Ptr.address().isAllOnes()) {
      setErrno(ErrnoBadFd);
      return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
    }
    MemoryObject *Obj = Ptr.provenance().getMemoryObject();
    if (!Obj || Ptr.address() != Obj->getAddress() ||
        Obj->getName() != "catopen" || !Obj->isHeapAllocated() ||
        Obj->getState() == MemoryObjectState::Freed) {
      setErrno(ErrnoBadFd);
      return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
    }
    if (!Ctx.free(*Obj)) {
      Exec.reportImmediateUB() << "catclose: failed to release catalog.";
      return AnyValue::poison();
    }
    return AnyValue(APInt(Exec.getIntSize(), 0));
  }
  case MiscOp::Catgets: {
    const auto &Ptr = Args[0].asPointer();
    if (!Ptr.address().isAllOnes()) {
      MemoryObject *Obj = Ptr.provenance().getMemoryObject();
      if (!Obj || Ptr.address() != Obj->getAddress() ||
          Obj->getName() != "catopen" || !Obj->isHeapAllocated() ||
          Obj->getState() == MemoryObjectState::Freed) {
        setErrno(ErrnoBadFd);
        return Args[3];
      }
    }
    if (!Args[3].asPointer().isNullPtr(0, DL)) {
      auto Default = Exec.readCString(Args[3].asPointer());
      if (!Default)
        return AnyValue::poison();
    }
    return Args[3];
  }
  }
  llvm_unreachable("unhandled misc function");
}

} // namespace pllvm::ubi
