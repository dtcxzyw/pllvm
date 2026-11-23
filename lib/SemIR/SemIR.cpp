// SPDX-License-Identifier: Apache-2.0
#include "pllvm/SemIR/SemIR.h"

#include "llvm/ADT/StringSwitch.h"

#include <algorithm>

namespace pllvm {
namespace semir {

bool isTerminator(Opcode opcode) {
  switch (opcode) {
  case Opcode::Ret:
  case Opcode::Br:
  case Opcode::Switch:
  case Opcode::IndirectBr:
  case Opcode::Invoke:
  case Opcode::CallBr:
  case Opcode::Resume:
  case Opcode::Unreachable:
  case Opcode::CleanupRet:
  case Opcode::CatchRet:
  case Opcode::CatchSwitch:
  case Opcode::CatchPad:
  case Opcode::CleanupPad:
    return true;
  default:
    return false;
  }
}

llvm::StringRef getOpcodeName(Opcode opcode) {
#define PLLVM_OPCODE(NAME)                                                     \
  case Opcode::NAME:                                                           \
    return #NAME;
  switch (opcode) {
    PLLVM_OPCODE(Ret)
    PLLVM_OPCODE(Br)
    PLLVM_OPCODE(Switch)
    PLLVM_OPCODE(IndirectBr)
    PLLVM_OPCODE(Invoke)
    PLLVM_OPCODE(CallBr)
    PLLVM_OPCODE(Resume)
    PLLVM_OPCODE(Unreachable)
    PLLVM_OPCODE(FNeg)
    PLLVM_OPCODE(Add)
    PLLVM_OPCODE(FAdd)
    PLLVM_OPCODE(Sub)
    PLLVM_OPCODE(FSub)
    PLLVM_OPCODE(Mul)
    PLLVM_OPCODE(FMul)
    PLLVM_OPCODE(UDiv)
    PLLVM_OPCODE(SDiv)
    PLLVM_OPCODE(FDiv)
    PLLVM_OPCODE(URem)
    PLLVM_OPCODE(SRem)
    PLLVM_OPCODE(FRem)
    PLLVM_OPCODE(Shl)
    PLLVM_OPCODE(LShr)
    PLLVM_OPCODE(AShr)
    PLLVM_OPCODE(And)
    PLLVM_OPCODE(Or)
    PLLVM_OPCODE(Xor)
    PLLVM_OPCODE(BitExtract)
    PLLVM_OPCODE(BitInsert)
    PLLVM_OPCODE(ExtractElement)
    PLLVM_OPCODE(InsertElement)
    PLLVM_OPCODE(ShuffleVector)
    PLLVM_OPCODE(ExtractValue)
    PLLVM_OPCODE(InsertValue)
    PLLVM_OPCODE(Alloca)
    PLLVM_OPCODE(Load)
    PLLVM_OPCODE(Store)
    PLLVM_OPCODE(Fence)
    PLLVM_OPCODE(CmpXchg)
    PLLVM_OPCODE(AtomicRMW)
    PLLVM_OPCODE(GetElementPtr)
    PLLVM_OPCODE(Trunc)
    PLLVM_OPCODE(ZExt)
    PLLVM_OPCODE(SExt)
    PLLVM_OPCODE(FPTrunc)
    PLLVM_OPCODE(FPExt)
    PLLVM_OPCODE(FPToUI)
    PLLVM_OPCODE(FPToSI)
    PLLVM_OPCODE(UIToFP)
    PLLVM_OPCODE(SIToFP)
    PLLVM_OPCODE(PtrToInt)
    PLLVM_OPCODE(PtrToAddr)
    PLLVM_OPCODE(IntToPtr)
    PLLVM_OPCODE(BitCast)
    PLLVM_OPCODE(AddrSpaceCast)
    PLLVM_OPCODE(ICmp)
    PLLVM_OPCODE(FCmp)
    PLLVM_OPCODE(Phi)
    PLLVM_OPCODE(Select)
    PLLVM_OPCODE(Call)
    PLLVM_OPCODE(VAArg)
    PLLVM_OPCODE(LandingPad)
    PLLVM_OPCODE(CatchPad)
    PLLVM_OPCODE(CleanupPad)
    PLLVM_OPCODE(CleanupRet)
    PLLVM_OPCODE(CatchRet)
    PLLVM_OPCODE(CatchSwitch)
    PLLVM_OPCODE(Freeze)
    PLLVM_OPCODE(DsoLocalEquivalent)
    PLLVM_OPCODE(NoCFI)
    PLLVM_OPCODE(PtrAuth)
  }
#undef PLLVM_OPCODE
  return "unknown";
}

uint64_t getTypeAlign(const Module &module, TypeId type,
                      unsigned pointerWidthBits) {
  const Type &record = module.Types.get(type);
  switch (record.Kind) {
  case TypeKind::Integer: {
    uint64_t bytes = (record.Data0 + 7) / 8;
    uint64_t align = 1;
    while (align < bytes && align < 16)
      align <<= 1;
    return align;
  }
  case TypeKind::Float:
    switch (static_cast<FloatKind>(record.Data0)) {
    case FloatKind::Half:
    case FloatKind::BFloat:
      return 2;
    case FloatKind::Float:
      return 4;
    case FloatKind::Double:
      return 8;
    case FloatKind::X86_FP80:
    case FloatKind::FP128:
    case FloatKind::PPC_FP128:
      return 16;
    }
    return 1;
  case TypeKind::Pointer:
    return pointerWidthBits / 8;
  case TypeKind::Array:
    return getTypeAlign(module, TypeId(record.Data0), pointerWidthBits);
  case TypeKind::Vector: {
    uint64_t bytes = record.Data1 * getTypeSize(module, TypeId(record.Data0),
                                                pointerWidthBits);
    uint64_t align = 1;
    while (align < bytes && align < 16)
      align <<= 1;
    return align;
  }
  case TypeKind::Struct: {
    if ((record.Flags & 1) != 0)
      return 1;
    uint64_t align = 1;
    for (TypeId field : module.Types.getTypeList(record.Data0, record.Data1))
      align = std::max(align, getTypeAlign(module, field, pointerWidthBits));
    return align;
  }
  default:
    return 1;
  }
}

uint64_t getTypeSize(const Module &module, TypeId type,
                     unsigned pointerWidthBits) {
  const Type &record = module.Types.get(type);
  switch (record.Kind) {
  case TypeKind::Integer:
    return (record.Data0 + 7) / 8;
  case TypeKind::Float:
    switch (static_cast<FloatKind>(record.Data0)) {
    case FloatKind::Half:
    case FloatKind::BFloat:
      return 2;
    case FloatKind::Float:
      return 4;
    case FloatKind::Double:
      return 8;
    case FloatKind::X86_FP80:
      return 10;
    case FloatKind::FP128:
    case FloatKind::PPC_FP128:
      return 16;
    }
    return 0;
  case TypeKind::Pointer:
    return pointerWidthBits / 8;
  case TypeKind::Array:
    return record.Data1 *
           getTypeSize(module, TypeId(record.Data0), pointerWidthBits);
  case TypeKind::Vector:
    return record.Data1 *
           getTypeSize(module, TypeId(record.Data0), pointerWidthBits);
  case TypeKind::Struct: {
    bool packed = (record.Flags & 1) != 0;
    uint64_t align = getTypeAlign(module, type, pointerWidthBits);
    uint64_t size = 0;
    for (TypeId field : module.Types.getTypeList(record.Data0, record.Data1)) {
      uint64_t fieldAlign =
          packed ? 1 : getTypeAlign(module, field, pointerWidthBits);
      if (fieldAlign > 1)
        size = (size + fieldAlign - 1) / fieldAlign * fieldAlign;
      size += getTypeSize(module, field, pointerWidthBits);
    }
    if (!packed && align > 1)
      size = (size + align - 1) / align * align;
    return size;
  }
  default:
    return 0;
  }
}

} // namespace semir
} // namespace pllvm
