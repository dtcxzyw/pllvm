// SPDX-License-Identifier: Apache-2.0
#include "TargetABI.h"

#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/DiagnosticOptions.h"
#include "clang/Basic/TargetInfo.h"
#include "clang/Basic/TargetOptions.h"

#include "llvm/IR/Module.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <utility>

namespace pllvm::ubi {

using namespace llvm;

using clang::IgnoringDiagConsumer;
using clang::LangAS;
using clang::TargetInfo;
using clang::TargetOptions;

/// libc time_t is not a compiler builtin. Resolve the libc ABI variants we
/// know explicitly and leave the rest unsupported instead of guessing.
static std::optional<CType> getLibcTimeT(const Triple &T) {
  if (T.isOSWindows())
    return CType::LongLong;
  if (T.isOSDarwin())
    return CType::Long;
  if (!T.isOSLinux())
    return std::nullopt;
  if (T.isAndroid())
    return std::nullopt;
  if (T.getEnvironment() == Triple::GNUX32)
    return std::nullopt;
  // musl has used 64-bit time_t on 32-bit architectures since 1.2. glibc
  // keeps the ILP32 long-based time_t for the legacy clock_gettime ABI.
  if (T.isMusl())
    return CType::LongLong;
  return CType::Long;
}

static std::optional<CTypeInfo> fromBits(uint64_t Bits, uint64_t AlignBits) {
  if (Bits % 8 != 0 || AlignBits == 0 || AlignBits % 8 != 0)
    return std::nullopt;
  return CTypeInfo{Bits / 8, AlignBits / 8};
}

TargetABI::TargetABI(DataLayout DL, std::shared_ptr<const TargetInfo> TI,
                     std::optional<CType> TimeT)
    : DL(std::move(DL)), TI(std::move(TI)), TimeT(TimeT) {}

std::optional<TargetABI> TargetABI::create(const Module &M) {
  Triple T(M.getTargetTriple());
  if (T.getArch() == Triple::UnknownArch)
    T = Triple(sys::getDefaultTargetTriple());

  clang::DiagnosticOptions DiagOpts;
  clang::DiagnosticsEngine Diags(new clang::DiagnosticIDs(), DiagOpts,
                                 new IgnoringDiagConsumer());
  TargetOptions Options;
  Options.Triple = T.str();
  std::shared_ptr<const TargetInfo> TI(
      TargetInfo::CreateTargetInfo(Diags, Options));
  if (!TI)
    return std::nullopt;

  DataLayout DL = M.getDataLayout();
  uint64_t PointerBits = DL.getPointerSizeInBits(0);
  uint64_t PointerAlignBits = DL.getPointerABIAlignment(0).value() * 8;
  if (PointerBits != TI->getPointerWidth(LangAS::Default) ||
      PointerAlignBits != TI->getPointerAlign(LangAS::Default))
    return std::nullopt;

  std::optional<CType> TimeT = getLibcTimeT(T);
  return TargetABI(std::move(DL), std::move(TI), TimeT);
}

std::optional<CTypeInfo> TargetABI::getCType(CType T) const {
  switch (T) {
  case CType::Void:
    return CTypeInfo{0, 1};
  case CType::Int:
    return fromBits(TI->getIntWidth(), TI->getTypeAlign(TargetInfo::SignedInt));
  case CType::Long:
    return fromBits(TI->getLongWidth(),
                    TI->getTypeAlign(TargetInfo::SignedLong));
  case CType::LongLong:
    return fromBits(TI->getLongLongWidth(),
                    TI->getTypeAlign(TargetInfo::SignedLongLong));
  case CType::TimeT:
    if (!TimeT)
      return std::nullopt;
    return getCType(*TimeT);
  case CType::ClockIdT:
    return getCType(CType::Int);
  case CType::SizeT:
    return fromBits(TI->getTypeWidth(TI->getSizeType()),
                    TI->getTypeAlign(TI->getSizeType()));
  case CType::SSizeT:
  case CType::OffT:
    return getCType(CType::Long);
  case CType::Float:
    return fromBits(TI->getFloatWidth(), TI->getFloatAlign());
  case CType::Double:
    return fromBits(TI->getDoubleWidth(), TI->getDoubleAlign());
  case CType::Ptr:
    return fromBits(TI->getPointerWidth(LangAS::Default),
                    TI->getPointerAlign(LangAS::Default));
  }
  llvm_unreachable("unknown C type");
}

bool TargetABI::matches(CType T, Type *Ty) const {
  switch (T) {
  case CType::Void:
    return Ty->isVoidTy();
  case CType::Ptr:
    return Ty->isPointerTy() && Ty->getPointerAddressSpace() == 0;
  case CType::TimeT:
    return TimeT && matches(*TimeT, Ty);
  case CType::ClockIdT:
    return matches(CType::Int, Ty);
  case CType::Float:
    return Ty->isFloatTy();
  case CType::Double:
    return Ty->isDoubleTy();
  default: {
    std::optional<CTypeInfo> Info = getCType(T);
    return Info && Ty->isIntegerTy(static_cast<unsigned>(Info->Size * 8));
  }
  }
}

std::optional<CStructLayout> TargetABI::layout(ArrayRef<CType> Fields) const {
  uint64_t Offset = 0;
  uint64_t Align = 1;
  SmallVector<CFieldLayout, 4> Result;
  for (CType T : Fields) {
    if (T == CType::Void)
      return std::nullopt;
    std::optional<CTypeInfo> Info = getCType(T);
    if (!Info || Info->Align == 0)
      return std::nullopt;
    Offset = alignTo(Offset, Info->Align);
    Result.push_back({T, Offset});
    Offset += Info->Size;
    Align = std::max(Align, Info->Align);
  }
  return CStructLayout{alignTo(Offset, Align), Align, std::move(Result)};
}

bool TargetABI::isLittleEndian() const { return DL.isLittleEndian(); }

const fltSemantics &TargetABI::getLongDoubleFormat() const {
  return TI->getLongDoubleFormat();
}

CTypeInfo TargetABI::getLongDoubleType() const {
  return CTypeInfo{TI->getLongDoubleWidth() / 8, TI->getLongDoubleAlign() / 8};
}

} // namespace pllvm::ubi
