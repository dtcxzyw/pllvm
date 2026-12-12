// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"
#include "LibcUB.h"

#include "llvm/ADT/APInt.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Error.h"

#include <cstdint>
#include <optional>

namespace pllvm::ubi {

using llvm::APInt;
using llvm::ArrayRef;
using llvm::IntrusiveRefCntPtr;
using llvm::Type;
using llvm::ubi::AnyValue;
using llvm::ubi::ExecutorBase;
using llvm::ubi::MemAllocKind;
using llvm::ubi::MemInitKind;
using llvm::ubi::MemoryObject;

namespace {

constexpr uint16_t IsUpper = 0x0100;
constexpr uint16_t IsLower = 0x0200;
constexpr uint16_t IsAlpha = 0x0400;
constexpr uint16_t IsDigit = 0x0800;
constexpr uint16_t IsXDigit = 0x1000;
constexpr uint16_t IsSpace = 0x2000;
constexpr uint16_t IsPrint = 0x4000;
constexpr uint16_t IsGraph = 0x8000;
constexpr uint16_t IsBlank = 0x0001;
constexpr uint16_t IsCntrl = 0x0002;
constexpr uint16_t IsPunct = 0x0004;
constexpr uint16_t IsAlnum = 0x0008;

} // namespace

static uint16_t flagsFor(unsigned char C) {
  uint16_t Flags = 0;
  if (C < 0x20 || C == 0x7f)
    Flags |= IsCntrl;
  if (C == ' ' || (C >= '\t' && C <= '\r'))
    Flags |= IsSpace;
  if (C == ' ' || C == '\t')
    Flags |= IsBlank;
  if (C >= 0x20 && C < 0x7f)
    Flags |= IsPrint;
  if (C > 0x20 && C < 0x7f)
    Flags |= IsGraph;
  if (C >= '0' && C <= '9') {
    Flags |= IsDigit | IsXDigit | IsAlnum;
  } else if (C >= 'A' && C <= 'Z') {
    Flags |= IsUpper | IsAlpha | IsAlnum;
    if (C <= 'F')
      Flags |= IsXDigit;
  } else if (C >= 'a' && C <= 'z') {
    Flags |= IsLower | IsAlpha | IsAlnum;
    if (C <= 'f')
      Flags |= IsXDigit;
  }
  if ((Flags & IsGraph) && !(Flags & IsAlnum))
    Flags |= IsPunct;
  return Flags;
}

llvm::Error Libc::initializeCTypes() {
  if (!ABI)
    return llvm::Error::success();

  auto AllocTable =
      [&](llvm::StringRef Name, uint64_t Size,
          uint64_t Align) -> llvm::Expected<IntrusiveRefCntPtr<MemoryObject>> {
    auto Obj = Ctx.allocate(Size, Align, Name, 0, MemInitKind::Zeroed,
                            MemAllocKind::Global, /*IsIRGlobalValue=*/true);
    if (!Obj)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "failed to allocate ctype table");
    return Obj;
  };

  auto BTable = AllocTable("ctype.b", 384 * 2, 2);
  if (!BTable)
    return BTable.takeError();
  CtypeBTable = *BTable;
  auto LowerTable = AllocTable("ctype.lower", 384 * 4, 4);
  if (!LowerTable)
    return LowerTable.takeError();
  CtypeLowerTable = *LowerTable;
  auto UpperTable = AllocTable("ctype.upper", 384 * 4, 4);
  if (!UpperTable)
    return UpperTable.takeError();
  CtypeUpperTable = *UpperTable;

  for (int I = 0; I != 384; ++I) {
    int C = I - 128;
    uint16_t Flags = 0;
    int32_t Lower = C;
    int32_t Upper = C;
    if (C >= 0 && C <= 255) {
      Flags = flagsFor(static_cast<unsigned char>(C));
      if (C >= 'A' && C <= 'Z')
        Lower = C - 'A' + 'a';
      if (C >= 'a' && C <= 'z')
        Upper = C - 'a' + 'A';
    } else {
      Lower = 0;
      Upper = 0;
    }
    Ctx.store(*CtypeBTable, I * 2, AnyValue(APInt(16, Flags)),
              Type::getInt16Ty(Ctx.getContext()));
    Ctx.store(*CtypeLowerTable, I * 4,
              AnyValue(APInt(32, static_cast<uint64_t>(Lower), true)),
              Type::getInt32Ty(Ctx.getContext()));
    Ctx.store(*CtypeUpperTable, I * 4,
              AnyValue(APInt(32, static_cast<uint64_t>(Upper), true)),
              Type::getInt32Ty(Ctx.getContext()));
  }

  Type *PtrTy = llvm::PointerType::get(Ctx.getContext(), 0);
  uint64_t PtrSize = Ctx.getDataLayout().getPointerSize(0);
  uint64_t PtrAlign = Ctx.getDataLayout().getPointerABIAlignment(0).value();
  auto AllocLoc = [&](llvm::StringRef Name)
      -> llvm::Expected<IntrusiveRefCntPtr<MemoryObject>> {
    auto Obj = Ctx.allocate(PtrSize, PtrAlign, Name, 0, MemInitKind::Zeroed,
                            MemAllocKind::Global, /*IsIRGlobalValue=*/true);
    if (!Obj)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "failed to allocate ctype location");
    return Obj;
  };

  auto BLoc = AllocLoc("ctype.b.loc");
  if (!BLoc)
    return BLoc.takeError();
  CtypeBLoc = *BLoc;
  auto LowerLoc = AllocLoc("ctype.lower.loc");
  if (!LowerLoc)
    return LowerLoc.takeError();
  CtypeLowerLoc = *LowerLoc;
  auto UpperLoc = AllocLoc("ctype.upper.loc");
  if (!UpperLoc)
    return UpperLoc.takeError();
  CtypeUpperLoc = *UpperLoc;

  auto StoreLoc = [&](IntrusiveRefCntPtr<MemoryObject> Loc,
                      IntrusiveRefCntPtr<MemoryObject> Table, uint64_t Offset) {
    AnyValue Base = AnyValue(Ctx.deriveFromMemoryObject(Table));
    AnyValue Ptr = addToPointer(Base.asPointer(), Offset);
    Ctx.store(*Loc, 0, Ptr, PtrTy);
  };
  StoreLoc(CtypeBLoc, CtypeBTable, 128 * 2);
  StoreLoc(CtypeLowerLoc, CtypeLowerTable, 128 * 4);
  StoreLoc(CtypeUpperLoc, CtypeUpperTable, 128 * 4);
  return llvm::Error::success();
}

std::optional<AnyValue> Libc::ctypeBLoc(ArrayRef<AnyValue> Args,
                                        ExecutorBase &Exec) {
  (void)Args;
  if (!CtypeBLoc) {
    Exec.reportError() << "__ctype_b_loc: ctype tables are not initialized.";
    return AnyValue::poison();
  }
  return AnyValue(Ctx.deriveFromMemoryObject(CtypeBLoc));
}

std::optional<AnyValue> Libc::ctypeTolowerLoc(ArrayRef<AnyValue> Args,
                                              ExecutorBase &Exec) {
  (void)Args;
  if (!CtypeLowerLoc) {
    Exec.reportError()
        << "__ctype_tolower_loc: ctype tables are not initialized.";
    return AnyValue::poison();
  }
  return AnyValue(Ctx.deriveFromMemoryObject(CtypeLowerLoc));
}

std::optional<AnyValue> Libc::ctypeToupperLoc(ArrayRef<AnyValue> Args,
                                              ExecutorBase &Exec) {
  (void)Args;
  if (!CtypeUpperLoc) {
    Exec.reportError()
        << "__ctype_toupper_loc: ctype tables are not initialized.";
    return AnyValue::poison();
  }
  return AnyValue(Ctx.deriveFromMemoryObject(CtypeUpperLoc));
}

std::optional<AnyValue> Libc::ctypeGetMbCurMax(ArrayRef<AnyValue> Args,
                                               ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return AnyValue(APInt(getSizeTBits(), 1));
}

std::optional<AnyValue> Libc::tolower(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  if (!checkCTypeArgument(Args[0], "tolower", Exec))
    return AnyValue::poison();
  int C = static_cast<int>(Args[0].asInteger().getSExtValue());
  if (C == -1)
    return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(-1), true));
  unsigned char UC = static_cast<unsigned char>(C);
  if (UC >= 'A' && UC <= 'Z')
    UC = UC - 'A' + 'a';
  return AnyValue(APInt(Exec.getIntSize(), UC));
}

std::optional<AnyValue> Libc::toupper(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  if (!checkCTypeArgument(Args[0], "toupper", Exec))
    return AnyValue::poison();
  int C = static_cast<int>(Args[0].asInteger().getSExtValue());
  if (C == -1)
    return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(-1), true));
  unsigned char UC = static_cast<unsigned char>(C);
  if (UC >= 'a' && UC <= 'z')
    UC = UC - 'a' + 'A';
  return AnyValue(APInt(Exec.getIntSize(), UC));
}

std::optional<AnyValue> Libc::ctypeTest(ArrayRef<AnyValue> Args,
                                        ExecutorBase &Exec, uint16_t Mask) {
  if (!checkCTypeArgument(Args[0], "ctype", Exec))
    return AnyValue::poison();
  int C = static_cast<int>(Args[0].asInteger().getSExtValue());
  bool Result = false;
  if (C >= 0 && C <= 255)
    Result = (flagsFor(static_cast<unsigned char>(C)) & Mask) != 0;
  return AnyValue(APInt(Exec.getIntSize(), Result));
}

std::optional<AnyValue> Libc::isascii(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  int C = static_cast<int>(Args[0].asInteger().getSExtValue());
  return AnyValue(APInt(Exec.getIntSize(), C >= 0 && C <= 0x7f));
}

std::optional<AnyValue> Libc::toascii(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  int C = static_cast<int>(Args[0].asInteger().getSExtValue());
  return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(C & 0x7f)));
}

} // namespace pllvm::ubi
