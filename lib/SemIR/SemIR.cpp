// SPDX-License-Identifier: Apache-2.0
#include "pllvm/SemIR/SemIR.h"

#include "llvm/ADT/StringSwitch.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/LLVMContext.h"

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

namespace {

class LayoutTypes {
public:
  LayoutTypes(const Module &module, unsigned pointerWidthBits)
      : Layout(module.DataLayout.empty()
                   ? llvm::StringRef(pointerWidthBits == 32
                                         ? "e-p:32:32-i64:64-i128:128-"
                                           "f80:128-n8:16:32:64-S128"
                                         : "e-p:64:64-i64:64-i128:128-"
                                           "f80:128-n8:16:32:64-S128")
                   : llvm::StringRef(module.DataLayout)),
        ModuleRef(module) {}

  const llvm::DataLayout &layout() const { return Layout; }

  llvm::Type *get(TypeId type) {
    auto cached = Cache.find(type.getRawEncoding());
    if (cached != Cache.end())
      return cached->second;
    const Type &record = ModuleRef.Types.get(type);
    llvm::Type *result = nullptr;
    switch (record.Kind) {
    case TypeKind::Void:
    case TypeKind::Label:
    case TypeKind::Token:
    case TypeKind::Metadata:
    case TypeKind::Function:
      break;
    case TypeKind::Integer:
    case TypeKind::Byte:
      result = llvm::IntegerType::get(Context, record.Data0);
      break;
    case TypeKind::Float:
      switch (static_cast<FloatKind>(record.Data0)) {
      case FloatKind::Half:
        result = llvm::Type::getHalfTy(Context);
        break;
      case FloatKind::BFloat:
        result = llvm::Type::getBFloatTy(Context);
        break;
      case FloatKind::Float:
        result = llvm::Type::getFloatTy(Context);
        break;
      case FloatKind::Double:
        result = llvm::Type::getDoubleTy(Context);
        break;
      case FloatKind::X86_FP80:
        result = llvm::Type::getX86_FP80Ty(Context);
        break;
      case FloatKind::FP128:
        result = llvm::Type::getFP128Ty(Context);
        break;
      case FloatKind::PPC_FP128:
        result = llvm::Type::getPPC_FP128Ty(Context);
        break;
      }
      break;
    case TypeKind::Pointer:
      result = llvm::PointerType::get(Context, record.Data1);
      break;
    case TypeKind::Array:
      if (llvm::Type *element = get(TypeId(record.Data0)))
        result = llvm::ArrayType::get(element, record.Data1);
      break;
    case TypeKind::Vector:
      if (llvm::Type *element = get(TypeId(record.Data0)))
        result = llvm::FixedVectorType::get(element, record.Data1);
      break;
    case TypeKind::Struct: {
      auto *structure = llvm::StructType::create(Context);
      result = structure;
      Cache[type.getRawEncoding()] = result;
      llvm::SmallVector<llvm::Type *, 0> fields;
      for (TypeId field :
           ModuleRef.Types.getTypeList(record.Data0, record.Data1)) {
        llvm::Type *fieldType = get(field);
        if (!fieldType) {
          Cache[type.getRawEncoding()] = nullptr;
          return nullptr;
        }
        fields.push_back(fieldType);
      }
      structure->setBody(fields, (record.Flags & 1) != 0);
      return result;
    }
    case TypeKind::X86AMX:
      result = llvm::Type::getX86_AMXTy(Context);
      break;
    case TypeKind::TargetExt:
      break;
    }
    Cache[type.getRawEncoding()] = result;
    return result;
  }

private:
  llvm::LLVMContext Context;
  llvm::DataLayout Layout;
  const Module &ModuleRef;
  llvm::DenseMap<uint32_t, llvm::Type *> Cache;
};

} // namespace

uint64_t getTypeAlign(const Module &module, TypeId type,
                      unsigned pointerWidthBits) {
  LayoutTypes types(module, pointerWidthBits);
  llvm::Type *llvmType = types.get(type);
  if (!llvmType || !llvmType->isSized())
    return 1;
  return types.layout().getABITypeAlign(llvmType).value();
}

uint64_t getTypeSize(const Module &module, TypeId type,
                     unsigned pointerWidthBits) {
  LayoutTypes types(module, pointerWidthBits);
  llvm::Type *llvmType = types.get(type);
  if (!llvmType || !llvmType->isSized())
    return 0;
  return types.layout().getTypeAllocSize(llvmType);
}

} // namespace semir
} // namespace pllvm
