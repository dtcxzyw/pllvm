// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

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
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <unistd.h>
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
using llvm::Type;
using llvm::ubi::AnyValue;
using llvm::ubi::ExecutorBase;

namespace {

enum class MiscOp {
  Realpath,
  Mkstemp,
  Mkdtemp,
  Basename,
  Dirname,
  Strsignal,
  StrerrorRGnu,
  StrerrorRXsi,
  Getsubopt,
  Getpagesize,
  Getdtablesize,
  Sync,
  Syncfs,
};

struct MiscProto {
  StringLiteral Name;
  MiscOp Op;
  CType Return;
  ArrayRef<CType> Params;
};

static const CType PtrParam[] = {CType::Ptr};
static const CType RealpathParams[] = {CType::Ptr, CType::Ptr};
static const CType IntPtrSizeParams[] = {CType::Int, CType::Ptr, CType::SizeT};
static const CType GetSuboptParams[] = {CType::Ptr, CType::Ptr, CType::Ptr};
static const CType IntParam[] = {CType::Int};

static const MiscProto MiscProtos[] = {
    {"realpath", MiscOp::Realpath, CType::Ptr, RealpathParams},
    {"mkstemp", MiscOp::Mkstemp, CType::Int, PtrParam},
    {"mkdtemp", MiscOp::Mkdtemp, CType::Ptr, PtrParam},
    {"basename", MiscOp::Basename, CType::Ptr, PtrParam},
    {"dirname", MiscOp::Dirname, CType::Ptr, PtrParam},
    {"strsignal", MiscOp::Strsignal, CType::Ptr, IntParam},
    {"strerror_r", MiscOp::StrerrorRGnu, CType::Ptr, IntPtrSizeParams},
    {"strerror_r", MiscOp::StrerrorRXsi, CType::Int, IntPtrSizeParams},
    {"getsubopt", MiscOp::Getsubopt, CType::Int, GetSuboptParams},
    {"getpagesize", MiscOp::Getpagesize, CType::Int, {}},
    {"getdtablesize", MiscOp::Getdtablesize, CType::Int, {}},
    {"sync", MiscOp::Sync, CType::Void, {}},
    {"syncfs", MiscOp::Syncfs, CType::Int, IntParam},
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

  const llvm::DataLayout &DL = Ctx.getDataLayout();
  Type *PtrTy = llvm::PointerType::get(Ctx.getContext(), 0);
  Align PtrAlign(DL.getPointerABIAlignment(0));
  uint64_t PtrSize = DL.getPointerSize(0);

  auto MakeString = [&](StringRef Name, StringRef Value) -> AnyValue {
    auto Obj = allocateString(Name, Value);
    if (!Obj) {
      llvm::consumeError(Obj.takeError());
      setErrno(ErrnoNoMem);
      return nullPointer();
    }
    return AnyValue(Ctx.deriveFromMemoryObject(*Obj));
  };

  switch (Proto->Op) {
  case MiscOp::Realpath: {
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
  case MiscOp::Mkstemp:
  case MiscOp::Mkdtemp: {
    auto Template = Exec.readCString(Args[0].asPointer());
    if (!Template)
      return AnyValue::poison();

    std::vector<char> Buffer(Template->begin(), Template->end());
    Buffer.push_back('\0');
    auto [Obj, Offset] = Exec.verifyMemAccess(
        Args[0].asPointer(), Buffer.size(), Align(1), /*IsStore=*/true);
    if (!Obj)
      return AnyValue::poison();

    errno = 0;
    if (Proto->Op == MiscOp::Mkstemp) {
      int HostFd = ::mkstemp(Buffer.data());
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
  case MiscOp::Basename:
  case MiscOp::Dirname: {
    // POSIX defines a null pathname as the empty path here; unlike most
    // pathname arguments it is not an invalid pointer.
    if (Args[0].asPointer().isNullPtr(0, DL))
      return MakeString(Proto->Name, ".");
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
        llvm::consumeError(Obj.takeError());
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
    if (Current.asPointer().isNullPtr(0, DL)) {
      Exec.reportImmediateUB() << "getsubopt: null option pointer.";
      return AnyValue::poison();
    }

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
  }
  llvm_unreachable("unhandled misc function");
}

} // namespace pllvm::ubi
