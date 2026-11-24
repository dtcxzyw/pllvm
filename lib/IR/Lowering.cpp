// SPDX-License-Identifier: Apache-2.0
#include "pllvm/IR/IR.h"

#include "llvm/ADT/FloatingPointMode.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DIBuilder.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalAlias.h"
#include "llvm/IR/GlobalIFunc.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/ModRef.h"
#include "llvm/TargetParser/Triple.h"

namespace pllvm {

namespace {

llvm::GlobalValue::LinkageTypes toLLVMLinkage(semir::Linkage linkage) {
  switch (linkage) {
  case semir::Linkage::External:
    return llvm::GlobalValue::ExternalLinkage;
  case semir::Linkage::AvailableExternally:
    return llvm::GlobalValue::AvailableExternallyLinkage;
  case semir::Linkage::LinkOnceAny:
    return llvm::GlobalValue::LinkOnceAnyLinkage;
  case semir::Linkage::LinkOnceODR:
    return llvm::GlobalValue::LinkOnceODRLinkage;
  case semir::Linkage::WeakAny:
    return llvm::GlobalValue::WeakAnyLinkage;
  case semir::Linkage::WeakODR:
    return llvm::GlobalValue::WeakODRLinkage;
  case semir::Linkage::Appending:
    return llvm::GlobalValue::AppendingLinkage;
  case semir::Linkage::Internal:
    return llvm::GlobalValue::InternalLinkage;
  case semir::Linkage::Private:
    return llvm::GlobalValue::PrivateLinkage;
  case semir::Linkage::ExternalWeak:
    return llvm::GlobalValue::ExternalWeakLinkage;
  case semir::Linkage::Common:
    return llvm::GlobalValue::CommonLinkage;
  }
  return llvm::GlobalValue::ExternalLinkage;
}

const llvm::fltSemantics &getFloatSemantics(semir::FloatKind kind) {
  switch (kind) {
  case semir::FloatKind::Half:
    return llvm::APFloat::IEEEhalf();
  case semir::FloatKind::BFloat:
    return llvm::APFloat::BFloat();
  case semir::FloatKind::Float:
    return llvm::APFloat::IEEEsingle();
  case semir::FloatKind::Double:
    return llvm::APFloat::IEEEdouble();
  case semir::FloatKind::X86_FP80:
    return llvm::APFloat::x87DoubleExtended();
  case semir::FloatKind::FP128:
    return llvm::APFloat::IEEEquad();
  case semir::FloatKind::PPC_FP128:
    return llvm::APFloat::PPCDoubleDouble();
  }
  llvm_unreachable("unknown float kind");
}

llvm::GlobalValue::ThreadLocalMode toLLVMTLSModel(semir::TLSModel model) {
  switch (model) {
  case semir::TLSModel::GeneralDynamic:
    return llvm::GlobalValue::GeneralDynamicTLSModel;
  case semir::TLSModel::LocalDynamic:
    return llvm::GlobalValue::LocalDynamicTLSModel;
  case semir::TLSModel::InitialExec:
    return llvm::GlobalValue::InitialExecTLSModel;
  case semir::TLSModel::LocalExec:
    return llvm::GlobalValue::LocalExecTLSModel;
  }
  return llvm::GlobalValue::GeneralDynamicTLSModel;
}

llvm::GlobalValue::VisibilityTypes
toLLVMVisibility(semir::Visibility visibility) {
  switch (visibility) {
  case semir::Visibility::Default:
    return llvm::GlobalValue::DefaultVisibility;
  case semir::Visibility::Hidden:
    return llvm::GlobalValue::HiddenVisibility;
  case semir::Visibility::Protected:
    return llvm::GlobalValue::ProtectedVisibility;
  }
  return llvm::GlobalValue::DefaultVisibility;
}

class Lowering {
public:
  Lowering(semir::Module &module, llvm::LLVMContext &context,
           const LoweringOptions &options, std::unique_ptr<llvm::Module> output)
      : Sem(module), Context(context), Options(options),
        Out(std::move(output)) {}

  llvm::Expected<std::unique_ptr<llvm::Module>> run();

private:
  llvm::Type *getType(semir::TypeId id);
  llvm::Constant *getConstant(semir::ConstantId id);
  llvm::InlineAsm *getInlineAsm(semir::ConstantId id);
  llvm::Value *getValue(semir::ValueId id);
  llvm::Function *getFunction(semir::FunctionId id);
  llvm::GlobalVariable *getGlobal(semir::GlobalId id);
  llvm::BasicBlock *getBlock(semir::BlockId id);
  llvm::Attribute getAttribute(semir::AttributeId id);
  llvm::AttributeSet getAttributeSet(llvm::ArrayRef<semir::AttributeId>);
  llvm::AttributeList getAttributeList(const semir::Function &function);
  void applyAttributes(const semir::Function &function, llvm::Function *llvmFn);
  void lowerFunction(semir::FunctionId id);
  void lowerBlock(semir::Function &function, semir::BlockId block,
                  llvm::Function *llvmFn);
  llvm::Value *lowerInstruction(semir::InstId instId,
                                llvm::IRBuilder<> &builder,
                                semir::Function &function);
  unsigned getPredicate(semir::Opcode opcode, unsigned predicate) const;
  llvm::FastMathFlags getFastMath(semir::InstId id,
                                  const semir::Function &function,
                                  bool allowDefaults) const;
  llvm::AtomicOrdering getAtomicOrdering(uint16_t encoded) const;
  llvm::SyncScope::ID getSyncScope(uint32_t encoded) const;
  llvm::Metadata *getMetadata(semir::MetadataId id);
  llvm::Metadata *getDebugNode(semir::DebugMetadataId id);
  llvm::DIType *getDebugType(semir::DebugMetadataId id) {
    return llvm::dyn_cast_or_null<llvm::DIType>(getDebugNode(id));
  }
  llvm::DIScope *getDebugScope(semir::DebugMetadataId id) {
    return llvm::dyn_cast_or_null<llvm::DIScope>(getDebugNode(id));
  }
  llvm::DIFile *getDebugFile(semir::DebugMetadataId id) {
    return llvm::dyn_cast_or_null<llvm::DIFile>(getDebugNode(id));
  }

  semir::Module &Sem;
  llvm::LLVMContext &Context;
  const LoweringOptions &Options;
  std::unique_ptr<llvm::Module> Out;
  llvm::SmallVector<llvm::Type *, 0> Types;
  llvm::SmallVector<llvm::Constant *, 0> Constants;
  llvm::SmallVector<llvm::Value *, 0> Values;
  llvm::SmallVector<llvm::Function *, 0> Functions;
  llvm::SmallVector<llvm::GlobalVariable *, 0> Globals;
  llvm::SmallVector<llvm::GlobalValue *, 0> Aliases;
  llvm::SmallVector<llvm::BasicBlock *, 0> Blocks;
  llvm::StringMap<llvm::Comdat *> Comdats;
  llvm::Error PendingError = llvm::Error::success();
  std::unique_ptr<llvm::DIBuilder> DebugBuilder;
  llvm::DICompileUnit *CompileUnit = nullptr;
  llvm::DIFile *DebugFile = nullptr;
  llvm::DenseMap<const llvm::Function *, llvm::DISubprogram *> Subprograms;
  llvm::DenseMap<uint32_t, llvm::Metadata *> MetadataCache;
  llvm::DenseMap<uint32_t, llvm::MDNode *> MetadataTemporaries;
  llvm::DenseSet<uint32_t> MetadataInProgress;
  llvm::SmallVector<llvm::Metadata *, 0> DebugNodes;
  llvm::DenseMap<uint32_t, llvm::InlineAsm *> InlineAsms;
  llvm::DenseMap<uint32_t, llvm::SmallVector<semir::ValueId, 2>>
      InstructionResultValues;
  struct PendingPhiValue {
    llvm::PHINode *Phi;
    unsigned Index;
    semir::ValueId Value;
  };
  llvm::SmallVector<PendingPhiValue, 0> PendingPhiValues;
};

static bool hasModuleFlag(llvm::Module &module, llvm::StringRef key) {
  llvm::NamedMDNode *flags = module.getModuleFlagsMetadata();
  if (!flags)
    return false;
  for (llvm::MDNode *flag : flags->operands()) {
    if (flag->getNumOperands() < 3)
      continue;
    auto *name = llvm::dyn_cast_or_null<llvm::MDString>(flag->getOperand(1));
    if (name && name->getString() == key)
      return true;
  }
  return false;
}

llvm::Type *Lowering::getType(semir::TypeId id) {
  if (!id.isValid())
    return llvm::Type::getVoidTy(Context);
  uint32_t index = id.getRawEncoding();
  if (index < Types.size() && Types[index])
    return Types[index];
  if (Types.size() <= index)
    Types.resize(index + 1, nullptr);
  const semir::Type &type = Sem.Types.get(id);
  llvm::Type *result = nullptr;
  switch (type.Kind) {
  case semir::TypeKind::Void:
    result = llvm::Type::getVoidTy(Context);
    break;
  case semir::TypeKind::Integer:
    result = llvm::IntegerType::get(Context, type.Data0);
    break;
  case semir::TypeKind::Byte:
    result = llvm::Type::getByteNTy(Context, type.Data0);
    break;
  case semir::TypeKind::Float:
    switch (static_cast<semir::FloatKind>(type.Data0)) {
    case semir::FloatKind::Half:
      result = llvm::Type::getHalfTy(Context);
      break;
    case semir::FloatKind::BFloat:
      result = llvm::Type::getBFloatTy(Context);
      break;
    case semir::FloatKind::Float:
      result = llvm::Type::getFloatTy(Context);
      break;
    case semir::FloatKind::Double:
      result = llvm::Type::getDoubleTy(Context);
      break;
    case semir::FloatKind::X86_FP80:
      result = llvm::Type::getX86_FP80Ty(Context);
      break;
    case semir::FloatKind::FP128:
      result = llvm::Type::getFP128Ty(Context);
      break;
    case semir::FloatKind::PPC_FP128:
      result = llvm::Type::getPPC_FP128Ty(Context);
      break;
    }
    break;
  case semir::TypeKind::Pointer:
    result = llvm::PointerType::get(Context, type.Data1);
    break;
  case semir::TypeKind::Array:
    result =
        llvm::ArrayType::get(getType(semir::TypeId(type.Data0)), type.Data1);
    break;
  case semir::TypeKind::Vector: {
    llvm::Type *element = getType(semir::TypeId(type.Data0));
    result = (type.Flags & 1)
                 ? static_cast<llvm::Type *>(
                       llvm::ScalableVectorType::get(element, type.Data1))
                 : static_cast<llvm::Type *>(
                       llvm::FixedVectorType::get(element, type.Data1));
    break;
  }
  case semir::TypeKind::Struct: {
    if (semir::NameId(type.Data2).isValid() &&
        !Sem.Names.get(semir::NameId(type.Data2)).empty()) {
      result = llvm::StructType::create(
          Context, Sem.Names.get(semir::NameId(type.Data2)));
      Types[index] = result;
      if ((type.Flags & 2) != 0)
        return result;
      llvm::SmallVector<llvm::Type *, 0> fields;
      for (semir::TypeId field : Sem.Types.getTypeList(type.Data0, type.Data1))
        fields.push_back(getType(field));
      llvm::cast<llvm::StructType>(result)->setBody(fields,
                                                    (type.Flags & 1) != 0);
    } else {
      llvm::SmallVector<llvm::Type *, 0> fields;
      for (semir::TypeId field : Sem.Types.getTypeList(type.Data0, type.Data1))
        fields.push_back(getType(field));
      result = llvm::StructType::get(Context, fields, (type.Flags & 1) != 0);
    }
    break;
  }
  case semir::TypeKind::Function: {
    llvm::SmallVector<llvm::Type *, 0> params;
    for (semir::TypeId param : Sem.Types.getTypeList(type.Data1, type.Data2))
      params.push_back(getType(param));
    result = llvm::FunctionType::get(getType(semir::TypeId(type.Data0)), params,
                                     (type.Flags & 1) != 0);
    break;
  }
  case semir::TypeKind::Label:
    result = llvm::Type::getLabelTy(Context);
    break;
  case semir::TypeKind::Token:
    result = llvm::Type::getTokenTy(Context);
    break;
  case semir::TypeKind::Metadata:
    result = llvm::Type::getMetadataTy(Context);
    break;
  case semir::TypeKind::X86AMX:
    result = llvm::Type::getX86_AMXTy(Context);
    break;
  case semir::TypeKind::TargetExt: {
    llvm::SmallVector<llvm::Type *, 0> parameters;
    for (semir::TypeId parameter :
         Sem.Types.getTypeList(type.Data1, type.Data2))
      parameters.push_back(getType(parameter));
    llvm::SmallVector<unsigned, 0> integers;
    for (uint32_t value : Sem.Types.getTargetExtIntegers(id))
      integers.push_back(value);
    auto targetExt = llvm::TargetExtType::getOrError(
        Context, Sem.Names.get(semir::NameId(type.Data0)), parameters,
        integers);
    if (!targetExt) {
      PendingError = targetExt.takeError();
      result = llvm::Type::getInt8Ty(Context);
      break;
    }
    result = *targetExt;
    break;
  }
  }
  Types[index] = result;
  return result;
}

llvm::InlineAsm *Lowering::getInlineAsm(semir::ConstantId id) {
  auto cached = InlineAsms.find(id.getRawEncoding());
  if (cached != InlineAsms.end())
    return cached->second;
  const semir::Constant &constant = Sem.Constants.get(id);
  auto *functionType =
      llvm::dyn_cast<llvm::FunctionType>(getType(constant.Type));
  if (!functionType)
    return nullptr;
  llvm::InlineAsm *result = llvm::InlineAsm::get(
      functionType, Sem.Constants.getString(id),
      Sem.Constants.getInlineAsmConstraints(id), (constant.Data2 & 1) != 0);
  InlineAsms[id.getRawEncoding()] = result;
  return result;
}

llvm::Constant *Lowering::getConstant(semir::ConstantId id) {
  if (!id.isValid())
    return llvm::Constant::getNullValue(llvm::Type::getInt8Ty(Context));
  uint32_t index = id.getRawEncoding();
  if (index < Constants.size() && Constants[index])
    return Constants[index];
  if (Constants.size() <= index)
    Constants.resize(index + 1, nullptr);
  const semir::Constant &constant = Sem.Constants.get(id);
  llvm::Type *type = getType(constant.Type);
  llvm::Constant *result = nullptr;
  switch (constant.Kind) {
  case semir::ConstantKind::Integer:
    if (auto *byteType = llvm::dyn_cast<llvm::ByteType>(type))
      result = llvm::ConstantByte::get(byteType, Sem.Constants.getInteger(id));
    else
      result = llvm::ConstantInt::get(llvm::cast<llvm::IntegerType>(type),
                                      Sem.Constants.getInteger(id));
    break;
  case semir::ConstantKind::Float:
    result = llvm::ConstantFP::get(Context, Sem.Constants.getFloat(id));
    break;
  case semir::ConstantKind::Null:
  case semir::ConstantKind::Zero:
    result = llvm::Constant::getNullValue(type);
    break;
  case semir::ConstantKind::Undef:
    result = llvm::UndefValue::get(type);
    break;
  case semir::ConstantKind::Poison:
    result = llvm::PoisonValue::get(type);
    break;
  case semir::ConstantKind::TokenNone:
    result = llvm::ConstantTokenNone::get(Context);
    break;
  case semir::ConstantKind::String: {
    llvm::StringRef text = Sem.Constants.getString(id);
    llvm::ArrayType *arrayType = llvm::dyn_cast<llvm::ArrayType>(type);
    if (arrayType && arrayType->getElementType()->isIntegerTy(8)) {
      bool addNull = arrayType->getNumElements() != text.size();
      if (addNull)
        result = llvm::ConstantDataArray::getString(Context, text, true);
      else
        result = llvm::ConstantDataArray::getString(Context, text, false);
      if (result->getType() != arrayType) {
        llvm::SmallVector<llvm::Constant *, 0> elements;
        for (char c : text)
          elements.push_back(llvm::ConstantInt::get(
              llvm::Type::getInt8Ty(Context), static_cast<unsigned char>(c)));
        while (elements.size() < arrayType->getNumElements())
          elements.push_back(
              llvm::ConstantInt::get(llvm::Type::getInt8Ty(Context), 0));
        result = llvm::ConstantArray::get(arrayType, elements);
      }
    } else {
      result = llvm::ConstantDataArray::getString(Context, text, false);
    }
    break;
  }
  case semir::ConstantKind::Array:
  case semir::ConstantKind::Vector: {
    llvm::SmallVector<llvm::Constant *, 0> elements;
    for (semir::ConstantId element : Sem.Constants.getElements(id))
      elements.push_back(getConstant(element));
    if (auto *arrayType = llvm::dyn_cast<llvm::ArrayType>(type))
      result = llvm::ConstantArray::get(arrayType, elements);
    else
      result = llvm::ConstantVector::get(elements);
    break;
  }
  case semir::ConstantKind::Splat: {
    llvm::ArrayRef<semir::ConstantId> elements = Sem.Constants.getElements(id);
    auto *vectorType = llvm::dyn_cast<llvm::VectorType>(type);
    if (elements.size() == 1 && vectorType)
      result = llvm::ConstantVector::getSplat(vectorType->getElementCount(),
                                              getConstant(elements[0]));
    if (!result)
      result = llvm::Constant::getNullValue(type);
    break;
  }
  case semir::ConstantKind::Struct: {
    llvm::SmallVector<llvm::Constant *, 0> elements;
    for (semir::ConstantId element : Sem.Constants.getElements(id))
      elements.push_back(getConstant(element));
    auto *structType = llvm::cast<llvm::StructType>(type);
    result = llvm::ConstantStruct::get(structType, elements);
    break;
  }
  case semir::ConstantKind::Global:
    result = getGlobal(semir::GlobalId(constant.Data0));
    break;
  case semir::ConstantKind::Function:
    result = getFunction(semir::FunctionId(constant.Data0));
    break;
  case semir::ConstantKind::Alias:
    if (constant.Data0 < Aliases.size())
      result = Aliases[constant.Data0];
    if (!result)
      result = llvm::Constant::getNullValue(type);
    break;
  case semir::ConstantKind::List:
  case semir::ConstantKind::InlineAsm:
    break;
  case semir::ConstantKind::BlockAddress: {
    llvm::StringRef functionName = Sem.Names.get(semir::NameId(constant.Data0));
    llvm::StringRef blockName = Sem.Names.get(semir::NameId(constant.Data1));
    for (size_t i = 0; i != Sem.Functions.size(); ++i) {
      const semir::Function &function = Sem.Functions[i];
      if (function.IsPlaceholder ||
          Sem.Names.get(function.Name) != functionName)
        continue;
      for (semir::BlockId blockId : function.Blocks) {
        const semir::Block &block = Sem.Blocks.get(blockId);
        if (Sem.Names.get(block.Name) == blockName) {
          result = llvm::BlockAddress::get(
              getFunction(semir::FunctionId(static_cast<uint32_t>(i))),
              getBlock(blockId));
          break;
        }
      }
      break;
    }
    if (!result)
      result = llvm::Constant::getNullValue(type);
    break;
  }
  case semir::ConstantKind::Expr: {
    llvm::SmallVector<llvm::Constant *, 0> operands;
    for (semir::ConstantId operand : Sem.Constants.getElements(id))
      operands.push_back(getConstant(operand));
    auto opcode = static_cast<semir::Opcode>(constant.Data0);
    auto binary = [&](bool arithmetic) -> llvm::Constant * {
      if (operands.size() != 2)
        return nullptr;
      bool nuw = (constant.Data4 & 1) != 0;
      bool nsw = (constant.Data4 & 2) != 0;
      switch (opcode) {
      case semir::Opcode::Add:
        return llvm::ConstantExpr::getAdd(operands[0], operands[1], nuw, nsw);
      case semir::Opcode::Sub:
        return llvm::ConstantExpr::getSub(operands[0], operands[1], nuw, nsw);
      case semir::Opcode::Xor:
        return llvm::ConstantExpr::getXor(operands[0], operands[1]);
      default:
        (void)arithmetic;
        return nullptr;
      }
    };
    switch (opcode) {
    case semir::Opcode::Add:
    case semir::Opcode::Sub:
    case semir::Opcode::Xor:
      result = binary(true);
      break;
    case semir::Opcode::InsertElement:
      if (operands.size() == 3)
        result = llvm::ConstantExpr::getInsertElement(operands[0], operands[1],
                                                      operands[2]);
      break;
    case semir::Opcode::ExtractElement:
      if (operands.size() == 2)
        result =
            llvm::ConstantExpr::getExtractElement(operands[0], operands[1]);
      break;
    case semir::Opcode::Trunc:
    case semir::Opcode::ZExt:
    case semir::Opcode::SExt:
    case semir::Opcode::FPTrunc:
    case semir::Opcode::FPExt:
    case semir::Opcode::FPToUI:
    case semir::Opcode::FPToSI:
    case semir::Opcode::UIToFP:
    case semir::Opcode::SIToFP:
    case semir::Opcode::PtrToInt:
    case semir::Opcode::PtrToAddr:
    case semir::Opcode::IntToPtr:
    case semir::Opcode::BitCast:
    case semir::Opcode::AddrSpaceCast: {
      if (operands.size() != 1)
        break;
      if (opcode == semir::Opcode::PtrToAddr) {
        result = llvm::ConstantExpr::getPtrToAddr(operands[0], type);
        break;
      }
      llvm::Instruction::CastOps castOp = llvm::Instruction::BitCast;
      switch (opcode) {
      case semir::Opcode::Trunc:
        castOp = llvm::Instruction::Trunc;
        break;
      case semir::Opcode::ZExt:
        castOp = llvm::Instruction::ZExt;
        break;
      case semir::Opcode::SExt:
        castOp = llvm::Instruction::SExt;
        break;
      case semir::Opcode::FPTrunc:
        castOp = llvm::Instruction::FPTrunc;
        break;
      case semir::Opcode::FPExt:
        castOp = llvm::Instruction::FPExt;
        break;
      case semir::Opcode::FPToUI:
        castOp = llvm::Instruction::FPToUI;
        break;
      case semir::Opcode::FPToSI:
        castOp = llvm::Instruction::FPToSI;
        break;
      case semir::Opcode::UIToFP:
        castOp = llvm::Instruction::UIToFP;
        break;
      case semir::Opcode::SIToFP:
        castOp = llvm::Instruction::SIToFP;
        break;
      case semir::Opcode::PtrToInt:
        castOp = llvm::Instruction::PtrToInt;
        break;
      case semir::Opcode::IntToPtr:
        castOp = llvm::Instruction::IntToPtr;
        break;
      case semir::Opcode::AddrSpaceCast:
        castOp = llvm::Instruction::AddrSpaceCast;
        break;
      default:
        break;
      }
      result = llvm::ConstantExpr::getCast(castOp, operands[0], type);
      break;
    }
    case semir::Opcode::GetElementPtr: {
      if (operands.size() < 2)
        break;
      llvm::Type *sourceType =
          Sem.Types.get(semir::TypeId(constant.Data3)).Kind ==
                  semir::TypeKind::Void
              ? llvm::Type::getInt8Ty(Context)
              : getType(semir::TypeId(constant.Data3));
      unsigned rawFlags = 0;
      if ((constant.Data4 & 1) != 0)
        rawFlags |= 1 | 2;
      if ((constant.Data4 & 2) != 0)
        rawFlags |= 4;
      if ((constant.Data4 & 4) != 0)
        rawFlags |= 2;
      llvm::GEPNoWrapFlags gepFlags =
          rawFlags ? llvm::GEPNoWrapFlags::fromRaw(rawFlags)
                   : llvm::GEPNoWrapFlags::none();
      std::optional<llvm::ConstantRange> inRange;
      if (constant.HasRange)
        inRange.emplace(llvm::APInt(64, constant.RangeStart),
                        llvm::APInt(64, constant.RangeEnd));
      result = llvm::ConstantExpr::getGetElementPtr(
          Out->getDataLayout(), sourceType, operands[0],
          llvm::ArrayRef<llvm::Constant *>(operands).drop_front(), gepFlags,
          inRange);
      break;
    }
    case semir::Opcode::ShuffleVector: {
      if (operands.size() != 3)
        break;
      auto *mask = llvm::dyn_cast<llvm::ConstantDataVector>(operands[2]);
      if (!mask)
        break;
      llvm::SmallVector<int, 8> maskValues;
      for (unsigned i = 0; i != mask->getNumElements(); ++i)
        maskValues.push_back(
            static_cast<int>(mask->getElementAsAPInt(i).getSExtValue()));
      result = llvm::ConstantExpr::getShuffleVector(operands[0], operands[1],
                                                    maskValues);
      break;
    }
    case semir::Opcode::DsoLocalEquivalent:
      if (operands.size() == 1)
        if (auto *globalValue = llvm::dyn_cast<llvm::GlobalValue>(operands[0]))
          result = llvm::DSOLocalEquivalent::get(globalValue);
      break;
    case semir::Opcode::NoCFI:
      if (operands.size() == 1)
        if (auto *globalValue = llvm::dyn_cast<llvm::GlobalValue>(operands[0]))
          result = llvm::NoCFIValue::get(globalValue);
      break;
    case semir::Opcode::PtrAuth:
      if (operands.size() >= 3)
        result = llvm::ConstantPtrAuth::get(
            operands[0], llvm::cast<llvm::ConstantInt>(operands[1]),
            llvm::cast<llvm::ConstantInt>(operands[2]),
            operands.size() > 3 ? operands[3]
                                : llvm::ConstantPointerNull::get(
                                      llvm::PointerType::get(Context, 0)),
            operands.size() > 4 ? operands[4]
                                : llvm::ConstantPointerNull::get(
                                      llvm::PointerType::get(Context, 0)));
      break;
    default:
      break;
    }
    if (!result)
      result = llvm::Constant::getNullValue(type);
    break;
  }
  }
  Constants[index] = result;
  return result;
}

llvm::Function *Lowering::getFunction(semir::FunctionId id) {
  if (!id.isValid() || id.getRawEncoding() >= Functions.size())
    return nullptr;
  return Functions[id.getRawEncoding()];
}

llvm::GlobalVariable *Lowering::getGlobal(semir::GlobalId id) {
  if (!id.isValid() || id.getRawEncoding() >= Globals.size())
    return nullptr;
  return Globals[id.getRawEncoding()];
}

llvm::BasicBlock *Lowering::getBlock(semir::BlockId id) {
  if (!id.isValid() || id.getRawEncoding() >= Blocks.size())
    return nullptr;
  return Blocks[id.getRawEncoding()];
}

llvm::Value *Lowering::getValue(semir::ValueId id) {
  if (!id.isValid())
    return nullptr;
  uint32_t index = id.getRawEncoding();
  if (index < Values.size() && Values[index])
    return Values[index];
  if (Values.size() <= index)
    Values.resize(index + 1, nullptr);
  const semir::Value &value = Sem.Values.get(id);
  llvm::Value *result = nullptr;
  switch (value.Kind) {
  case semir::ValueKind::Metadata:
    result = llvm::MetadataAsValue::get(
        Context, getMetadata(semir::MetadataId(value.Data)));
    break;
  case semir::ValueKind::Constant: {
    semir::ConstantId constantId(value.Data);
    const semir::Constant &constant = Sem.Constants.get(constantId);
    result = constant.Kind == semir::ConstantKind::InlineAsm
                 ? static_cast<llvm::Value *>(getInlineAsm(constantId))
                 : static_cast<llvm::Value *>(getConstant(constantId));
    break;
  }
  case semir::ValueKind::Global:
    result = getGlobal(semir::GlobalId(value.Data));
    break;
  case semir::ValueKind::Function:
    result = getFunction(semir::FunctionId(value.Data));
    break;
  case semir::ValueKind::BasicBlock:
    result = getBlock(semir::BlockId(value.Data));
    break;
  case semir::ValueKind::Instruction:
  case semir::ValueKind::Argument:
  case semir::ValueKind::BlockAddress:
    break;
  }
  Values[index] = result;
  return result;
}

llvm::Attribute Lowering::getAttribute(semir::AttributeId id) {
  const semir::Attribute &attr = Sem.Attributes.get(id);
  llvm::StringRef name = Sem.Names.get(attr.Name);
  switch (attr.Kind) {
  case semir::AttributeKind::Enum: {
    llvm::Attribute::AttrKind kind = llvm::Attribute::getAttrKindFromName(name);
    if (kind != llvm::Attribute::None)
      return llvm::Attribute::get(Context, kind);
    return llvm::Attribute::get(Context, name);
  }
  case semir::AttributeKind::String: {
    llvm::StringRef actualName = name;
    llvm::StringRef value;
    size_t equals = name.find('=');
    if (equals != llvm::StringRef::npos) {
      actualName = name.take_front(equals);
      value = name.drop_front(equals + 1);
    }
    if (value.empty())
      return llvm::Attribute::get(Context, name);
    return llvm::Attribute::get(Context, actualName, value);
  }
  case semir::AttributeKind::Integer:
    if (name == "align")
      return llvm::Attribute::getWithAlignment(
          Context, llvm::Align(attr.Value ? attr.Value : 1));
    if (name == "alignstack")
      return llvm::Attribute::getWithStackAlignment(
          Context, llvm::Align(attr.Value ? attr.Value : 1));
    return llvm::Attribute::get(Context, name);
  case semir::AttributeKind::Type:
    if (name == "byval")
      return llvm::Attribute::getWithByValType(Context, getType(attr.Type));
    if (name == "sret")
      return llvm::Attribute::getWithStructRetType(Context, getType(attr.Type));
    if (name == "byref")
      return llvm::Attribute::getWithByRefType(Context, getType(attr.Type));
    return llvm::Attribute::get(Context, name);
  case semir::AttributeKind::Memory:
    return llvm::Attribute::getWithMemoryEffects(
        Context, llvm::MemoryEffects::createFromIntValue(attr.Data0));
  case semir::AttributeKind::Captures:
    return llvm::Attribute::getWithCaptureInfo(
        Context, llvm::CaptureInfo::createFromIntValue(attr.Data0));
  case semir::AttributeKind::AllocSize: {
    std::optional<unsigned> numElems;
    if (!attr.Values.empty())
      numElems = static_cast<unsigned>(attr.Values[0]);
    return llvm::Attribute::getWithAllocSizeArgs(
        Context, static_cast<unsigned>(attr.Value), numElems);
  }
  case semir::AttributeKind::Range: {
    llvm::Type *rangeType = getType(attr.Type);
    auto *integerType = llvm::dyn_cast<llvm::IntegerType>(rangeType);
    if (!integerType)
      return llvm::Attribute();
    llvm::StringRef payload = Sem.Names.get(attr.Text);
    llvm::SmallVector<llvm::StringRef, 2> parts;
    payload.split(parts, ' ', /*MaxSplit=*/-1, /*KeepEmpty=*/false);
    if (parts.size() != 2)
      return llvm::Attribute();
    unsigned width = integerType->getBitWidth();
    llvm::APInt low(width, parts[0], 10);
    llvm::APInt high(width, parts[1], 10);
    llvm::ConstantRange range(low, high);
    return llvm::Attribute::get(Context, llvm::Attribute::Range, range);
  }
  case semir::AttributeKind::VScaleRange: {
    unsigned maximum = attr.Values.empty() ? 0 : attr.Values[0];
    if (attr.Values.empty())
      maximum = static_cast<unsigned>(attr.Value);
    return llvm::Attribute::getWithVScaleRangeArgs(
        Context, static_cast<unsigned>(attr.Value), maximum);
  }
  case semir::AttributeKind::AllocKind: {
    uint64_t kind = 0;
    llvm::StringRef payload = Sem.Names.get(attr.Text);
    llvm::SmallVector<llvm::StringRef, 4> parts;
    payload.split(parts, ',', /*MaxSplit=*/-1, /*KeepEmpty=*/false);
    for (llvm::StringRef part : parts) {
      part = part.trim();
      kind |=
          llvm::StringSwitch<uint64_t>(part)
              .Case("alloc", static_cast<uint64_t>(llvm::AllocFnKind::Alloc))
              .Case("realloc",
                    static_cast<uint64_t>(llvm::AllocFnKind::Realloc))
              .Case("free", static_cast<uint64_t>(llvm::AllocFnKind::Free))
              .Case("uninitialized",
                    static_cast<uint64_t>(llvm::AllocFnKind::Uninitialized))
              .Case("zeroed", static_cast<uint64_t>(llvm::AllocFnKind::Zeroed))
              .Case("aligned",
                    static_cast<uint64_t>(llvm::AllocFnKind::Aligned))
              .Default(0);
    }
    return llvm::Attribute::getWithAllocKind(
        Context, static_cast<llvm::AllocFnKind>(kind));
  }
  case semir::AttributeKind::NoFPClass:
    return llvm::Attribute::getWithNoFPClass(
        Context, static_cast<llvm::FPClassTest>(attr.Data0));
  case semir::AttributeKind::Alignment:
    return llvm::Attribute::getWithAlignment(
        Context, llvm::Align(attr.Value ? attr.Value : 1));
  case semir::AttributeKind::StackAlignment:
    return llvm::Attribute::getWithStackAlignment(
        Context, llvm::Align(attr.Value ? attr.Value : 1));
  case semir::AttributeKind::Dereferenceable:
    return llvm::Attribute::getWithDereferenceableBytes(Context, attr.Value);
  case semir::AttributeKind::DereferenceableOrNull:
    return llvm::Attribute::getWithDereferenceableOrNullBytes(Context,
                                                              attr.Value);
  case semir::AttributeKind::ByVal:
    return llvm::Attribute::getWithByValType(Context, getType(attr.Type));
  case semir::AttributeKind::ByRef:
    return llvm::Attribute::getWithByRefType(Context, getType(attr.Type));
  case semir::AttributeKind::StructRet:
    return llvm::Attribute::getWithStructRetType(Context, getType(attr.Type));
  case semir::AttributeKind::Preallocated:
    return llvm::Attribute::getWithPreallocatedType(Context,
                                                    getType(attr.Type));
  case semir::AttributeKind::InAlloca:
    return llvm::Attribute::getWithInAllocaType(Context, getType(attr.Type));
  case semir::AttributeKind::ElementType:
    return llvm::Attribute::get(Context, llvm::Attribute::ElementType,
                                getType(attr.Type));
  case semir::AttributeKind::Initializes: {
    llvm::StringRef payload = Sem.Names.get(attr.Text);
    llvm::SmallVector<llvm::ConstantRange, 2> ranges;
    while (!payload.empty()) {
      payload = payload.drop_front(payload.find_first_not_of(",()"));
      if (payload.empty())
        break;
      size_t close = payload.find(')');
      llvm::StringRef rangeText = payload.take_front(close);
      llvm::StringRef lowText;
      llvm::StringRef highText;
      std::tie(lowText, highText) = rangeText.split(',');
      lowText = lowText.trim();
      highText = highText.trim();
      uint64_t low = 0;
      uint64_t high = 0;
      if (lowText.getAsInteger(10, low) || highText.getAsInteger(10, high))
        break;
      ranges.emplace_back(llvm::APInt(64, low), llvm::APInt(64, high));
      payload = close == llvm::StringRef::npos ? llvm::StringRef()
                                               : payload.drop_front(close + 1);
    }
    if (ranges.empty())
      return llvm::Attribute();
    return llvm::Attribute::get(Context, llvm::Attribute::Initializes,
                                llvm::ArrayRef<llvm::ConstantRange>(ranges));
  }
  case semir::AttributeKind::UWTable:
    return llvm::Attribute::getWithUWTableKind(
        Context, static_cast<llvm::UWTableKind>(attr.Value));
  case semir::AttributeKind::DenormalFPEnv: {
    llvm::StringRef payload = Sem.Names.get(attr.Text);
    auto parseMode = [](llvm::StringRef text) {
      llvm::DenormalMode::DenormalModeKind output =
          llvm::StringSwitch<llvm::DenormalMode::DenormalModeKind>(text)
              .Case("ieee", llvm::DenormalMode::IEEE)
              .Case("preservesign", llvm::DenormalMode::PreserveSign)
              .Case("positivezero", llvm::DenormalMode::PositiveZero)
              .Case("dynamic", llvm::DenormalMode::Dynamic)
              .Default(llvm::DenormalMode::Invalid);
      return output;
    };
    auto parseEntry = [&](llvm::StringRef text) {
      llvm::StringRef outputText;
      llvm::StringRef inputText;
      std::tie(outputText, inputText) = text.split('|');
      auto output = parseMode(outputText.trim());
      auto input = inputText.empty() ? output : parseMode(inputText.trim());
      return llvm::DenormalMode(output, input);
    };
    llvm::SmallVector<llvm::StringRef, 2> entries;
    payload.split(entries, ',', /*MaxSplit=*/-1, /*KeepEmpty=*/false);
    llvm::DenormalMode defaultMode = llvm::DenormalMode::getIEEE();
    llvm::DenormalMode floatMode = llvm::DenormalMode::getInvalid();
    for (llvm::StringRef entry : entries) {
      entry = entry.trim();
      llvm::StringRef typeText;
      llvm::StringRef modeText;
      std::tie(typeText, modeText) = entry.split(':');
      if (!modeText.empty())
        floatMode = parseEntry(modeText);
      else
        defaultMode = parseEntry(typeText);
    }
    return llvm::Attribute::get(
        Context, llvm::Attribute::DenormalFPEnv,
        static_cast<uint64_t>(
            llvm::DenormalFPEnv(defaultMode, floatMode).toIntValue()));
  }
  case semir::AttributeKind::DeadOnReturn:
    return llvm::Attribute::getWithDeadOnReturnInfo(
        Context, attr.Values.empty() ? llvm::DeadOnReturnInfo()
                                     : llvm::DeadOnReturnInfo(attr.Value));
  }
  return llvm::Attribute();
}

llvm::AttributeSet
Lowering::getAttributeSet(llvm::ArrayRef<semir::AttributeId> attributes) {
  llvm::AttrBuilder builder(Context);
  for (semir::AttributeId id : attributes) {
    llvm::Attribute attribute = getAttribute(id);
    if (attribute.isValid())
      builder.addAttribute(attribute);
  }
  return llvm::AttributeSet::get(Context, builder);
}

llvm::AttributeList
Lowering::getAttributeList(const semir::Function &function) {
  llvm::SmallVector<llvm::AttributeSet, 4> sets;
  sets.resize(
      std::max(function.Params.size(), function.ParamAttributes.size()) + 1);
  for (semir::AttributeId id : function.ReturnAttributes) {
    llvm::Attribute attr = getAttribute(id);
    if (!attr.isValid())
      continue;
    llvm::AttrBuilder builder(Context);
    builder.addAttribute(attr);
    sets[0] = llvm::AttributeSet::get(Context, builder);
  }
  for (size_t i = 0; i != function.ParamAttributes.size(); ++i) {
    llvm::AttrBuilder builder(Context);
    bool any = false;
    for (semir::AttributeId id : function.ParamAttributes[i]) {
      llvm::Attribute attr = getAttribute(id);
      if (!attr.isValid())
        continue;
      builder.addAttribute(attr);
      any = true;
    }
    if (any)
      sets[i + 1] = llvm::AttributeSet::get(Context, builder);
  }
  llvm::AttrBuilder functionBuilder(Context);
  for (semir::AttributeId id : function.Attributes) {
    llvm::Attribute attr = getAttribute(id);
    if (attr.isValid())
      functionBuilder.addAttribute(attr);
  }
  llvm::AttributeSet functionSet =
      llvm::AttributeSet::get(Context, functionBuilder);
  return llvm::AttributeList::get(
      Context, functionSet, sets[0],
      llvm::ArrayRef<llvm::AttributeSet>(sets).drop_front());
}

void Lowering::applyAttributes(const semir::Function &function,
                               llvm::Function *llvmFn) {
  llvmFn->setAttributes(getAttributeList(function));
  if (!function.Section.isValid())
    return;
  // Sections are attached in lowerFunction because they are not attributes.
}

llvm::FastMathFlags Lowering::getFastMath(semir::InstId id,
                                          const semir::Function &function,
                                          bool allowDefaults) const {
  llvm::FastMathFlags flags;
  uint16_t encoded = Sem.Insts.getExtra(id).FastMathFlags;
  bool explicitFlags = (Sem.Insts.get(id).Flags & (1 << 7)) != 0;
  if (!explicitFlags && allowDefaults && !function.HasFastMathDefaults &&
      !function.NoDefaultAttributes)
    encoded |= Options.DefaultFastMathFlags;
  if (encoded & 1)
    flags.setAllowReassoc();
  if (encoded & 2)
    flags.setNoNaNs();
  if (encoded & 4)
    flags.setNoInfs();
  if (encoded & 8)
    flags.setNoSignedZeros();
  if (encoded & 16)
    flags.setAllowReciprocal();
  if (encoded & 32)
    flags.setAllowContract();
  if (encoded & 64)
    flags.setApproxFunc();
  return flags;
}

unsigned Lowering::getPredicate(semir::Opcode opcode,
                                unsigned predicate) const {
  if (opcode == semir::Opcode::FCmp) {
    switch (predicate) {
    case 10:
      return llvm::CmpInst::FCMP_FALSE;
    case 11:
      return llvm::CmpInst::FCMP_OEQ;
    case 12:
      return llvm::CmpInst::FCMP_OGT;
    case 13:
      return llvm::CmpInst::FCMP_OGE;
    case 14:
      return llvm::CmpInst::FCMP_OLT;
    case 15:
      return llvm::CmpInst::FCMP_OLE;
    case 16:
      return llvm::CmpInst::FCMP_ONE;
    case 17:
      return llvm::CmpInst::FCMP_ORD;
    case 18:
      return llvm::CmpInst::FCMP_UEQ;
    case 19:
      return llvm::CmpInst::FCMP_UGT;
    case 20:
      return llvm::CmpInst::FCMP_UGE;
    case 21:
      return llvm::CmpInst::FCMP_ULT;
    case 22:
      return llvm::CmpInst::FCMP_ULE;
    case 23:
      return llvm::CmpInst::FCMP_UNE;
    case 24:
      return llvm::CmpInst::FCMP_UNO;
    case 25:
      return llvm::CmpInst::FCMP_TRUE;
    default:
      llvm_unreachable("invalid fcmp predicate encoding");
    }
  }
  switch (predicate) {
  case 0:
    return llvm::CmpInst::ICMP_EQ;
  case 1:
    return llvm::CmpInst::ICMP_NE;
  case 2:
    return llvm::CmpInst::ICMP_UGT;
  case 3:
    return llvm::CmpInst::ICMP_UGE;
  case 4:
    return llvm::CmpInst::ICMP_ULT;
  case 5:
    return llvm::CmpInst::ICMP_ULE;
  case 6:
    return llvm::CmpInst::ICMP_SGT;
  case 7:
    return llvm::CmpInst::ICMP_SGE;
  case 8:
    return llvm::CmpInst::ICMP_SLT;
  case 9:
    return llvm::CmpInst::ICMP_SLE;
  default:
    llvm_unreachable("invalid icmp predicate encoding");
  }
}

llvm::AtomicOrdering Lowering::getAtomicOrdering(uint16_t encoded) const {
  switch (encoded) {
  case 1:
    return llvm::AtomicOrdering::Unordered;
  case 2:
    return llvm::AtomicOrdering::Monotonic;
  case 4:
    return llvm::AtomicOrdering::Acquire;
  case 5:
    return llvm::AtomicOrdering::Release;
  case 6:
    return llvm::AtomicOrdering::AcquireRelease;
  default:
    return llvm::AtomicOrdering::SequentiallyConsistent;
  }
}

llvm::SyncScope::ID Lowering::getSyncScope(uint32_t encoded) const {
  if (encoded == semir::NameId::Invalid)
    return llvm::SyncScope::System;
  return Context.getOrInsertSyncScopeID(Sem.Names.get(semir::NameId(encoded)));
}

llvm::Metadata *Lowering::getMetadata(semir::MetadataId id) {
  auto cached = MetadataCache.find(id.getRawEncoding());
  if (cached != MetadataCache.end())
    return cached->second;
  const semir::Metadata &node = Sem.Metadata.get(id);
  // Metadata may be cyclic (for example `!0 = distinct !{!0}` for loop
  // hints).  When a node is revisited before it is finished, hand out a
  // temporary placeholder and replace it with the final node afterwards.
  if (MetadataInProgress.contains(id.getRawEncoding())) {
    auto existing = MetadataTemporaries.find(id.getRawEncoding());
    if (existing != MetadataTemporaries.end())
      return existing->second;
    if (node.Kind != semir::MetadataKind::Node &&
        node.Kind != semir::MetadataKind::DistinctNode &&
        node.Kind != semir::MetadataKind::Named)
      return nullptr;
    llvm::SmallVector<llvm::Metadata *, 8> placeholders(node.Operands.size(),
                                                        nullptr);
    llvm::MDNode *placeholder =
        llvm::MDNode::getTemporary(Context, placeholders).release();
    MetadataTemporaries[id.getRawEncoding()] = placeholder;
    return placeholder;
  }
  MetadataInProgress.insert(id.getRawEncoding());
  llvm::Metadata *result = nullptr;
  switch (node.Kind) {
  case semir::MetadataKind::String:
    result = llvm::MDString::get(Context, Sem.Names.get(node.Name));
    break;
  case semir::MetadataKind::Integer: {
    unsigned width = node.Data0 ? node.Data0 : 32;
    llvm::APInt value(width, node.IntValue, false);
    result =
        llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(Context, value));
    break;
  }
  case semir::MetadataKind::Float: {
    semir::FloatKind kind = static_cast<semir::FloatKind>(node.Data0);
    const llvm::fltSemantics &semantics = getFloatSemantics(kind);
    unsigned width = llvm::APFloat::semanticsSizeInBits(semantics);
    llvm::APFloat value(semantics, llvm::APInt(width, node.IntValue, false));
    result =
        llvm::ConstantAsMetadata::get(llvm::ConstantFP::get(Context, value));
    break;
  }
  case semir::MetadataKind::Null:
    result = llvm::ConstantAsMetadata::get(
        llvm::ConstantPointerNull::get(llvm::PointerType::get(Context, 0)));
    break;
  case semir::MetadataKind::Global:
    if (llvm::GlobalVariable *global =
            Out->getNamedGlobal(Sem.Names.get(node.Name)))
      result = llvm::ValueAsMetadata::get(global);
    else if (llvm::Function *function =
                 Out->getFunction(Sem.Names.get(node.Name)))
      result = llvm::ValueAsMetadata::get(function);
    break;
  case semir::MetadataKind::FunctionValue:
    if (llvm::Function *function = Out->getFunction(Sem.Names.get(node.Name)))
      result = llvm::ValueAsMetadata::get(function);
    break;
  case semir::MetadataKind::Value: {
    llvm::Value *value = getValue(semir::ValueId(node.Data0));
    if (value)
      result = llvm::ValueAsMetadata::get(value);
    break;
  }
  case semir::MetadataKind::DIExpression:
    result = llvm::DIExpression::get(Context, node.IntOperands);
    break;
  case semir::MetadataKind::Debug:
    result = getDebugNode(semir::DebugMetadataId(node.Data0));
    break;
  case semir::MetadataKind::Node:
  case semir::MetadataKind::DistinctNode:
  case semir::MetadataKind::Named: {
    llvm::SmallVector<llvm::Metadata *, 8> operands;
    for (semir::MetadataId operand : node.Operands) {
      if (llvm::Metadata *value = getMetadata(operand))
        operands.push_back(value);
    }
    result = node.Kind == semir::MetadataKind::DistinctNode
                 ? llvm::MDNode::getDistinct(Context, operands)
                 : llvm::MDNode::get(Context, operands);
    break;
  }
  }
  MetadataInProgress.erase(id.getRawEncoding());
  MetadataCache[id.getRawEncoding()] = result;
  auto seeded = MetadataTemporaries.find(id.getRawEncoding());
  if (seeded != MetadataTemporaries.end()) {
    if (result)
      seeded->second->replaceAllUsesWith(result);
    llvm::MDNode::deleteTemporary(seeded->second);
    MetadataTemporaries.erase(seeded);
  }
  return result;
}

llvm::Metadata *Lowering::getDebugNode(semir::DebugMetadataId id) {
  if (!id.isValid() || !DebugBuilder)
    return nullptr;
  uint32_t index = id.getRawEncoding();
  if (index < DebugNodes.size() && DebugNodes[index])
    return DebugNodes[index];
  if (DebugNodes.size() <= index)
    DebugNodes.resize(index + 1, nullptr);
  const semir::DebugMetadata &node = Sem.DebugMetadata.get(id);
  auto appendMetadataElements =
      [&](llvm::SmallVectorImpl<llvm::Metadata *> &out,
          semir::MetadataId tupleId) {
        if (!tupleId.isValid())
          return;
        const semir::Metadata &tuple = Sem.Metadata.get(tupleId);
        for (semir::MetadataId operand : tuple.Operands) {
          const semir::Metadata &record = Sem.Metadata.get(operand);
          out.push_back(record.Kind == semir::MetadataKind::Null
                            ? nullptr
                            : getMetadata(operand));
        }
      };
  llvm::Metadata *result = nullptr;
  switch (node.Kind) {
  case semir::DebugMetadataKind::File: {
    std::optional<llvm::DIFile::ChecksumInfo<llvm::StringRef>> checksum;
    if (node.Checksum.isValid()) {
      llvm::DIFile::ChecksumKind kind = llvm::DIFile::CSK_MD5;
      llvm::StringRef kindName = Sem.Names.get(node.ChecksumKind);
      if (kindName == "CSK_SHA1")
        kind = llvm::DIFile::CSK_SHA1;
      else if (kindName == "CSK_SHA256")
        kind = llvm::DIFile::CSK_SHA256;
      checksum.emplace(kind, Sem.Names.get(node.Checksum));
    }
    std::optional<llvm::StringRef> source;
    if (node.SourceFile.isValid())
      source = Sem.Names.get(node.SourceFile);
    result = DebugBuilder->createFile(Sem.Names.get(node.Name),
                                      Sem.Names.get(node.Directory), checksum,
                                      source);
    break;
  }
  case semir::DebugMetadataKind::CompileUnit:
    result = DebugBuilder->createCompileUnit(
        node.Language ? node.Language : llvm::dwarf::DW_LANG_C_plus_plus_14,
        getDebugFile(node.File), Sem.Names.get(node.Producer), node.IsOptimized,
        Sem.Names.get(node.Flags), node.RuntimeVersion, {},
        static_cast<llvm::DICompileUnit::DebugEmissionKind>(node.EmissionKind));
    break;
  case semir::DebugMetadataKind::BasicType:
    result = DebugBuilder->createBasicType(
        Sem.Names.get(node.Name), node.SizeInBits, node.Encoding,
        static_cast<llvm::DINode::DIFlags>(node.FlagsBits));
    break;
  case semir::DebugMetadataKind::SubroutineType: {
    llvm::SmallVector<llvm::Metadata *, 8> types;
    for (semir::DebugMetadataId element : node.Elements)
      types.push_back(getDebugNode(element));
    for (semir::MetadataId element : node.MetadataElements) {
      const semir::Metadata &record = Sem.Metadata.get(element);
      types.push_back(record.Kind == semir::MetadataKind::Null
                          ? nullptr
                          : getMetadata(element));
    }
    appendMetadataElements(types, node.ElementsMetadata);
    result = DebugBuilder->createSubroutineType(
        DebugBuilder->getOrCreateTypeArray(types),
        static_cast<llvm::DINode::DIFlags>(node.FlagsBits));
    break;
  }
  case semir::DebugMetadataKind::CompositeType: {
    llvm::SmallVector<llvm::Metadata *, 8> elements;
    for (semir::DebugMetadataId element : node.Elements)
      elements.push_back(getDebugNode(element));
    for (semir::MetadataId element : node.MetadataElements) {
      const semir::Metadata &record = Sem.Metadata.get(element);
      elements.push_back(record.Kind == semir::MetadataKind::Null
                             ? nullptr
                             : getMetadata(element));
    }
    appendMetadataElements(elements, node.ElementsMetadata);
    llvm::DINodeArray elementArray = DebugBuilder->getOrCreateArray(elements);
    unsigned tag = node.FromSource
                       ? node.Tag
                       : (node.Tag == 1 ? llvm::dwarf::DW_TAG_union_type
                                        : llvm::dwarf::DW_TAG_structure_type);
    if (tag == llvm::dwarf::DW_TAG_union_type) {
      result = DebugBuilder->createUnionType(
          getDebugScope(node.Scope), Sem.Names.get(node.Name),
          getDebugFile(node.File), node.Line, node.SizeInBits, node.AlignInBits,
          static_cast<llvm::DINode::DIFlags>(node.FlagsBits), elementArray,
          node.Language, {}, {});
    } else if (tag == llvm::dwarf::DW_TAG_class_type) {
      result = DebugBuilder->createClassType(
          getDebugScope(node.Scope), Sem.Names.get(node.Name),
          getDebugFile(node.File), node.Line, node.SizeInBits, node.AlignInBits,
          node.OffsetInBits, static_cast<llvm::DINode::DIFlags>(node.FlagsBits),
          getDebugType(node.Base), elementArray, node.Language, nullptr,
          nullptr, {}, {});
    } else if (tag == llvm::dwarf::DW_TAG_enumeration_type) {
      result = DebugBuilder->createEnumerationType(
          getDebugScope(node.Scope), Sem.Names.get(node.Name),
          getDebugFile(node.File), node.Line, node.SizeInBits, node.AlignInBits,
          elementArray, getDebugType(node.Base), node.Language, {}, false);
    } else if (tag == llvm::dwarf::DW_TAG_array_type) {
      result = DebugBuilder->createArrayType(
          getDebugScope(node.Scope), Sem.Names.get(node.Name),
          getDebugFile(node.File), node.Line, node.SizeInBits, node.AlignInBits,
          getDebugType(node.Base), elementArray);
    } else {
      result = DebugBuilder->createStructType(
          getDebugScope(node.Scope), Sem.Names.get(node.Name),
          getDebugFile(node.File), node.Line, node.SizeInBits, node.AlignInBits,
          static_cast<llvm::DINode::DIFlags>(node.FlagsBits),
          getDebugType(node.Base), elementArray, node.Language, nullptr, {});
    }
    break;
  }
  case semir::DebugMetadataKind::MemberType:
    result = DebugBuilder->createMemberType(
        getDebugScope(node.Scope), Sem.Names.get(node.Name),
        getDebugFile(node.File), node.Line, node.SizeInBits, node.AlignInBits,
        node.OffsetInBits, static_cast<llvm::DINode::DIFlags>(node.FlagsBits),
        getDebugType(node.Type));
    break;
  case semir::DebugMetadataKind::DerivedType: {
    unsigned tag = node.FromSource ? node.Tag : llvm::dwarf::DW_TAG_typedef;
    if (tag == llvm::dwarf::DW_TAG_typedef ||
        (!node.FromSource && node.Tag == 1))
      result = DebugBuilder->createTypedef(
          getDebugType(node.Base), Sem.Names.get(node.Name),
          getDebugFile(node.File), node.Line, getDebugScope(node.Scope),
          node.AlignInBits);
    else if (tag == llvm::dwarf::DW_TAG_pointer_type)
      result = DebugBuilder->createPointerType(
          getDebugType(node.Base), node.SizeInBits, node.AlignInBits,
          node.DwarfAddressSpace
              ? std::optional<unsigned>(node.DwarfAddressSpace)
              : std::nullopt,
          Sem.Names.get(node.Name));
    else if (tag == llvm::dwarf::DW_TAG_reference_type ||
             tag == llvm::dwarf::DW_TAG_rvalue_reference_type)
      result = DebugBuilder->createReferenceType(
          tag, getDebugType(node.Base), node.SizeInBits, node.AlignInBits,
          node.DwarfAddressSpace
              ? std::optional<unsigned>(node.DwarfAddressSpace)
              : std::nullopt);
    else if (tag == llvm::dwarf::DW_TAG_member)
      result = DebugBuilder->createMemberType(
          getDebugScope(node.Scope), Sem.Names.get(node.Name),
          getDebugFile(node.File), node.Line, node.SizeInBits, node.AlignInBits,
          node.OffsetInBits, static_cast<llvm::DINode::DIFlags>(node.FlagsBits),
          getDebugType(node.Base));
    else
      result = llvm::DIDerivedType::getDistinct(
          Context, tag, Sem.Names.get(node.Name), getDebugFile(node.File),
          node.Line, getDebugScope(node.Scope), getDebugType(node.Base),
          node.SizeInBits, node.AlignInBits, node.OffsetInBits,
          node.DwarfAddressSpace
              ? std::optional<unsigned>(node.DwarfAddressSpace)
              : std::nullopt,
          std::nullopt, static_cast<llvm::DINode::DIFlags>(node.FlagsBits),
          nullptr, nullptr);
    break;
  }
  case semir::DebugMetadataKind::Subprogram:
    result = DebugBuilder->createFunction(
        getDebugScope(node.Scope), Sem.Names.get(node.Name),
        Sem.Names.get(node.LinkageName), getDebugFile(node.File), node.Line,
        llvm::dyn_cast_or_null<llvm::DISubroutineType>(getDebugNode(node.Type)),
        node.ScopeLine ? node.ScopeLine : node.Line,
        static_cast<llvm::DINode::DIFlags>(node.FlagsBits),
        static_cast<llvm::DISubprogram::DISPFlags>(node.SubprogramFlags));
    DebugBuilder->finalizeSubprogram(llvm::cast<llvm::DISubprogram>(result));
    break;
  case semir::DebugMetadataKind::Location:
    result = llvm::DILocation::get(
        Context, node.Line, node.Column, getDebugScope(node.Scope),
        llvm::dyn_cast_or_null<llvm::DILocation>(getDebugNode(node.InlinedAt)),
        node.IsImplicitCode);
    break;
  case semir::DebugMetadataKind::LexicalBlock:
    if (node.Discriminator)
      result = DebugBuilder->createLexicalBlockFile(getDebugScope(node.Scope),
                                                    getDebugFile(node.File),
                                                    node.Discriminator);
    else
      result = DebugBuilder->createLexicalBlock(getDebugScope(node.Scope),
                                                getDebugFile(node.File),
                                                node.Line, node.Column);
    break;
  case semir::DebugMetadataKind::LocalVariable:
    if (node.ArgNumber != 0)
      result = DebugBuilder->createParameterVariable(
          getDebugScope(node.Scope), Sem.Names.get(node.Name), node.ArgNumber,
          getDebugFile(node.File), node.Line, getDebugType(node.Type), true,
          static_cast<llvm::DINode::DIFlags>(node.FlagsBits));
    else
      result = DebugBuilder->createAutoVariable(
          getDebugScope(node.Scope), Sem.Names.get(node.Name),
          getDebugFile(node.File), node.Line, getDebugType(node.Type), true,
          static_cast<llvm::DINode::DIFlags>(node.FlagsBits));
    break;
  case semir::DebugMetadataKind::Expression:
    result = llvm::DIExpression::get(Context, {});
    break;
  case semir::DebugMetadataKind::Namespace:
    result = DebugBuilder->createNameSpace(getDebugScope(node.Scope),
                                           Sem.Names.get(node.Name),
                                           (node.FlagsBits & 1) != 0);
    break;
  case semir::DebugMetadataKind::GlobalVariable:
    result = llvm::DIGlobalVariable::getDistinct(
        Context, getDebugScope(node.Scope), Sem.Names.get(node.Name),
        Sem.Names.get(node.LinkageName), getDebugFile(node.File), node.Line,
        getDebugType(node.Type), node.IsLocal, node.IsDefinition, nullptr,
        nullptr, node.AlignInBits, nullptr);
    break;
  case semir::DebugMetadataKind::GlobalVariableExpression: {
    auto *expression = llvm::dyn_cast_or_null<llvm::DIExpression>(
        node.Expr.isValid() ? getMetadata(node.Expr) : nullptr);
    result = llvm::DIGlobalVariableExpression::get(
        Context, getDebugNode(node.Var), expression);
    break;
  }
  case semir::DebugMetadataKind::Label:
    result = llvm::DILabel::get(
        Context,
        llvm::dyn_cast_or_null<llvm::DILocalScope>(getDebugScope(node.Scope)),
        Sem.Names.get(node.Name), getDebugFile(node.File), node.Line,
        node.Column, false, std::nullopt);
    break;
  }
  DebugNodes[index] = result;
  return result;
}

llvm::Value *Lowering::lowerInstruction(semir::InstId instId,
                                        llvm::IRBuilder<> &builder,
                                        semir::Function &function) {
  const semir::Inst &inst = Sem.Insts.get(instId);
  llvm::ArrayRef<semir::ValueId> operands = Sem.Insts.getOperands(instId);
  llvm::SmallVector<llvm::Value *, 8> values;
  for (semir::ValueId operand : operands)
    values.push_back(getValue(operand));
  const semir::InstExtra &extra = Sem.Insts.getExtra(instId);
  bool allowFastMathDefaults = inst.Kind != semir::Opcode::Call &&
                               inst.Kind != semir::Opcode::Invoke &&
                               inst.Kind != semir::Opcode::CallBr;
  llvm::FastMathFlags fmf =
      getFastMath(instId, function, allowFastMathDefaults);
  builder.setFastMathFlags(fmf);
  llvm::Type *type = getType(inst.Type);
  (void)function;

  auto require = [&](size_t count) -> bool {
    if (values.size() < count) {
      llvm::errs() << "pllvm: malformed SemIR instruction "
                   << semir::getOpcodeName(inst.Kind) << "\n";
      return false;
    }
    return true;
  };

  switch (inst.Kind) {
  case semir::Opcode::Ret:
    if (values.empty())
      return builder.CreateRetVoid();
    return builder.CreateRet(values[0]);
  case semir::Opcode::Br:
    if (extra.Extra0) {
      if (!require(3))
        return nullptr;
      return builder.CreateCondBr(values[0],
                                  llvm::cast<llvm::BasicBlock>(values[1]),
                                  llvm::cast<llvm::BasicBlock>(values[2]));
    }
    if (!require(1))
      return nullptr;
    return builder.CreateBr(llvm::cast<llvm::BasicBlock>(values[0]));
  case semir::Opcode::Switch: {
    if (!require(2))
      return nullptr;
    llvm::SwitchInst *switchInst = builder.CreateSwitch(
        values[0], llvm::cast<llvm::BasicBlock>(values[1]), extra.Extra0);
    for (uint32_t i = 0; i != extra.Extra0; ++i) {
      if (2 + i * 2 + 1 >= values.size())
        break;
      switchInst->addCase(llvm::cast<llvm::ConstantInt>(values[2 + i * 2]),
                          llvm::cast<llvm::BasicBlock>(values[2 + i * 2 + 1]));
    }
    return switchInst;
  }
  case semir::Opcode::Unreachable:
    return builder.CreateUnreachable();
  case semir::Opcode::IndirectBr: {
    if (values.empty())
      return nullptr;
    llvm::IndirectBrInst *branch = builder.CreateIndirectBr(
        values[0], static_cast<unsigned>(values.size() - 1));
    for (size_t i = 1; i < values.size(); ++i)
      branch->addDestination(llvm::cast<llvm::BasicBlock>(values[i]));
    return branch;
  }
  case semir::Opcode::VAArg:
    if (!require(1))
      return nullptr;
    return builder.CreateVAArg(values[0], type);
  case semir::Opcode::CatchSwitch: {
    size_t index = 0;
    llvm::Value *parent =
        extra.Extra0 ? values[index++] : llvm::ConstantTokenNone::get(Context);
    llvm::BasicBlock *unwind = nullptr;
    if (extra.Extra2)
      unwind = llvm::cast<llvm::BasicBlock>(values[index + extra.Extra1]);
    llvm::CatchSwitchInst *switchInst =
        builder.CreateCatchSwitch(parent, unwind, extra.Extra1);
    for (unsigned i = 0; i != extra.Extra1; ++i)
      switchInst->addHandler(llvm::cast<llvm::BasicBlock>(values[index + i]));
    return switchInst;
  }
  case semir::Opcode::CatchPad:
  case semir::Opcode::CleanupPad: {
    size_t index = 0;
    llvm::Value *parent =
        extra.Extra0 ? values[index++] : llvm::ConstantTokenNone::get(Context);
    llvm::SmallVector<llvm::Value *, 4> arguments(values.begin() + index,
                                                  values.end());
    if (inst.Kind == semir::Opcode::CatchPad)
      return builder.CreateCatchPad(parent, arguments);
    return builder.CreateCleanupPad(parent, arguments);
  }
  case semir::Opcode::CatchRet:
    if (!require(2))
      return nullptr;
    return builder.CreateCatchRet(llvm::cast<llvm::CatchPadInst>(values[0]),
                                  llvm::cast<llvm::BasicBlock>(values[1]));
  case semir::Opcode::CleanupRet: {
    if (values.empty())
      return nullptr;
    llvm::BasicBlock *unwind = nullptr;
    if (extra.Extra0 && values.size() > 1)
      unwind = llvm::cast<llvm::BasicBlock>(values[1]);
    return builder.CreateCleanupRet(llvm::cast<llvm::CleanupPadInst>(values[0]),
                                    unwind);
  }
  case semir::Opcode::LandingPad: {
    auto *structType = llvm::dyn_cast<llvm::StructType>(getType(inst.Type));
    if (!structType)
      return nullptr;
    llvm::LandingPadInst *landingPad =
        builder.CreateLandingPad(structType, values.size());
    landingPad->setCleanup(extra.Extra0 != 0);
    for (llvm::Value *clause : values)
      landingPad->addClause(llvm::cast<llvm::Constant>(clause));
    return landingPad;
  }
  case semir::Opcode::Resume:
    if (!require(1))
      return nullptr;
    return builder.CreateResume(values[0]);
  case semir::Opcode::Add:
    return builder.CreateAdd(values[0], values[1], "", (inst.Flags & 1) != 0,
                             (inst.Flags & 2) != 0);
  case semir::Opcode::Sub:
    return builder.CreateSub(values[0], values[1], "", (inst.Flags & 1) != 0,
                             (inst.Flags & 2) != 0);
  case semir::Opcode::Mul:
    return builder.CreateMul(values[0], values[1], "", (inst.Flags & 1) != 0,
                             (inst.Flags & 2) != 0);
  case semir::Opcode::UDiv:
    return builder.CreateUDiv(values[0], values[1], "", (inst.Flags & 4) != 0);
  case semir::Opcode::SDiv:
    return builder.CreateSDiv(values[0], values[1], "", (inst.Flags & 4) != 0);
  case semir::Opcode::URem:
    return builder.CreateURem(values[0], values[1]);
  case semir::Opcode::SRem:
    return builder.CreateSRem(values[0], values[1]);
  case semir::Opcode::Shl:
    return builder.CreateShl(values[0], values[1], "", (inst.Flags & 1) != 0,
                             (inst.Flags & 2) != 0);
  case semir::Opcode::LShr:
    return builder.CreateLShr(values[0], values[1], "", (inst.Flags & 4) != 0);
  case semir::Opcode::AShr:
    return builder.CreateAShr(values[0], values[1], "", (inst.Flags & 4) != 0);
  case semir::Opcode::And:
    return builder.CreateAnd(values[0], values[1]);
  case semir::Opcode::Or: {
    llvm::Value *result = builder.CreateOr(values[0], values[1]);
    if ((inst.Flags & (1 << 11)) && llvm::isa<llvm::BinaryOperator>(result))
      llvm::cast<llvm::PossiblyDisjointInst>(result)->setIsDisjoint(true);
    return result;
  }
  case semir::Opcode::Xor:
    return builder.CreateXor(values[0], values[1]);
  case semir::Opcode::BitExtract:
    return builder.CreateBitExtract(type, values[0], values[1]);
  case semir::Opcode::BitInsert:
    return builder.CreateBitInsert(values[0], values[1], values[2]);
  case semir::Opcode::FAdd: {
    return builder.CreateFAdd(values[0], values[1]);
  }
  case semir::Opcode::FSub: {
    return builder.CreateFSub(values[0], values[1]);
  }
  case semir::Opcode::FMul: {
    return builder.CreateFMul(values[0], values[1]);
  }
  case semir::Opcode::FDiv: {
    return builder.CreateFDiv(values[0], values[1]);
  }
  case semir::Opcode::FRem: {
    return builder.CreateFRem(values[0], values[1]);
  }
  case semir::Opcode::FNeg: {
    return builder.CreateFNeg(values[0]);
  }
  case semir::Opcode::ICmp: {
    llvm::Value *result =
        builder.CreateICmp(static_cast<llvm::CmpInst::Predicate>(getPredicate(
                               semir::Opcode::ICmp, extra.Predicate)),
                           values[0], values[1]);
    if ((inst.Flags & (1 << 12)) && llvm::isa<llvm::ICmpInst>(result))
      llvm::cast<llvm::ICmpInst>(result)->setSameSign(true);
    return result;
  }
  case semir::Opcode::FCmp: {
    return builder.CreateFCmp(
        static_cast<llvm::CmpInst::Predicate>(
            getPredicate(semir::Opcode::FCmp, extra.Predicate)),
        values[0], values[1]);
  }
  case semir::Opcode::Alloca: {
    llvm::Type *allocated = getType(semir::TypeId(extra.Extra0));
    llvm::Value *count = values.empty() ? nullptr : values[0];
    auto *pointerType = llvm::dyn_cast<llvm::PointerType>(getType(inst.Type));
    unsigned addressSpace = pointerType ? pointerType->getAddressSpace() : 0;
    llvm::AllocaInst *alloca =
        builder.CreateAlloca(allocated, addressSpace, count);
    alloca->setUsedWithInAlloca((inst.Flags & (1u << 6)) != 0);
    alloca->setSwiftError((inst.Flags & (1u << 8)) != 0);
    if (extra.Alignment)
      alloca->setAlignment(llvm::Align(extra.Alignment));
    return alloca;
  }
  case semir::Opcode::Load: {
    if (!require(1))
      return nullptr;
    llvm::LoadInst *load = builder.CreateLoad(type, values[0]);
    if (extra.Alignment)
      load->setAlignment(llvm::Align(extra.Alignment));
    load->setVolatile((inst.Flags & 16) != 0);
    if (inst.Flags & 32) {
      load->setAtomic(getAtomicOrdering(extra.Predicate));
      load->setSyncScopeID(getSyncScope(extra.Extra1));
    }
    return load;
  }
  case semir::Opcode::Store: {
    if (!require(2))
      return nullptr;
    llvm::StoreInst *store = builder.CreateStore(values[0], values[1]);
    if (extra.Alignment)
      store->setAlignment(llvm::Align(extra.Alignment));
    store->setVolatile((inst.Flags & 16) != 0);
    if (inst.Flags & 32) {
      store->setAtomic(getAtomicOrdering(extra.Predicate));
      store->setSyncScopeID(getSyncScope(extra.Extra1));
    }
    return store;
  }
  case semir::Opcode::Fence:
    return builder.CreateFence(getAtomicOrdering(extra.Predicate),
                               getSyncScope(extra.Extra1));
  case semir::Opcode::AtomicRMW: {
    if (!require(2))
      return nullptr;
    auto op = static_cast<llvm::AtomicRMWInst::BinOp>(extra.Extra0);
    return builder.CreateAtomicRMW(
        op, values[0], values[1],
        extra.Alignment ? llvm::MaybeAlign(extra.Alignment)
                        : llvm::MaybeAlign(),
        getAtomicOrdering(extra.Predicate), getSyncScope(extra.Extra1));
  }
  case semir::Opcode::CmpXchg: {
    if (!require(3))
      return nullptr;
    auto *cmpxchg = builder.CreateAtomicCmpXchg(
        values[0], values[1], values[2],
        extra.Alignment ? llvm::MaybeAlign(extra.Alignment)
                        : llvm::MaybeAlign(),
        getAtomicOrdering(extra.Predicate),
        getAtomicOrdering(static_cast<uint16_t>(extra.Extra0)),
        getSyncScope(extra.Extra2));
    cmpxchg->setWeak(extra.Extra1 != 0);
    return cmpxchg;
  }
  case semir::Opcode::GetElementPtr: {
    if (values.empty())
      return nullptr;
    llvm::Value *gep =
        builder.CreateGEP(getType(semir::TypeId(extra.Extra0)), values[0],
                          llvm::ArrayRef<llvm::Value *>(values).drop_front());
    if (auto *gepInst = llvm::dyn_cast<llvm::GetElementPtrInst>(gep)) {
      unsigned raw = 0;
      if (inst.Flags & 8)
        raw |= 1 | 2;
      if (inst.Flags & (1 << 9))
        raw |= 2;
      if (inst.Flags & 1)
        raw |= 4;
      if (raw)
        gepInst->setNoWrapFlags(llvm::GEPNoWrapFlags::fromRaw(raw));
    }
    return gep;
  }
  case semir::Opcode::Trunc: {
    llvm::Value *result = builder.CreateTrunc(values[0], type);
    auto *trunc = llvm::cast<llvm::TruncInst>(result);
    trunc->setHasNoUnsignedWrap((inst.Flags & 1) != 0);
    trunc->setHasNoSignedWrap((inst.Flags & 2) != 0);
    return result;
  }
  case semir::Opcode::ZExt: {
    llvm::Value *result = builder.CreateZExt(values[0], type);
    if ((inst.Flags & (1 << 10)) && llvm::isa<llvm::Instruction>(result))
      llvm::cast<llvm::Instruction>(result)->setNonNeg(true);
    return result;
  }
  case semir::Opcode::SExt:
    return builder.CreateSExt(values[0], type);
  case semir::Opcode::FPTrunc:
    return builder.CreateFPTrunc(values[0], type);
  case semir::Opcode::FPExt:
    return builder.CreateFPExt(values[0], type);
  case semir::Opcode::FPToUI:
    return builder.CreateFPToUI(values[0], type);
  case semir::Opcode::FPToSI:
    return builder.CreateFPToSI(values[0], type);
  case semir::Opcode::UIToFP:
    return builder.CreateUIToFP(values[0], type);
  case semir::Opcode::SIToFP:
    return builder.CreateSIToFP(values[0], type);
  case semir::Opcode::PtrToInt:
    return builder.CreatePtrToInt(values[0], type);
  case semir::Opcode::PtrToAddr:
    return builder.CreatePtrToAddr(values[0]);
  case semir::Opcode::IntToPtr:
    return builder.CreateIntToPtr(values[0], type);
  case semir::Opcode::BitCast:
    return builder.CreateBitCast(values[0], type);
  case semir::Opcode::AddrSpaceCast:
    return builder.CreateAddrSpaceCast(values[0], type);
  case semir::Opcode::Phi: {
    llvm::PHINode *phi = builder.CreatePHI(type, values.size() / 2);
    for (size_t i = 0; i + 1 < values.size(); i += 2) {
      llvm::BasicBlock *incomingBlock =
          llvm::cast<llvm::BasicBlock>(values[i + 1]);
      if (!values[i]) {
        // The incoming value is defined by a block that has not been lowered
        // yet.  LLVM requires a real value here, so use undef and patch the
        // edge after the whole function has been lowered.
        unsigned incomingIndex = phi->getNumIncomingValues();
        phi->addIncoming(llvm::UndefValue::get(type), incomingBlock);
        PendingPhiValues.push_back({phi, incomingIndex, operands[i]});
      } else {
        phi->addIncoming(values[i], incomingBlock);
      }
    }
    return phi;
  }
  case semir::Opcode::Select:
    return builder.CreateSelect(values[0], values[1], values[2]);
  case semir::Opcode::Call:
  case semir::Opcode::Invoke:
  case semir::Opcode::CallBr: {
    if (values.empty())
      return nullptr;
    llvm::Value *callee = values[0];
    if (extra.CallAddressSpace != ~0u) {
      llvm::Type *targetType =
          llvm::PointerType::get(Context, extra.CallAddressSpace);
      if (callee->getType() != targetType)
        callee = builder.CreateAddrSpaceCast(callee, targetType);
    }
    llvm::FunctionType *functionType = nullptr;
    if (auto *fn = llvm::dyn_cast<llvm::Function>(callee))
      functionType = fn->getFunctionType();
    else
      functionType = llvm::dyn_cast<llvm::FunctionType>(
          getType(semir::TypeId(extra.Extra0)));
    if (!functionType) {
      llvm::errs() << "pllvm: call has no function type\n";
      return nullptr;
    }
    unsigned argumentCount = extra.Extra1;
    if (values.size() < 1 + argumentCount) {
      llvm::errs() << "pllvm: malformed call operands\n";
      return nullptr;
    }
    llvm::ArrayRef<llvm::Value *> argumentValues(values.data() + 1,
                                                 argumentCount);
    llvm::SmallVector<llvm::OperandBundleDef, 4> bundleDefs;
    for (const semir::OperandBundle &bundle :
         Sem.Insts.getOperandBundles(instId)) {
      llvm::SmallVector<llvm::Value *, 4> inputs;
      for (semir::ValueId input : Sem.Insts.getBundleInputs(bundle))
        inputs.push_back(getValue(input));
      bundleDefs.emplace_back(Sem.Names.get(bundle.Tag).str(), inputs);
    }
    llvm::CallBase *call = nullptr;
    if (inst.Kind == semir::Opcode::Call) {
      llvm::SmallVector<llvm::Value *, 8> arguments(argumentValues.begin(),
                                                    argumentValues.end());
      call = builder.CreateCall(functionType, callee, arguments, bundleDefs);
    } else if (inst.Kind == semir::Opcode::Invoke) {
      if (values.size() < 2 + argumentCount + 1)
        return nullptr;
      auto *normal = llvm::cast<llvm::BasicBlock>(values[1 + argumentCount]);
      auto *unwind = llvm::cast<llvm::BasicBlock>(values[2 + argumentCount]);
      llvm::SmallVector<llvm::Value *, 8> arguments(argumentValues.begin(),
                                                    argumentValues.end());
      call = builder.CreateInvoke(functionType, callee, normal, unwind,
                                  arguments, bundleDefs);
    } else {
      if (values.size() < 2 + argumentCount)
        return nullptr;
      auto *defaultDest =
          llvm::cast<llvm::BasicBlock>(values[1 + argumentCount]);
      llvm::SmallVector<llvm::BasicBlock *, 4> indirectDests;
      for (size_t i = 2 + argumentCount; i < values.size(); ++i)
        indirectDests.push_back(llvm::cast<llvm::BasicBlock>(values[i]));
      llvm::SmallVector<llvm::Value *, 8> arguments(argumentValues.begin(),
                                                    argumentValues.end());
      call = builder.CreateCallBr(functionType, callee, defaultDest,
                                  indirectDests, arguments, bundleDefs);
    }
    if (extra.CallingConv != 0)
      call->setCallingConv(
          static_cast<llvm::CallingConv::ID>(extra.CallingConv));
    if (inst.Kind == semir::Opcode::Call && extra.TailCallKind != 0)
      llvm::cast<llvm::CallInst>(call)->setTailCallKind(
          static_cast<llvm::CallInst::TailCallKind>(extra.TailCallKind));
    if (llvm::isa<llvm::FPMathOperator>(call))
      call->setFastMathFlags(getFastMath(instId, function, false));
    if (auto *calleeFunction = llvm::dyn_cast<llvm::Function>(values[0])) {
      call->setAttributes(calleeFunction->getAttributes());
      call->removeFnAttr(llvm::Attribute::Speculatable);
      call->removeFnAttr(llvm::Attribute::AlwaysInline);
      call->removeFnAttr(llvm::Attribute::NoInline);
      call->removeFnAttr(llvm::Attribute::OptimizeNone);
    }
    auto isPseudoAttribute = [&](semir::AttributeId id) {
      llvm::StringRef name = Sem.Names.get(Sem.Attributes.get(id).Name);
      return name == "may_unwind" || name == "maybe_undef" ||
             name == "no_default_attributes";
    };
    bool siteMayUnwind = false;
    for (semir::AttributeId id : Sem.Insts.getAttributes(instId))
      if (Sem.Names.get(Sem.Attributes.get(id).Name) == "may_unwind")
        siteMayUnwind = true;
    if (siteMayUnwind || inst.Kind == semir::Opcode::Invoke)
      call->removeFnAttr(llvm::Attribute::NoUnwind);
    if (Options.DefaultNounwind && inst.Kind == semir::Opcode::Call &&
        !siteMayUnwind && !call->hasFnAttr(llvm::Attribute::NoUnwind)) {
      if (auto *calleeFunction = llvm::dyn_cast<llvm::Function>(values[0])) {
        if (calleeFunction->hasFnAttribute(llvm::Attribute::NoUnwind))
          call->addFnAttr(llvm::Attribute::NoUnwind);
      } else {
        call->addFnAttr(llvm::Attribute::NoUnwind);
      }
    }
    llvm::ArrayRef<semir::AttributeId> callAttributes =
        Sem.Insts.getAttributes(instId);
    for (semir::AttributeId id : callAttributes) {
      if (isPseudoAttribute(id))
        continue;
      llvm::Attribute attribute = getAttribute(id);
      if (attribute.isValid())
        call->addFnAttr(attribute);
    }
    for (semir::AttributeId id : Sem.Insts.getReturnAttributes(instId)) {
      if (isPseudoAttribute(id))
        continue;
      llvm::Attribute attribute = getAttribute(id);
      if (attribute.isValid())
        call->addRetAttr(attribute);
    }
    for (size_t i = 0; i != argumentCount; ++i)
      for (semir::AttributeId id : Sem.Insts.getArgumentAttributes(instId, i)) {
        if (isPseudoAttribute(id))
          continue;
        llvm::Attribute attribute = getAttribute(id);
        if (attribute.isValid())
          call->addParamAttr(i, attribute);
      }
    return call;
  }
  case semir::Opcode::ExtractElement:
    return builder.CreateExtractElement(values[0], values[1]);
  case semir::Opcode::InsertElement:
    return builder.CreateInsertElement(values[0], values[1], values[2]);
  case semir::Opcode::ShuffleVector:
    return builder.CreateShuffleVector(values[0], values[1], values[2]);
  case semir::Opcode::ExtractValue: {
    unsigned inlineIndex = extra.Extra0;
    llvm::ArrayRef<unsigned> indices = Sem.Insts.getIndices(instId);
    if (indices.empty())
      indices = llvm::ArrayRef<unsigned>(&inlineIndex, 1);
    return builder.CreateExtractValue(values[0], indices);
  }
  case semir::Opcode::InsertValue: {
    unsigned inlineIndex = extra.Extra0;
    llvm::ArrayRef<unsigned> indices = Sem.Insts.getIndices(instId);
    if (indices.empty())
      indices = llvm::ArrayRef<unsigned>(&inlineIndex, 1);
    return builder.CreateInsertValue(values[0], values[1], indices);
  }
  case semir::Opcode::Freeze:
    return builder.CreateFreeze(values[0]);
  case semir::Opcode::DsoLocalEquivalent:
  case semir::Opcode::NoCFI:
  case semir::Opcode::PtrAuth:
    llvm_unreachable("constant-expression opcode cannot be an instruction");
  }
  llvm_unreachable("lowering does not support an accepted instruction");
}

void Lowering::lowerBlock(semir::Function &function, semir::BlockId blockId,
                          llvm::Function *llvmFn) {
  semir::Block &block = Sem.Blocks.get(blockId);
  llvm::BasicBlock *llvmBlock = getBlock(blockId);
  if (!llvmBlock)
    return;
  llvm::IRBuilder<> builder(llvmBlock);
  for (semir::InstId instId : block.Insts) {
    llvm::Value *value = lowerInstruction(instId, builder, function);
    const semir::Inst &inst = Sem.Insts.get(instId);
    if (value) {
      if (auto *loweredInstruction = llvm::dyn_cast<llvm::Instruction>(value)) {
        if (DebugBuilder) {
          auto locationIt = instId.getRawEncoding() < Sem.InstDebugLocs.size()
                                ? Sem.InstDebugLocs[instId.getRawEncoding()]
                                : semir::DebugLocation();
          llvm::DISubprogram *subprogram = Subprograms.lookup(llvmFn);
          if (instId.getRawEncoding() < Sem.Insts.size()) {
            uint32_t debugLocation = Sem.Insts.getExtra(instId).DebugLocation;
            if (debugLocation != ~0u) {
              if (auto *location = llvm::dyn_cast_or_null<llvm::DILocation>(
                      getDebugNode(semir::DebugMetadataId(debugLocation))))
                loweredInstruction->setDebugLoc(location);
            } else if (subprogram) {
              unsigned line = locationIt.Line;
              if (line == 0)
                line = subprogram->getLine();
              if (line == 0)
                line = 1;
              loweredInstruction->setDebugLoc(llvm::DILocation::get(
                  Context, line, locationIt.Column ? locationIt.Column : 1,
                  subprogram));
            }
          }
        }
        for (const semir::MetadataAttachment &attachment :
             Sem.Insts.getMetadataAttachments(instId)) {
          if (auto *metadata = llvm::dyn_cast_or_null<llvm::MDNode>(
                  getMetadata(attachment.ID)))
            loweredInstruction->setMetadata(Sem.Names.get(attachment.Kind),
                                            metadata);
        }
      }
    }
    if (value && inst.Type.isValid() &&
        Sem.Types.get(inst.Type).Kind != semir::TypeKind::Void) {
      // Both the result value and any resolved forward-reference placeholders
      // point at this instruction, so update every alias.
      auto resultIt = InstructionResultValues.find(instId.getRawEncoding());
      if (resultIt != InstructionResultValues.end())
        for (semir::ValueId result : resultIt->second)
          Values[result.getRawEncoding()] = value;
    }
  }
  (void)function;
  (void)llvmFn;
}

void Lowering::lowerFunction(semir::FunctionId id) {
  semir::Function &function = Sem.Functions[id.getRawEncoding()];
  llvm::Function *llvmFn = Functions[id.getRawEncoding()];
  if (!llvmFn)
    return;
  llvmFn->setLinkage(
      static_cast<llvm::GlobalValue::LinkageTypes>(function.Link));
  llvmFn->setVisibility(
      static_cast<llvm::GlobalValue::VisibilityTypes>(function.Vis));
  llvmFn->setCallingConv(static_cast<llvm::CallingConv::ID>(function.CC));
  llvmFn->setDLLStorageClass(
      static_cast<llvm::GlobalValue::DLLStorageClassTypes>(
          function.DLLStorage));
  llvmFn->setDSOLocal(function.DsoLocal ||
                      function.Link == semir::Linkage::Internal ||
                      function.Link == semir::Linkage::Private ||
                      function.Vis != semir::Visibility::Default);
  llvmFn->setUnnamedAddr(
      function.UnnamedAddr == 1   ? llvm::GlobalValue::UnnamedAddr::Global
      : function.UnnamedAddr == 2 ? llvm::GlobalValue::UnnamedAddr::Local
                                  : llvm::GlobalValue::UnnamedAddr::None);
  for (const semir::MetadataAttachment &attachment :
       function.MetadataAttachments)
    if (auto *metadata =
            llvm::dyn_cast_or_null<llvm::MDNode>(getMetadata(attachment.ID)))
      llvmFn->setMetadata(Sem.Names.get(attachment.Kind), metadata);
  applyAttributes(function, llvmFn);
  if (function.Section.isValid())
    llvmFn->setSection(Sem.Names.get(function.Section));
  if (function.Partition.isValid())
    llvmFn->setPartition(Sem.Names.get(function.Partition));
  if (function.GC.isValid())
    llvmFn->setGC(Sem.Names.get(function.GC).str());
  if (function.PrefixData.isValid())
    llvmFn->setPrefixData(getConstant(function.PrefixData));
  if (function.PrologueData.isValid())
    llvmFn->setPrologueData(getConstant(function.PrologueData));
  if (function.Personality.isValid()) {
    llvm::StringRef personality = Sem.Names.get(function.Personality);
    for (size_t index = 0; index != Sem.Functions.size(); ++index)
      if (Sem.Names.get(Sem.Functions[index].Name) == personality) {
        llvmFn->setPersonalityFn(
            getFunction(semir::FunctionId(static_cast<uint32_t>(index))));
        break;
      }
  }
  if (function.TargetCpu.isValid())
    llvmFn->addFnAttr("target-cpu", Sem.Names.get(function.TargetCpu));
  if (function.TargetFeatures.isValid())
    llvmFn->addFnAttr("target-features",
                      Sem.Names.get(function.TargetFeatures));
  if (function.TuneCpu.isValid())
    llvmFn->addFnAttr("tune-cpu", Sem.Names.get(function.TuneCpu));
  if (function.Comdat.isValid()) {
    auto it = Comdats.find(Sem.Names.get(function.Comdat));
    if (it != Comdats.end())
      llvmFn->setComdat(it->second);
  }
  if (function.IsDeclaration)
    return;

  llvm::DISubprogram *Subprogram = nullptr;
  if (DebugBuilder) {
    for (const semir::MetadataAttachment &attachment :
         function.MetadataAttachments) {
      if (Sem.Names.get(attachment.Kind) != "dbg")
        continue;
      const semir::Metadata &record = Sem.Metadata.get(attachment.ID);
      if (record.Kind != semir::MetadataKind::Debug)
        continue;
      const semir::DebugMetadata &node =
          Sem.DebugMetadata.get(semir::DebugMetadataId(record.Data0));
      if (node.Kind == semir::DebugMetadataKind::Subprogram)
        Subprogram = llvm::dyn_cast_or_null<llvm::DISubprogram>(
            getDebugNode(semir::DebugMetadataId(record.Data0)));
    }
    if (function.DebugSubprogram.isValid() && !Subprogram)
      Subprogram = llvm::dyn_cast_or_null<llvm::DISubprogram>(
          getDebugNode(function.DebugSubprogram));
    if (!Subprogram) {
      llvm::DISubroutineType *subroutineType =
          DebugBuilder->createSubroutineType(
              DebugBuilder->getOrCreateTypeArray({}));
      unsigned line = function.DebugLine ? function.DebugLine : 1;
      Subprogram = DebugBuilder->createFunction(
          DebugFile, Sem.Names.get(function.Name), Sem.Names.get(function.Name),
          DebugFile, line, subroutineType, line, llvm::DINode::FlagZero,
          llvm::DISubprogram::SPFlagDefinition);
    }
    llvmFn->setSubprogram(Subprogram);
    Subprograms[llvmFn] = Subprogram;
  }

  PendingPhiValues.clear();
  Blocks.resize(Sem.Blocks.size(), nullptr);
  for (semir::BlockId blockId : function.Blocks) {
    semir::Block &block = Sem.Blocks.get(blockId);
    llvm::BasicBlock *llvmBlock =
        llvm::BasicBlock::Create(Context, Sem.Names.get(block.Name), llvmFn);
    Blocks[blockId.getRawEncoding()] = llvmBlock;
  }
  for (size_t i = 0; i != function.Params.size(); ++i) {
    if (i < llvmFn->arg_size()) {
      Values.resize(Sem.Values.size(), nullptr);
      Values[function.Params[i].getRawEncoding()] = llvmFn->getArg(i);
      if (i < function.ParamNames.size() && function.ParamNames[i].isValid())
        llvmFn->getArg(i)->setName(Sem.Names.get(function.ParamNames[i]));
    }
  }
  for (semir::BlockId blockId : function.Blocks)
    lowerBlock(function, blockId, llvmFn);
  for (const PendingPhiValue &pending : PendingPhiValues) {
    llvm::Value *incoming = getValue(pending.Value);
    if (!incoming)
      incoming = llvm::UndefValue::get(pending.Phi->getType());
    pending.Phi->setIncomingValue(pending.Index, incoming);
  }
  PendingPhiValues.clear();
}

llvm::Expected<std::unique_ptr<llvm::Module>> Lowering::run() {
  if (!Options.TargetTriple.empty())
    Out->setTargetTriple(llvm::Triple(Options.TargetTriple));
  if (!Options.DataLayout.empty())
    Out->setDataLayout(Options.DataLayout);
  if (!Options.ModuleName.empty())
    Out->setModuleIdentifier(Options.ModuleName);
  if (!Options.SourceFilename.empty())
    Out->setSourceFileName(Options.SourceFilename);

  Types.resize(Sem.Types.size(), nullptr);
  Values.resize(Sem.Values.size(), nullptr);
  Constants.resize(Sem.Constants.size(), nullptr);
  for (size_t i = 0; i != Sem.Values.size(); ++i) {
    const semir::Value &value = Sem.Values.get(semir::ValueId(i));
    if (value.Kind == semir::ValueKind::Instruction)
      InstructionResultValues[value.Data].push_back(semir::ValueId(i));
  }
  for (size_t i = 0; i != Sem.Types.size(); ++i)
    (void)getType(semir::TypeId(static_cast<uint32_t>(i)));
  if (PendingError)
    return std::move(PendingError);

  if (Options.DebugInfo || Options.DebugLineTablesOnly ||
      !Sem.DebugMetadata.empty()) {
    DebugBuilder = std::make_unique<llvm::DIBuilder>(*Out);
    llvm::StringRef filename = Sem.SourceFilename;
    if (filename.empty())
      filename = "pllvm";
    llvm::StringRef directory = ".";
    size_t slash = filename.rfind('/');
    if (slash != llvm::StringRef::npos) {
      directory = filename.take_front(slash);
      filename = filename.drop_front(slash + 1);
    }
    if (!Options.DebugCompilationDir.empty())
      directory = Options.DebugCompilationDir;
    for (size_t i = 0; i != Sem.DebugMetadata.size(); ++i) {
      auto id = semir::DebugMetadataId(static_cast<uint32_t>(i));
      if (Sem.DebugMetadata.get(id).Kind !=
          semir::DebugMetadataKind::CompileUnit)
        continue;
      CompileUnit =
          llvm::dyn_cast_or_null<llvm::DICompileUnit>(getDebugNode(id));
      if (CompileUnit)
        DebugFile = CompileUnit->getFile();
      break;
    }
    if (!DebugFile)
      DebugFile = DebugBuilder->createFile(filename, directory);
    if (!CompileUnit)
      CompileUnit = DebugBuilder->createCompileUnit(
          llvm::DISourceLanguageName(llvm::dwarf::DW_LANG_C_plus_plus_14),
          DebugFile, "pllvm", false, "", 0,
          Options.SplitDwarf ? Options.SplitDwarfFile : llvm::StringRef(),
          Options.DebugLineTablesOnly ? llvm::DICompileUnit::LineTablesOnly
                                      : llvm::DICompileUnit::FullDebug,
          0, !Options.SplitDwarf, false,
          Options.DebugPubnames
              ? llvm::DICompileUnit::DebugNameTableKind::GNU
              : llvm::DICompileUnit::DebugNameTableKind::Default);
  }

  // Functions first so calls and function constants resolve.
  Functions.resize(Sem.Functions.size(), nullptr);
  for (size_t i = 0; i != Sem.Functions.size(); ++i) {
    semir::Function &function = Sem.Functions[i];
    if (function.IsPlaceholder)
      continue;
    llvm::Type *type = getType(function.Type);
    auto *functionType = llvm::dyn_cast<llvm::FunctionType>(type);
    if (!functionType)
      return llvm::createStringError(
          llvm::inconvertibleErrorCode(),
          "function '%s' has a non-function type",
          Sem.Names.get(function.Name).str().c_str());
    llvm::Function *llvmFn = llvm::Function::Create(
        functionType, toLLVMLinkage(function.Link), function.AddressSpace,
        Sem.Names.get(function.Name), Out.get());
    Functions[i] = llvmFn;
  }

  // Comdats.
  for (const semir::Comdat &comdat : Sem.Comdats) {
    llvm::Comdat *llvmComdat =
        Out->getOrInsertComdat(Sem.Names.get(comdat.Name));
    llvm::StringRef kind = Sem.Names.get(comdat.Kind);
    if (kind == "exactmatch")
      llvmComdat->setSelectionKind(llvm::Comdat::ExactMatch);
    else if (kind == "largest")
      llvmComdat->setSelectionKind(llvm::Comdat::Largest);
    else if (kind == "nodeduplicate")
      llvmComdat->setSelectionKind(llvm::Comdat::NoDeduplicate);
    else if (kind == "samesize")
      llvmComdat->setSelectionKind(llvm::Comdat::SameSize);
    Comdats[Sem.Names.get(comdat.Name)] = llvmComdat;
  }

  // Globals.
  Globals.resize(Sem.Globals.size(), nullptr);
  for (size_t i = 0; i != Sem.Globals.size(); ++i) {
    semir::Global &global = Sem.Globals[i];
    llvm::Type *type = getType(global.Type);
    auto *variable = new llvm::GlobalVariable(
        *Out, type, global.IsConstant, toLLVMLinkage(global.Link), nullptr,
        Sem.Names.get(global.Name), nullptr,
        global.IsThreadLocal ? toLLVMTLSModel(global.TLS)
                             : llvm::GlobalVariable::NotThreadLocal,
        global.AddressSpace);
    variable->setVisibility(toLLVMVisibility(global.Vis));
    variable->setDLLStorageClass(
        static_cast<llvm::GlobalValue::DLLStorageClassTypes>(
            global.DLLStorage));
    variable->setDSOLocal(global.DsoLocal ||
                          global.Link == semir::Linkage::Internal ||
                          global.Link == semir::Linkage::Private ||
                          global.Vis != semir::Visibility::Default);
    variable->setExternallyInitialized(global.ExternallyInitialized);
    variable->setUnnamedAddr(
        global.UnnamedAddr == 1   ? llvm::GlobalValue::UnnamedAddr::Global
        : global.UnnamedAddr == 2 ? llvm::GlobalValue::UnnamedAddr::Local
                                  : llvm::GlobalValue::UnnamedAddr::None);
    for (const semir::MetadataAttachment &attachment :
         global.MetadataAttachments)
      if (auto *metadata =
              llvm::dyn_cast_or_null<llvm::MDNode>(getMetadata(attachment.ID)))
        variable->setMetadata(Sem.Names.get(attachment.Kind), metadata);
    if (!global.Attributes.empty()) {
      llvm::AttributeSet set = getAttributeSet(global.Attributes);
      variable->setAttributes(set);
    }
    if (global.Alignment)
      variable->setAlignment(llvm::Align(global.Alignment));
    if (global.Section.isValid())
      variable->setSection(Sem.Names.get(global.Section));
    if (global.Partition.isValid())
      variable->setPartition(Sem.Names.get(global.Partition));
    if (global.Comdat.isValid()) {
      auto it = Comdats.find(Sem.Names.get(global.Comdat));
      if (it != Comdats.end())
        variable->setComdat(it->second);
    }
    Globals[i] = variable;
  }

  // Aliases before function bodies so source-level references resolve.
  Aliases.resize(Sem.Aliases.size(), nullptr);
  for (size_t i = 0; i != Sem.Aliases.size(); ++i) {
    const semir::Alias &alias = Sem.Aliases[i];
    llvm::Value *value = getValue(alias.Aliasee);
    if (alias.IsIFunc) {
      if (auto *resolver = llvm::dyn_cast_or_null<llvm::Constant>(value)) {
        llvm::GlobalIFunc *created = llvm::GlobalIFunc::create(
            getType(alias.Type), 0, toLLVMLinkage(alias.Link),
            Sem.Names.get(alias.Name), resolver, Out.get());
        created->setVisibility(toLLVMVisibility(alias.Vis));
        created->setDLLStorageClass(
            static_cast<llvm::GlobalValue::DLLStorageClassTypes>(
                alias.DLLStorage));
        created->setDSOLocal(alias.DsoLocal);
        if (alias.IsThreadLocal)
          created->setThreadLocalMode(toLLVMTLSModel(alias.TLS));
        if (alias.Partition.isValid())
          created->setPartition(Sem.Names.get(alias.Partition));
        for (const semir::MetadataAttachment &attachment :
             alias.MetadataAttachments)
          if (auto *metadata = llvm::dyn_cast_or_null<llvm::MDNode>(
                  getMetadata(attachment.ID)))
            created->setMetadata(Sem.Names.get(attachment.Kind), metadata);
        Aliases[i] = created;
      }
      continue;
    }
    if (auto *globalValue = llvm::dyn_cast_or_null<llvm::GlobalValue>(value)) {
      llvm::GlobalAlias *created = llvm::GlobalAlias::create(
          getType(alias.Type), 0, toLLVMLinkage(alias.Link),
          Sem.Names.get(alias.Name), globalValue, Out.get());
      created->setVisibility(toLLVMVisibility(alias.Vis));
      created->setDLLStorageClass(
          static_cast<llvm::GlobalValue::DLLStorageClassTypes>(
              alias.DLLStorage));
      created->setDSOLocal(alias.DsoLocal ||
                           alias.Link == semir::Linkage::Internal ||
                           alias.Link == semir::Linkage::Private ||
                           alias.Vis != semir::Visibility::Default);
      if (alias.IsThreadLocal)
        created->setThreadLocalMode(toLLVMTLSModel(alias.TLS));
      if (alias.Partition.isValid())
        created->setPartition(Sem.Names.get(alias.Partition));
      created->setUnnamedAddr(
          alias.UnnamedAddr == 1   ? llvm::GlobalValue::UnnamedAddr::Global
          : alias.UnnamedAddr == 2 ? llvm::GlobalValue::UnnamedAddr::Local
                                   : llvm::GlobalValue::UnnamedAddr::None);
      Aliases[i] = created;
    }
  }

  // Function bodies before global initializers so blockaddress constants can
  // refer to blocks.
  for (size_t i = 0; i != Sem.Functions.size(); ++i)
    if (!Sem.Functions[i].IsPlaceholder)
      lowerFunction(semir::FunctionId(i));

  for (size_t i = 0; i != Sem.Globals.size(); ++i) {
    semir::Global &global = Sem.Globals[i];
    if (global.IsDeclaration)
      continue;
    Globals[i]->setInitializer(getConstant(global.Init));
  }

  for (const semir::NameId assembly : Sem.ModuleAsm)
    Out->appendModuleInlineAsm(Sem.Names.get(assembly));

  for (size_t i = 0; i != Sem.Metadata.size(); ++i) {
    const semir::Metadata &node =
        Sem.Metadata.get(semir::MetadataId(static_cast<uint32_t>(i)));
    if (node.Kind != semir::MetadataKind::Named)
      continue;
    llvm::StringRef name = Sem.Names.get(node.Name);
    if (DebugBuilder && name == "llvm.dbg.cu")
      continue;
    llvm::NamedMDNode *named = Out->getOrInsertNamedMetadata(name);
    for (semir::MetadataId operand : node.Operands)
      if (llvm::Metadata *metadata = getMetadata(operand))
        if (auto *tuple = llvm::dyn_cast<llvm::MDNode>(metadata))
          named->addOperand(tuple);
  }

  for (const semir::Module::ModuleFlag &flag : Sem.ModuleFlags) {
    if (llvm::Metadata *metadata = getMetadata(flag.Metadata))
      Out->addModuleFlag(
          static_cast<llvm::Module::ModFlagBehavior>(flag.Behavior),
          Sem.Names.get(flag.Name), metadata);
  }

  if (DebugBuilder) {
    if (!hasModuleFlag(*Out, "Dwarf Version"))
      Out->addModuleFlag(llvm::Module::Max, "Dwarf Version",
                         Options.DwarfVersion);
    if (!hasModuleFlag(*Out, "Debug Info Version"))
      Out->addModuleFlag(llvm::Module::Warning, "Debug Info Version",
                         llvm::DEBUG_METADATA_VERSION);
    llvm::Triple triple(Options.TargetTriple);
    if ((Options.DebugCodeView || triple.isOSWindows()) &&
        !hasModuleFlag(*Out, "CodeView"))
      Out->addModuleFlag(llvm::Module::Warning, "CodeView", 1);
    DebugBuilder->finalize();
  }

  std::string error;
  llvm::raw_string_ostream stream(error);
  if (llvm::verifyModule(*Out, &stream)) {
    stream.flush();
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "module verification failed: %s",
                                   error.c_str());
  }
  return std::move(Out);
}

} // namespace

llvm::Expected<std::unique_ptr<llvm::Module>>
lowerToLLVM(semir::Module &module, llvm::LLVMContext &context,
            const LoweringOptions &options) {
  std::unique_ptr<llvm::Module> output =
      std::make_unique<llvm::Module>("pllvm", context);
  Lowering lowering(module, context, options, std::move(output));
  return lowering.run();
}

} // namespace pllvm
