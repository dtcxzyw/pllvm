// SPDX-License-Identifier: Apache-2.0
#include "pllvm/IR/Builder.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/ConstantFold.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DIBuilder.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalAlias.h"
#include "llvm/IR/GlobalIFunc.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/raw_ostream.h"

#include <cstring>

namespace pllvm::builder {

namespace {
thread_local std::string PendingJITError;

constexpr uint32_t kindOf(Handle handle) {
  return static_cast<uint32_t>(handle >> 32);
}
constexpr uint32_t slotOf(Handle handle) {
  return static_cast<uint32_t>(handle & 0xffffffffu) - 1;
}

Handle makeHandle(ObjectKind kind, uint32_t index) {
  return (static_cast<uint64_t>(kind) << 32) | (index + 1);
}

template <typename T>
T *lookup(llvm::SmallVectorImpl<T *> &objects, Handle handle, ObjectKind kind) {
  if (handle == InvalidHandle || kindOf(handle) != static_cast<uint32_t>(kind))
    return nullptr;
  uint32_t index = slotOf(handle);
  if (index >= objects.size())
    return nullptr;
  return objects[index];
}

thread_local Builder *CurrentBuilder = nullptr;

bool validLinkage(unsigned linkage) {
  return linkage <= llvm::GlobalValue::CommonLinkage;
}

bool validVisibility(unsigned visibility) {
  return visibility <= llvm::GlobalValue::ProtectedVisibility;
}

bool validDLLStorage(unsigned storage) {
  return storage <= llvm::GlobalValue::DLLExportStorageClass;
}

bool validUnnamedAddr(unsigned kind) { return kind <= 2; }

uint64_t copyString(llvm::StringRef text, char *buffer, size_t capacity);

} // namespace

struct Builder::Impl {
  llvm::SmallVector<llvm::Type *, 0> Types;
  llvm::SmallVector<llvm::Function *, 0> Functions;
  llvm::SmallVector<llvm::GlobalVariable *, 0> Globals;
  llvm::SmallVector<llvm::BasicBlock *, 0> Blocks;
  llvm::SmallVector<llvm::Value *, 0> Values;
  llvm::SmallVector<llvm::Attribute, 0> Attributes;
  llvm::SmallVector<llvm::Metadata *, 0> Metadata;
  llvm::SmallVector<llvm::NamedMDNode *, 0> NamedMetadata;
  llvm::Instruction *LastInstruction = nullptr;
  std::string Error;
  llvm::DenseMap<const llvm::Function *, unsigned> ParameterCounts;

  template <typename T>
  T *get(llvm::SmallVectorImpl<T *> &objects, Handle handle, ObjectKind kind) {
    return lookup(objects, handle, kind);
  }

  void setError(llvm::StringRef message) { Error = message.str(); }

  llvm::Value *value(Handle handle) {
    llvm::Value *value = get(Values, handle, ObjectKind::Value);
    if (!value && kindOf(handle) == static_cast<uint32_t>(ObjectKind::Function))
      value = get(Functions, handle, ObjectKind::Function);
    if (!value && kindOf(handle) == static_cast<uint32_t>(ObjectKind::Block))
      value = get(Blocks, handle, ObjectKind::Block);
    if (!value && kindOf(handle) == static_cast<uint32_t>(ObjectKind::Global))
      value = get(Globals, handle, ObjectKind::Global);
    return value;
  }

  llvm::BasicBlock *block(Handle handle) {
    return get(Blocks, handle, ObjectKind::Block);
  }

  Handle addValue(llvm::Value *value) {
    if (!value)
      return InvalidHandle;
    Values.push_back(value);
    return makeHandle(ObjectKind::Value,
                      static_cast<uint32_t>(Values.size() - 1));
  }

  Handle addMetadata(llvm::Metadata *metadata) {
    if (!metadata)
      return InvalidHandle;
    for (size_t i = 0; i != Metadata.size(); ++i)
      if (Metadata[i] == metadata)
        return makeHandle(ObjectKind::Metadata, static_cast<uint32_t>(i));
    Metadata.push_back(metadata);
    return makeHandle(ObjectKind::Metadata,
                      static_cast<uint32_t>(Metadata.size() - 1));
  }
};

namespace {

void applyInstructionFacts(llvm::Module &module, llvm::Instruction *inst,
                           const InstructionFacts &facts) {
  if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(inst)) {
    if (facts.Flags & 1)
      binary->setHasNoUnsignedWrap(true);
    if (facts.Flags & 2)
      binary->setHasNoSignedWrap(true);
    if (facts.Flags & 4)
      binary->setIsExact(true);
  }
  if (auto *disjoint = llvm::dyn_cast<llvm::PossiblyDisjointInst>(inst)) {
    if (facts.Flags & (1u << 11))
      disjoint->setIsDisjoint(true);
  }
  if (facts.Flags & (1u << 10))
    inst->setNonNeg(true);
  if (auto *compare = llvm::dyn_cast<llvm::ICmpInst>(inst)) {
    compare->setPredicate(
        static_cast<llvm::CmpInst::Predicate>(facts.Predicate));
    if (facts.Flags & (1u << 12))
      compare->setSameSign(true);
  } else if (auto *compare = llvm::dyn_cast<llvm::FCmpInst>(inst)) {
    compare->setPredicate(
        static_cast<llvm::CmpInst::Predicate>(facts.Predicate));
  }
  llvm::FastMathFlags fastMath;
  if (facts.FastMathFlags & 1)
    fastMath.setAllowReassoc(true);
  if (facts.FastMathFlags & (1 << 1))
    fastMath.setNoNaNs(true);
  if (facts.FastMathFlags & (1 << 2))
    fastMath.setNoInfs(true);
  if (facts.FastMathFlags & (1 << 3))
    fastMath.setNoSignedZeros(true);
  if (facts.FastMathFlags & (1 << 4))
    fastMath.setAllowReciprocal(true);
  if (facts.FastMathFlags & (1 << 5))
    fastMath.setAllowContract(true);
  if (facts.FastMathFlags & (1 << 6))
    fastMath.setApproxFunc(true);
  if (llvm::isa<llvm::FPMathOperator>(inst))
    inst->setFastMathFlags(fastMath);
  if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(inst)) {
    unsigned raw = 0;
    if (facts.Flags & 8)
      raw |= 1 | 2;
    if (facts.Flags & (1 << 9))
      raw |= 2;
    if (facts.Flags & 1)
      raw |= 4;
    if (raw)
      gep->setNoWrapFlags(llvm::GEPNoWrapFlags::fromRaw(raw));
  }
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(inst)) {
    if (facts.Alignment)
      load->setAlignment(llvm::Align(facts.Alignment));
    load->setVolatile((facts.Flags & 16) != 0);
    if (facts.Flags & 32)
      load->setAtomic(static_cast<llvm::AtomicOrdering>(facts.Predicate),
                      facts.SyncScope == ~0u ? llvm::SyncScope::System
                                             : facts.SyncScope);
  }
  if (auto *store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
    if (facts.Alignment)
      store->setAlignment(llvm::Align(facts.Alignment));
    store->setVolatile((facts.Flags & 16) != 0);
    if (facts.Flags & 32)
      store->setAtomic(static_cast<llvm::AtomicOrdering>(facts.Predicate),
                       facts.SyncScope == ~0u ? llvm::SyncScope::System
                                              : facts.SyncScope);
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
    call->setCallingConv(static_cast<llvm::CallingConv::ID>(facts.CallingConv));
    if (auto *callInst = llvm::dyn_cast<llvm::CallInst>(inst))
      callInst->setTailCallKind(
          static_cast<llvm::CallInst::TailCallKind>(facts.TailCallKind));
    if (facts.AddressSpace != ~0u) {
      auto *callee = call->getCalledOperand();
      llvm::Type *target =
          llvm::PointerType::get(module.getContext(), facts.AddressSpace);
      if (callee->getType() != target) {
        llvm::IRBuilder<> builder(call);
        call->setCalledOperand(builder.CreateAddrSpaceCast(callee, target));
      }
    }
  }
  if (auto *atomic = llvm::dyn_cast<llvm::AtomicRMWInst>(inst)) {
    if (facts.Alignment)
      atomic->setAlignment(llvm::Align(facts.Alignment));
    atomic->setOrdering(static_cast<llvm::AtomicOrdering>(facts.Predicate));
    if (facts.SyncScope != ~0u)
      atomic->setSyncScopeID(facts.SyncScope);
  }
  if (auto *cmpxchg = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(inst)) {
    if (facts.Alignment)
      cmpxchg->setAlignment(llvm::Align(facts.Alignment));
    cmpxchg->setSuccessOrdering(
        static_cast<llvm::AtomicOrdering>(facts.Predicate));
    cmpxchg->setFailureOrdering(
        static_cast<llvm::AtomicOrdering>(facts.Extra0));
    if (facts.SyncScope != ~0u)
      cmpxchg->setSyncScopeID(facts.SyncScope);
  }
}

llvm::CmpInst::Predicate decodeICmpPredicate(unsigned predicate) {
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

llvm::CmpInst::Predicate decodeFCmpPredicate(unsigned predicate) {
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

bool isIntegerLike(llvm::Type *type) {
  return type && (type->isIntegerTy() ||
                  (type->isVectorTy() && llvm::cast<llvm::VectorType>(type)
                                             ->getElementType()
                                             ->isIntegerTy()));
}

bool isFloatLike(llvm::Type *type) {
  return type && (type->isFloatingPointTy() ||
                  (type->isVectorTy() && llvm::cast<llvm::VectorType>(type)
                                             ->getElementType()
                                             ->isFloatingPointTy()));
}

bool isConditionType(llvm::Type *type) {
  if (!type)
    return false;
  if (type->isIntegerTy(1))
    return true;
  return type->isVectorTy() &&
         llvm::cast<llvm::VectorType>(type)->getElementType()->isIntegerTy(1);
}

bool validateCallArguments(llvm::FunctionType *functionType,
                           llvm::ArrayRef<llvm::Value *> arguments,
                           std::string &error) {
  if (!functionType) {
    error = "callee does not have a function type";
    return false;
  }
  if (!functionType->isVarArg() &&
      arguments.size() != functionType->getNumParams()) {
    error = "call argument count does not match the function type";
    return false;
  }
  size_t fixed = functionType->getNumParams();
  for (size_t i = 0; i != arguments.size() && i < fixed; ++i) {
    if (arguments[i]->getType() != functionType->getParamType(i)) {
      error = "call argument " + std::to_string(i) +
              " does not match the function type";
      return false;
    }
  }
  return true;
}

bool validateInstructionOperands(unsigned opcode,
                                 llvm::ArrayRef<llvm::Value *> values,
                                 llvm::Type *resultType,
                                 llvm::BasicBlock *block, std::string &error) {
  auto fail = [&](const llvm::Twine &message) {
    error = ("invalid operand for '" +
             llvm::StringRef(llvm::Instruction::getOpcodeName(opcode)) +
             "': " + message)
                .str();
    return false;
  };
  auto require = [&](size_t count) {
    if (values.size() != count)
      return fail("expected " + llvm::Twine(count) + " operands, got " +
                  llvm::Twine(values.size()));
    return true;
  };
  switch (opcode) {
  case llvm::Instruction::Add:
  case llvm::Instruction::Sub:
  case llvm::Instruction::Mul:
  case llvm::Instruction::UDiv:
  case llvm::Instruction::SDiv:
  case llvm::Instruction::URem:
  case llvm::Instruction::SRem:
  case llvm::Instruction::And:
  case llvm::Instruction::Or:
  case llvm::Instruction::Xor:
  case llvm::Instruction::Shl:
  case llvm::Instruction::LShr:
  case llvm::Instruction::AShr:
    if (!require(2))
      return false;
    if (values[0]->getType() != values[1]->getType())
      return fail("both operands must have the same type");
    if (!isIntegerLike(values[0]->getType()))
      return fail("operands must be integers or integer vectors");
    if (resultType && resultType != values[0]->getType())
      return fail("result type does not match the operand type");
    return true;
  case llvm::Instruction::FAdd:
  case llvm::Instruction::FSub:
  case llvm::Instruction::FMul:
  case llvm::Instruction::FDiv:
  case llvm::Instruction::FRem:
    if (!require(2))
      return false;
    if (values[0]->getType() != values[1]->getType())
      return fail("both operands must have the same type");
    if (!isFloatLike(values[0]->getType()))
      return fail("operands must be floating-point values");
    if (resultType && resultType != values[0]->getType())
      return fail("result type does not match the operand type");
    return true;
  case llvm::Instruction::Store:
    if (!require(2))
      return false;
    if (!values[1]->getType()->isPointerTy())
      return fail("the destination must be a pointer");
    return true;
  case llvm::Instruction::Load:
    if (!require(1))
      return false;
    if (!values[0]->getType()->isPointerTy())
      return fail("the address must be a pointer");
    if (!resultType || resultType->isVoidTy() || resultType->isFunctionTy() ||
        resultType->isLabelTy() || resultType->isMetadataTy() ||
        resultType->isTokenTy())
      return fail("load requires a first-class result type");
    return true;
  case llvm::Instruction::Select:
    if (!require(3))
      return false;
    if (!isConditionType(values[0]->getType()))
      return fail("the condition must be i1 or a vector of i1");
    if (values[1]->getType() != values[2]->getType())
      return fail("both selected values must have the same type");
    if (resultType && resultType != values[1]->getType())
      return fail("result type does not match the selected values");
    return true;
  case llvm::Instruction::Freeze:
    if (!require(1))
      return false;
    if (resultType && resultType != values[0]->getType())
      return fail("result type does not match the frozen value");
    return true;
  case llvm::Instruction::UncondBr:
    if (!require(1))
      return false;
    if (!llvm::isa<llvm::BasicBlock>(values[0]))
      return fail("the target must be a basic block");
    return true;
  case llvm::Instruction::CondBr:
    if (!require(3))
      return false;
    if (!isConditionType(values[0]->getType()))
      return fail("the condition must be i1 or a vector of i1");
    if (!llvm::isa<llvm::BasicBlock>(values[1]) ||
        !llvm::isa<llvm::BasicBlock>(values[2]))
      return fail("branch targets must be basic blocks");
    return true;
  case llvm::Instruction::Ret: {
    llvm::Function *function = block ? block->getParent() : nullptr;
    if (!function)
      return fail("the block has no parent function");
    if (function->getReturnType()->isVoidTy())
      return values.empty() ? true
                            : fail("a void function must return no value");
    if (values.size() != 1)
      return fail("a non-void function must return exactly one value");
    if (values[0]->getType() != function->getReturnType())
      return fail("returned value does not match the function return type");
    return true;
  }
  case llvm::Instruction::ZExt:
  case llvm::Instruction::SExt:
  case llvm::Instruction::Trunc:
  case llvm::Instruction::PtrToInt:
  case llvm::Instruction::IntToPtr:
  case llvm::Instruction::BitCast:
    if (!require(1))
      return false;
    if (!resultType)
      return fail("a cast requires a result type");
    if (!llvm::CastInst::castIsValid(
            static_cast<llvm::Instruction::CastOps>(opcode), values[0],
            resultType))
      return fail("the source and destination types are not cast-compatible");
    return true;
  case llvm::Instruction::Call: {
    if (values.empty())
      return fail("a call requires a callee");
    auto *function = llvm::dyn_cast<llvm::Function>(values[0]);
    if (!function)
      return fail("the generic call instruction requires a direct function");
    llvm::ArrayRef<llvm::Value *> arguments(values.begin() + 1, values.end());
    std::string message;
    if (!validateCallArguments(function->getFunctionType(), arguments, message))
      return fail(message);
    return true;
  }
  default:
    return true;
  }
}

} // namespace

Builder::Builder(llvm::LLVMContext &context, llvm::StringRef moduleName,
                 llvm::StringRef triple)
    : P(std::make_unique<Impl>()),
      Module(std::make_unique<llvm::Module>(moduleName, context)) {
  if (!triple.empty())
    Module->setTargetTriple(llvm::Triple(triple));
}

Builder::~Builder() {
  if (CurrentBuilder == this)
    CurrentBuilder = nullptr;
}

Builder *Builder::createWithOwnedContext(llvm::StringRef moduleName,
                                         llvm::StringRef triple) {
  auto *builder = new Builder(*new llvm::LLVMContext(), moduleName, triple);
  builder->OwnedContext =
      std::unique_ptr<llvm::LLVMContext>(&builder->Module->getContext());
  return builder;
}

Handle Builder::module() const { return makeHandle(ObjectKind::Module, 0); }

Handle Builder::integerType(unsigned bits) {
  if (bits == 0 || bits > (1u << 23)) {
    P->setError("invalid integer bit width");
    return InvalidHandle;
  }
  P->Types.push_back(llvm::IntegerType::get(Module->getContext(), bits));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::floatType(unsigned kind) {
  llvm::Type *type = nullptr;
  switch (kind) {
  case 0:
    type = llvm::Type::getHalfTy(Module->getContext());
    break;
  case 1:
    type = llvm::Type::getBFloatTy(Module->getContext());
    break;
  case 2:
    type = llvm::Type::getFloatTy(Module->getContext());
    break;
  case 3:
    type = llvm::Type::getDoubleTy(Module->getContext());
    break;
  case 4:
    type = llvm::Type::getX86_FP80Ty(Module->getContext());
    break;
  case 5:
    type = llvm::Type::getFP128Ty(Module->getContext());
    break;
  case 6:
    type = llvm::Type::getPPC_FP128Ty(Module->getContext());
    break;
  default:
    P->setError("unknown floating-point kind");
    return InvalidHandle;
  }
  P->Types.push_back(type);
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::pointerType(unsigned addressSpace) {
  P->Types.push_back(
      llvm::PointerType::get(Module->getContext(), addressSpace));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::arrayType(Handle element, uint64_t count) {
  llvm::Type *type = P->get(P->Types, element, ObjectKind::Type);
  if (!type) {
    P->setError("invalid array element type handle");
    return InvalidHandle;
  }
  P->Types.push_back(llvm::ArrayType::get(type, count));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::vectorType(Handle element, uint64_t count, bool scalable) {
  llvm::Type *type = P->get(P->Types, element, ObjectKind::Type);
  if (!type) {
    P->setError("invalid vector element type handle");
    return InvalidHandle;
  }
  P->Types.push_back(scalable ? static_cast<llvm::Type *>(
                                    llvm::ScalableVectorType::get(type, count))
                              : static_cast<llvm::Type *>(
                                    llvm::FixedVectorType::get(type, count)));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::structType(llvm::ArrayRef<Handle> fields, bool packed,
                           llvm::StringRef name) {
  llvm::SmallVector<llvm::Type *, 8> fieldTypes;
  for (Handle field : fields) {
    llvm::Type *type = P->get(P->Types, field, ObjectKind::Type);
    if (!type) {
      P->setError("invalid struct field type handle");
      return InvalidHandle;
    }
    fieldTypes.push_back(type);
  }
  llvm::StructType *type =
      name.empty()
          ? llvm::StructType::get(Module->getContext(), fieldTypes, packed)
          : llvm::StructType::create(Module->getContext(), name);
  if (!name.empty())
    type->setBody(fieldTypes, packed);
  P->Types.push_back(type);
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::functionType(Handle result, llvm::ArrayRef<Handle> params,
                             bool varArg) {
  llvm::Type *returnType = P->get(P->Types, result, ObjectKind::Type);
  if (!returnType) {
    P->setError("invalid function result type handle");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Type *, 8> parameterTypes;
  for (Handle parameter : params) {
    llvm::Type *type = P->get(P->Types, parameter, ObjectKind::Type);
    if (!type) {
      P->setError("invalid function parameter type handle");
      return InvalidHandle;
    }
    parameterTypes.push_back(type);
  }
  P->Types.push_back(
      llvm::FunctionType::get(returnType, parameterTypes, varArg));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::voidType() {
  P->Types.push_back(llvm::Type::getVoidTy(Module->getContext()));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::labelType() {
  P->Types.push_back(llvm::Type::getLabelTy(Module->getContext()));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::tokenType() {
  P->Types.push_back(llvm::Type::getTokenTy(Module->getContext()));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::metadataType() {
  P->Types.push_back(llvm::Type::getMetadataTy(Module->getContext()));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::x86AmxType() {
  P->Types.push_back(llvm::Type::getX86_AMXTy(Module->getContext()));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::byteType(unsigned bits) {
  if (bits == 0 || bits > (1u << 23)) {
    P->setError("invalid byte bit width");
    return InvalidHandle;
  }
  P->Types.push_back(llvm::Type::getByteNTy(Module->getContext(), bits));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::targetExtType(llvm::StringRef name,
                              llvm::ArrayRef<Handle> params,
                              llvm::ArrayRef<uint32_t> integers) {
  llvm::SmallVector<llvm::Type *, 4> parameterTypes;
  for (Handle parameter : params) {
    llvm::Type *type = P->get(P->Types, parameter, ObjectKind::Type);
    if (!type) {
      P->setError("invalid target extension parameter type");
      return InvalidHandle;
    }
    parameterTypes.push_back(type);
  }
  auto targetExt = llvm::TargetExtType::getOrError(Module->getContext(), name,
                                                   parameterTypes, integers);
  if (!targetExt) {
    P->setError(llvm::toString(targetExt.takeError()).c_str());
    return InvalidHandle;
  }
  P->Types.push_back(*targetExt);
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::function(Handle type, llvm::StringRef name, unsigned linkage) {
  auto *functionType = llvm::dyn_cast_or_null<llvm::FunctionType>(
      P->get(P->Types, type, ObjectKind::Type));
  if (!functionType) {
    P->setError("function handle requires a function type");
    return InvalidHandle;
  }
  if (!validLinkage(linkage)) {
    P->setError("invalid linkage");
    return InvalidHandle;
  }
  auto *function = llvm::Function::Create(
      functionType, static_cast<llvm::GlobalValue::LinkageTypes>(linkage), name,
      Module.get());
  P->Functions.push_back(function);
  return makeHandle(ObjectKind::Function,
                    static_cast<uint32_t>(P->Functions.size() - 1));
}

Handle Builder::functionInAddressSpace(Handle type, llvm::StringRef name,
                                       unsigned linkage,
                                       unsigned addressSpace) {
  auto *functionType = llvm::dyn_cast_or_null<llvm::FunctionType>(
      P->get(P->Types, type, ObjectKind::Type));
  if (!functionType) {
    P->setError("function handle requires a function type");
    return InvalidHandle;
  }
  auto *function = llvm::Function::Create(
      functionType, static_cast<llvm::GlobalValue::LinkageTypes>(linkage),
      addressSpace, name, Module.get());
  P->Functions.push_back(function);
  return makeHandle(ObjectKind::Function,
                    static_cast<uint32_t>(P->Functions.size() - 1));
}

Handle Builder::global(Handle type, llvm::StringRef name, bool isConstant) {
  llvm::Type *valueType = P->get(P->Types, type, ObjectKind::Type);
  if (!valueType) {
    P->setError("invalid global type handle");
    return InvalidHandle;
  }
  auto *global = new llvm::GlobalVariable(*Module, valueType, isConstant,
                                          llvm::GlobalValue::ExternalLinkage,
                                          nullptr, name);
  P->Globals.push_back(global);
  return makeHandle(ObjectKind::Global,
                    static_cast<uint32_t>(P->Globals.size() - 1));
}

Handle Builder::globalInAddressSpace(Handle type, llvm::StringRef name,
                                     bool isConstant, unsigned addressSpace) {
  llvm::Type *valueType = P->get(P->Types, type, ObjectKind::Type);
  if (!valueType) {
    P->setError("invalid global type handle");
    return InvalidHandle;
  }
  auto *global = new llvm::GlobalVariable(
      *Module, valueType, isConstant, llvm::GlobalValue::ExternalLinkage,
      nullptr, name, nullptr, llvm::GlobalValue::NotThreadLocal, addressSpace);
  P->Globals.push_back(global);
  return makeHandle(ObjectKind::Global,
                    static_cast<uint32_t>(P->Globals.size() - 1));
}

Handle Builder::alias(Handle type, llvm::StringRef name, Handle aliasee,
                      unsigned linkage) {
  llvm::Type *aliasType = P->get(P->Types, type, ObjectKind::Type);
  llvm::Constant *target =
      llvm::dyn_cast_or_null<llvm::Constant>(P->value(aliasee));
  if (!aliasType || !target) {
    P->setError("alias requires a type and a constant aliasee");
    return InvalidHandle;
  }
  llvm::GlobalAlias *alias = llvm::GlobalAlias::create(
      aliasType, 0, static_cast<llvm::GlobalValue::LinkageTypes>(linkage), name,
      target, Module.get());
  return P->addValue(alias);
}

Handle Builder::ifunc(Handle type, llvm::StringRef name, Handle resolver,
                      unsigned linkage) {
  llvm::Type *ifuncType = P->get(P->Types, type, ObjectKind::Type);
  llvm::Constant *target =
      llvm::dyn_cast_or_null<llvm::Constant>(P->value(resolver));
  if (!ifuncType || !target) {
    P->setError("ifunc requires a type and a constant resolver");
    return InvalidHandle;
  }
  llvm::GlobalIFunc *ifunc = llvm::GlobalIFunc::create(
      ifuncType, 0, static_cast<llvm::GlobalValue::LinkageTypes>(linkage), name,
      target, Module.get());
  return P->addValue(ifunc);
}

bool Builder::setFunctionLinkage(Handle functionHandle, unsigned linkage) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  if (!function) {
    P->setError("invalid function handle");
    return false;
  }
  if (!validLinkage(linkage)) {
    P->setError("invalid linkage");
    return false;
  }
  function->setLinkage(static_cast<llvm::GlobalValue::LinkageTypes>(linkage));
  return true;
}

bool Builder::setFunctionVisibility(Handle functionHandle,
                                    unsigned visibility) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  if (!function) {
    P->setError("invalid function handle");
    return false;
  }
  if (!validVisibility(visibility)) {
    P->setError("invalid visibility");
    return false;
  }
  function->setVisibility(
      static_cast<llvm::GlobalValue::VisibilityTypes>(visibility));
  return true;
}

bool Builder::setFunctionCallingConv(Handle functionHandle,
                                     unsigned convention) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  if (!function) {
    P->setError("invalid function handle");
    return false;
  }
  function->setCallingConv(static_cast<llvm::CallingConv::ID>(convention));
  return true;
}

bool Builder::setFunctionDSOLocal(Handle functionHandle, bool dsoLocal) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  if (!function) {
    P->setError("invalid function handle");
    return false;
  }
  function->setDSOLocal(dsoLocal);
  return true;
}

bool Builder::setFunctionUnnamedAddr(Handle functionHandle, unsigned kind) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  if (!function) {
    P->setError("invalid function handle");
    return false;
  }
  if (!validUnnamedAddr(kind)) {
    P->setError("invalid unnamed address kind");
    return false;
  }
  function->setUnnamedAddr(static_cast<llvm::GlobalValue::UnnamedAddr>(kind));
  return true;
}

bool Builder::setFunctionSection(Handle functionHandle,
                                 llvm::StringRef section) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  if (!function) {
    P->setError("invalid function handle");
    return false;
  }
  function->setSection(section);
  return true;
}

bool Builder::setFunctionComdat(Handle functionHandle, llvm::StringRef name) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  if (!function) {
    P->setError("invalid function handle");
    return false;
  }
  if (name.empty()) {
    function->setComdat(nullptr);
    return true;
  }
  function->setComdat(Module->getOrInsertComdat(name));
  return true;
}

bool Builder::setFunctionPartition(Handle functionHandle,
                                   llvm::StringRef partition) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  if (!function) {
    P->setError("invalid function handle");
    return false;
  }
  function->setPartition(partition);
  return true;
}

bool Builder::setFunctionDLLStorage(Handle functionHandle, unsigned storage) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  if (!function) {
    P->setError("invalid function handle");
    return false;
  }
  if (!validDLLStorage(storage)) {
    P->setError("invalid DLL storage class");
    return false;
  }
  function->setDLLStorageClass(
      static_cast<llvm::GlobalValue::DLLStorageClassTypes>(storage));
  return true;
}

bool Builder::setFunctionPersonality(Handle functionHandle,
                                     Handle personality) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  auto *value = llvm::dyn_cast_or_null<llvm::Constant>(P->value(personality));
  if (!function || !value) {
    P->setError("personality requires a function and a constant");
    return false;
  }
  function->setPersonalityFn(value);
  return true;
}

bool Builder::setFunctionGC(Handle functionHandle, llvm::StringRef gc) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  if (!function) {
    P->setError("invalid function handle");
    return false;
  }
  function->setGC(gc.str());
  return true;
}

bool Builder::setFunctionPrefixData(Handle functionHandle, Handle data) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  auto *value = llvm::dyn_cast_or_null<llvm::Constant>(P->value(data));
  if (!function || !value) {
    P->setError("prefix data requires a function and a constant");
    return false;
  }
  function->setPrefixData(value);
  return true;
}

bool Builder::setFunctionPrologueData(Handle functionHandle, Handle data) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  auto *value = llvm::dyn_cast_or_null<llvm::Constant>(P->value(data));
  if (!function || !value) {
    P->setError("prologue data requires a function and a constant");
    return false;
  }
  function->setPrologueData(value);
  return true;
}

bool Builder::setFunctionAlignment(Handle functionHandle, uint64_t alignment) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  if (!function) {
    P->setError("invalid function handle");
    return false;
  }
  function->setAlignment(llvm::Align(alignment ? alignment : 1));
  return true;
}

bool Builder::setFunctionPreferredAlignment(Handle functionHandle,
                                            uint64_t alignment) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  if (!function) {
    P->setError("invalid function handle");
    return false;
  }
  function->setPreferredAlignment(llvm::MaybeAlign(alignment));
  return true;
}

bool Builder::setFunctionTargetCPU(Handle functionHandle, llvm::StringRef cpu) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  if (!function) {
    P->setError("invalid function handle");
    return false;
  }
  function->addFnAttr("target-cpu", cpu);
  return true;
}

bool Builder::setFunctionTargetFeatures(Handle functionHandle,
                                        llvm::StringRef features) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  if (!function) {
    P->setError("invalid function handle");
    return false;
  }
  function->addFnAttr("target-features", features);
  return true;
}

bool Builder::setFunctionTuneCPU(Handle functionHandle, llvm::StringRef cpu) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  if (!function) {
    P->setError("invalid function handle");
    return false;
  }
  function->addFnAttr("tune-cpu", cpu);
  return true;
}

bool Builder::setGlobalPartition(Handle globalHandle,
                                 llvm::StringRef partition) {
  llvm::GlobalVariable *global =
      P->get(P->Globals, globalHandle, ObjectKind::Global);
  if (!global) {
    P->setError("invalid global handle");
    return false;
  }
  global->setPartition(partition);
  return true;
}

bool Builder::setGlobalDLLStorage(Handle globalHandle, unsigned storage) {
  llvm::GlobalVariable *global =
      P->get(P->Globals, globalHandle, ObjectKind::Global);
  if (!global) {
    P->setError("invalid global handle");
    return false;
  }
  if (!validDLLStorage(storage)) {
    P->setError("invalid DLL storage class");
    return false;
  }
  global->setDLLStorageClass(
      static_cast<llvm::GlobalValue::DLLStorageClassTypes>(storage));
  return true;
}

static llvm::GlobalValue *aliasValue(llvm::Value *value) {
  if (llvm::isa_and_nonnull<llvm::GlobalAlias>(value) ||
      llvm::isa_and_nonnull<llvm::GlobalIFunc>(value))
    return llvm::cast<llvm::GlobalValue>(value);
  return nullptr;
}

bool Builder::setAliasLinkage(Handle aliasHandle, unsigned linkage) {
  llvm::GlobalValue *alias = aliasValue(P->value(aliasHandle));
  if (!alias) {
    P->setError("invalid alias handle");
    return false;
  }
  alias->setLinkage(static_cast<llvm::GlobalValue::LinkageTypes>(linkage));
  return true;
}

bool Builder::setAliasVisibility(Handle aliasHandle, unsigned visibility) {
  llvm::GlobalValue *alias = aliasValue(P->value(aliasHandle));
  if (!alias) {
    P->setError("invalid alias handle");
    return false;
  }
  alias->setVisibility(
      static_cast<llvm::GlobalValue::VisibilityTypes>(visibility));
  return true;
}

bool Builder::setAliasDSOLocal(Handle aliasHandle, bool dsoLocal) {
  llvm::GlobalValue *alias = aliasValue(P->value(aliasHandle));
  if (!alias) {
    P->setError("invalid alias handle");
    return false;
  }
  alias->setDSOLocal(dsoLocal);
  return true;
}

bool Builder::setAliasUnnamedAddr(Handle aliasHandle, unsigned kind) {
  llvm::GlobalValue *alias = aliasValue(P->value(aliasHandle));
  if (!alias) {
    P->setError("invalid alias handle");
    return false;
  }
  if (!validUnnamedAddr(kind)) {
    P->setError("invalid unnamed address kind");
    return false;
  }
  alias->setUnnamedAddr(static_cast<llvm::GlobalValue::UnnamedAddr>(kind));
  return true;
}

bool Builder::setAliasPartition(Handle aliasHandle, llvm::StringRef partition) {
  llvm::GlobalValue *alias = aliasValue(P->value(aliasHandle));
  if (!alias) {
    P->setError("invalid alias handle");
    return false;
  }
  alias->setPartition(partition);
  return true;
}

bool Builder::setAliasThreadLocal(Handle aliasHandle, bool threadLocal,
                                  unsigned model) {
  llvm::GlobalValue *alias = aliasValue(P->value(aliasHandle));
  if (!alias) {
    P->setError("invalid alias handle");
    return false;
  }
  alias->setThreadLocal(threadLocal);
  if (threadLocal)
    alias->setThreadLocalMode(
        static_cast<llvm::GlobalValue::ThreadLocalMode>(model));
  return true;
}

bool Builder::setGlobalLinkage(Handle globalHandle, unsigned linkage) {
  llvm::GlobalVariable *global =
      P->get(P->Globals, globalHandle, ObjectKind::Global);
  if (!global) {
    P->setError("invalid global handle");
    return false;
  }
  if (!validLinkage(linkage)) {
    P->setError("invalid linkage");
    return false;
  }
  global->setLinkage(static_cast<llvm::GlobalValue::LinkageTypes>(linkage));
  return true;
}

bool Builder::setGlobalVisibility(Handle globalHandle, unsigned visibility) {
  llvm::GlobalVariable *global =
      P->get(P->Globals, globalHandle, ObjectKind::Global);
  if (!global) {
    P->setError("invalid global handle");
    return false;
  }
  if (!validVisibility(visibility)) {
    P->setError("invalid visibility");
    return false;
  }
  global->setVisibility(
      static_cast<llvm::GlobalValue::VisibilityTypes>(visibility));
  return true;
}

bool Builder::setGlobalThreadLocal(Handle globalHandle, bool threadLocal,
                                   unsigned model) {
  llvm::GlobalVariable *global =
      P->get(P->Globals, globalHandle, ObjectKind::Global);
  if (!global) {
    P->setError("invalid global handle");
    return false;
  }
  global->setThreadLocalMode(
      threadLocal ? static_cast<llvm::GlobalValue::ThreadLocalMode>(model + 1)
                  : llvm::GlobalValue::NotThreadLocal);
  return true;
}

bool Builder::setGlobalDSOLocal(Handle globalHandle, bool dsoLocal) {
  llvm::GlobalVariable *global =
      P->get(P->Globals, globalHandle, ObjectKind::Global);
  if (!global) {
    P->setError("invalid global handle");
    return false;
  }
  global->setDSOLocal(dsoLocal);
  return true;
}

bool Builder::setGlobalUnnamedAddr(Handle globalHandle, unsigned kind) {
  llvm::GlobalVariable *global =
      P->get(P->Globals, globalHandle, ObjectKind::Global);
  if (!global) {
    P->setError("invalid global handle");
    return false;
  }
  if (!validUnnamedAddr(kind)) {
    P->setError("invalid unnamed address kind");
    return false;
  }
  global->setUnnamedAddr(static_cast<llvm::GlobalValue::UnnamedAddr>(kind));
  return true;
}

bool Builder::setGlobalSection(Handle globalHandle, llvm::StringRef section) {
  llvm::GlobalVariable *global =
      P->get(P->Globals, globalHandle, ObjectKind::Global);
  if (!global) {
    P->setError("invalid global handle");
    return false;
  }
  global->setSection(section);
  return true;
}

bool Builder::setGlobalComdat(Handle globalHandle, llvm::StringRef name) {
  llvm::GlobalVariable *global =
      P->get(P->Globals, globalHandle, ObjectKind::Global);
  if (!global) {
    P->setError("invalid global handle");
    return false;
  }
  if (name.empty()) {
    global->setComdat(nullptr);
    return true;
  }
  global->setComdat(Module->getOrInsertComdat(name));
  return true;
}

bool Builder::setGlobalAlignment(Handle globalHandle, uint64_t alignment) {
  llvm::GlobalVariable *global =
      P->get(P->Globals, globalHandle, ObjectKind::Global);
  if (!global) {
    P->setError("invalid global handle");
    return false;
  }
  if (alignment != 0 && !llvm::isPowerOf2_64(alignment)) {
    P->setError("global alignment must be a power of two");
    return false;
  }
  global->setAlignment(alignment ? llvm::Align(alignment) : llvm::Align());
  return true;
}

bool Builder::setGlobalExternallyInitialized(Handle globalHandle, bool value) {
  llvm::GlobalVariable *global =
      P->get(P->Globals, globalHandle, ObjectKind::Global);
  if (!global) {
    P->setError("invalid global handle");
    return false;
  }
  global->setExternallyInitialized(value);
  return true;
}

bool Builder::setGlobalInitializer(Handle globalHandle, Handle valueHandle) {
  llvm::GlobalVariable *global =
      P->get(P->Globals, globalHandle, ObjectKind::Global);
  llvm::Constant *value =
      llvm::dyn_cast_or_null<llvm::Constant>(P->value(valueHandle));
  if (!global || !value) {
    P->setError("setGlobalInitializer requires a constant value");
    return false;
  }
  if (value->getType() != global->getValueType()) {
    P->setError("global initializer type mismatch");
    return false;
  }
  global->setInitializer(value);
  return true;
}

Handle Builder::block(Handle functionHandle, llvm::StringRef name) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  if (!function) {
    P->setError("invalid function handle");
    return InvalidHandle;
  }
  llvm::BasicBlock *block =
      llvm::BasicBlock::Create(Module->getContext(), name, function);
  P->Blocks.push_back(block);
  return makeHandle(ObjectKind::Block,
                    static_cast<uint32_t>(P->Blocks.size() - 1));
}

Handle Builder::parameter(Handle blockHandle, Handle type,
                          llvm::StringRef name) {
  llvm::BasicBlock *block = P->get(P->Blocks, blockHandle, ObjectKind::Block);
  if (!block) {
    P->setError("invalid block handle");
    return InvalidHandle;
  }
  if (!P->get(P->Types, type, ObjectKind::Type)) {
    P->setError("invalid parameter type handle");
    return InvalidHandle;
  }
  llvm::Function *function = block->getParent();
  unsigned &index = P->ParameterCounts[function];
  if (index >= function->arg_size()) {
    P->setError("function has no remaining parameter slots");
    return InvalidHandle;
  }
  llvm::Argument *argument = function->getArg(index++);
  if (!name.empty())
    argument->setName(name);
  return P->addValue(argument);
}

Handle Builder::attributeEnum(llvm::StringRef name) {
  llvm::Attribute attribute = llvm::Attribute::get(Module->getContext(), name);
  P->Attributes.push_back(attribute);
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

bool Builder::addFunctionAttribute(Handle functionHandle, Handle attribute) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  if (!function ||
      kindOf(attribute) != static_cast<uint32_t>(ObjectKind::Attribute) ||
      slotOf(attribute) >= P->Attributes.size()) {
    P->setError("invalid function attribute handle");
    return false;
  }
  function->addFnAttr(P->Attributes[slotOf(attribute)]);
  return true;
}

bool Builder::addReturnAttribute(Handle functionHandle, Handle attribute) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  if (!function ||
      kindOf(attribute) != static_cast<uint32_t>(ObjectKind::Attribute) ||
      slotOf(attribute) >= P->Attributes.size()) {
    P->setError("invalid return attribute handle");
    return false;
  }
  function->addRetAttr(P->Attributes[slotOf(attribute)]);
  return true;
}

bool Builder::addParameterAttribute(Handle functionHandle, unsigned index,
                                    Handle attribute) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  if (!function || index >= function->arg_size() ||
      kindOf(attribute) != static_cast<uint32_t>(ObjectKind::Attribute) ||
      slotOf(attribute) >= P->Attributes.size()) {
    P->setError("invalid parameter attribute handle");
    return false;
  }
  function->addParamAttr(index, P->Attributes[slotOf(attribute)]);
  return true;
}

bool Builder::addGlobalAttribute(Handle globalHandle, Handle attribute) {
  llvm::GlobalVariable *global =
      P->get(P->Globals, globalHandle, ObjectKind::Global);
  if (!global ||
      kindOf(attribute) != static_cast<uint32_t>(ObjectKind::Attribute) ||
      slotOf(attribute) >= P->Attributes.size()) {
    P->setError("invalid global attribute handle");
    return false;
  }
  llvm::AttrBuilder builder(Module->getContext());
  builder.addAttribute(P->Attributes[slotOf(attribute)]);
  global->addAttributes(builder);
  return true;
}

Handle Builder::constantString(Handle type, llvm::StringRef value) {
  llvm::Type *constantType = P->get(P->Types, type, ObjectKind::Type);
  if (!constantType) {
    P->setError("invalid constant type handle");
    return InvalidHandle;
  }
  llvm::Constant *constant = nullptr;
  if (auto *arrayType = llvm::dyn_cast<llvm::ArrayType>(constantType)) {
    if (arrayType->getElementType()->isIntegerTy(8)) {
      constant = llvm::ConstantDataArray::getString(
          Module->getContext(), value,
          arrayType->getNumElements() != value.size());
      if (constant->getType() != arrayType) {
        llvm::SmallVector<llvm::Constant *, 16> elements;
        for (char c : value)
          elements.push_back(llvm::ConstantInt::get(
              llvm::Type::getInt8Ty(Module->getContext()),
              static_cast<unsigned char>(c)));
        while (elements.size() < arrayType->getNumElements())
          elements.push_back(llvm::ConstantInt::get(
              llvm::Type::getInt8Ty(Module->getContext()), 0));
        constant = llvm::ConstantArray::get(arrayType, elements);
      }
    }
  }
  if (!constant) {
    P->setError("constantString requires an array of i8");
    return InvalidHandle;
  }
  return P->addValue(constant);
}

Handle Builder::constantArray(Handle type, llvm::ArrayRef<Handle> elements) {
  auto *arrayType = llvm::dyn_cast_or_null<llvm::ArrayType>(
      P->get(P->Types, type, ObjectKind::Type));
  if (!arrayType) {
    P->setError("constantArray requires an array type");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Constant *, 8> values;
  for (Handle element : elements) {
    auto *constant = llvm::dyn_cast_or_null<llvm::Constant>(P->value(element));
    if (!constant) {
      P->setError("array elements must be constants");
      return InvalidHandle;
    }
    values.push_back(constant);
  }
  return P->addValue(llvm::ConstantArray::get(arrayType, values));
}

Handle Builder::constantStruct(Handle type, llvm::ArrayRef<Handle> elements) {
  auto *structType = llvm::dyn_cast_or_null<llvm::StructType>(
      P->get(P->Types, type, ObjectKind::Type));
  if (!structType) {
    P->setError("constantStruct requires a struct type");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Constant *, 8> values;
  for (Handle element : elements) {
    auto *constant = llvm::dyn_cast_or_null<llvm::Constant>(P->value(element));
    if (!constant) {
      P->setError("struct elements must be constants");
      return InvalidHandle;
    }
    values.push_back(constant);
  }
  return P->addValue(llvm::ConstantStruct::get(structType, values));
}

Handle Builder::constantVector(Handle type, llvm::ArrayRef<Handle> elements) {
  auto *vectorType = llvm::dyn_cast_or_null<llvm::VectorType>(
      P->get(P->Types, type, ObjectKind::Type));
  if (!vectorType) {
    P->setError("constantVector requires a vector type");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Constant *, 8> values;
  for (Handle element : elements) {
    auto *constant = llvm::dyn_cast_or_null<llvm::Constant>(P->value(element));
    if (!constant) {
      P->setError("vector elements must be constants");
      return InvalidHandle;
    }
    values.push_back(constant);
  }
  return P->addValue(llvm::ConstantVector::get(values));
}

Handle Builder::constantInlineAsm(Handle functionType,
                                  llvm::StringRef asmString,
                                  llvm::StringRef constraints,
                                  bool sideEffects) {
  auto *type = llvm::dyn_cast_or_null<llvm::FunctionType>(
      P->get(P->Types, functionType, ObjectKind::Type));
  if (!type) {
    P->setError("inline asm requires a function type");
    return InvalidHandle;
  }
  return P->addValue(
      llvm::InlineAsm::get(type, asmString, constraints, sideEffects));
}

Handle Builder::constantBlockAddress(Handle functionHandle,
                                     Handle blockHandle) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  llvm::BasicBlock *block = P->get(P->Blocks, blockHandle, ObjectKind::Block);
  if (!function || !block || block->getParent() != function) {
    P->setError("block address requires a block owned by the function");
    return InvalidHandle;
  }
  return P->addValue(llvm::BlockAddress::get(function, block));
}

bool Builder::addCallSiteAttribute(Handle callHandle, Handle attributeHandle) {
  auto *call = llvm::dyn_cast_or_null<llvm::CallBase>(P->value(callHandle));
  if (!call ||
      kindOf(attributeHandle) != static_cast<uint32_t>(ObjectKind::Attribute) ||
      slotOf(attributeHandle) >= P->Attributes.size()) {
    P->setError("call-site attribute requires a call and an attribute");
    return false;
  }
  call->addFnAttr(P->Attributes[slotOf(attributeHandle)]);
  return true;
}

bool Builder::addOperandBundle(Handle callHandle, llvm::StringRef tag,
                               llvm::ArrayRef<Handle> inputs) {
  auto *call = llvm::dyn_cast_or_null<llvm::CallBase>(P->value(callHandle));
  if (!call) {
    P->setError("operand bundle requires a call");
    return false;
  }
  llvm::SmallVector<llvm::Value *, 4> values;
  for (Handle input : inputs) {
    llvm::Value *value = P->value(input);
    if (!value) {
      P->setError("invalid operand bundle input");
      return false;
    }
    values.push_back(value);
  }
  unsigned id = 0;
  if (tag == "deopt")
    id = llvm::LLVMContext::OB_deopt;
  else if (tag == "funclet")
    id = llvm::LLVMContext::OB_funclet;
  else if (tag == "clang.arc.attachedcall")
    id = llvm::LLVMContext::OB_clang_arc_attachedcall;
  else if (tag == "ptrauth")
    id = llvm::LLVMContext::OB_ptrauth;
  else if (tag == "kcfi")
    id = llvm::LLVMContext::OB_kcfi;
  else {
    P->setError("unknown operand bundle tag");
    return false;
  }
  llvm::OperandBundleDef bundle(tag.str(), values);
  llvm::CallBase *replacement =
      llvm::CallBase::addOperandBundle(call, id, bundle, call->getIterator());
  call->replaceAllUsesWith(replacement);
  for (size_t i = 0; i != P->Values.size(); ++i)
    if (P->Values[i] == call)
      P->Values[i] = replacement;
  call->eraseFromParent();
  return true;
}

Handle Builder::metadataString(llvm::StringRef text) {
  llvm::MDString *metadata = llvm::MDString::get(Module->getContext(), text);
  P->Metadata.push_back(metadata);
  return makeHandle(ObjectKind::Metadata,
                    static_cast<uint32_t>(P->Metadata.size() - 1));
}

Handle Builder::metadataInteger(uint32_t value) {
  llvm::Metadata *metadata =
      llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(
          llvm::Type::getInt32Ty(Module->getContext()), value));
  P->Metadata.push_back(metadata);
  return makeHandle(ObjectKind::Metadata,
                    static_cast<uint32_t>(P->Metadata.size() - 1));
}

llvm::DIBuilder &Builder::debugBuilder() {
  if (!DebugBuilder)
    DebugBuilder = std::make_unique<llvm::DIBuilder>(*Module);
  return *DebugBuilder;
}

Handle Builder::diFile(llvm::StringRef filename, llvm::StringRef directory) {
  return P->addMetadata(debugBuilder().createFile(filename, directory));
}

Handle Builder::diCompileUnit(Handle fileHandle, llvm::StringRef producer,
                              unsigned language, bool isOptimized,
                              llvm::StringRef flags, unsigned runtimeVersion,
                              unsigned emissionKind) {
  auto *file = P->get(P->Metadata, fileHandle, ObjectKind::Metadata);
  auto *diFile = llvm::dyn_cast_or_null<llvm::DIFile>(file);
  if (!diFile) {
    P->setError("compile unit requires a DIFile");
    return InvalidHandle;
  }
  if (language == 0)
    language = llvm::dwarf::DW_LANG_C11;
  auto kind = static_cast<llvm::DICompileUnit::DebugEmissionKind>(emissionKind);
  if (kind > llvm::DICompileUnit::LastEmissionKind)
    kind = llvm::DICompileUnit::FullDebug;
  return P->addMetadata(debugBuilder().createCompileUnit(
      llvm::DISourceLanguageName(static_cast<uint16_t>(language)), diFile,
      producer, isOptimized, flags, runtimeVersion, "", kind));
}

static unsigned toDwarfEncoding(DIBasicTypeEncoding encoding) {
  switch (encoding) {
  case DIBasicTypeEncoding::Signed:
    return llvm::dwarf::DW_ATE_signed;
  case DIBasicTypeEncoding::Unsigned:
    return llvm::dwarf::DW_ATE_unsigned;
  case DIBasicTypeEncoding::Float:
    return llvm::dwarf::DW_ATE_float;
  case DIBasicTypeEncoding::Boolean:
    return llvm::dwarf::DW_ATE_boolean;
  case DIBasicTypeEncoding::Address:
    return llvm::dwarf::DW_ATE_address;
  case DIBasicTypeEncoding::UTF:
    return llvm::dwarf::DW_ATE_UTF;
  }
  return llvm::dwarf::DW_ATE_signed;
}

Handle Builder::diBasicType(llvm::StringRef name, uint64_t sizeInBits,
                            DIBasicTypeEncoding encoding, unsigned flags) {
  return diBasicType(name, sizeInBits, toDwarfEncoding(encoding), flags);
}

Handle Builder::diBasicType(llvm::StringRef name, uint64_t sizeInBits,
                            unsigned encoding, unsigned flags) {
  return P->addMetadata(debugBuilder().createBasicType(
      name, sizeInBits, encoding, static_cast<llvm::DINode::DIFlags>(flags)));
}

Handle Builder::diSubroutineType(llvm::ArrayRef<Handle> types, unsigned flags) {
  llvm::SmallVector<llvm::Metadata *, 8> entries;
  for (Handle handle : types) {
    auto *metadata = P->get(P->Metadata, handle, ObjectKind::Metadata);
    if (!metadata || !llvm::isa<llvm::DIType>(metadata)) {
      P->setError("subroutine type requires DI type handles");
      return InvalidHandle;
    }
    entries.push_back(metadata);
  }
  return P->addMetadata(debugBuilder().createSubroutineType(
      debugBuilder().getOrCreateTypeArray(entries),
      static_cast<llvm::DINode::DIFlags>(flags)));
}

Handle Builder::diCompositeType(DICompositeTypeKind kind, Handle scopeHandle,
                                llvm::StringRef name, Handle fileHandle,
                                unsigned line, uint64_t sizeInBits,
                                uint32_t alignInBits, unsigned flags,
                                llvm::ArrayRef<Handle> elements) {
  auto *scope = scopeHandle == InvalidHandle
                    ? nullptr
                    : llvm::dyn_cast_or_null<llvm::DIScope>(P->get(
                          P->Metadata, scopeHandle, ObjectKind::Metadata));
  auto *file = llvm::dyn_cast_or_null<llvm::DIFile>(
      P->get(P->Metadata, fileHandle, ObjectKind::Metadata));
  llvm::SmallVector<llvm::Metadata *, 8> entries;
  for (Handle handle : elements) {
    auto *metadata = P->get(P->Metadata, handle, ObjectKind::Metadata);
    if (!metadata || !llvm::isa<llvm::DINode>(metadata)) {
      P->setError("composite type requires DI node elements");
      return InvalidHandle;
    }
    entries.push_back(metadata);
  }
  llvm::DINodeArray array = debugBuilder().getOrCreateArray(entries);
  auto diflags = static_cast<llvm::DINode::DIFlags>(flags);
  if (kind == DICompositeTypeKind::Union)
    return P->addMetadata(debugBuilder().createUnionType(
        scope, name, file, line, sizeInBits, alignInBits, diflags, array));
  return P->addMetadata(
      debugBuilder().createStructType(scope, name, file, line, sizeInBits,
                                      alignInBits, diflags, nullptr, array));
}

Handle Builder::diMemberType(Handle scopeHandle, llvm::StringRef name,
                             Handle fileHandle, unsigned line,
                             uint64_t sizeInBits, uint32_t alignInBits,
                             uint64_t offsetInBits, unsigned flags,
                             Handle typeHandle) {
  auto *scope = llvm::dyn_cast_or_null<llvm::DIScope>(
      P->get(P->Metadata, scopeHandle, ObjectKind::Metadata));
  auto *file = llvm::dyn_cast_or_null<llvm::DIFile>(
      P->get(P->Metadata, fileHandle, ObjectKind::Metadata));
  auto *type = llvm::dyn_cast_or_null<llvm::DIType>(
      P->get(P->Metadata, typeHandle, ObjectKind::Metadata));
  if (!scope || !file || !type) {
    P->setError("member type requires a scope, file, and DI type");
    return InvalidHandle;
  }
  return P->addMetadata(debugBuilder().createMemberType(
      scope, name, file, line, sizeInBits, alignInBits, offsetInBits,
      static_cast<llvm::DINode::DIFlags>(flags), type));
}

Handle Builder::diDerivedType(DIDerivedTypeKind kind, Handle baseHandle,
                              llvm::StringRef name, Handle fileHandle,
                              unsigned line, uint64_t sizeInBits,
                              uint32_t alignInBits, unsigned flags,
                              Handle scopeHandle) {
  auto *base = llvm::dyn_cast_or_null<llvm::DIType>(
      P->get(P->Metadata, baseHandle, ObjectKind::Metadata));
  auto *file = llvm::dyn_cast_or_null<llvm::DIFile>(
      P->get(P->Metadata, fileHandle, ObjectKind::Metadata));
  auto *scope = scopeHandle == InvalidHandle
                    ? nullptr
                    : llvm::dyn_cast_or_null<llvm::DIScope>(P->get(
                          P->Metadata, scopeHandle, ObjectKind::Metadata));
  if (!base) {
    P->setError("derived type requires a DI base type");
    return InvalidHandle;
  }
  if (kind == DIDerivedTypeKind::Pointer)
    return P->addMetadata(debugBuilder().createPointerType(
        base, sizeInBits, alignInBits, std::nullopt, name));
  if (!file) {
    P->setError("typedef requires a DIFile");
    return InvalidHandle;
  }
  return P->addMetadata(
      debugBuilder().createTypedef(base, name, file, line, scope, alignInBits,
                                   static_cast<llvm::DINode::DIFlags>(flags)));
}

Handle Builder::diSubprogram(Handle scopeHandle, llvm::StringRef name,
                             llvm::StringRef linkageName, Handle fileHandle,
                             unsigned line, Handle typeHandle,
                             unsigned scopeLine, unsigned flags,
                             unsigned spFlags) {
  auto *scope = llvm::dyn_cast_or_null<llvm::DIScope>(
      P->get(P->Metadata, scopeHandle, ObjectKind::Metadata));
  auto *file = llvm::dyn_cast_or_null<llvm::DIFile>(
      P->get(P->Metadata, fileHandle, ObjectKind::Metadata));
  auto *type = llvm::dyn_cast_or_null<llvm::DISubroutineType>(
      P->get(P->Metadata, typeHandle, ObjectKind::Metadata));
  if (!scope || !file || !type) {
    P->setError("subprogram requires a scope, file, and subroutine type");
    return InvalidHandle;
  }
  return P->addMetadata(debugBuilder().createFunction(
      scope, name, linkageName, file, line, type, scopeLine,
      static_cast<llvm::DINode::DIFlags>(flags),
      static_cast<llvm::DISubprogram::DISPFlags>(spFlags)));
}

Handle Builder::diLocation(unsigned line, unsigned column, Handle scopeHandle,
                           Handle inlinedAtHandle) {
  auto *scope = llvm::dyn_cast_or_null<llvm::DILocalScope>(
      P->get(P->Metadata, scopeHandle, ObjectKind::Metadata));
  auto *inlinedAt =
      inlinedAtHandle == InvalidHandle
          ? nullptr
          : llvm::dyn_cast_or_null<llvm::DILocation>(
                P->get(P->Metadata, inlinedAtHandle, ObjectKind::Metadata));
  if (!scope || (inlinedAtHandle != InvalidHandle && !inlinedAt)) {
    P->setError("location requires a local scope");
    return InvalidHandle;
  }
  return P->addMetadata(llvm::DILocation::get(Module->getContext(), line,
                                              column, scope, inlinedAt));
}

Handle Builder::diLexicalBlock(Handle scopeHandle, Handle fileHandle,
                               unsigned line, unsigned column) {
  auto *scope = llvm::dyn_cast_or_null<llvm::DIScope>(
      P->get(P->Metadata, scopeHandle, ObjectKind::Metadata));
  auto *file = llvm::dyn_cast_or_null<llvm::DIFile>(
      P->get(P->Metadata, fileHandle, ObjectKind::Metadata));
  if (!scope || !file) {
    P->setError("lexical block requires a scope and file");
    return InvalidHandle;
  }
  return P->addMetadata(
      debugBuilder().createLexicalBlock(scope, file, line, column));
}

Handle Builder::diLocalVariable(Handle scopeHandle, llvm::StringRef name,
                                Handle fileHandle, unsigned line,
                                Handle typeHandle, unsigned argNumber,
                                unsigned flags) {
  auto *scope = llvm::dyn_cast_or_null<llvm::DIScope>(
      P->get(P->Metadata, scopeHandle, ObjectKind::Metadata));
  auto *file = llvm::dyn_cast_or_null<llvm::DIFile>(
      P->get(P->Metadata, fileHandle, ObjectKind::Metadata));
  auto *type = llvm::dyn_cast_or_null<llvm::DIType>(
      P->get(P->Metadata, typeHandle, ObjectKind::Metadata));
  if (!scope || !file || !type) {
    P->setError("local variable requires a scope, file, and DI type");
    return InvalidHandle;
  }
  auto diflags = static_cast<llvm::DINode::DIFlags>(flags);
  if (argNumber != 0)
    return P->addMetadata(debugBuilder().createParameterVariable(
        scope, name, argNumber, file, line, type, true, diflags));
  return P->addMetadata(debugBuilder().createAutoVariable(
      scope, name, file, line, type, true, diflags));
}

bool Builder::attachDebugLocation(Handle instructionHandle,
                                  Handle locationHandle) {
  auto *instruction =
      llvm::dyn_cast_or_null<llvm::Instruction>(P->value(instructionHandle));
  auto *location = llvm::dyn_cast_or_null<llvm::DILocation>(
      P->get(P->Metadata, locationHandle, ObjectKind::Metadata));
  if (!instruction || !location) {
    P->setError("debug location attachment requires an instruction and a "
                "DILocation");
    return false;
  }
  instruction->setDebugLoc(llvm::DebugLoc(location));
  return true;
}

bool Builder::attachSubprogram(Handle functionHandle, Handle subprogramHandle) {
  auto *function = P->get(P->Functions, functionHandle, ObjectKind::Function);
  auto *subprogram = llvm::dyn_cast_or_null<llvm::DISubprogram>(
      P->get(P->Metadata, subprogramHandle, ObjectKind::Metadata));
  if (!function || !subprogram) {
    P->setError("subprogram attachment requires a function and a "
                "DISubprogram");
    return false;
  }
  function->setSubprogram(subprogram);
  return true;
}

bool Builder::finalizeDebugInfoImpl() {
  if (DebugInfoFinalized)
    return true;
  DebugInfoFinalized = true;
  if (!DebugBuilder)
    return true;
  DebugBuilder->finalize();
  Module->addModuleFlag(llvm::Module::Warning, "Debug Info Version",
                        llvm::DEBUG_METADATA_VERSION);
  return true;
}

bool Builder::finalizeDebugInfo() { return finalizeDebugInfoImpl(); }

llvm::StringRef Builder::metadataKind(Handle metadataHandle) const {
  auto *metadata = P->get(P->Metadata, metadataHandle, ObjectKind::Metadata);
  if (!metadata)
    return {};
  if (llvm::isa<llvm::DIFile>(metadata))
    return "di_file";
  if (llvm::isa<llvm::DICompileUnit>(metadata))
    return "di_compile_unit";
  if (llvm::isa<llvm::DISubroutineType>(metadata))
    return "di_subroutine_type";
  if (llvm::isa<llvm::DISubprogram>(metadata))
    return "di_subprogram";
  if (llvm::isa<llvm::DICompositeType>(metadata))
    return "di_composite_type";
  if (llvm::isa<llvm::DIBasicType>(metadata))
    return "di_basic_type";
  if (llvm::isa<llvm::DIDerivedType>(metadata))
    return "di_derived_type";
  if (llvm::isa<llvm::DILocalVariable>(metadata))
    return "di_local_variable";
  if (llvm::isa<llvm::DILexicalBlock>(metadata))
    return "di_lexical_block";
  if (llvm::isa<llvm::DILocation>(metadata))
    return "di_location";
  if (llvm::isa<llvm::DIType>(metadata))
    return "di_type";
  if (llvm::isa<llvm::DINode>(metadata))
    return "di_node";
  if (llvm::isa<llvm::MDString>(metadata))
    return "md_string";
  if (llvm::isa<llvm::ValueAsMetadata>(metadata))
    return "value";
  if (llvm::isa<llvm::MDNode>(metadata))
    return "md_node";
  return "metadata";
}

unsigned Builder::metadataOperandCount(Handle metadataHandle) const {
  auto *node = llvm::dyn_cast_or_null<llvm::MDNode>(
      P->get(P->Metadata, metadataHandle, ObjectKind::Metadata));
  return node ? node->getNumOperands() : 0;
}

Handle Builder::metadataOperand(Handle metadataHandle, unsigned index) const {
  auto *node = llvm::dyn_cast_or_null<llvm::MDNode>(
      P->get(P->Metadata, metadataHandle, ObjectKind::Metadata));
  if (!node || index >= node->getNumOperands())
    return InvalidHandle;
  return P->addMetadata(node->getOperand(index).get());
}

llvm::StringRef Builder::metadataStringValue(Handle metadataHandle) const {
  auto *string = llvm::dyn_cast_or_null<llvm::MDString>(
      P->get(P->Metadata, metadataHandle, ObjectKind::Metadata));
  return string ? string->getString() : llvm::StringRef();
}

uint64_t Builder::metadataIntegerValue(Handle metadataHandle) const {
  auto *value = llvm::dyn_cast_or_null<llvm::ValueAsMetadata>(
      P->get(P->Metadata, metadataHandle, ObjectKind::Metadata));
  auto *integer =
      value ? llvm::dyn_cast<llvm::ConstantInt>(value->getValue()) : nullptr;
  return integer ? integer->getZExtValue() : 0;
}

Handle Builder::instructionMetadata(Handle instructionHandle,
                                    llvm::StringRef kind) const {
  auto *instruction =
      llvm::dyn_cast_or_null<llvm::Instruction>(P->value(instructionHandle));
  if (!instruction)
    return InvalidHandle;
  return P->addMetadata(instruction->getMetadata(kind));
}

bool Builder::addModuleFlag(Handle metadata, llvm::StringRef name,
                            unsigned behavior) {
  if (kindOf(metadata) != static_cast<uint32_t>(ObjectKind::Metadata) ||
      slotOf(metadata) >= P->Metadata.size()) {
    P->setError("invalid metadata handle");
    return false;
  }
  Module->addModuleFlag(static_cast<llvm::Module::ModFlagBehavior>(behavior),
                        name, P->Metadata[slotOf(metadata)]);
  return true;
}

llvm::StringRef Builder::functionName(Handle functionHandle) const {
  auto *function = lookup(const_cast<Impl *>(P.get())->Functions,
                          functionHandle, ObjectKind::Function);
  return function ? function->getName() : llvm::StringRef();
}

TypeKind Builder::typeKind(Handle typeHandle) const {
  llvm::Type *type =
      lookup(const_cast<Impl *>(P.get())->Types, typeHandle, ObjectKind::Type);
  if (!type)
    return TypeKind::Other;
  switch (type->getTypeID()) {
  case llvm::Type::VoidTyID:
    return TypeKind::Void;
  case llvm::Type::IntegerTyID:
    return TypeKind::Integer;
  case llvm::Type::HalfTyID:
  case llvm::Type::BFloatTyID:
  case llvm::Type::FloatTyID:
  case llvm::Type::DoubleTyID:
  case llvm::Type::X86_FP80TyID:
  case llvm::Type::FP128TyID:
  case llvm::Type::PPC_FP128TyID:
    return TypeKind::Float;
  case llvm::Type::PointerTyID:
    return TypeKind::Pointer;
  case llvm::Type::ArrayTyID:
    return TypeKind::Array;
  case llvm::Type::FixedVectorTyID:
    return TypeKind::Vector;
  case llvm::Type::ScalableVectorTyID:
    return TypeKind::ScalableVector;
  case llvm::Type::StructTyID:
    return TypeKind::Struct;
  case llvm::Type::FunctionTyID:
    return TypeKind::Function;
  case llvm::Type::LabelTyID:
    return TypeKind::Label;
  case llvm::Type::TokenTyID:
    return TypeKind::Token;
  case llvm::Type::MetadataTyID:
    return TypeKind::Metadata;
  case llvm::Type::X86_AMXTyID:
    return TypeKind::X86AMX;
  case llvm::Type::TargetExtTyID:
    return TypeKind::TargetExt;
  case llvm::Type::ByteTyID:
    return TypeKind::Byte;
  default:
    return TypeKind::Other;
  }
}

uint64_t Builder::typeSize(Handle typeHandle) const {
  llvm::Type *type =
      lookup(const_cast<Impl *>(P.get())->Types, typeHandle, ObjectKind::Type);
  if (!type || !type->isSized() || !Module)
    return 0;
  return Module->getDataLayout().getTypeAllocSize(type);
}

uint32_t Builder::typeAlign(Handle typeHandle) const {
  llvm::Type *type =
      lookup(const_cast<Impl *>(P.get())->Types, typeHandle, ObjectKind::Type);
  if (!type || !type->isSized() || !Module)
    return 1;
  return Module->getDataLayout().getABITypeAlign(type).value();
}

unsigned Builder::structFieldCount(Handle typeHandle) const {
  auto *type = llvm::dyn_cast_or_null<llvm::StructType>(
      lookup(const_cast<Impl *>(P.get())->Types, typeHandle, ObjectKind::Type));
  return type ? type->getNumElements() : 0;
}

Handle Builder::structField(Handle typeHandle, unsigned index) const {
  auto *type = llvm::dyn_cast_or_null<llvm::StructType>(
      lookup(const_cast<Impl *>(P.get())->Types, typeHandle, ObjectKind::Type));
  if (!type || index >= type->getNumElements())
    return InvalidHandle;
  P->Types.push_back(type->getElementType(index));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

uint64_t Builder::arrayLength(Handle typeHandle) const {
  auto *type = llvm::dyn_cast_or_null<llvm::ArrayType>(
      lookup(const_cast<Impl *>(P.get())->Types, typeHandle, ObjectKind::Type));
  return type ? type->getNumElements() : 0;
}

Handle Builder::arrayElement(Handle typeHandle) const {
  auto *type = llvm::dyn_cast_or_null<llvm::ArrayType>(
      lookup(const_cast<Impl *>(P.get())->Types, typeHandle, ObjectKind::Type));
  if (!type)
    return InvalidHandle;
  P->Types.push_back(type->getElementType());
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::functionReturn(Handle typeHandle) const {
  auto *type = llvm::dyn_cast_or_null<llvm::FunctionType>(
      lookup(const_cast<Impl *>(P.get())->Types, typeHandle, ObjectKind::Type));
  if (!type)
    return InvalidHandle;
  P->Types.push_back(type->getReturnType());
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

unsigned Builder::functionParameterCount(Handle typeHandle) const {
  auto *type = llvm::dyn_cast_or_null<llvm::FunctionType>(
      lookup(const_cast<Impl *>(P.get())->Types, typeHandle, ObjectKind::Type));
  return type ? type->getNumParams() : 0;
}

Handle Builder::functionParameter(Handle typeHandle, unsigned index) const {
  auto *type = llvm::dyn_cast_or_null<llvm::FunctionType>(
      lookup(const_cast<Impl *>(P.get())->Types, typeHandle, ObjectKind::Type));
  if (!type || index >= type->getNumParams())
    return InvalidHandle;
  P->Types.push_back(type->getParamType(index));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

bool Builder::isFunctionVarArg(Handle typeHandle) const {
  auto *type = llvm::dyn_cast_or_null<llvm::FunctionType>(
      lookup(const_cast<Impl *>(P.get())->Types, typeHandle, ObjectKind::Type));
  return type && type->isVarArg();
}

llvm::StringRef Builder::typeName(Handle typeHandle) const {
  auto *type = llvm::dyn_cast_or_null<llvm::StructType>(
      lookup(const_cast<Impl *>(P.get())->Types, typeHandle, ObjectKind::Type));
  return type && type->hasName() ? type->getName() : llvm::StringRef();
}

bool Builder::eraseFunction(Handle functionHandle) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  if (!function) {
    P->setError("invalid function handle");
    return false;
  }
  for (llvm::BasicBlock &block : *function)
    for (size_t i = 0; i != P->Blocks.size(); ++i)
      if (P->Blocks[i] == &block)
        P->Blocks[i] = nullptr;
  for (llvm::BasicBlock &block : *function)
    for (llvm::Instruction &instruction : block)
      for (size_t i = 0; i != P->Values.size(); ++i)
        if (P->Values[i] == &instruction)
          P->Values[i] = nullptr;
  for (llvm::Argument &argument : function->args())
    for (size_t i = 0; i != P->Values.size(); ++i)
      if (P->Values[i] == &argument)
        P->Values[i] = nullptr;
  P->Functions[slotOf(functionHandle)] = nullptr;
  function->eraseFromParent();
  return true;
}

bool Builder::eraseInstruction(Handle instructionHandle) {
  auto *instruction =
      llvm::dyn_cast_or_null<llvm::Instruction>(P->value(instructionHandle));
  if (!instruction) {
    P->setError("invalid instruction handle");
    return false;
  }
  if (kindOf(instructionHandle) == static_cast<uint32_t>(ObjectKind::Value))
    P->Values[slotOf(instructionHandle)] = nullptr;
  instruction->eraseFromParent();
  return true;
}

bool Builder::eraseBlock(Handle blockHandle) {
  llvm::BasicBlock *block = P->block(blockHandle);
  if (!block) {
    P->setError("invalid block handle");
    return false;
  }
  for (llvm::Instruction &instruction : *block)
    for (size_t i = 0; i != P->Values.size(); ++i)
      if (P->Values[i] == &instruction)
        P->Values[i] = nullptr;
  P->Blocks[slotOf(blockHandle)] = nullptr;
  block->eraseFromParent();
  return true;
}

bool Builder::eraseGlobal(Handle globalHandle) {
  llvm::GlobalVariable *global =
      P->get(P->Globals, globalHandle, ObjectKind::Global);
  if (!global) {
    P->setError("invalid global handle");
    return false;
  }
  P->Globals[slotOf(globalHandle)] = nullptr;
  global->eraseFromParent();
  return true;
}

bool Builder::eraseMetadata(Handle metadataHandle) {
  llvm::Metadata *metadata =
      P->get(P->Metadata, metadataHandle, ObjectKind::Metadata);
  if (!metadata) {
    P->setError("invalid metadata handle");
    return false;
  }
  P->Metadata[slotOf(metadataHandle)] = nullptr;
  return true;
}

bool Builder::eraseNamedMetadata(Handle metadataHandle) {
  llvm::NamedMDNode *node =
      P->get(P->NamedMetadata, metadataHandle, ObjectKind::NamedMetadata);
  if (!node) {
    P->setError("invalid named metadata handle");
    return false;
  }
  P->NamedMetadata[slotOf(metadataHandle)] = nullptr;
  node->eraseFromParent();
  return true;
}

bool Builder::replaceAllUsesWith(Handle valueHandle, Handle replacementHandle) {
  llvm::Value *value = P->value(valueHandle);
  llvm::Value *replacement = P->value(replacementHandle);
  if (!value || !replacement) {
    P->setError("replaceAllUsesWith requires two values");
    return false;
  }
  if (value->getType() != replacement->getType()) {
    P->setError("replacement value has a different type");
    return false;
  }
  value->replaceAllUsesWith(replacement);
  return true;
}

bool Builder::addCallFunctionAttribute(Handle callHandle, Handle attribute) {
  auto *call = llvm::dyn_cast_or_null<llvm::CallBase>(P->value(callHandle));
  if (!call ||
      kindOf(attribute) != static_cast<uint32_t>(ObjectKind::Attribute) ||
      slotOf(attribute) >= P->Attributes.size()) {
    P->setError("call-site function attribute requires a call and attribute");
    return false;
  }
  call->addFnAttr(P->Attributes[slotOf(attribute)]);
  return true;
}

bool Builder::addCallReturnAttribute(Handle callHandle, Handle attribute) {
  auto *call = llvm::dyn_cast_or_null<llvm::CallBase>(P->value(callHandle));
  if (!call ||
      kindOf(attribute) != static_cast<uint32_t>(ObjectKind::Attribute) ||
      slotOf(attribute) >= P->Attributes.size()) {
    P->setError("call-site return attribute requires a call and attribute");
    return false;
  }
  call->addRetAttr(P->Attributes[slotOf(attribute)]);
  return true;
}

bool Builder::addCallParameterAttribute(Handle callHandle, unsigned index,
                                        Handle attribute) {
  auto *call = llvm::dyn_cast_or_null<llvm::CallBase>(P->value(callHandle));
  if (!call ||
      kindOf(attribute) != static_cast<uint32_t>(ObjectKind::Attribute) ||
      slotOf(attribute) >= P->Attributes.size() || index >= call->arg_size()) {
    P->setError("call-site parameter attribute requires a valid call, index, "
                "and attribute");
    return false;
  }
  call->addParamAttr(index, P->Attributes[slotOf(attribute)]);
  return true;
}

unsigned Builder::functionArgumentCount(Handle functionHandle) const {
  auto *function = lookup(const_cast<Impl *>(P.get())->Functions,
                          functionHandle, ObjectKind::Function);
  return function ? function->arg_size() : 0;
}

Handle Builder::functionArgument(Handle functionHandle, unsigned index) const {
  auto *function = lookup(const_cast<Impl *>(P.get())->Functions,
                          functionHandle, ObjectKind::Function);
  if (!function || index >= function->arg_size())
    return InvalidHandle;
  return const_cast<Impl *>(P.get())->addValue(function->getArg(index));
}

unsigned Builder::functionBlockCount(Handle functionHandle) const {
  auto *function = lookup(const_cast<Impl *>(P.get())->Functions,
                          functionHandle, ObjectKind::Function);
  return function ? function->size() : 0;
}

Handle Builder::functionBlock(Handle functionHandle, unsigned index) const {
  auto *function = lookup(const_cast<Impl *>(P.get())->Functions,
                          functionHandle, ObjectKind::Function);
  if (!function || index >= function->size())
    return InvalidHandle;
  llvm::BasicBlock *block = &*std::next(function->begin(), index);
  const_cast<Impl *>(P.get())->Blocks.push_back(block);
  return makeHandle(ObjectKind::Block,
                    static_cast<uint32_t>(P->Blocks.size() - 1));
}

unsigned Builder::blockInstructionCount(Handle blockHandle) const {
  auto *block = lookup(const_cast<Impl *>(P.get())->Blocks, blockHandle,
                       ObjectKind::Block);
  return block ? block->size() : 0;
}

Handle Builder::blockInstruction(Handle blockHandle, unsigned index) const {
  auto *block = lookup(const_cast<Impl *>(P.get())->Blocks, blockHandle,
                       ObjectKind::Block);
  if (!block || index >= block->size())
    return InvalidHandle;
  auto it = block->begin();
  std::advance(it, index);
  return const_cast<Impl *>(P.get())->addValue(&*it);
}

unsigned Builder::instructionOperandCount(Handle instructionHandle) const {
  auto *instruction = llvm::dyn_cast_or_null<llvm::Instruction>(
      const_cast<Impl *>(P.get())->value(instructionHandle));
  return instruction ? instruction->getNumOperands() : 0;
}

Handle Builder::instructionOperand(Handle instructionHandle,
                                   unsigned index) const {
  auto *instruction = llvm::dyn_cast_or_null<llvm::Instruction>(
      const_cast<Impl *>(P.get())->value(instructionHandle));
  if (!instruction || index >= instruction->getNumOperands())
    return InvalidHandle;
  return const_cast<Impl *>(P.get())->addValue(instruction->getOperand(index));
}

unsigned Builder::instructionOpcode(Handle instructionHandle) const {
  auto *instruction = llvm::dyn_cast_or_null<llvm::Instruction>(
      const_cast<Impl *>(P.get())->value(instructionHandle));
  return instruction ? instruction->getOpcode() : ~0u;
}

uint16_t Builder::instructionFlags(Handle instructionHandle) const {
  auto *instruction = llvm::dyn_cast_or_null<llvm::Instruction>(
      const_cast<Impl *>(P.get())->value(instructionHandle));
  if (!instruction)
    return 0;
  uint16_t flags = 0;
  if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(instruction)) {
    if (binary->hasNoUnsignedWrap())
      flags |= 1;
    if (binary->hasNoSignedWrap())
      flags |= 2;
    if (binary->isExact())
      flags |= 4;
  }
  if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(instruction)) {
    if (gep->isInBounds())
      flags |= 8;
  }
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(instruction)) {
    if (load->isVolatile())
      flags |= 16;
    if (load->isAtomic())
      flags |= 32;
  }
  if (auto *store = llvm::dyn_cast<llvm::StoreInst>(instruction)) {
    if (store->isVolatile())
      flags |= 16;
    if (store->isAtomic())
      flags |= 32;
  }
  return flags;
}

Handle Builder::instructionResultType(Handle instructionHandle) const {
  auto *instruction = llvm::dyn_cast_or_null<llvm::Instruction>(
      const_cast<Impl *>(P.get())->value(instructionHandle));
  if (!instruction || instruction->getType()->isVoidTy())
    return InvalidHandle;
  const_cast<Impl *>(P.get())->Types.push_back(instruction->getType());
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

unsigned Builder::valueUseCount(Handle valueHandle) const {
  llvm::Value *value = const_cast<Impl *>(P.get())->value(valueHandle);
  return value ? static_cast<unsigned>(value->getNumUses()) : 0;
}

Handle Builder::valueUse(Handle valueHandle, unsigned index) const {
  llvm::Value *value = const_cast<Impl *>(P.get())->value(valueHandle);
  if (!value || index >= value->getNumUses())
    return InvalidHandle;
  auto it = value->user_begin();
  std::advance(it, index);
  llvm::User *user = *it;
  return const_cast<Impl *>(P.get())->addValue(user);
}

unsigned Builder::functionAttributeCount(Handle functionHandle) const {
  auto *function = lookup(const_cast<Impl *>(P.get())->Functions,
                          functionHandle, ObjectKind::Function);
  return function ? function->getAttributes().getFnAttrs().getNumAttributes()
                  : 0;
}

Handle Builder::functionAttribute(Handle functionHandle, unsigned index) const {
  auto *function = lookup(const_cast<Impl *>(P.get())->Functions,
                          functionHandle, ObjectKind::Function);
  if (!function ||
      index >= function->getAttributes().getFnAttrs().getNumAttributes())
    return InvalidHandle;
  const llvm::Attribute &attribute =
      function->getAttributes().getFnAttrs().begin()[index];
  auto *impl = const_cast<Impl *>(P.get());
  impl->Attributes.push_back(attribute);
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(impl->Attributes.size() - 1));
}

unsigned Builder::returnAttributeCount(Handle functionHandle) const {
  auto *function = lookup(const_cast<Impl *>(P.get())->Functions,
                          functionHandle, ObjectKind::Function);
  return function ? function->getAttributes().getRetAttrs().getNumAttributes()
                  : 0;
}

Handle Builder::returnAttribute(Handle functionHandle, unsigned index) const {
  auto *function = lookup(const_cast<Impl *>(P.get())->Functions,
                          functionHandle, ObjectKind::Function);
  if (!function ||
      index >= function->getAttributes().getRetAttrs().getNumAttributes())
    return InvalidHandle;
  const llvm::Attribute &attribute =
      function->getAttributes().getRetAttrs().begin()[index];
  auto *impl = const_cast<Impl *>(P.get());
  impl->Attributes.push_back(attribute);
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(impl->Attributes.size() - 1));
}

unsigned Builder::parameterAttributeCount(Handle functionHandle,
                                          unsigned parameter) const {
  auto *function = lookup(const_cast<Impl *>(P.get())->Functions,
                          functionHandle, ObjectKind::Function);
  if (!function || parameter >= function->arg_size())
    return 0;
  return function->getAttributes().getParamAttrs(parameter).getNumAttributes();
}

Handle Builder::parameterAttribute(Handle functionHandle, unsigned parameter,
                                   unsigned index) const {
  auto *function = lookup(const_cast<Impl *>(P.get())->Functions,
                          functionHandle, ObjectKind::Function);
  if (!function || parameter >= function->arg_size())
    return InvalidHandle;
  llvm::AttributeSet attributes =
      function->getAttributes().getParamAttrs(parameter);
  if (index >= attributes.getNumAttributes())
    return InvalidHandle;
  auto *impl = const_cast<Impl *>(P.get());
  impl->Attributes.push_back(attributes.begin()[index]);
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(impl->Attributes.size() - 1));
}

unsigned Builder::globalAttributeCount(Handle) const { return 0; }

Handle Builder::globalAttribute(Handle, unsigned) const {
  return InvalidHandle;
}

unsigned Builder::instructionAttributeCount(Handle instructionHandle) const {
  auto *call = llvm::dyn_cast_or_null<llvm::CallBase>(
      const_cast<Impl *>(P.get())->value(instructionHandle));
  return call ? call->getAttributes().getFnAttrs().getNumAttributes() : 0;
}

Handle Builder::instructionAttribute(Handle instructionHandle,
                                     unsigned index) const {
  auto *call = llvm::dyn_cast_or_null<llvm::CallBase>(
      const_cast<Impl *>(P.get())->value(instructionHandle));
  if (!call || index >= call->getAttributes().getFnAttrs().getNumAttributes())
    return InvalidHandle;
  auto *impl = const_cast<Impl *>(P.get());
  impl->Attributes.push_back(call->getAttributes().getFnAttrs().begin()[index]);
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(impl->Attributes.size() - 1));
}

Handle Builder::lookupFunction(llvm::StringRef name) const {
  llvm::Function *function = Module->getFunction(name);
  if (!function)
    return InvalidHandle;
  for (size_t i = 0; i != P->Functions.size(); ++i)
    if (P->Functions[i] == function)
      return makeHandle(ObjectKind::Function, static_cast<uint32_t>(i));
  return const_cast<Impl *>(P.get())->addValue(function);
}

Handle Builder::lookupGlobal(llvm::StringRef name) const {
  llvm::GlobalVariable *global = Module->getNamedGlobal(name);
  if (!global)
    return InvalidHandle;
  for (size_t i = 0; i != P->Globals.size(); ++i)
    if (P->Globals[i] == global)
      return makeHandle(ObjectKind::Global, static_cast<uint32_t>(i));
  return const_cast<Impl *>(P.get())->addValue(global);
}

bool Builder::structIsPacked(Handle typeHandle) const {
  auto *type = llvm::dyn_cast_or_null<llvm::StructType>(
      lookup(const_cast<Impl *>(P.get())->Types, typeHandle, ObjectKind::Type));
  return type && type->isPacked();
}

bool Builder::structIsOpaque(Handle typeHandle) const {
  auto *type = llvm::dyn_cast_or_null<llvm::StructType>(
      lookup(const_cast<Impl *>(P.get())->Types, typeHandle, ObjectKind::Type));
  return type && type->isOpaque();
}

bool Builder::vectorIsScalable(Handle typeHandle) const {
  auto *type = llvm::dyn_cast_or_null<llvm::VectorType>(
      lookup(const_cast<Impl *>(P.get())->Types, typeHandle, ObjectKind::Type));
  return type && type->getElementCount().isScalable();
}

Handle Builder::attributeString(llvm::StringRef name, llvm::StringRef value) {
  P->Attributes.push_back(
      llvm::Attribute::get(Module->getContext(), name, value));
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

Handle Builder::attributeInteger(llvm::StringRef name, uint64_t value) {
  llvm::Attribute attribute;
  if (name == "align")
    attribute = llvm::Attribute::getWithAlignment(
        Module->getContext(), llvm::Align(value ? value : 1));
  else if (name == "stackalign")
    attribute = llvm::Attribute::getWithStackAlignment(
        Module->getContext(), llvm::Align(value ? value : 1));
  else if (name == "dereferenceable")
    attribute = llvm::Attribute::getWithDereferenceableBytes(
        Module->getContext(), value);
  else if (name == "dereferenceable_or_null")
    attribute = llvm::Attribute::getWithDereferenceableOrNullBytes(
        Module->getContext(), value);
  else if (name == "allocsize")
    attribute = llvm::Attribute::getWithAllocSizeArgs(
        Module->getContext(), static_cast<unsigned>(value), std::nullopt);
  else if (name == "nofpclass")
    attribute = llvm::Attribute::getWithNoFPClass(
        Module->getContext(), static_cast<llvm::FPClassTest>(value));
  else if (name == "uwtable")
    attribute = llvm::Attribute::getWithUWTableKind(
        Module->getContext(), static_cast<llvm::UWTableKind>(value));
  else if (name == "allockind")
    attribute = llvm::Attribute::getWithAllocKind(
        Module->getContext(), static_cast<llvm::AllocFnKind>(value));
  else if (name == "memory")
    attribute = llvm::Attribute::getWithMemoryEffects(
        Module->getContext(),
        llvm::MemoryEffects::createFromIntValue(static_cast<uint32_t>(value)));
  else {
    llvm::Attribute::AttrKind kind = llvm::Attribute::getAttrKindFromName(name);
    if (kind != llvm::Attribute::None)
      attribute = llvm::Attribute::get(Module->getContext(), kind, value);
    else
      attribute = llvm::Attribute::get(Module->getContext(), name);
  }
  P->Attributes.push_back(attribute);
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

Handle Builder::attributeType(llvm::StringRef name, Handle type) {
  llvm::Type *valueType = P->get(P->Types, type, ObjectKind::Type);
  if (!valueType) {
    P->setError("invalid attribute type handle");
    return InvalidHandle;
  }
  llvm::Attribute attribute = llvm::Attribute::get(Module->getContext(), name);
  if (name == "byval")
    attribute =
        llvm::Attribute::getWithByValType(Module->getContext(), valueType);
  else if (name == "byref")
    attribute =
        llvm::Attribute::getWithByRefType(Module->getContext(), valueType);
  else if (name == "sret")
    attribute =
        llvm::Attribute::getWithStructRetType(Module->getContext(), valueType);
  else if (name == "preallocated")
    attribute = llvm::Attribute::getWithPreallocatedType(Module->getContext(),
                                                         valueType);
  else if (name == "elementtype")
    attribute = llvm::Attribute::get(Module->getContext(),
                                     llvm::Attribute::ElementType, valueType);
  P->Attributes.push_back(attribute);
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

Handle Builder::attributeAlignment(uint64_t alignment) {
  return attributeInteger("align", alignment);
}

Handle Builder::attributeMemory(unsigned kind) {
  llvm::MemoryEffects effects = llvm::MemoryEffects::none();
  switch (kind) {
  case 1:
    effects = llvm::MemoryEffects::readOnly();
    break;
  case 2:
    effects = llvm::MemoryEffects::writeOnly();
    break;
  case 3:
    effects = llvm::MemoryEffects::argMemOnly();
    break;
  case 4:
    effects = llvm::MemoryEffects::inaccessibleMemOnly();
    break;
  case 5:
    effects = llvm::MemoryEffects::otherMemOnly();
    break;
  default:
    effects = llvm::MemoryEffects::none();
    break;
  }
  P->Attributes.push_back(
      llvm::Attribute::getWithMemoryEffects(Module->getContext(), effects));
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

Handle Builder::attributeCaptures(unsigned captures) {
  llvm::CaptureInfo info =
      captures ? llvm::CaptureInfo::all() : llvm::CaptureInfo::none();
  P->Attributes.push_back(
      llvm::Attribute::getWithCaptureInfo(Module->getContext(), info));
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

Handle Builder::attributeAllocSize(llvm::ArrayRef<uint32_t> sizes) {
  if (sizes.empty() || sizes.size() > 2) {
    P->setError("allocsize expects one or two indices");
    return InvalidHandle;
  }
  P->Attributes.push_back(llvm::Attribute::getWithAllocSizeArgs(
      Module->getContext(), sizes[0],
      sizes.size() == 2 ? std::optional<unsigned>(sizes[1]) : std::nullopt));
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

Handle Builder::attributeAllocFamily(llvm::StringRef family) {
  return attributeString("alloc-family", family);
}

Handle Builder::attributeRange(uint64_t start, uint64_t end) {
  llvm::ConstantRange range(llvm::APInt(64, start), llvm::APInt(64, end));
  P->Attributes.push_back(llvm::Attribute::get(Module->getContext(),
                                               llvm::Attribute::Range, range));
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

Handle Builder::attributeVScaleRange(uint32_t min, uint32_t max) {
  P->Attributes.push_back(
      llvm::Attribute::getWithVScaleRangeArgs(Module->getContext(), min, max));
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

Handle Builder::attributeUWTable(unsigned kind) {
  P->Attributes.push_back(llvm::Attribute::getWithUWTableKind(
      Module->getContext(), static_cast<llvm::UWTableKind>(kind)));
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

Handle Builder::attributeNoFPClass(uint64_t mask) {
  P->Attributes.push_back(llvm::Attribute::getWithNoFPClass(
      Module->getContext(), static_cast<llvm::FPClassTest>(mask)));
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

Handle Builder::attributeDenormal(llvm::StringRef mode) {
  return attributeString("denormal-fp-math", mode);
}

Handle Builder::attributeAllocKind(uint64_t mask) {
  P->Attributes.push_back(llvm::Attribute::getWithAllocKind(
      Module->getContext(), static_cast<llvm::AllocFnKind>(mask)));
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

Handle Builder::metadataIntegerWidth(unsigned bits, uint64_t value) {
  P->Metadata.push_back(llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(
      llvm::IntegerType::get(Module->getContext(), bits ? bits : 1), value)));
  return makeHandle(ObjectKind::Metadata,
                    static_cast<uint32_t>(P->Metadata.size() - 1));
}

Handle Builder::metadataNode(llvm::ArrayRef<Handle> operands) {
  llvm::SmallVector<llvm::Metadata *, 8> metadata;
  for (Handle operand : operands) {
    if (kindOf(operand) != static_cast<uint32_t>(ObjectKind::Metadata) ||
        slotOf(operand) >= P->Metadata.size()) {
      P->setError("invalid metadata operand handle");
      return InvalidHandle;
    }
    metadata.push_back(P->Metadata[slotOf(operand)]);
  }
  P->Metadata.push_back(llvm::MDNode::get(Module->getContext(), metadata));
  return makeHandle(ObjectKind::Metadata,
                    static_cast<uint32_t>(P->Metadata.size() - 1));
}

Handle Builder::metadataDistinctNode(llvm::ArrayRef<Handle> operands) {
  llvm::SmallVector<llvm::Metadata *, 8> values;
  for (Handle operand : operands) {
    llvm::Metadata *metadata =
        P->get(P->Metadata, operand, ObjectKind::Metadata);
    if (!metadata) {
      P->setError("invalid metadata operand");
      return InvalidHandle;
    }
    values.push_back(metadata);
  }
  return P->addMetadata(
      llvm::MDNode::getDistinct(Module->getContext(), values));
}

Handle Builder::metadataFloat(double value) {
  return P->addMetadata(llvm::ConstantAsMetadata::get(
      llvm::ConstantFP::get(Module->getContext(), llvm::APFloat(value))));
}

Handle Builder::metadataNull() {
  return P->addMetadata(
      llvm::ConstantAsMetadata::get(llvm::ConstantPointerNull::get(
          llvm::PointerType::get(Module->getContext(), 0))));
}

Handle Builder::metadataGlobal(Handle valueHandle) {
  llvm::Value *value = P->value(valueHandle);
  if (!value || !llvm::isa<llvm::GlobalValue>(value)) {
    P->setError("metadataGlobal requires a global value");
    return InvalidHandle;
  }
  return P->addMetadata(llvm::ValueAsMetadata::get(value));
}

bool Builder::attachValueMetadata(Handle valueHandle, llvm::StringRef kind,
                                  Handle metadataHandle) {
  llvm::Value *value = P->value(valueHandle);
  auto *metadata = P->get(P->Metadata, metadataHandle, ObjectKind::Metadata);
  auto *node = llvm::dyn_cast_or_null<llvm::MDNode>(metadata);
  if (!value || !node) {
    P->setError("attachValueMetadata requires a value and an MDNode");
    return false;
  }
  if (auto *instruction = llvm::dyn_cast<llvm::Instruction>(value))
    instruction->setMetadata(kind, node);
  else if (auto *global = llvm::dyn_cast<llvm::GlobalObject>(value))
    global->setMetadata(kind, node);
  else {
    P->setError("attachValueMetadata requires an instruction or global value");
    return false;
  }
  return true;
}

bool Builder::attachMetadata(Handle instruction, llvm::StringRef kind,
                             Handle metadata) {
  llvm::Value *value = P->get(P->Values, instruction, ObjectKind::Value);
  auto *inst = llvm::dyn_cast_or_null<llvm::Instruction>(value);
  if (!inst ||
      kindOf(metadata) != static_cast<uint32_t>(ObjectKind::Metadata) ||
      slotOf(metadata) >= P->Metadata.size()) {
    P->setError("invalid metadata attachment");
    return false;
  }
  auto *node = llvm::dyn_cast<llvm::MDNode>(P->Metadata[slotOf(metadata)]);
  if (!node) {
    P->setError("metadata attachment requires an MDNode");
    return false;
  }
  inst->setMetadata(kind, node);
  return true;
}

Handle Builder::namedMetadata(llvm::StringRef name,
                              llvm::ArrayRef<Handle> operands) {
  llvm::NamedMDNode *named = Module->getOrInsertNamedMetadata(name);
  for (Handle operand : operands) {
    if (kindOf(operand) != static_cast<uint32_t>(ObjectKind::Metadata) ||
        slotOf(operand) >= P->Metadata.size()) {
      P->setError("invalid named metadata operand");
      return InvalidHandle;
    }
    auto *node = llvm::dyn_cast<llvm::MDNode>(P->Metadata[slotOf(operand)]);
    if (!node) {
      P->setError("named metadata requires MDNode operands");
      return InvalidHandle;
    }
    named->addOperand(node);
  }
  if (P->NamedMetadata.empty() || P->NamedMetadata.back() != named) {
    P->NamedMetadata.push_back(named);
  }
  for (size_t i = 0; i < P->NamedMetadata.size(); ++i)
    if (P->NamedMetadata[i] == named)
      return makeHandle(ObjectKind::NamedMetadata, static_cast<uint32_t>(i));
  return InvalidHandle;
}

bool Builder::isValidHandle(Handle handle) const {
  switch (static_cast<ObjectKind>(kindOf(handle))) {
  case ObjectKind::Module:
    return slotOf(handle) == 0;
  case ObjectKind::Type:
    return slotOf(handle) < P->Types.size();
  case ObjectKind::Function:
    return slotOf(handle) < P->Functions.size() &&
           P->Functions[slotOf(handle)] != nullptr;
  case ObjectKind::Global:
    return slotOf(handle) < P->Globals.size() &&
           P->Globals[slotOf(handle)] != nullptr;
  case ObjectKind::Block:
    return slotOf(handle) < P->Blocks.size() &&
           P->Blocks[slotOf(handle)] != nullptr;
  case ObjectKind::Value:
    return slotOf(handle) < P->Values.size() &&
           P->Values[slotOf(handle)] != nullptr;
  case ObjectKind::Attribute:
    return slotOf(handle) < P->Attributes.size();
  case ObjectKind::Metadata:
    return slotOf(handle) < P->Metadata.size() &&
           P->Metadata[slotOf(handle)] != nullptr;
  case ObjectKind::NamedMetadata:
    return slotOf(handle) < P->NamedMetadata.size() &&
           P->NamedMetadata[slotOf(handle)] != nullptr;
  }
  return false;
}

Handle Builder::constantInteger(Handle type, uint64_t value) {
  auto *integerType = llvm::dyn_cast_or_null<llvm::IntegerType>(
      P->get(P->Types, type, ObjectKind::Type));
  if (!integerType) {
    P->setError("constantInteger requires an integer type");
    return InvalidHandle;
  }
  return P->addValue(llvm::ConstantInt::get(
      integerType, llvm::APInt(integerType->getBitWidth(), value, true)));
}
Handle Builder::constantInteger(Handle type, const llvm::APInt &value) {
  auto *integerType = llvm::dyn_cast_or_null<llvm::IntegerType>(
      P->get(P->Types, type, ObjectKind::Type));
  if (!integerType) {
    P->setError("constantInteger requires an integer type");
    return InvalidHandle;
  }
  return P->addValue(llvm::ConstantInt::get(
      integerType, value.sextOrTrunc(integerType->getBitWidth())));
}

Handle Builder::constantByte(Handle typeHandle, const llvm::APInt &value) {
  llvm::Type *type = P->get(P->Types, typeHandle, ObjectKind::Type);
  auto *byteType = llvm::dyn_cast_or_null<llvm::ByteType>(type);
  if (!byteType) {
    P->setError("constantByte requires a byte type");
    return InvalidHandle;
  }
  return P->addValue(llvm::ConstantByte::get(byteType, value));
}

Handle Builder::constantFloat(Handle type, double value) {
  llvm::Type *constantType = P->get(P->Types, type, ObjectKind::Type);
  if (!constantType || !constantType->isFloatingPointTy()) {
    P->setError("constantFloat requires a floating-point type");
    return InvalidHandle;
  }
  return P->addValue(llvm::ConstantFP::get(constantType, value));
}

Handle Builder::constantFloatBits(Handle type, const llvm::APInt &bits) {
  llvm::Type *constantType = P->get(P->Types, type, ObjectKind::Type);
  if (!constantType || !constantType->isFloatingPointTy()) {
    P->setError("constantFloatBits requires a floating-point type");
    return InvalidHandle;
  }
  const llvm::fltSemantics &semantics = constantType->getFltSemantics();
  unsigned width = llvm::APFloat::semanticsSizeInBits(semantics);
  return P->addValue(llvm::ConstantFP::get(
      Module->getContext(), llvm::APFloat(semantics, bits.sextOrTrunc(width))));
}

Handle Builder::constantGEP(Handle sourceType, Handle pointer,
                            llvm::ArrayRef<Handle> indices, bool inbounds) {
  llvm::Type *type = P->get(P->Types, sourceType, ObjectKind::Type);
  auto *base = llvm::dyn_cast_or_null<llvm::Constant>(P->value(pointer));
  if (!type || !base) {
    P->setError("constant gep requires a source type and pointer");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Constant *, 4> values;
  for (Handle index : indices) {
    auto *constant = llvm::dyn_cast_or_null<llvm::Constant>(P->value(index));
    if (!constant) {
      P->setError("constant gep indices must be constants");
      return InvalidHandle;
    }
    values.push_back(constant);
  }
  return P->addValue(llvm::ConstantExpr::getGetElementPtr(
      Module->getDataLayout(), type, base, values,
      inbounds ? llvm::GEPNoWrapFlags::inBounds()
               : llvm::GEPNoWrapFlags::none()));
}

Handle Builder::constantICmp(unsigned predicate, Handle lhs, Handle rhs) {
  auto *left = llvm::dyn_cast_or_null<llvm::Constant>(P->value(lhs));
  auto *right = llvm::dyn_cast_or_null<llvm::Constant>(P->value(rhs));
  if (!left || !right) {
    P->setError("constant icmp requires constants");
    return InvalidHandle;
  }
  return P->addValue(llvm::ConstantFoldCompareInstruction(
      static_cast<llvm::CmpInst::Predicate>(predicate), left, right));
}

Handle Builder::constantSelect(Handle condition, Handle trueValue,
                               Handle falseValue) {
  auto *cond = llvm::dyn_cast_or_null<llvm::Constant>(P->value(condition));
  auto *ifTrue = llvm::dyn_cast_or_null<llvm::Constant>(P->value(trueValue));
  auto *ifFalse = llvm::dyn_cast_or_null<llvm::Constant>(P->value(falseValue));
  if (!cond || !ifTrue || !ifFalse) {
    P->setError("constant select requires constants");
    return InvalidHandle;
  }
  return P->addValue(
      llvm::ConstantFoldSelectInstruction(cond, ifTrue, ifFalse));
}

Handle Builder::constantZero(Handle type) {
  llvm::Type *valueType = P->get(P->Types, type, ObjectKind::Type);
  if (!valueType) {
    P->setError("invalid constant type handle");
    return InvalidHandle;
  }
  return P->addValue(llvm::Constant::getNullValue(valueType));
}

Handle Builder::constantNull(Handle type) { return constantZero(type); }

Handle Builder::undef(Handle type) {
  llvm::Type *valueType = P->get(P->Types, type, ObjectKind::Type);
  if (!valueType) {
    P->setError("invalid undef type handle");
    return InvalidHandle;
  }
  return P->addValue(llvm::UndefValue::get(valueType));
}

Handle Builder::poison(Handle type) {
  llvm::Type *valueType = P->get(P->Types, type, ObjectKind::Type);
  if (!valueType) {
    P->setError("invalid poison type handle");
    return InvalidHandle;
  }
  return P->addValue(llvm::PoisonValue::get(valueType));
}

Handle Builder::constantExpr(unsigned opcode, Handle typeHandle,
                             llvm::ArrayRef<Handle> operands,
                             unsigned predicate) {
  llvm::Type *type = P->get(P->Types, typeHandle, ObjectKind::Type);
  if (!type) {
    P->setError("constant expression requires a result type");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Constant *, 4> values;
  for (Handle operand : operands) {
    auto *constant = llvm::dyn_cast_or_null<llvm::Constant>(P->value(operand));
    if (!constant) {
      P->setError("constant expression operands must be constants");
      return InvalidHandle;
    }
    values.push_back(constant);
  }
  llvm::Constant *result = nullptr;
  switch (opcode) {
  case llvm::Instruction::Add:
    if (values.size() == 2)
      result = llvm::ConstantExpr::getAdd(values[0], values[1]);
    break;
  case llvm::Instruction::Sub:
    if (values.size() == 2)
      result = llvm::ConstantExpr::getSub(values[0], values[1]);
    break;
  case llvm::Instruction::Xor:
    if (values.size() == 2)
      result = llvm::ConstantExpr::getXor(values[0], values[1]);
    break;
  case llvm::Instruction::Trunc:
  case llvm::Instruction::ZExt:
  case llvm::Instruction::SExt:
  case llvm::Instruction::FPTrunc:
  case llvm::Instruction::FPExt:
  case llvm::Instruction::FPToUI:
  case llvm::Instruction::FPToSI:
  case llvm::Instruction::UIToFP:
  case llvm::Instruction::SIToFP:
  case llvm::Instruction::PtrToInt:
  case llvm::Instruction::IntToPtr:
  case llvm::Instruction::BitCast:
  case llvm::Instruction::AddrSpaceCast:
    if (values.size() == 1)
      result = llvm::ConstantExpr::getCast(
          static_cast<llvm::Instruction::CastOps>(opcode), values[0], type);
    break;
  case llvm::Instruction::GetElementPtr:
    if (!values.empty())
      result = llvm::ConstantExpr::getGetElementPtr(
          Module->getDataLayout(), type, values[0],
          llvm::ArrayRef<llvm::Constant *>(values).drop_front(),
          llvm::GEPNoWrapFlags::none());
    break;
  case llvm::Instruction::ICmp:
    if (values.size() == 2 &&
        llvm::CmpInst::isIntPredicate(
            static_cast<llvm::CmpInst::Predicate>(predicate)))
      result = llvm::ConstantFoldCompareInstruction(
          static_cast<llvm::CmpInst::Predicate>(predicate), values[0],
          values[1]);
    break;
  case llvm::Instruction::FCmp:
    if (values.size() == 2 &&
        llvm::CmpInst::isFPPredicate(
            static_cast<llvm::CmpInst::Predicate>(predicate)))
      result = llvm::ConstantFoldCompareInstruction(
          static_cast<llvm::CmpInst::Predicate>(predicate), values[0],
          values[1]);
    break;
  case llvm::Instruction::Select:
    if (values.size() == 3)
      result =
          llvm::ConstantFoldSelectInstruction(values[0], values[1], values[2]);
    break;
  case llvm::Instruction::ShuffleVector:
    if (values.size() == 3) {
      auto *mask = llvm::dyn_cast<llvm::ConstantDataVector>(values[2]);
      if (mask) {
        llvm::SmallVector<int, 8> maskValues;
        for (unsigned i = 0; i != mask->getNumElements(); ++i)
          maskValues.push_back(
              static_cast<int>(mask->getElementAsAPInt(i).getSExtValue()));
        result = llvm::ConstantExpr::getShuffleVector(values[0], values[1],
                                                      maskValues);
      }
    }
    break;
  default:
    break;
  }
  if (!result) {
    P->setError("unsupported constant expression opcode or operands");
    return InvalidHandle;
  }
  if (opcode != llvm::Instruction::GetElementPtr && result->getType() != type) {
    P->setError("constant expression result type does not match");
    return InvalidHandle;
  }
  return P->addValue(result);
}

Handle Builder::instruction(unsigned opcode, Handle blockHandle,
                            llvm::ArrayRef<Handle> operands, Handle resultType,
                            llvm::StringRef name) {
  llvm::BasicBlock *block = P->get(P->Blocks, blockHandle, ObjectKind::Block);
  if (!block) {
    P->setError("invalid block handle");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Value *, 8> values;
  for (Handle operand : operands) {
    llvm::Value *value = P->get(P->Values, operand, ObjectKind::Value);
    if (!value &&
        kindOf(operand) == static_cast<uint32_t>(ObjectKind::Function))
      value = P->get(P->Functions, operand, ObjectKind::Function);
    if (!value && kindOf(operand) == static_cast<uint32_t>(ObjectKind::Global))
      value = P->get(P->Globals, operand, ObjectKind::Global);
    if (!value && kindOf(operand) == static_cast<uint32_t>(ObjectKind::Block))
      value = P->get(P->Blocks, operand, ObjectKind::Block);
    if (!value) {
      P->setError("invalid operand handle");
      return InvalidHandle;
    }
    values.push_back(value);
  }
  unsigned requiredOperands = 0;
  switch (opcode) {
  case llvm::Instruction::Add:
  case llvm::Instruction::Sub:
  case llvm::Instruction::Mul:
  case llvm::Instruction::UDiv:
  case llvm::Instruction::SDiv:
  case llvm::Instruction::URem:
  case llvm::Instruction::SRem:
  case llvm::Instruction::And:
  case llvm::Instruction::Or:
  case llvm::Instruction::Xor:
  case llvm::Instruction::Shl:
  case llvm::Instruction::LShr:
  case llvm::Instruction::AShr:
  case llvm::Instruction::FAdd:
  case llvm::Instruction::FSub:
  case llvm::Instruction::FMul:
  case llvm::Instruction::FDiv:
  case llvm::Instruction::FRem:
  case llvm::Instruction::Store:
    requiredOperands = 2;
    break;
  case llvm::Instruction::Select:
  case llvm::Instruction::CondBr:
    requiredOperands = 3;
    break;
  case llvm::Instruction::ZExt:
  case llvm::Instruction::SExt:
  case llvm::Instruction::Trunc:
  case llvm::Instruction::PtrToInt:
  case llvm::Instruction::IntToPtr:
  case llvm::Instruction::BitCast:
  case llvm::Instruction::Load:
  case llvm::Instruction::Freeze:
  case llvm::Instruction::UncondBr:
  case llvm::Instruction::Call:
    requiredOperands = 1;
    break;
  default:
    break;
  }
  if (values.size() < requiredOperands) {
    P->setError("not enough operands for the instruction");
    return InvalidHandle;
  }
  llvm::Type *type = P->get(P->Types, resultType, ObjectKind::Type);
  if (resultType != InvalidHandle && !type) {
    P->setError("invalid result type handle");
    return InvalidHandle;
  }
  std::string operandError;
  if (!validateInstructionOperands(opcode, values, type, block, operandError)) {
    P->setError(operandError);
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  llvm::Value *result = nullptr;
  switch (opcode) {
  case llvm::Instruction::Add:
    result = builder.CreateAdd(values[0], values[1], name);
    break;
  case llvm::Instruction::Sub:
    result = builder.CreateSub(values[0], values[1], name);
    break;
  case llvm::Instruction::Mul:
    result = builder.CreateMul(values[0], values[1], name);
    break;
  case llvm::Instruction::UDiv:
    result = builder.CreateUDiv(values[0], values[1], name);
    break;
  case llvm::Instruction::SDiv:
    result = builder.CreateSDiv(values[0], values[1], name);
    break;
  case llvm::Instruction::URem:
    result = builder.CreateURem(values[0], values[1], name);
    break;
  case llvm::Instruction::SRem:
    result = builder.CreateSRem(values[0], values[1], name);
    break;
  case llvm::Instruction::And:
    result = builder.CreateAnd(values[0], values[1], name);
    break;
  case llvm::Instruction::Or:
    result = builder.CreateOr(values[0], values[1], name);
    break;
  case llvm::Instruction::Xor:
    result = builder.CreateXor(values[0], values[1], name);
    break;
  case llvm::Instruction::Shl:
    result = builder.CreateShl(values[0], values[1], name);
    break;
  case llvm::Instruction::LShr:
    result = builder.CreateLShr(values[0], values[1], name);
    break;
  case llvm::Instruction::AShr:
    result = builder.CreateAShr(values[0], values[1], name);
    break;
  case llvm::Instruction::FAdd:
    result = builder.CreateFAdd(values[0], values[1], name);
    break;
  case llvm::Instruction::FSub:
    result = builder.CreateFSub(values[0], values[1], name);
    break;
  case llvm::Instruction::FMul:
    result = builder.CreateFMul(values[0], values[1], name);
    break;
  case llvm::Instruction::FDiv:
    result = builder.CreateFDiv(values[0], values[1], name);
    break;
  case llvm::Instruction::FRem:
    result = builder.CreateFRem(values[0], values[1], name);
    break;
  case llvm::Instruction::ZExt:
    result = builder.CreateZExt(values[0], type, name);
    break;
  case llvm::Instruction::SExt:
    result = builder.CreateSExt(values[0], type, name);
    break;
  case llvm::Instruction::Trunc:
    result = builder.CreateTrunc(values[0], type, name);
    break;
  case llvm::Instruction::PtrToInt:
    result = builder.CreatePtrToInt(values[0], type, name);
    break;
  case llvm::Instruction::IntToPtr:
    result = builder.CreateIntToPtr(values[0], type, name);
    break;
  case llvm::Instruction::BitCast:
    result = builder.CreateBitCast(values[0], type, name);
    break;
  case llvm::Instruction::Load:
    result = builder.CreateLoad(type, values[0], name);
    break;
  case llvm::Instruction::Store:
    result = builder.CreateStore(values[0], values[1]);
    break;
  case llvm::Instruction::Select:
    result = builder.CreateSelect(values[0], values[1], values[2], name);
    break;
  case llvm::Instruction::Freeze:
    result = builder.CreateFreeze(values[0], name);
    break;
  case llvm::Instruction::Ret:
    result =
        values.empty() ? builder.CreateRetVoid() : builder.CreateRet(values[0]);
    break;
  case llvm::Instruction::UncondBr:
    result = builder.CreateBr(llvm::cast<llvm::BasicBlock>(values[0]));
    break;
  case llvm::Instruction::CondBr:
    result =
        builder.CreateCondBr(values[0], llvm::cast<llvm::BasicBlock>(values[1]),
                             llvm::cast<llvm::BasicBlock>(values[2]));
    break;
  case llvm::Instruction::Call: {
    if (values.empty()) {
      P->setError("call requires a callee");
      return InvalidHandle;
    }
    llvm::Value *callee = values[0];
    llvm::FunctionType *functionType = nullptr;
    if (auto *function = llvm::dyn_cast<llvm::Function>(callee))
      functionType = function->getFunctionType();
    else if (auto *function = llvm::dyn_cast<llvm::Function>(values[0]))
      functionType = function->getFunctionType();
    if (!functionType) {
      P->setError("call callee has no function type");
      return InvalidHandle;
    }
    llvm::SmallVector<llvm::Value *, 8> arguments(values.begin() + 1,
                                                  values.end());
    result = builder.CreateCall(functionType, callee, arguments, name);
    break;
  }
  default:
    P->setError("unsupported builder opcode");
    return InvalidHandle;
  }
  if (!result)
    return InvalidHandle;
  P->LastInstruction = llvm::dyn_cast<llvm::Instruction>(result);
  if (llvm::isa<llvm::Instruction>(result) && result->getType()->isVoidTy())
    return InvalidHandle;
  return P->addValue(result);
}

Handle Builder::instruction(unsigned opcode, Handle block,
                            llvm::ArrayRef<Handle> operands, Handle resultType,
                            llvm::StringRef name,
                            const InstructionFacts &facts) {
  Handle handle = instruction(opcode, block, operands, resultType, name);
  llvm::Instruction *instruction = P->LastInstruction;
  if (!instruction) {
    llvm::Value *value = P->value(handle);
    instruction = llvm::dyn_cast_or_null<llvm::Instruction>(value);
  }
  if (instruction)
    applyInstructionFacts(*Module, instruction, facts);
  return handle;
}

Handle Builder::ret(Handle blockHandle, Handle value) {
  return instruction(llvm::Instruction::Ret, blockHandle,
                     value == InvalidHandle ? llvm::ArrayRef<Handle>()
                                            : llvm::ArrayRef<Handle>(&value, 1),
                     InvalidHandle);
}

Handle Builder::br(Handle blockHandle, Handle target) {
  return instruction(llvm::Instruction::UncondBr, blockHandle,
                     llvm::ArrayRef<Handle>(&target, 1), InvalidHandle);
}

Handle Builder::condBr(Handle blockHandle, Handle condition, Handle trueTarget,
                       Handle falseTarget) {
  Handle operands[] = {condition, trueTarget, falseTarget};
  return instruction(llvm::Instruction::CondBr, blockHandle, operands,
                     InvalidHandle);
}

Handle Builder::add(Handle block, Handle lhs, Handle rhs, llvm::StringRef name,
                    uint16_t flags) {
  Handle operands[] = {lhs, rhs};
  InstructionFacts facts;
  facts.Flags = flags;
  return instruction(llvm::Instruction::Add, block, operands, InvalidHandle,
                     name, facts);
}

Handle Builder::sub(Handle block, Handle lhs, Handle rhs, llvm::StringRef name,
                    uint16_t flags) {
  Handle operands[] = {lhs, rhs};
  InstructionFacts facts;
  facts.Flags = flags;
  return instruction(llvm::Instruction::Sub, block, operands, InvalidHandle,
                     name, facts);
}

Handle Builder::mul(Handle block, Handle lhs, Handle rhs, llvm::StringRef name,
                    uint16_t flags) {
  Handle operands[] = {lhs, rhs};
  InstructionFacts facts;
  facts.Flags = flags;
  return instruction(llvm::Instruction::Mul, block, operands, InvalidHandle,
                     name, facts);
}

Handle Builder::icmp(unsigned predicate, Handle blockHandle, Handle lhs,
                     Handle rhs) {
  llvm::BasicBlock *block = P->get(P->Blocks, blockHandle, ObjectKind::Block);
  llvm::Value *left = P->get(P->Values, lhs, ObjectKind::Value);
  llvm::Value *right = P->get(P->Values, rhs, ObjectKind::Value);
  if (!block || !left || !right) {
    P->setError("invalid icmp operand");
    return InvalidHandle;
  }
  auto predicateValue = static_cast<llvm::CmpInst::Predicate>(predicate);
  if (!llvm::CmpInst::isIntPredicate(predicateValue)) {
    P->setError("invalid integer comparison predicate");
    return InvalidHandle;
  }
  if (left->getType() != right->getType() ||
      !(left->getType()->isIntegerTy() || left->getType()->isPointerTy() ||
        (left->getType()->isVectorTy() &&
         (llvm::cast<llvm::VectorType>(left->getType())
              ->getElementType()
              ->isIntegerTy() ||
          llvm::cast<llvm::VectorType>(left->getType())
              ->getElementType()
              ->isPointerTy())))) {
    P->setError("icmp operands must have the same integer or pointer type");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  return P->addValue(builder.CreateICmp(predicateValue, left, right));
}

Handle Builder::call(Handle block, Handle callee,
                     llvm::ArrayRef<Handle> arguments, llvm::StringRef name) {
  llvm::SmallVector<Handle, 8> operands;
  operands.push_back(callee);
  operands.append(arguments.begin(), arguments.end());
  return instruction(llvm::Instruction::Call, block, operands, InvalidHandle,
                     name);
}

Handle Builder::callWithFacts(Handle blockHandle, Handle callee,
                              llvm::ArrayRef<Handle> arguments,
                              const InstructionFacts &facts,
                              llvm::StringRef name) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *calleeValue = P->value(callee);
  if (!block || !calleeValue) {
    P->setError("invalid call operand");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Value *, 8> values;
  for (Handle argument : arguments) {
    llvm::Value *value = P->value(argument);
    if (!value) {
      P->setError("invalid call argument");
      return InvalidHandle;
    }
    values.push_back(value);
  }
  llvm::FunctionType *functionType = nullptr;
  if (auto *function = llvm::dyn_cast<llvm::Function>(calleeValue))
    functionType = function->getFunctionType();
  else if (facts.Extra0 != 0)
    functionType = llvm::dyn_cast_or_null<llvm::FunctionType>(
        P->get(P->Types, facts.Extra0, ObjectKind::Type));
  if (!functionType) {
    P->setError("call needs a direct function or a function type");
    return InvalidHandle;
  }
  std::string argumentError;
  if (!validateCallArguments(functionType, values, argumentError)) {
    P->setError(argumentError);
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  llvm::CallInst *call =
      builder.CreateCall(functionType, calleeValue, values, name);
  applyInstructionFacts(*Module, call, facts);
  P->LastInstruction = call;
  return P->addValue(call);
}

Handle Builder::fneg(Handle blockHandle, Handle valueHandle,
                     llvm::StringRef name) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *value = P->value(valueHandle);
  if (!block || !value) {
    P->setError("invalid fneg operand");
    return InvalidHandle;
  }
  if (!isFloatLike(value->getType())) {
    P->setError("fneg requires a floating-point operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  return P->addValue(builder.CreateFNeg(value, name));
}

Handle Builder::fcmp(unsigned predicate, Handle blockHandle, Handle lhs,
                     Handle rhs) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *left = P->value(lhs);
  llvm::Value *right = P->value(rhs);
  if (!block || !left || !right) {
    P->setError("invalid fcmp operand");
    return InvalidHandle;
  }
  auto predicateValue = static_cast<llvm::CmpInst::Predicate>(predicate);
  if (!llvm::CmpInst::isFPPredicate(predicateValue)) {
    P->setError("invalid floating-point comparison predicate");
    return InvalidHandle;
  }
  if (left->getType() != right->getType() || !isFloatLike(left->getType())) {
    P->setError("fcmp operands must have the same floating-point type");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  return P->addValue(builder.CreateFCmp(predicateValue, left, right));
}

Handle Builder::createAlloca(Handle blockHandle, Handle allocatedType,
                             Handle count, uint32_t alignment,
                             uint32_t addressSpace, uint16_t flags) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Type *type = P->get(P->Types, allocatedType, ObjectKind::Type);
  llvm::Value *countValue = count == InvalidHandle ? nullptr : P->value(count);
  if (!block || !type || (count != InvalidHandle && !countValue)) {
    P->setError("invalid alloca operand");
    return InvalidHandle;
  }
  if (!type->isSized() || type->isVoidTy() || type->isFunctionTy()) {
    P->setError("alloca requires a sized first-class allocated type");
    return InvalidHandle;
  }
  if (countValue && (!countValue->getType()->isIntegerTy() ||
                     countValue->getType()->getIntegerBitWidth() < 32)) {
    P->setError("alloca count must be an integer of at least 32 bits");
    return InvalidHandle;
  }
  if (alignment != 0 && !llvm::isPowerOf2_32(alignment)) {
    P->setError("alloca alignment must be a power of two");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  llvm::AllocaInst *result =
      builder.CreateAlloca(type, addressSpace, countValue);
  if (alignment)
    result->setAlignment(llvm::Align(alignment));
  result->setUsedWithInAlloca((flags & (1 << 6)) != 0);
  result->setSwiftError((flags & (1 << 8)) != 0);
  P->LastInstruction = result;
  return P->addValue(result);
}

Handle Builder::load(Handle block, Handle type, Handle pointer,
                     uint32_t alignment, bool isVolatile) {
  InstructionFacts facts;
  facts.Alignment = alignment;
  if (isVolatile)
    facts.Flags |= 16;
  return loadWithFacts(block, type, pointer, facts);
}

Handle Builder::loadWithFacts(Handle block, Handle type, Handle pointer,
                              const InstructionFacts &facts) {
  return instruction(llvm::Instruction::Load, block, {pointer}, type, "",
                     facts);
}

Handle Builder::store(Handle block, Handle value, Handle pointer,
                      uint32_t alignment, bool isVolatile) {
  InstructionFacts facts;
  facts.Alignment = alignment;
  if (isVolatile)
    facts.Flags |= 16;
  return storeWithFacts(block, value, pointer, facts);
}

Handle Builder::storeWithFacts(Handle block, Handle value, Handle pointer,
                               const InstructionFacts &facts) {
  instruction(llvm::Instruction::Store, block, {value, pointer}, InvalidHandle,
              "", facts);
  return InvalidHandle;
}

Handle Builder::gep(Handle block, Handle sourceType, Handle pointer,
                    llvm::ArrayRef<Handle> indices, bool inbounds) {
  InstructionFacts facts;
  if (inbounds)
    facts.Flags |= 8;
  return gepWithFacts(block, sourceType, pointer, indices, facts);
}

Handle Builder::gepWithFacts(Handle blockHandle, Handle sourceType,
                             Handle pointer, llvm::ArrayRef<Handle> indices,
                             const InstructionFacts &facts) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Type *type = P->get(P->Types, sourceType, ObjectKind::Type);
  llvm::Value *address = P->value(pointer);
  if (!block || !type || !address) {
    P->setError("invalid getelementptr operand");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Value *, 8> values;
  for (Handle index : indices) {
    llvm::Value *value = P->value(index);
    if (!value) {
      P->setError("invalid getelementptr index");
      return InvalidHandle;
    }
    values.push_back(value);
  }
  llvm::IRBuilder<> builder(block);
  llvm::Value *result = builder.CreateGEP(type, address, values);
  auto *instruction = llvm::dyn_cast<llvm::Instruction>(result);
  if (instruction)
    applyInstructionFacts(*Module, instruction, facts);
  P->LastInstruction = instruction;
  return P->addValue(result);
}

Handle Builder::cast(unsigned opcode, Handle blockHandle, Handle valueHandle,
                     Handle targetType) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *value = P->value(valueHandle);
  llvm::Type *type = P->get(P->Types, targetType, ObjectKind::Type);
  if (!block || !value || !type) {
    P->setError("invalid cast operand");
    return InvalidHandle;
  }
  if (opcode != llvm::Instruction::PtrToAddr &&
      !llvm::CastInst::castIsValid(
          static_cast<llvm::Instruction::CastOps>(opcode), value, type)) {
    P->setError("cast source and destination types are not compatible");
    return InvalidHandle;
  }
  if (opcode == llvm::Instruction::PtrToAddr &&
      !value->getType()->isPointerTy()) {
    P->setError("ptrtoaddr requires a pointer operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  llvm::Value *result = nullptr;
  switch (opcode) {
  case llvm::Instruction::Trunc:
    result = builder.CreateTrunc(value, type);
    break;
  case llvm::Instruction::ZExt:
    result = builder.CreateZExt(value, type);
    break;
  case llvm::Instruction::SExt:
    result = builder.CreateSExt(value, type);
    break;
  case llvm::Instruction::FPTrunc:
    result = builder.CreateFPTrunc(value, type);
    break;
  case llvm::Instruction::FPExt:
    result = builder.CreateFPExt(value, type);
    break;
  case llvm::Instruction::FPToUI:
    result = builder.CreateFPToUI(value, type);
    break;
  case llvm::Instruction::FPToSI:
    result = builder.CreateFPToSI(value, type);
    break;
  case llvm::Instruction::UIToFP:
    result = builder.CreateUIToFP(value, type);
    break;
  case llvm::Instruction::SIToFP:
    result = builder.CreateSIToFP(value, type);
    break;
  case llvm::Instruction::PtrToInt:
    result = builder.CreatePtrToInt(value, type);
    break;
  case llvm::Instruction::PtrToAddr:
    result = builder.CreatePtrToAddr(value);
    break;
  case llvm::Instruction::IntToPtr:
    result = builder.CreateIntToPtr(value, type);
    break;
  case llvm::Instruction::BitCast:
    result = builder.CreateBitCast(value, type);
    break;
  case llvm::Instruction::AddrSpaceCast:
    result = builder.CreateAddrSpaceCast(value, type);
    break;
  default:
    P->setError("unsupported cast opcode");
    return InvalidHandle;
  }
  return P->addValue(result);
}

Handle Builder::select(Handle blockHandle, Handle condition, Handle trueValue,
                       Handle falseValue) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *cond = P->value(condition);
  llvm::Value *trueV = P->value(trueValue);
  llvm::Value *falseV = P->value(falseValue);
  if (!block || !cond || !trueV || !falseV) {
    P->setError("invalid select operand");
    return InvalidHandle;
  }
  if (!isConditionType(cond->getType()) ||
      trueV->getType() != falseV->getType()) {
    P->setError("select requires an i1 condition and matching value types");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  return P->addValue(builder.CreateSelect(cond, trueV, falseV));
}

Handle Builder::phi(Handle blockHandle, Handle typeHandle,
                    llvm::ArrayRef<Handle> incomingValues,
                    llvm::ArrayRef<Handle> incomingBlocks) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Type *type = P->get(P->Types, typeHandle, ObjectKind::Type);
  if (!block || !type || incomingValues.size() != incomingBlocks.size()) {
    P->setError("invalid phi operand");
    return InvalidHandle;
  }
  if (!type->isFirstClassType() || type->isVoidTy()) {
    P->setError("phi requires a first-class value type");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  llvm::PHINode *phi = builder.CreatePHI(type, incomingValues.size());
  for (size_t i = 0; i != incomingValues.size(); ++i) {
    llvm::Value *value = P->value(incomingValues[i]);
    llvm::BasicBlock *incoming = P->block(incomingBlocks[i]);
    if (!value || !incoming) {
      P->setError("invalid phi incoming edge");
      return InvalidHandle;
    }
    if (value->getType() != type) {
      P->setError("phi incoming value does not match the result type");
      return InvalidHandle;
    }
    phi->addIncoming(value, incoming);
  }
  return P->addValue(phi);
}

Handle Builder::switchInst(Handle blockHandle, Handle condition,
                           Handle defaultBlock,
                           llvm::ArrayRef<Handle> caseValues,
                           llvm::ArrayRef<Handle> caseBlocks) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *cond = P->value(condition);
  llvm::BasicBlock *defaultDest = P->block(defaultBlock);
  if (!block || !cond || !defaultDest ||
      caseValues.size() != caseBlocks.size()) {
    P->setError("invalid switch operand");
    return InvalidHandle;
  }
  if (!cond->getType()->isIntegerTy()) {
    P->setError("switch condition must be an integer");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  llvm::SwitchInst *result = builder.CreateSwitch(cond, defaultDest);
  for (size_t i = 0; i != caseValues.size(); ++i) {
    auto *value = llvm::dyn_cast<llvm::ConstantInt>(P->value(caseValues[i]));
    llvm::BasicBlock *dest = P->block(caseBlocks[i]);
    if (!value || !dest) {
      P->setError("invalid switch case");
      return InvalidHandle;
    }
    if (value->getType() != cond->getType()) {
      P->setError("switch case value type does not match the condition");
      return InvalidHandle;
    }
    result->addCase(value, dest);
  }
  return P->addValue(result);
}

Handle Builder::indirectBr(Handle blockHandle, Handle address,
                           llvm::ArrayRef<Handle> destinations) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *value = P->value(address);
  if (!block || !value) {
    P->setError("invalid indirectbr operand");
    return InvalidHandle;
  }
  if (!value->getType()->isPointerTy()) {
    P->setError("indirectbr address must be a pointer");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  llvm::IndirectBrInst *result =
      builder.CreateIndirectBr(value, destinations.size());
  for (Handle destination : destinations) {
    llvm::BasicBlock *dest = P->block(destination);
    if (!dest) {
      P->setError("invalid indirectbr destination");
      return InvalidHandle;
    }
    result->addDestination(dest);
  }
  return P->addValue(result);
}

Handle Builder::invoke(Handle blockHandle, Handle callee,
                       llvm::ArrayRef<Handle> arguments, Handle normalBlock,
                       Handle unwindBlock, llvm::StringRef name,
                       Handle functionTypeHandle) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *calleeValue = P->value(callee);
  llvm::BasicBlock *normal = P->block(normalBlock);
  llvm::BasicBlock *unwind = P->block(unwindBlock);
  auto *function = llvm::dyn_cast_or_null<llvm::Function>(calleeValue);
  llvm::FunctionType *functionType =
      function ? function->getFunctionType()
               : llvm::dyn_cast_or_null<llvm::FunctionType>(
                     P->get(P->Types, functionTypeHandle, ObjectKind::Type));
  if (!block || !calleeValue || !functionType || !normal || !unwind) {
    P->setError("invalid invoke operand");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Value *, 8> values;
  for (Handle argument : arguments) {
    llvm::Value *value = P->value(argument);
    if (!value) {
      P->setError("invalid invoke argument");
      return InvalidHandle;
    }
    values.push_back(value);
  }
  std::string argumentError;
  if (!validateCallArguments(functionType, values, argumentError)) {
    P->setError(argumentError);
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  llvm::InvokeInst *result = builder.CreateInvoke(functionType, calleeValue,
                                                  normal, unwind, values, name);
  if (function)
    result->setAttributes(function->getAttributes());
  return P->addValue(result);
}

Handle Builder::callBr(Handle blockHandle, Handle callee,
                       llvm::ArrayRef<Handle> arguments,
                       Handle fallthroughBlock,
                       llvm::ArrayRef<Handle> indirectBlocks,
                       llvm::StringRef name, Handle functionTypeHandle) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *calleeValue = P->value(callee);
  llvm::BasicBlock *fallthroughDest = P->block(fallthroughBlock);
  auto *function = llvm::dyn_cast_or_null<llvm::Function>(calleeValue);
  llvm::FunctionType *functionType =
      function ? function->getFunctionType()
               : llvm::dyn_cast_or_null<llvm::FunctionType>(
                     P->get(P->Types, functionTypeHandle, ObjectKind::Type));
  if (!block || !calleeValue || !functionType || !fallthroughDest) {
    P->setError("invalid callbr operand");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Value *, 8> values;
  for (Handle argument : arguments) {
    llvm::Value *value = P->value(argument);
    if (!value) {
      P->setError("invalid callbr argument");
      return InvalidHandle;
    }
    values.push_back(value);
  }
  std::string argumentError;
  if (!validateCallArguments(functionType, values, argumentError)) {
    P->setError(argumentError);
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::BasicBlock *, 8> destinations;
  for (Handle destination : indirectBlocks) {
    llvm::BasicBlock *dest = P->block(destination);
    if (!dest) {
      P->setError("invalid callbr destination");
      return InvalidHandle;
    }
    destinations.push_back(dest);
  }
  llvm::IRBuilder<> builder(block);
  llvm::CallBrInst *result = builder.CreateCallBr(
      functionType, calleeValue, fallthroughDest, destinations, values, name);
  if (function)
    result->setAttributes(function->getAttributes());
  return P->addValue(result);
}

Handle Builder::resume(Handle blockHandle, Handle valueHandle) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *value = P->value(valueHandle);
  if (!block || !value) {
    P->setError("invalid resume operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  return P->addValue(builder.CreateResume(value));
}

Handle Builder::unreachable(Handle blockHandle) {
  llvm::BasicBlock *block = P->block(blockHandle);
  if (!block) {
    P->setError("invalid unreachable block");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  return P->addValue(builder.CreateUnreachable());
}

Handle Builder::fence(Handle blockHandle, unsigned ordering,
                      llvm::StringRef syncScope) {
  llvm::BasicBlock *block = P->block(blockHandle);
  if (!block) {
    P->setError("invalid fence block");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  llvm::SyncScope::ID scope =
      Module->getContext().getOrInsertSyncScopeID(syncScope);
  return P->addValue(
      builder.CreateFence(static_cast<llvm::AtomicOrdering>(ordering), scope));
}

Handle Builder::cmpxchg(Handle block, Handle pointer, Handle compare,
                        Handle newValue, unsigned successOrdering,
                        unsigned failureOrdering, bool weak) {
  InstructionFacts facts;
  facts.Predicate = static_cast<uint16_t>(successOrdering);
  facts.Extra0 = failureOrdering;
  if (weak)
    facts.Extra1 = 1;
  return cmpxchgWithFacts(block, pointer, compare, newValue, successOrdering,
                          failureOrdering, weak, facts);
}

Handle Builder::cmpxchgWithFacts(Handle blockHandle, Handle pointer,
                                 Handle compare, Handle newValue,
                                 unsigned successOrdering,
                                 unsigned failureOrdering, bool weak,
                                 const InstructionFacts &facts) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *ptr = P->value(pointer);
  llvm::Value *cmp = P->value(compare);
  llvm::Value *newV = P->value(newValue);
  if (!block || !ptr || !cmp || !newV) {
    P->setError("invalid cmpxchg operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  llvm::AtomicCmpXchgInst *result = builder.CreateAtomicCmpXchg(
      ptr, cmp, newV,
      facts.Alignment ? llvm::MaybeAlign(facts.Alignment) : llvm::MaybeAlign(),
      static_cast<llvm::AtomicOrdering>(successOrdering),
      static_cast<llvm::AtomicOrdering>(failureOrdering));
  result->setWeak(weak);
  applyInstructionFacts(*Module, result, facts);
  P->LastInstruction = result;
  return P->addValue(result);
}

Handle Builder::atomicrmw(Handle block, unsigned operation, Handle pointer,
                          Handle value, unsigned ordering, bool volatileFlag) {
  InstructionFacts facts;
  facts.Predicate = static_cast<uint16_t>(ordering);
  if (volatileFlag)
    facts.Flags |= 16;
  return atomicrmwWithFacts(block, operation, pointer, value, facts);
}

Handle Builder::atomicrmwWithFacts(Handle blockHandle, unsigned operation,
                                   Handle pointer, Handle value,
                                   const InstructionFacts &facts) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *ptr = P->value(pointer);
  llvm::Value *operand = P->value(value);
  if (!block || !ptr || !operand) {
    P->setError("invalid atomicrmw operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  llvm::AtomicRMWInst *result = builder.CreateAtomicRMW(
      static_cast<llvm::AtomicRMWInst::BinOp>(operation), ptr, operand,
      facts.Alignment ? llvm::MaybeAlign(facts.Alignment) : llvm::MaybeAlign(),
      static_cast<llvm::AtomicOrdering>(facts.Predicate));
  result->setVolatile((facts.Flags & 16) != 0);
  applyInstructionFacts(*Module, result, facts);
  P->LastInstruction = result;
  return P->addValue(result);
}

Handle Builder::extractElement(Handle blockHandle, Handle vector,
                               Handle index) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *vec = P->value(vector);
  llvm::Value *idx = P->value(index);
  if (!block || !vec || !idx) {
    P->setError("invalid extractelement operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  return P->addValue(builder.CreateExtractElement(vec, idx));
}

Handle Builder::insertElement(Handle blockHandle, Handle vector, Handle value,
                              Handle index) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *vec = P->value(vector);
  llvm::Value *val = P->value(value);
  llvm::Value *idx = P->value(index);
  if (!block || !vec || !val || !idx) {
    P->setError("invalid insertelement operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  return P->addValue(builder.CreateInsertElement(vec, val, idx));
}

Handle Builder::bitExtract(Handle blockHandle, Handle typeHandle, Handle source,
                           Handle offset) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Type *type = P->get(P->Types, typeHandle, ObjectKind::Type);
  llvm::Value *value = P->value(source);
  llvm::Value *offsetValue = P->value(offset);
  if (!block || !type || !value || !offsetValue) {
    P->setError("invalid bit extract operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  return P->addValue(builder.CreateBitExtract(type, value, offsetValue));
}

Handle Builder::bitInsert(Handle blockHandle, Handle base, Handle value,
                          Handle offset) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *baseValue = P->value(base);
  llvm::Value *inserted = P->value(value);
  llvm::Value *offsetValue = P->value(offset);
  if (!block || !baseValue || !inserted || !offsetValue) {
    P->setError("invalid bit insert operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  return P->addValue(builder.CreateBitInsert(baseValue, inserted, offsetValue));
}

Handle Builder::shuffleVector(Handle blockHandle, Handle first, Handle second,
                              Handle mask) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *a = P->value(first);
  llvm::Value *b = P->value(second);
  llvm::Value *m = P->value(mask);
  if (!block || !a || !b || !m) {
    P->setError("invalid shufflevector operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  return P->addValue(builder.CreateShuffleVector(a, b, m));
}

Handle Builder::extractValue(Handle blockHandle, Handle aggregate,
                             unsigned index) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *value = P->value(aggregate);
  if (!block || !value) {
    P->setError("invalid extractvalue operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  return P->addValue(builder.CreateExtractValue(value, {index}));
}

Handle Builder::insertValue(Handle blockHandle, Handle aggregate, Handle value,
                            unsigned index) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *agg = P->value(aggregate);
  llvm::Value *val = P->value(value);
  if (!block || !agg || !val) {
    P->setError("invalid insertvalue operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  return P->addValue(builder.CreateInsertValue(agg, val, {index}));
}

Handle Builder::vaArg(Handle blockHandle, Handle list, Handle typeHandle) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *value = P->value(list);
  llvm::Type *type = P->get(P->Types, typeHandle, ObjectKind::Type);
  if (!block || !value || !type) {
    P->setError("invalid va_arg operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  return P->addValue(builder.CreateVAArg(value, type));
}

Handle Builder::landingPad(Handle blockHandle, Handle typeHandle,
                           Handle personality, Handle clause) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Type *type = P->get(P->Types, typeHandle, ObjectKind::Type);
  llvm::Value *personalityValue = P->value(personality);
  llvm::Value *clauseValue = P->value(clause);
  if (!block || !type || !personalityValue || !clauseValue) {
    P->setError("invalid landingpad operand");
    return InvalidHandle;
  }
  if (auto *constant = llvm::dyn_cast<llvm::Constant>(personalityValue))
    block->getParent()->setPersonalityFn(constant);
  llvm::IRBuilder<> builder(block);
  llvm::LandingPadInst *result = builder.CreateLandingPad(type, 1);
  if (auto *constant = llvm::dyn_cast<llvm::Constant>(clauseValue))
    result->addClause(constant);
  return P->addValue(result);
}

Handle Builder::catchPad(Handle blockHandle, Handle parentHandle,
                         llvm::ArrayRef<Handle> arguments) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *parent = P->value(parentHandle);
  if (!block || !parent || !parent->getType()->isTokenTy()) {
    P->setError("catchpad requires a token parent");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Value *, 8> values;
  for (Handle argument : arguments) {
    llvm::Value *value = P->value(argument);
    if (!value) {
      P->setError("invalid catchpad argument");
      return InvalidHandle;
    }
    values.push_back(value);
  }
  llvm::IRBuilder<> builder(block);
  return P->addValue(builder.CreateCatchPad(parent, values));
}

Handle Builder::cleanupPad(Handle blockHandle, Handle parentHandle,
                           llvm::ArrayRef<Handle> arguments) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *parent = P->value(parentHandle);
  if (!block || !parent || !parent->getType()->isTokenTy()) {
    P->setError("cleanuppad requires a token parent");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Value *, 8> values;
  for (Handle argument : arguments) {
    llvm::Value *value = P->value(argument);
    if (!value) {
      P->setError("invalid cleanuppad argument");
      return InvalidHandle;
    }
    values.push_back(value);
  }
  llvm::IRBuilder<> builder(block);
  return P->addValue(builder.CreateCleanupPad(parent, values));
}

Handle Builder::catchSwitch(Handle blockHandle, Handle parentPad,
                            Handle defaultPad,
                            llvm::ArrayRef<Handle> handlers) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *parent = P->value(parentPad);
  llvm::BasicBlock *defaultDest = P->block(defaultPad);
  if (!block || !parent || !defaultDest) {
    P->setError("invalid catchswitch operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  llvm::CatchSwitchInst *result =
      builder.CreateCatchSwitch(parent, defaultDest, handlers.size());
  for (Handle handler : handlers) {
    llvm::BasicBlock *dest = P->block(handler);
    if (!dest) {
      P->setError("invalid catchswitch handler");
      return InvalidHandle;
    }
    result->addHandler(dest);
  }
  return P->addValue(result);
}

Handle Builder::catchRet(Handle blockHandle, Handle catchPadHandle,
                         Handle target) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *pad = P->value(catchPadHandle);
  llvm::BasicBlock *dest = P->block(target);
  auto *catchPadInst = llvm::dyn_cast_or_null<llvm::CatchPadInst>(pad);
  if (!block || !catchPadInst || !dest) {
    P->setError("invalid catchret operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  return P->addValue(builder.CreateCatchRet(catchPadInst, dest));
}

Handle Builder::cleanupRet(Handle blockHandle, Handle cleanupPadHandle,
                           Handle unwindTarget) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *pad = P->value(cleanupPadHandle);
  llvm::BasicBlock *dest =
      unwindTarget == InvalidHandle ? nullptr : P->block(unwindTarget);
  auto *cleanupPadInst = llvm::dyn_cast_or_null<llvm::CleanupPadInst>(pad);
  if (!block || !cleanupPadInst) {
    P->setError("invalid cleanupret operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  return P->addValue(builder.CreateCleanupRet(cleanupPadInst, dest));
}

Handle Builder::freeze(Handle blockHandle, Handle valueHandle,
                       llvm::StringRef name) {
  llvm::BasicBlock *block = P->block(blockHandle);
  llvm::Value *value = P->value(valueHandle);
  if (!block || !value) {
    P->setError("invalid freeze operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  return P->addValue(builder.CreateFreeze(value, name));
}

bool Builder::verify(std::string &error) {
  finalizeDebugInfoImpl();
  llvm::raw_string_ostream stream(error);
  bool broken = llvm::verifyModule(*Module, &stream);
  stream.flush();
  return !broken;
}

std::string Builder::print() {
  finalizeDebugInfoImpl();
  std::string text;
  llvm::raw_string_ostream stream(text);
  Module->print(stream, nullptr);
  return text;
}

llvm::StringRef Builder::lastError() const { return P->Error; }

void Builder::setError(llvm::StringRef message) { P->setError(message); }

void Builder::clearError() { P->Error.clear(); }

std::unique_ptr<llvm::Module> Builder::takeModule() {
  finalizeDebugInfoImpl();
  DebugBuilder.reset();
  return std::move(Module);
}

Builder *Builder::setCurrent() {
  Builder *previous = CurrentBuilder;
  CurrentBuilder = this;
  return previous;
}

Builder *Builder::getCurrent() { return CurrentBuilder; }

//===----------------------------------------------------------------------===//
// C ABI for JIT-compiled meta code and external builder clients.
//===----------------------------------------------------------------------===//

extern "C" {

void *pllvm_builder_create(const char *name, size_t nameLength,
                           const char *triple, size_t tripleLength) {
  Builder *builder = Builder::createWithOwnedContext(
      llvm::StringRef(name ? name : "", nameLength),
      llvm::StringRef(triple ? triple : "", tripleLength));
  if (builder)
    builder->setCurrent();
  return builder;
}

void pllvm_builder_destroy(void *opaque) {
  delete static_cast<Builder *>(opaque);
}

void pllvm_builder_set_current(void *opaque) {
  if (opaque)
    static_cast<Builder *>(opaque)->setCurrent();
}

uint64_t pllvm_builder_module(void *opaque) {
  return opaque ? static_cast<Builder *>(opaque)->module() : InvalidHandle;
}

uint64_t pllvm_builder_integer_type(void *opaque, unsigned bits) {
  return opaque ? static_cast<Builder *>(opaque)->integerType(bits)
                : InvalidHandle;
}

uint64_t pllvm_builder_float_type(void *opaque, unsigned kind) {
  return opaque ? static_cast<Builder *>(opaque)->floatType(kind)
                : InvalidHandle;
}

uint64_t pllvm_builder_pointer_type(void *opaque, unsigned addressSpace) {
  return opaque ? static_cast<Builder *>(opaque)->pointerType(addressSpace)
                : InvalidHandle;
}

uint64_t pllvm_builder_array_type(void *opaque, uint64_t element,
                                  uint64_t count) {
  return opaque ? static_cast<Builder *>(opaque)->arrayType(element, count)
                : InvalidHandle;
}

uint64_t pllvm_builder_vector_type(void *opaque, uint64_t element,
                                   uint64_t count, int scalable) {
  return opaque ? static_cast<Builder *>(opaque)->vectorType(element, count,
                                                             scalable != 0)
                : InvalidHandle;
}

uint64_t pllvm_builder_struct_type(void *opaque, const uint64_t *fields,
                                   size_t count, int packed) {
  if (!opaque)
    return InvalidHandle;
  return static_cast<Builder *>(opaque)->structType(
      llvm::ArrayRef<uint64_t>(fields, count), packed != 0);
}

uint64_t pllvm_builder_struct_type_named(void *opaque, const uint64_t *fields,
                                         size_t count, int packed,
                                         const char *name, size_t nameLength) {
  if (!opaque)
    return InvalidHandle;
  return static_cast<Builder *>(opaque)->structType(
      llvm::ArrayRef<uint64_t>(fields, count), packed != 0,
      llvm::StringRef(name ? name : "", nameLength));
}

uint64_t pllvm_builder_function_type(void *opaque, uint64_t result,
                                     const uint64_t *params, size_t count,
                                     int varArg) {
  if (!opaque)
    return InvalidHandle;
  return static_cast<Builder *>(opaque)->functionType(
      result, llvm::ArrayRef<uint64_t>(params, count), varArg != 0);
}

uint64_t pllvm_builder_function(void *opaque, uint64_t type, const char *name,
                                size_t nameLength, unsigned linkage) {
  if (!opaque)
    return InvalidHandle;
  return static_cast<Builder *>(opaque)->function(
      type, llvm::StringRef(name ? name : "", nameLength), linkage);
}

uint64_t pllvm_builder_global(void *opaque, uint64_t type, const char *name,
                              size_t nameLength, int isConstant) {
  if (!opaque)
    return InvalidHandle;
  return static_cast<Builder *>(opaque)->global(
      type, llvm::StringRef(name ? name : "", nameLength), isConstant != 0);
}

uint64_t pllvm_builder_block(void *opaque, uint64_t function, const char *name,
                             size_t nameLength) {
  if (!opaque)
    return InvalidHandle;
  return static_cast<Builder *>(opaque)->block(
      function, llvm::StringRef(name ? name : "", nameLength));
}

uint64_t pllvm_builder_param(void *opaque, uint64_t block, uint64_t type,
                             const char *name, size_t nameLength) {
  if (!opaque)
    return InvalidHandle;
  return static_cast<Builder *>(opaque)->parameter(
      block, type, llvm::StringRef(name ? name : "", nameLength));
}

uint64_t pllvm_builder_alias(void *opaque, uint64_t type, const char *name,
                             size_t nameLength, uint64_t aliasee,
                             unsigned linkage) {
  return opaque ? static_cast<Builder *>(opaque)->alias(
                      type, llvm::StringRef(name ? name : "", nameLength),
                      aliasee, linkage)
                : InvalidHandle;
}

uint64_t pllvm_builder_ifunc(void *opaque, uint64_t type, const char *name,
                             size_t nameLength, uint64_t resolver,
                             unsigned linkage) {
  return opaque ? static_cast<Builder *>(opaque)->ifunc(
                      type, llvm::StringRef(name ? name : "", nameLength),
                      resolver, linkage)
                : InvalidHandle;
}

int pllvm_builder_set_function_linkage(void *opaque, uint64_t function,
                                       unsigned linkage) {
  return opaque && static_cast<Builder *>(opaque)->setFunctionLinkage(function,
                                                                      linkage)
             ? 1
             : 0;
}

int pllvm_builder_set_function_visibility(void *opaque, uint64_t function,
                                          unsigned visibility) {
  return opaque && static_cast<Builder *>(opaque)->setFunctionVisibility(
                       function, visibility)
             ? 1
             : 0;
}

int pllvm_builder_set_function_calling_conv(void *opaque, uint64_t function,
                                            unsigned convention) {
  return opaque && static_cast<Builder *>(opaque)->setFunctionCallingConv(
                       function, convention)
             ? 1
             : 0;
}

int pllvm_builder_set_function_dso_local(void *opaque, uint64_t function,
                                         int dsoLocal) {
  return opaque && static_cast<Builder *>(opaque)->setFunctionDSOLocal(
                       function, dsoLocal != 0)
             ? 1
             : 0;
}

int pllvm_builder_set_function_unnamed_addr(void *opaque, uint64_t function,
                                            unsigned kind) {
  return opaque && static_cast<Builder *>(opaque)->setFunctionUnnamedAddr(
                       function, kind)
             ? 1
             : 0;
}

int pllvm_builder_set_function_section(void *opaque, uint64_t function,
                                       const char *section,
                                       size_t sectionLength) {
  return opaque && static_cast<Builder *>(opaque)->setFunctionSection(
                       function,
                       llvm::StringRef(section ? section : "", sectionLength))
             ? 1
             : 0;
}

int pllvm_builder_set_function_comdat(void *opaque, uint64_t function,
                                      const char *name, size_t nameLength) {
  return opaque && static_cast<Builder *>(opaque)->setFunctionComdat(
                       function, llvm::StringRef(name ? name : "", nameLength))
             ? 1
             : 0;
}

int pllvm_builder_set_global_linkage(void *opaque, uint64_t global,
                                     unsigned linkage) {
  return opaque && static_cast<Builder *>(opaque)->setGlobalLinkage(global,
                                                                    linkage)
             ? 1
             : 0;
}

int pllvm_builder_set_global_visibility(void *opaque, uint64_t global,
                                        unsigned visibility) {
  return opaque && static_cast<Builder *>(opaque)->setGlobalVisibility(
                       global, visibility)
             ? 1
             : 0;
}

int pllvm_builder_set_global_thread_local(void *opaque, uint64_t global,
                                          int threadLocal, unsigned model) {
  return opaque && static_cast<Builder *>(opaque)->setGlobalThreadLocal(
                       global, threadLocal != 0, model)
             ? 1
             : 0;
}

int pllvm_builder_set_global_dso_local(void *opaque, uint64_t global,
                                       int dsoLocal) {
  return opaque && static_cast<Builder *>(opaque)->setGlobalDSOLocal(
                       global, dsoLocal != 0)
             ? 1
             : 0;
}

int pllvm_builder_set_global_unnamed_addr(void *opaque, uint64_t global,
                                          unsigned kind) {
  return opaque && static_cast<Builder *>(opaque)->setGlobalUnnamedAddr(global,
                                                                        kind)
             ? 1
             : 0;
}

int pllvm_builder_set_global_section(void *opaque, uint64_t global,
                                     const char *section,
                                     size_t sectionLength) {
  return opaque && static_cast<Builder *>(opaque)->setGlobalSection(
                       global,
                       llvm::StringRef(section ? section : "", sectionLength))
             ? 1
             : 0;
}

int pllvm_builder_set_global_comdat(void *opaque, uint64_t global,
                                    const char *name, size_t nameLength) {
  return opaque && static_cast<Builder *>(opaque)->setGlobalComdat(
                       global, llvm::StringRef(name ? name : "", nameLength))
             ? 1
             : 0;
}

int pllvm_builder_set_global_alignment(void *opaque, uint64_t global,
                                       uint64_t alignment) {
  return opaque && static_cast<Builder *>(opaque)->setGlobalAlignment(global,
                                                                      alignment)
             ? 1
             : 0;
}

int pllvm_builder_set_global_externally_initialized(void *opaque,
                                                    uint64_t global,
                                                    int value) {
  return opaque &&
                 static_cast<Builder *>(opaque)->setGlobalExternallyInitialized(
                     global, value != 0)
             ? 1
             : 0;
}

int pllvm_builder_set_global_initializer(void *opaque, uint64_t global,
                                         uint64_t value) {
  return opaque && static_cast<Builder *>(opaque)->setGlobalInitializer(global,
                                                                        value)
             ? 1
             : 0;
}

int pllvm_builder_add_return_attr(void *opaque, uint64_t function,
                                  uint64_t attribute) {
  return opaque && static_cast<Builder *>(opaque)->addReturnAttribute(function,
                                                                      attribute)
             ? 1
             : 0;
}

int pllvm_builder_add_param_attr(void *opaque, uint64_t function,
                                 unsigned index, uint64_t attribute) {
  return opaque && static_cast<Builder *>(opaque)->addParameterAttribute(
                       function, index, attribute)
             ? 1
             : 0;
}

int pllvm_builder_add_global_attr(void *opaque, uint64_t global,
                                  uint64_t attribute) {
  return opaque && static_cast<Builder *>(opaque)->addGlobalAttribute(global,
                                                                      attribute)
             ? 1
             : 0;
}

uint64_t pllvm_builder_constant_float_bits(void *opaque, uint64_t type,
                                           uint64_t bits, unsigned width) {
  if (!opaque)
    return InvalidHandle;
  return static_cast<Builder *>(opaque)->constantFloatBits(
      type, llvm::APInt(width ? width : 64, bits));
}

uint64_t pllvm_builder_constant_string(void *opaque, uint64_t type,
                                       const char *value, size_t valueLength) {
  return opaque ? static_cast<Builder *>(opaque)->constantString(
                      type, llvm::StringRef(value ? value : "", valueLength))
                : InvalidHandle;
}

uint64_t pllvm_builder_constant_array(void *opaque, uint64_t type,
                                      const uint64_t *elements, size_t count) {
  return opaque ? static_cast<Builder *>(opaque)->constantArray(
                      type, llvm::ArrayRef<uint64_t>(elements, count))
                : InvalidHandle;
}

uint64_t pllvm_builder_constant_struct(void *opaque, uint64_t type,
                                       const uint64_t *elements, size_t count) {
  return opaque ? static_cast<Builder *>(opaque)->constantStruct(
                      type, llvm::ArrayRef<uint64_t>(elements, count))
                : InvalidHandle;
}

uint64_t pllvm_builder_constant_vector(void *opaque, uint64_t type,
                                       const uint64_t *elements, size_t count) {
  return opaque ? static_cast<Builder *>(opaque)->constantVector(
                      type, llvm::ArrayRef<uint64_t>(elements, count))
                : InvalidHandle;
}

uint64_t pllvm_builder_constant_inline_asm(void *opaque, uint64_t functionType,
                                           const char *asmString,
                                           size_t asmLength,
                                           const char *constraints,
                                           size_t constraintsLength,
                                           int sideEffects) {
  return opaque ? static_cast<Builder *>(opaque)->constantInlineAsm(
                      functionType,
                      llvm::StringRef(asmString ? asmString : "", asmLength),
                      llvm::StringRef(constraints ? constraints : "",
                                      constraintsLength),
                      sideEffects != 0)
                : InvalidHandle;
}

uint64_t pllvm_builder_constant_block_address(void *opaque, uint64_t function,
                                              uint64_t block) {
  return opaque ? static_cast<Builder *>(opaque)->constantBlockAddress(function,
                                                                       block)
                : InvalidHandle;
}

uint64_t pllvm_builder_constant_expr(void *opaque, unsigned opcode,
                                     uint64_t type, const uint64_t *operands,
                                     size_t count, unsigned predicate) {
  return opaque ? static_cast<Builder *>(opaque)->constantExpr(
                      opcode, type, llvm::ArrayRef<uint64_t>(operands, count),
                      predicate)
                : InvalidHandle;
}

uint64_t pllvm_builder_metadata_distinct_node(void *opaque,
                                              const uint64_t *operands,
                                              size_t count) {
  return opaque ? static_cast<Builder *>(opaque)->metadataDistinctNode(
                      llvm::ArrayRef<uint64_t>(operands, count))
                : InvalidHandle;
}

uint64_t pllvm_builder_metadata_float(void *opaque, double value) {
  return opaque ? static_cast<Builder *>(opaque)->metadataFloat(value)
                : InvalidHandle;
}

uint64_t pllvm_builder_metadata_null(void *opaque) {
  return opaque ? static_cast<Builder *>(opaque)->metadataNull()
                : InvalidHandle;
}

uint64_t pllvm_builder_metadata_global(void *opaque, uint64_t value) {
  return opaque ? static_cast<Builder *>(opaque)->metadataGlobal(value)
                : InvalidHandle;
}

int pllvm_builder_attach_value_metadata(void *opaque, uint64_t value,
                                        const char *kind, size_t kindLength,
                                        uint64_t metadata) {
  return opaque && static_cast<Builder *>(opaque)->attachValueMetadata(
                       value, llvm::StringRef(kind ? kind : "", kindLength),
                       metadata)
             ? 1
             : 0;
}

uint64_t pllvm_builder_global_in_address_space(void *opaque, uint64_t type,
                                               const char *name,
                                               size_t nameLength,
                                               int isConstant,
                                               unsigned addressSpace) {
  return opaque ? static_cast<Builder *>(opaque)->globalInAddressSpace(
                      type, llvm::StringRef(name ? name : "", nameLength),
                      isConstant != 0, addressSpace)
                : InvalidHandle;
}

uint64_t pllvm_builder_constant_float(void *opaque, uint64_t type,
                                      double value) {
  return opaque ? static_cast<Builder *>(opaque)->constantFloat(type, value)
                : InvalidHandle;
}

uint64_t pllvm_builder_constant_int(void *opaque, uint64_t type,
                                    uint64_t value) {
  return opaque ? static_cast<Builder *>(opaque)->constantInteger(type, value)
                : InvalidHandle;
}

uint64_t pllvm_builder_instruction(void *opaque, unsigned opcode,
                                   uint64_t block, const uint64_t *operands,
                                   size_t count, uint64_t type) {
  if (!opaque)
    return InvalidHandle;
  return static_cast<Builder *>(opaque)->instruction(
      opcode, block, llvm::ArrayRef<uint64_t>(operands, count), type);
}

uint64_t pllvm_builder_attribute_string(void *opaque, const char *name,
                                        size_t nameLength, const char *value,
                                        size_t valueLength) {
  return opaque ? static_cast<Builder *>(opaque)->attributeString(
                      llvm::StringRef(name ? name : "", nameLength),
                      llvm::StringRef(value ? value : "", valueLength))
                : InvalidHandle;
}

uint64_t pllvm_builder_attribute_int(void *opaque, const char *name,
                                     size_t nameLength, uint64_t value) {
  return opaque ? static_cast<Builder *>(opaque)->attributeInteger(
                      llvm::StringRef(name ? name : "", nameLength), value)
                : InvalidHandle;
}

uint64_t pllvm_builder_attribute_type(void *opaque, const char *name,
                                      size_t nameLength, uint64_t type) {
  return opaque ? static_cast<Builder *>(opaque)->attributeType(
                      llvm::StringRef(name ? name : "", nameLength), type)
                : InvalidHandle;
}

uint64_t pllvm_builder_metadata_node(void *opaque, const uint64_t *operands,
                                     size_t count) {
  return opaque ? static_cast<Builder *>(opaque)->metadataNode(
                      llvm::ArrayRef<uint64_t>(operands, count))
                : InvalidHandle;
}

uint64_t pllvm_builder_attach_metadata(void *opaque, uint64_t instruction,
                                       const char *kind, size_t kindLength,
                                       uint64_t metadata) {
  return opaque && static_cast<Builder *>(opaque)->attachMetadata(
                       instruction,
                       llvm::StringRef(kind ? kind : "", kindLength), metadata)
             ? 1
             : 0;
}

uint64_t pllvm_builder_named_metadata(void *opaque, const char *name,
                                      size_t nameLength,
                                      const uint64_t *operands, size_t count) {
  return opaque ? static_cast<Builder *>(opaque)->namedMetadata(
                      llvm::StringRef(name ? name : "", nameLength),
                      llvm::ArrayRef<uint64_t>(operands, count))
                : InvalidHandle;
}

uint64_t pllvm_builder_di_file(void *opaque, const char *filename,
                               size_t filenameLength, const char *directory,
                               size_t directoryLength) {
  return opaque
             ? static_cast<Builder *>(opaque)->diFile(
                   llvm::StringRef(filename ? filename : "", filenameLength),
                   llvm::StringRef(directory ? directory : "", directoryLength))
             : InvalidHandle;
}

uint64_t pllvm_builder_di_compile_unit(
    void *opaque, uint64_t file, const char *producer, size_t producerLength,
    unsigned language, int isOptimized, const char *flags, size_t flagsLength,
    unsigned runtimeVersion, unsigned emissionKind) {
  return opaque ? static_cast<Builder *>(opaque)->diCompileUnit(
                      file,
                      llvm::StringRef(producer ? producer : "", producerLength),
                      language, isOptimized != 0,
                      llvm::StringRef(flags ? flags : "", flagsLength),
                      runtimeVersion, emissionKind)
                : InvalidHandle;
}

uint64_t pllvm_builder_di_basic_type(void *opaque, const char *name,
                                     size_t nameLength, uint64_t sizeInBits,
                                     unsigned encoding, unsigned flags) {
  return opaque ? static_cast<Builder *>(opaque)->diBasicType(
                      llvm::StringRef(name ? name : "", nameLength), sizeInBits,
                      encoding, flags)
                : InvalidHandle;
}

uint64_t pllvm_builder_di_subroutine_type(void *opaque, const uint64_t *types,
                                          size_t count, unsigned flags) {
  return opaque ? static_cast<Builder *>(opaque)->diSubroutineType(
                      llvm::ArrayRef<uint64_t>(types, count), flags)
                : InvalidHandle;
}

uint64_t pllvm_builder_di_composite_type(void *opaque, unsigned kind,
                                         uint64_t scope, const char *name,
                                         size_t nameLength, uint64_t file,
                                         unsigned line, uint64_t sizeInBits,
                                         unsigned alignInBits, unsigned flags,
                                         const uint64_t *elements,
                                         size_t count) {
  return opaque ? static_cast<Builder *>(opaque)->diCompositeType(
                      static_cast<DICompositeTypeKind>(kind), scope,
                      llvm::StringRef(name ? name : "", nameLength), file, line,
                      sizeInBits, alignInBits, flags,
                      llvm::ArrayRef<uint64_t>(elements, count))
                : InvalidHandle;
}

uint64_t pllvm_builder_di_member_type(void *opaque, uint64_t scope,
                                      const char *name, size_t nameLength,
                                      uint64_t file, unsigned line,
                                      uint64_t sizeInBits, unsigned alignInBits,
                                      uint64_t offsetInBits, unsigned flags,
                                      uint64_t type) {
  return opaque
             ? static_cast<Builder *>(opaque)->diMemberType(
                   scope, llvm::StringRef(name ? name : "", nameLength), file,
                   line, sizeInBits, alignInBits, offsetInBits, flags, type)
             : InvalidHandle;
}

uint64_t pllvm_builder_di_derived_type(void *opaque, unsigned kind,
                                       uint64_t base, const char *name,
                                       size_t nameLength, uint64_t file,
                                       unsigned line, uint64_t sizeInBits,
                                       unsigned alignInBits, unsigned flags,
                                       uint64_t scope) {
  return opaque ? static_cast<Builder *>(opaque)->diDerivedType(
                      static_cast<DIDerivedTypeKind>(kind), base,
                      llvm::StringRef(name ? name : "", nameLength), file, line,
                      sizeInBits, alignInBits, flags, scope)
                : InvalidHandle;
}

uint64_t pllvm_builder_di_subprogram(
    void *opaque, uint64_t scope, const char *name, size_t nameLength,
    const char *linkageName, size_t linkageLength, uint64_t file, unsigned line,
    uint64_t type, unsigned scopeLine, unsigned flags, unsigned spFlags) {
  return opaque ? static_cast<Builder *>(opaque)->diSubprogram(
                      scope, llvm::StringRef(name ? name : "", nameLength),
                      llvm::StringRef(linkageName ? linkageName : "",
                                      linkageLength),
                      file, line, type, scopeLine, flags, spFlags)
                : InvalidHandle;
}

uint64_t pllvm_builder_di_location(void *opaque, unsigned line, unsigned column,
                                   uint64_t scope, uint64_t inlinedAt) {
  return opaque ? static_cast<Builder *>(opaque)->diLocation(line, column,
                                                             scope, inlinedAt)
                : InvalidHandle;
}

uint64_t pllvm_builder_di_lexical_block(void *opaque, uint64_t scope,
                                        uint64_t file, unsigned line,
                                        unsigned column) {
  return opaque ? static_cast<Builder *>(opaque)->diLexicalBlock(scope, file,
                                                                 line, column)
                : InvalidHandle;
}

uint64_t pllvm_builder_di_local_variable(void *opaque, uint64_t scope,
                                         const char *name, size_t nameLength,
                                         uint64_t file, unsigned line,
                                         uint64_t type, unsigned argNumber,
                                         unsigned flags) {
  return opaque ? static_cast<Builder *>(opaque)->diLocalVariable(
                      scope, llvm::StringRef(name ? name : "", nameLength),
                      file, line, type, argNumber, flags)
                : InvalidHandle;
}

int pllvm_builder_attach_debug_location(void *opaque, uint64_t instruction,
                                        uint64_t location) {
  return opaque && static_cast<Builder *>(opaque)->attachDebugLocation(
                       instruction, location)
             ? 1
             : 0;
}

int pllvm_builder_attach_subprogram(void *opaque, uint64_t function,
                                    uint64_t subprogram) {
  return opaque && static_cast<Builder *>(opaque)->attachSubprogram(function,
                                                                    subprogram)
             ? 1
             : 0;
}

int pllvm_builder_finalize_debug_info(void *opaque) {
  return opaque && static_cast<Builder *>(opaque)->finalizeDebugInfo() ? 1 : 0;
}

uint64_t pllvm_builder_metadata_kind(void *opaque, uint64_t metadata,
                                     char *buffer, size_t capacity) {
  if (!opaque)
    return 0;
  llvm::StringRef kind = static_cast<Builder *>(opaque)->metadataKind(metadata);
  if (buffer && capacity)
    std::memcpy(buffer, kind.data(), std::min(kind.size(), capacity - 1));
  if (buffer && capacity)
    buffer[std::min(kind.size(), capacity - 1)] = '\0';
  return kind.size();
}

uint64_t pllvm_builder_metadata_operand_count(void *opaque, uint64_t metadata) {
  return opaque ? static_cast<Builder *>(opaque)->metadataOperandCount(metadata)
                : 0;
}

uint64_t pllvm_builder_metadata_operand(void *opaque, uint64_t metadata,
                                        unsigned index) {
  return opaque
             ? static_cast<Builder *>(opaque)->metadataOperand(metadata, index)
             : InvalidHandle;
}

uint64_t pllvm_builder_metadata_string_value(void *opaque, uint64_t metadata,
                                             char *buffer, size_t capacity) {
  if (!opaque)
    return 0;
  llvm::StringRef value =
      static_cast<Builder *>(opaque)->metadataStringValue(metadata);
  if (buffer && capacity)
    std::memcpy(buffer, value.data(), std::min(value.size(), capacity - 1));
  if (buffer && capacity)
    buffer[std::min(value.size(), capacity - 1)] = '\0';
  return value.size();
}

uint64_t pllvm_builder_metadata_int_value(void *opaque, uint64_t metadata) {
  return opaque ? static_cast<Builder *>(opaque)->metadataIntegerValue(metadata)
                : 0;
}

uint64_t pllvm_builder_instruction_metadata(void *opaque, uint64_t instruction,
                                            const char *kind,
                                            size_t kindLength) {
  return opaque
             ? static_cast<Builder *>(opaque)->instructionMetadata(
                   instruction, llvm::StringRef(kind ? kind : "", kindLength))
             : InvalidHandle;
}

uint64_t pllvm_builder_ret(void *opaque, uint64_t block, uint64_t value) {
  return opaque ? static_cast<Builder *>(opaque)->ret(block, value)
                : InvalidHandle;
}

int pllvm_builder_verify(void *opaque) {
  if (!opaque)
    return 0;
  std::string error;
  bool valid = static_cast<Builder *>(opaque)->verify(error);
  if (!valid)
    static_cast<Builder *>(opaque)->setError(error);
  return valid ? 1 : 0;
}

uint64_t pllvm_builder_attribute_enum(void *opaque, const char *name,
                                      size_t nameLength) {
  return opaque ? static_cast<Builder *>(opaque)->attributeEnum(
                      llvm::StringRef(name ? name : "", nameLength))
                : InvalidHandle;
}

int pllvm_builder_add_function_attr(void *opaque, uint64_t function,
                                    uint64_t attribute) {
  return opaque && static_cast<Builder *>(opaque)->addFunctionAttribute(
                       function, attribute)
             ? 1
             : 0;
}

uint64_t pllvm_builder_metadata_int(void *opaque, uint32_t value) {
  return opaque ? static_cast<Builder *>(opaque)->metadataInteger(value)
                : InvalidHandle;
}

uint64_t pllvm_builder_metadata_string(void *opaque, const char *text,
                                       size_t textLength) {
  return opaque ? static_cast<Builder *>(opaque)->metadataString(
                      llvm::StringRef(text ? text : "", textLength))
                : InvalidHandle;
}

int pllvm_builder_add_module_flag(void *opaque, uint64_t metadata,
                                  const char *name, size_t nameLength,
                                  unsigned behavior) {
  return opaque && static_cast<Builder *>(opaque)->addModuleFlag(
                       metadata, llvm::StringRef(name ? name : "", nameLength),
                       behavior)
             ? 1
             : 0;
}

uint64_t pllvm_builder_function_name(void *opaque, uint64_t function,
                                     char *buffer, size_t capacity) {
  if (!opaque)
    return 0;
  llvm::StringRef name = static_cast<Builder *>(opaque)->functionName(function);
  if (buffer && capacity)
    std::memcpy(buffer, name.data(), std::min(name.size(), capacity - 1));
  if (buffer && capacity)
    buffer[std::min(name.size(), capacity - 1)] = '\0';
  return name.size();
}

// JIT-facing functions use the current builder. The JIT registers aliases with
// dots as well, matching the documented @pllvm.* spelling.
uint64_t pllvm_current_module() {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->module() : InvalidHandle;
}

uint64_t pllvm_integer_type(unsigned bits) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->integerType(bits) : InvalidHandle;
}

uint64_t pllvm_function_type(uint64_t result, const uint64_t *params,
                             size_t count, int varArg) {
  Builder *builder = Builder::getCurrent();
  return builder
             ? builder->functionType(
                   result, llvm::ArrayRef<uint64_t>(params, count), varArg != 0)
             : InvalidHandle;
}

uint64_t pllvm_function(uint64_t type, const char *name, size_t nameLength) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->function(
                       type, llvm::StringRef(name ? name : "", nameLength))
                 : InvalidHandle;
}

uint64_t pllvm_global(uint64_t type, const char *name, size_t nameLength,
                      int isConstant) {
  Builder *builder = Builder::getCurrent();
  return builder
             ? builder->global(type,
                               llvm::StringRef(name ? name : "", nameLength),
                               isConstant != 0)
             : InvalidHandle;
}

uint64_t pllvm_block(uint64_t function, const char *name, size_t nameLength) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->block(function,
                                  llvm::StringRef(name ? name : "", nameLength))
                 : InvalidHandle;
}

uint64_t pllvm_param(uint64_t block, uint64_t type, const char *name,
                     size_t nameLength) {
  Builder *builder = Builder::getCurrent();
  return builder
             ? builder->parameter(block, type,
                                  llvm::StringRef(name ? name : "", nameLength))
             : InvalidHandle;
}

uint64_t pllvm_add(uint64_t block, uint64_t lhs, uint64_t rhs, const char *name,
                   size_t nameLength) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->add(block, lhs, rhs,
                                llvm::StringRef(name ? name : "", nameLength))
                 : InvalidHandle;
}

uint64_t pllvm_sub(uint64_t block, uint64_t lhs, uint64_t rhs, const char *name,
                   size_t nameLength) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->sub(block, lhs, rhs,
                                llvm::StringRef(name ? name : "", nameLength))
                 : InvalidHandle;
}

uint64_t pllvm_mul(uint64_t block, uint64_t lhs, uint64_t rhs, const char *name,
                   size_t nameLength) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->mul(block, lhs, rhs,
                                llvm::StringRef(name ? name : "", nameLength))
                 : InvalidHandle;
}

uint64_t pllvm_attribute(const char *name, size_t nameLength) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->attributeEnum(
                       llvm::StringRef(name ? name : "", nameLength))
                 : InvalidHandle;
}

uint64_t pllvm_metadata_int(uint32_t value) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->metadataInteger(value) : InvalidHandle;
}

uint64_t pllvm_metadata_string(const char *text, size_t textLength) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->metadataString(
                       llvm::StringRef(text ? text : "", textLength))
                 : InvalidHandle;
}

uint64_t pllvm_instruction(unsigned opcode, uint64_t block,
                           const uint64_t *operands, size_t count,
                           uint64_t type) {
  Builder *builder = Builder::getCurrent();
  return builder
             ? builder->instruction(opcode, block,
                                    llvm::ArrayRef<uint64_t>(operands, count),
                                    type)
             : InvalidHandle;
}

uint64_t pllvm_attribute_string(const char *name, size_t nameLength,
                                const char *value, size_t valueLength) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->attributeString(
                       llvm::StringRef(name ? name : "", nameLength),
                       llvm::StringRef(value ? value : "", valueLength))
                 : InvalidHandle;
}

uint64_t pllvm_attribute_int(const char *name, size_t nameLength,
                             uint64_t value) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->attributeInteger(
                       llvm::StringRef(name ? name : "", nameLength), value)
                 : InvalidHandle;
}

uint64_t pllvm_attribute_type(const char *name, size_t nameLength,
                              uint64_t type) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->attributeType(
                       llvm::StringRef(name ? name : "", nameLength), type)
                 : InvalidHandle;
}

uint64_t pllvm_metadata_node(const uint64_t *operands, size_t count) {
  Builder *builder = Builder::getCurrent();
  return builder
             ? builder->metadataNode(llvm::ArrayRef<uint64_t>(operands, count))
             : InvalidHandle;
}

uint64_t pllvm_attach_metadata(uint64_t instruction, const char *kind,
                               size_t kindLength, uint64_t metadata) {
  Builder *builder = Builder::getCurrent();
  return builder && builder->attachMetadata(
                        instruction,
                        llvm::StringRef(kind ? kind : "", kindLength), metadata)
             ? 1
             : 0;
}

uint64_t pllvm_named_metadata(const char *name, size_t nameLength,
                              const uint64_t *operands, size_t count) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->namedMetadata(
                       llvm::StringRef(name ? name : "", nameLength),
                       llvm::ArrayRef<uint64_t>(operands, count))
                 : InvalidHandle;
}

uint64_t pllvm_di_file(const char *filename, size_t filenameLength,
                       const char *directory, size_t directoryLength) {
  return pllvm_builder_di_file(Builder::getCurrent(), filename, filenameLength,
                               directory, directoryLength);
}

uint64_t pllvm_di_compile_unit(uint64_t file, const char *producer,
                               size_t producerLength, unsigned language,
                               int isOptimized, const char *flags,
                               size_t flagsLength, unsigned runtimeVersion,
                               unsigned emissionKind) {
  return pllvm_builder_di_compile_unit(
      Builder::getCurrent(), file, producer, producerLength, language,
      isOptimized, flags, flagsLength, runtimeVersion, emissionKind);
}

uint64_t pllvm_di_basic_type(const char *name, size_t nameLength,
                             uint64_t sizeInBits, unsigned encoding,
                             unsigned flags) {
  return pllvm_builder_di_basic_type(Builder::getCurrent(), name, nameLength,
                                     sizeInBits, encoding, flags);
}

uint64_t pllvm_di_subroutine_type(const uint64_t *types, size_t count,
                                  unsigned flags) {
  return pllvm_builder_di_subroutine_type(Builder::getCurrent(), types, count,
                                          flags);
}

uint64_t pllvm_di_composite_type(unsigned kind, uint64_t scope,
                                 const char *name, size_t nameLength,
                                 uint64_t file, unsigned line,
                                 uint64_t sizeInBits, unsigned alignInBits,
                                 unsigned flags, const uint64_t *elements,
                                 size_t count) {
  return pllvm_builder_di_composite_type(
      Builder::getCurrent(), kind, scope, name, nameLength, file, line,
      sizeInBits, alignInBits, flags, elements, count);
}

uint64_t pllvm_di_member_type(uint64_t scope, const char *name,
                              size_t nameLength, uint64_t file, unsigned line,
                              uint64_t sizeInBits, unsigned alignInBits,
                              uint64_t offsetInBits, unsigned flags,
                              uint64_t type) {
  return pllvm_builder_di_member_type(Builder::getCurrent(), scope, name,
                                      nameLength, file, line, sizeInBits,
                                      alignInBits, offsetInBits, flags, type);
}

uint64_t pllvm_di_derived_type(unsigned kind, uint64_t base, const char *name,
                               size_t nameLength, uint64_t file, unsigned line,
                               uint64_t sizeInBits, unsigned alignInBits,
                               unsigned flags, uint64_t scope) {
  return pllvm_builder_di_derived_type(Builder::getCurrent(), kind, base, name,
                                       nameLength, file, line, sizeInBits,
                                       alignInBits, flags, scope);
}

uint64_t pllvm_di_subprogram(uint64_t scope, const char *name,
                             size_t nameLength, const char *linkageName,
                             size_t linkageLength, uint64_t file, unsigned line,
                             uint64_t type, unsigned scopeLine, unsigned flags,
                             unsigned spFlags) {
  return pllvm_builder_di_subprogram(
      Builder::getCurrent(), scope, name, nameLength, linkageName,
      linkageLength, file, line, type, scopeLine, flags, spFlags);
}

uint64_t pllvm_di_location(unsigned line, unsigned column, uint64_t scope,
                           uint64_t inlinedAt) {
  return pllvm_builder_di_location(Builder::getCurrent(), line, column, scope,
                                   inlinedAt);
}

uint64_t pllvm_di_lexical_block(uint64_t scope, uint64_t file, unsigned line,
                                unsigned column) {
  return pllvm_builder_di_lexical_block(Builder::getCurrent(), scope, file,
                                        line, column);
}

uint64_t pllvm_di_local_variable(uint64_t scope, const char *name,
                                 size_t nameLength, uint64_t file,
                                 unsigned line, uint64_t type,
                                 unsigned argNumber, unsigned flags) {
  return pllvm_builder_di_local_variable(Builder::getCurrent(), scope, name,
                                         nameLength, file, line, type,
                                         argNumber, flags);
}

int pllvm_attach_debug_location(uint64_t instruction, uint64_t location) {
  return pllvm_builder_attach_debug_location(Builder::getCurrent(), instruction,
                                             location);
}

int pllvm_attach_subprogram(uint64_t function, uint64_t subprogram) {
  return pllvm_builder_attach_subprogram(Builder::getCurrent(), function,
                                         subprogram);
}

int pllvm_finalize_debug_info() {
  return pllvm_builder_finalize_debug_info(Builder::getCurrent());
}

uint64_t pllvm_metadata_kind(uint64_t metadata, char *buffer, size_t capacity) {
  return pllvm_builder_metadata_kind(Builder::getCurrent(), metadata, buffer,
                                     capacity);
}

uint64_t pllvm_metadata_operand_count(uint64_t metadata) {
  return pllvm_builder_metadata_operand_count(Builder::getCurrent(), metadata);
}

uint64_t pllvm_metadata_operand(uint64_t metadata, unsigned index) {
  return pllvm_builder_metadata_operand(Builder::getCurrent(), metadata, index);
}

uint64_t pllvm_metadata_string_value(uint64_t metadata, char *buffer,
                                     size_t capacity) {
  return pllvm_builder_metadata_string_value(Builder::getCurrent(), metadata,
                                             buffer, capacity);
}

uint64_t pllvm_metadata_int_value(uint64_t metadata) {
  return pllvm_builder_metadata_int_value(Builder::getCurrent(), metadata);
}

uint64_t pllvm_instruction_metadata(uint64_t instruction, const char *kind,
                                    size_t kindLength) {
  return pllvm_builder_instruction_metadata(Builder::getCurrent(), instruction,
                                            kind, kindLength);
}

uint64_t pllvm_ret(uint64_t block, uint64_t value) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->ret(block, value) : InvalidHandle;
}

uint64_t pllvm_error(const char *message, size_t length) {
  Builder *builder = Builder::getCurrent();
  if (message && length != 0) {
    PendingJITError.assign(message, length);
    if (builder)
      builder->setError(PendingJITError);
  } else {
    PendingJITError.clear();
    if (builder)
      builder->clearError();
  }
  return 0;
}

void pllvm_reset_pending_error(void) { PendingJITError.clear(); }

uint64_t pllvm_pending_error(char *buffer, size_t capacity) {
  return copyString(PendingJITError, buffer, capacity);
}

uint64_t pllvm_verify_module() {
  Builder *builder = Builder::getCurrent();
  if (!builder)
    return 0;
  std::string error;
  return builder->verify(error) ? 1 : 0;
}

int pllvm_builder_erase_function(void *opaque, uint64_t function) {
  auto *b = static_cast<Builder *>(opaque);
  return b && b->eraseFunction(function) ? 1 : 0;
}

int pllvm_builder_erase_instruction(void *opaque, uint64_t instruction) {
  auto *b = static_cast<Builder *>(opaque);
  return b && b->eraseInstruction(instruction) ? 1 : 0;
}

int pllvm_builder_erase_block(void *opaque, uint64_t block) {
  auto *b = static_cast<Builder *>(opaque);
  return b && b->eraseBlock(block) ? 1 : 0;
}

int pllvm_builder_erase_global(void *opaque, uint64_t global) {
  auto *b = static_cast<Builder *>(opaque);
  return b && b->eraseGlobal(global) ? 1 : 0;
}

int pllvm_builder_erase_metadata(void *opaque, uint64_t metadata) {
  auto *b = static_cast<Builder *>(opaque);
  return b && b->eraseMetadata(metadata) ? 1 : 0;
}

int pllvm_builder_erase_named_metadata(void *opaque, uint64_t metadata) {
  auto *b = static_cast<Builder *>(opaque);
  return b && b->eraseNamedMetadata(metadata) ? 1 : 0;
}

int pllvm_builder_replace_all_uses(void *opaque, uint64_t value,
                                   uint64_t replacement) {
  auto *b = static_cast<Builder *>(opaque);
  return b && b->replaceAllUsesWith(value, replacement) ? 1 : 0;
}

uint64_t pllvm_builder_module_triple(void *opaque, char *buffer,
                                     size_t capacity) {
  auto *b = static_cast<Builder *>(opaque);
  if (!b)
    return 0;
  return copyString(b->getModule()->getTargetTriple().str(), buffer, capacity);
}

uint64_t pllvm_builder_module_data_layout(void *opaque, char *buffer,
                                          size_t capacity) {
  auto *b = static_cast<Builder *>(opaque);
  if (!b)
    return 0;
  return copyString(b->getModule()->getDataLayoutStr(), buffer, capacity);
}

void pllvm_builder_set_module_data_layout(void *opaque, const char *layout,
                                          size_t length) {
  auto *b = static_cast<Builder *>(opaque);
  if (b)
    b->getModule()->setDataLayout(
        llvm::StringRef(layout ? layout : "", length));
}

int pllvm_builder_add_call_function_attr(void *opaque, uint64_t call,
                                         uint64_t attribute) {
  auto *b = static_cast<Builder *>(opaque);
  return b && b->addCallFunctionAttribute(call, attribute) ? 1 : 0;
}

int pllvm_builder_add_call_return_attr(void *opaque, uint64_t call,
                                       uint64_t attribute) {
  auto *b = static_cast<Builder *>(opaque);
  return b && b->addCallReturnAttribute(call, attribute) ? 1 : 0;
}

int pllvm_builder_add_call_param_attr(void *opaque, uint64_t call,
                                      unsigned index, uint64_t attribute) {
  auto *b = static_cast<Builder *>(opaque);
  return b && b->addCallParameterAttribute(call, index, attribute) ? 1 : 0;
}

uint64_t pllvm_builder_add_operand_bundle(void *opaque, uint64_t call,
                                          const char *tag, size_t tagLength,
                                          const uint64_t *inputs,
                                          size_t count) {
  auto *b = static_cast<Builder *>(opaque);
  if (!b)
    return InvalidHandle;
  llvm::ArrayRef<uint64_t> inputHandles(
      inputs ? llvm::ArrayRef<uint64_t>(inputs, count)
             : llvm::ArrayRef<uint64_t>());
  return b->addOperandBundle(call, llvm::StringRef(tag ? tag : "", tagLength),
                             inputHandles)
             ? call
             : InvalidHandle;
}

int pllvm_builder_is_valid(void *opaque, uint64_t handle) {
  auto *b = static_cast<Builder *>(opaque);
  return b && b->isValidHandle(handle) ? 1 : 0;
}

namespace {
uint64_t copyString(llvm::StringRef text, char *buffer, size_t capacity) {
  if (buffer && capacity) {
    size_t copy = text.size() < capacity - 1 ? text.size() : capacity - 1;
    std::memcpy(buffer, text.data(), copy);
    buffer[copy] = '\0';
  }
  return text.size();
}
} // namespace

uint64_t pllvm_builder_print(void *opaque, char *buffer, size_t capacity) {
  if (!opaque)
    return 0;
  std::string text = static_cast<Builder *>(opaque)->print();
  return copyString(text, buffer, capacity);
}

uint64_t pllvm_builder_last_error(void *opaque, char *buffer, size_t capacity) {
  if (!opaque)
    return 0;
  return copyString(static_cast<Builder *>(opaque)->lastError(), buffer,
                    capacity);
}

void pllvm_builder_clear_error(void *opaque) {
  if (opaque)
    static_cast<Builder *>(opaque)->clearError();
}

uint64_t pllvm_builder_type_kind(void *opaque, uint64_t type) {
  auto *b = static_cast<Builder *>(opaque);
  if (!b)
    return 0;
  return static_cast<uint64_t>(b->typeKind(type));
}

uint64_t pllvm_type_kind(uint64_t type) {
  Builder *b = Builder::getCurrent();
  if (!b)
    return 0;
  return static_cast<uint64_t>(b->typeKind(type));
}

uint64_t pllvm_builder_type_size(void *opaque, uint64_t type) {
  auto *b = static_cast<Builder *>(opaque);
  if (!b)
    return 0;
  return b->typeSize(type);
}

uint64_t pllvm_type_size(uint64_t type) {
  Builder *b = Builder::getCurrent();
  if (!b)
    return 0;
  return b->typeSize(type);
}

uint64_t pllvm_builder_type_align(void *opaque, uint64_t type) {
  auto *b = static_cast<Builder *>(opaque);
  if (!b)
    return 0;
  return b->typeAlign(type);
}

uint64_t pllvm_type_align(uint64_t type) {
  Builder *b = Builder::getCurrent();
  if (!b)
    return 0;
  return b->typeAlign(type);
}

uint64_t pllvm_builder_struct_field_count(void *opaque, uint64_t type) {
  auto *b = static_cast<Builder *>(opaque);
  if (!b)
    return 0;
  return b->structFieldCount(type);
}

uint64_t pllvm_struct_field_count(uint64_t type) {
  Builder *b = Builder::getCurrent();
  if (!b)
    return 0;
  return b->structFieldCount(type);
}

uint64_t pllvm_builder_struct_field(void *opaque, uint64_t type,
                                    unsigned index) {
  auto *b = static_cast<Builder *>(opaque);
  if (!b)
    return InvalidHandle;
  return b->structField(type, index);
}

uint64_t pllvm_struct_field(uint64_t type, unsigned index) {
  Builder *b = Builder::getCurrent();
  if (!b)
    return InvalidHandle;
  return b->structField(type, index);
}

uint64_t pllvm_builder_array_length(void *opaque, uint64_t type) {
  auto *b = static_cast<Builder *>(opaque);
  if (!b)
    return 0;
  return b->arrayLength(type);
}

uint64_t pllvm_array_length(uint64_t type) {
  Builder *b = Builder::getCurrent();
  if (!b)
    return 0;
  return b->arrayLength(type);
}

uint64_t pllvm_builder_array_element(void *opaque, uint64_t type) {
  auto *b = static_cast<Builder *>(opaque);
  if (!b)
    return InvalidHandle;
  return b->arrayElement(type);
}

uint64_t pllvm_array_element(uint64_t type) {
  Builder *b = Builder::getCurrent();
  if (!b)
    return InvalidHandle;
  return b->arrayElement(type);
}

uint64_t pllvm_builder_function_return(void *opaque, uint64_t type) {
  auto *b = static_cast<Builder *>(opaque);
  if (!b)
    return InvalidHandle;
  return b->functionReturn(type);
}

uint64_t pllvm_function_return(uint64_t type) {
  Builder *b = Builder::getCurrent();
  if (!b)
    return InvalidHandle;
  return b->functionReturn(type);
}

uint64_t pllvm_builder_function_param_count(void *opaque, uint64_t type) {
  auto *b = static_cast<Builder *>(opaque);
  if (!b)
    return 0;
  return b->functionParameterCount(type);
}

uint64_t pllvm_function_param_count(uint64_t type) {
  Builder *b = Builder::getCurrent();
  if (!b)
    return 0;
  return b->functionParameterCount(type);
}

uint64_t pllvm_builder_function_param(void *opaque, uint64_t type,
                                      unsigned index) {
  auto *b = static_cast<Builder *>(opaque);
  if (!b)
    return InvalidHandle;
  return b->functionParameter(type, index);
}

uint64_t pllvm_function_param(uint64_t type, unsigned index) {
  Builder *b = Builder::getCurrent();
  if (!b)
    return InvalidHandle;
  return b->functionParameter(type, index);
}

uint64_t pllvm_builder_function_vararg(void *opaque, uint64_t type) {
  auto *b = static_cast<Builder *>(opaque);
  if (!b)
    return 0;
  return b->isFunctionVarArg(type) ? 1 : 0;
}

uint64_t pllvm_function_vararg(uint64_t type) {
  Builder *b = Builder::getCurrent();
  if (!b)
    return 0;
  return b->isFunctionVarArg(type) ? 1 : 0;
}

uint64_t pllvm_builder_type_name(void *opaque, uint64_t type, char *buffer,
                                 size_t capacity) {
  if (!opaque)
    return 0;
  llvm::StringRef name = static_cast<Builder *>(opaque)->typeName(type);
  if (buffer && capacity) {
    size_t copy = name.size() < capacity - 1 ? name.size() : capacity - 1;
    std::memcpy(buffer, name.data(), copy);
    buffer[copy] = '\0';
  }
  return name.size();
}

uint64_t pllvm_type_name(uint64_t type, char *buffer, size_t capacity) {
  Builder *builder = Builder::getCurrent();
  if (!builder)
    return 0;
  llvm::StringRef name = builder->typeName(type);
  if (buffer && capacity) {
    size_t copy = name.size() < capacity - 1 ? name.size() : capacity - 1;
    std::memcpy(buffer, name.data(), copy);
    buffer[copy] = '\0';
  }
  return name.size();
}

uint64_t pllvm_builder_br(void *opaque, uint64_t block, uint64_t target) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->br(block, target) : InvalidHandle;
}

uint64_t pllvm_br(uint64_t block, uint64_t target) {
  Builder *b = Builder::getCurrent();
  return b ? b->br(block, target) : InvalidHandle;
}

uint64_t pllvm_builder_cond_br(void *opaque, uint64_t block, uint64_t condition,
                               uint64_t trueBlock, uint64_t falseBlock) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->condBr(block, condition, trueBlock, falseBlock) : InvalidHandle;
}

uint64_t pllvm_cond_br(uint64_t block, uint64_t condition, uint64_t trueBlock,
                       uint64_t falseBlock) {
  Builder *b = Builder::getCurrent();
  return b ? b->condBr(block, condition, trueBlock, falseBlock) : InvalidHandle;
}

uint64_t pllvm_builder_icmp(void *opaque, unsigned predicate, uint64_t block,
                            uint64_t lhs, uint64_t rhs) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->icmp(decodeICmpPredicate(predicate), block, lhs, rhs)
           : InvalidHandle;
}

uint64_t pllvm_icmp(unsigned predicate, uint64_t block, uint64_t lhs,
                    uint64_t rhs) {
  Builder *b = Builder::getCurrent();
  return b ? b->icmp(decodeICmpPredicate(predicate), block, lhs, rhs)
           : InvalidHandle;
}

uint64_t pllvm_builder_fcmp(void *opaque, unsigned predicate, uint64_t block,
                            uint64_t lhs, uint64_t rhs) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->fcmp(decodeFCmpPredicate(predicate), block, lhs, rhs)
           : InvalidHandle;
}

uint64_t pllvm_fcmp(unsigned predicate, uint64_t block, uint64_t lhs,
                    uint64_t rhs) {
  Builder *b = Builder::getCurrent();
  return b ? b->fcmp(decodeFCmpPredicate(predicate), block, lhs, rhs)
           : InvalidHandle;
}

uint64_t pllvm_builder_fneg(void *opaque, uint64_t block, uint64_t value,
                            const char *name, size_t nameLength) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->fneg(block, value,
                     llvm::StringRef(name ? name : "", nameLength))
           : InvalidHandle;
}

uint64_t pllvm_fneg(uint64_t block, uint64_t value, const char *name,
                    size_t nameLength) {
  Builder *b = Builder::getCurrent();
  return b ? b->fneg(block, value,
                     llvm::StringRef(name ? name : "", nameLength))
           : InvalidHandle;
}

uint64_t pllvm_builder_call(void *opaque, uint64_t block, uint64_t callee,
                            const uint64_t *arguments, size_t count,
                            const char *name, size_t nameLength) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->call(block, callee, llvm::ArrayRef<uint64_t>(arguments, count),
                     llvm::StringRef(name ? name : "", nameLength))
           : InvalidHandle;
}

uint64_t pllvm_call(uint64_t block, uint64_t callee, const uint64_t *arguments,
                    size_t count, const char *name, size_t nameLength) {
  Builder *b = Builder::getCurrent();
  return b ? b->call(block, callee, llvm::ArrayRef<uint64_t>(arguments, count),
                     llvm::StringRef(name ? name : "", nameLength))
           : InvalidHandle;
}

uint64_t pllvm_builder_alloca(void *opaque, uint64_t block, uint64_t type,
                              uint64_t count, uint32_t alignment) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->createAlloca(block, type, count, alignment) : InvalidHandle;
}

uint64_t pllvm_alloca(uint64_t block, uint64_t type, uint64_t count,
                      uint32_t alignment) {
  Builder *b = Builder::getCurrent();
  return b ? b->createAlloca(block, type, count, alignment) : InvalidHandle;
}

uint64_t pllvm_builder_load(void *opaque, uint64_t block, uint64_t type,
                            uint64_t pointer, uint32_t alignment,
                            int isVolatile) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->load(block, type, pointer, alignment, isVolatile != 0)
           : InvalidHandle;
}

uint64_t pllvm_load(uint64_t block, uint64_t type, uint64_t pointer,
                    uint32_t alignment, int isVolatile) {
  Builder *b = Builder::getCurrent();
  return b ? b->load(block, type, pointer, alignment, isVolatile != 0)
           : InvalidHandle;
}

uint64_t pllvm_builder_store(void *opaque, uint64_t block, uint64_t value,
                             uint64_t pointer, uint32_t alignment,
                             int isVolatile) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->store(block, value, pointer, alignment, isVolatile != 0)
           : InvalidHandle;
}

uint64_t pllvm_store(uint64_t block, uint64_t value, uint64_t pointer,
                     uint32_t alignment, int isVolatile) {
  Builder *b = Builder::getCurrent();
  return b ? b->store(block, value, pointer, alignment, isVolatile != 0)
           : InvalidHandle;
}

uint64_t pllvm_builder_gep(void *opaque, uint64_t block, uint64_t sourceType,
                           uint64_t pointer, const uint64_t *indices,
                           size_t count, int inbounds) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->gep(block, sourceType, pointer,
                    llvm::ArrayRef<uint64_t>(indices, count), inbounds != 0)
           : InvalidHandle;
}

uint64_t pllvm_gep(uint64_t block, uint64_t sourceType, uint64_t pointer,
                   const uint64_t *indices, size_t count, int inbounds) {
  Builder *b = Builder::getCurrent();
  return b ? b->gep(block, sourceType, pointer,
                    llvm::ArrayRef<uint64_t>(indices, count), inbounds != 0)
           : InvalidHandle;
}

uint64_t pllvm_builder_cast(void *opaque, unsigned opcode, uint64_t block,
                            uint64_t value, uint64_t targetType) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->cast(opcode, block, value, targetType) : InvalidHandle;
}

uint64_t pllvm_cast(unsigned opcode, uint64_t block, uint64_t value,
                    uint64_t targetType) {
  Builder *b = Builder::getCurrent();
  return b ? b->cast(opcode, block, value, targetType) : InvalidHandle;
}

uint64_t pllvm_builder_select(void *opaque, uint64_t block, uint64_t condition,
                              uint64_t trueValue, uint64_t falseValue) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->select(block, condition, trueValue, falseValue) : InvalidHandle;
}

uint64_t pllvm_select(uint64_t block, uint64_t condition, uint64_t trueValue,
                      uint64_t falseValue) {
  Builder *b = Builder::getCurrent();
  return b ? b->select(block, condition, trueValue, falseValue) : InvalidHandle;
}

uint64_t pllvm_builder_phi(void *opaque, uint64_t block, uint64_t type,
                           const uint64_t *values, const uint64_t *blocks,
                           size_t count) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->phi(block, type, llvm::ArrayRef<uint64_t>(values, count),
                    llvm::ArrayRef<uint64_t>(blocks, count))
           : InvalidHandle;
}

uint64_t pllvm_phi(uint64_t block, uint64_t type, const uint64_t *values,
                   const uint64_t *blocks, size_t count) {
  Builder *b = Builder::getCurrent();
  return b ? b->phi(block, type, llvm::ArrayRef<uint64_t>(values, count),
                    llvm::ArrayRef<uint64_t>(blocks, count))
           : InvalidHandle;
}

uint64_t pllvm_builder_switch(void *opaque, uint64_t block, uint64_t condition,
                              uint64_t defaultBlock, const uint64_t *caseValues,
                              const uint64_t *caseBlocks, size_t count) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->switchInst(block, condition, defaultBlock,
                           llvm::ArrayRef<uint64_t>(caseValues, count),
                           llvm::ArrayRef<uint64_t>(caseBlocks, count))
           : InvalidHandle;
}

uint64_t pllvm_switch(uint64_t block, uint64_t condition, uint64_t defaultBlock,
                      const uint64_t *caseValues, const uint64_t *caseBlocks,
                      size_t count) {
  Builder *b = Builder::getCurrent();
  return b ? b->switchInst(block, condition, defaultBlock,
                           llvm::ArrayRef<uint64_t>(caseValues, count),
                           llvm::ArrayRef<uint64_t>(caseBlocks, count))
           : InvalidHandle;
}

uint64_t pllvm_builder_indirect_br(void *opaque, uint64_t block,
                                   uint64_t address,
                                   const uint64_t *destinations, size_t count) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->indirectBr(block, address,
                           llvm::ArrayRef<uint64_t>(destinations, count))
           : InvalidHandle;
}

uint64_t pllvm_indirect_br(uint64_t block, uint64_t address,
                           const uint64_t *destinations, size_t count) {
  Builder *b = Builder::getCurrent();
  return b ? b->indirectBr(block, address,
                           llvm::ArrayRef<uint64_t>(destinations, count))
           : InvalidHandle;
}

uint64_t pllvm_builder_invoke(void *opaque, uint64_t block, uint64_t callee,
                              const uint64_t *arguments, size_t count,
                              uint64_t normalBlock, uint64_t unwindBlock,
                              const char *name, size_t nameLength) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->invoke(block, callee,
                       llvm::ArrayRef<uint64_t>(arguments, count), normalBlock,
                       unwindBlock,
                       llvm::StringRef(name ? name : "", nameLength))
           : InvalidHandle;
}

uint64_t pllvm_invoke(uint64_t block, uint64_t callee,
                      const uint64_t *arguments, size_t count,
                      uint64_t normalBlock, uint64_t unwindBlock,
                      const char *name, size_t nameLength) {
  Builder *b = Builder::getCurrent();
  return b ? b->invoke(block, callee,
                       llvm::ArrayRef<uint64_t>(arguments, count), normalBlock,
                       unwindBlock,
                       llvm::StringRef(name ? name : "", nameLength))
           : InvalidHandle;
}

uint64_t pllvm_builder_callbr(void *opaque, uint64_t block, uint64_t callee,
                              const uint64_t *arguments, size_t count,
                              uint64_t fallthroughBlock,
                              const uint64_t *indirectBlocks,
                              size_t indirectCount, const char *name,
                              size_t nameLength) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->callBr(block, callee,
                       llvm::ArrayRef<uint64_t>(arguments, count),
                       fallthroughBlock,
                       llvm::ArrayRef<uint64_t>(indirectBlocks, indirectCount),
                       llvm::StringRef(name ? name : "", nameLength))
           : InvalidHandle;
}

uint64_t pllvm_callbr(uint64_t block, uint64_t callee,
                      const uint64_t *arguments, size_t count,
                      uint64_t fallthroughBlock, const uint64_t *indirectBlocks,
                      size_t indirectCount, const char *name,
                      size_t nameLength) {
  Builder *b = Builder::getCurrent();
  return b ? b->callBr(block, callee,
                       llvm::ArrayRef<uint64_t>(arguments, count),
                       fallthroughBlock,
                       llvm::ArrayRef<uint64_t>(indirectBlocks, indirectCount),
                       llvm::StringRef(name ? name : "", nameLength))
           : InvalidHandle;
}

uint64_t pllvm_builder_resume(void *opaque, uint64_t block, uint64_t value) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->resume(block, value) : InvalidHandle;
}

uint64_t pllvm_resume(uint64_t block, uint64_t value) {
  Builder *b = Builder::getCurrent();
  return b ? b->resume(block, value) : InvalidHandle;
}

uint64_t pllvm_builder_unreachable(void *opaque, uint64_t block) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->unreachable(block) : InvalidHandle;
}

uint64_t pllvm_unreachable(uint64_t block) {
  Builder *b = Builder::getCurrent();
  return b ? b->unreachable(block) : InvalidHandle;
}

uint64_t pllvm_builder_fence(void *opaque, uint64_t block, unsigned ordering,
                             const char *syncScope, size_t scopeLength) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->fence(block, ordering,
                      llvm::StringRef(syncScope ? syncScope : "", scopeLength))
           : InvalidHandle;
}

uint64_t pllvm_fence(uint64_t block, unsigned ordering, const char *syncScope,
                     size_t scopeLength) {
  Builder *b = Builder::getCurrent();
  return b ? b->fence(block, ordering,
                      llvm::StringRef(syncScope ? syncScope : "", scopeLength))
           : InvalidHandle;
}

uint64_t pllvm_builder_cmpxchg(void *opaque, uint64_t block, uint64_t pointer,
                               uint64_t compare, uint64_t newValue,
                               unsigned successOrdering,
                               unsigned failureOrdering, int weak) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->cmpxchg(block, pointer, compare, newValue, successOrdering,
                        failureOrdering, weak != 0)
           : InvalidHandle;
}

uint64_t pllvm_cmpxchg(uint64_t block, uint64_t pointer, uint64_t compare,
                       uint64_t newValue, unsigned successOrdering,
                       unsigned failureOrdering, int weak) {
  Builder *b = Builder::getCurrent();
  return b ? b->cmpxchg(block, pointer, compare, newValue, successOrdering,
                        failureOrdering, weak != 0)
           : InvalidHandle;
}

uint64_t pllvm_builder_atomicrmw(void *opaque, uint64_t block,
                                 unsigned operation, uint64_t pointer,
                                 uint64_t value, unsigned ordering,
                                 int isVolatile) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->atomicrmw(block, operation, pointer, value, ordering,
                          isVolatile != 0)
           : InvalidHandle;
}

uint64_t pllvm_atomicrmw(uint64_t block, unsigned operation, uint64_t pointer,
                         uint64_t value, unsigned ordering, int isVolatile) {
  Builder *b = Builder::getCurrent();
  return b ? b->atomicrmw(block, operation, pointer, value, ordering,
                          isVolatile != 0)
           : InvalidHandle;
}

uint64_t pllvm_builder_extract_element(void *opaque, uint64_t block,
                                       uint64_t vector, uint64_t index) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->extractElement(block, vector, index) : InvalidHandle;
}

uint64_t pllvm_extract_element(uint64_t block, uint64_t vector,
                               uint64_t index) {
  Builder *b = Builder::getCurrent();
  return b ? b->extractElement(block, vector, index) : InvalidHandle;
}

uint64_t pllvm_builder_insert_element(void *opaque, uint64_t block,
                                      uint64_t vector, uint64_t value,
                                      uint64_t index) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->insertElement(block, vector, value, index) : InvalidHandle;
}

uint64_t pllvm_insert_element(uint64_t block, uint64_t vector, uint64_t value,
                              uint64_t index) {
  Builder *b = Builder::getCurrent();
  return b ? b->insertElement(block, vector, value, index) : InvalidHandle;
}

uint64_t pllvm_builder_shuffle_vector(void *opaque, uint64_t block,
                                      uint64_t first, uint64_t second,
                                      uint64_t mask) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->shuffleVector(block, first, second, mask) : InvalidHandle;
}

uint64_t pllvm_shuffle_vector(uint64_t block, uint64_t first, uint64_t second,
                              uint64_t mask) {
  Builder *b = Builder::getCurrent();
  return b ? b->shuffleVector(block, first, second, mask) : InvalidHandle;
}

uint64_t pllvm_builder_extract_value(void *opaque, uint64_t block,
                                     uint64_t aggregate, unsigned index) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->extractValue(block, aggregate, index) : InvalidHandle;
}

uint64_t pllvm_extract_value(uint64_t block, uint64_t aggregate,
                             unsigned index) {
  Builder *b = Builder::getCurrent();
  return b ? b->extractValue(block, aggregate, index) : InvalidHandle;
}

uint64_t pllvm_builder_insert_value(void *opaque, uint64_t block,
                                    uint64_t aggregate, uint64_t value,
                                    unsigned index) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->insertValue(block, aggregate, value, index) : InvalidHandle;
}

uint64_t pllvm_insert_value(uint64_t block, uint64_t aggregate, uint64_t value,
                            unsigned index) {
  Builder *b = Builder::getCurrent();
  return b ? b->insertValue(block, aggregate, value, index) : InvalidHandle;
}

uint64_t pllvm_builder_va_arg(void *opaque, uint64_t block, uint64_t list,
                              uint64_t type) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->vaArg(block, list, type) : InvalidHandle;
}

uint64_t pllvm_va_arg(uint64_t block, uint64_t list, uint64_t type) {
  Builder *b = Builder::getCurrent();
  return b ? b->vaArg(block, list, type) : InvalidHandle;
}

uint64_t pllvm_builder_landing_pad(void *opaque, uint64_t block, uint64_t type,
                                   uint64_t personality, uint64_t clause) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->landingPad(block, type, personality, clause) : InvalidHandle;
}

uint64_t pllvm_landing_pad(uint64_t block, uint64_t type, uint64_t personality,
                           uint64_t clause) {
  Builder *b = Builder::getCurrent();
  return b ? b->landingPad(block, type, personality, clause) : InvalidHandle;
}

uint64_t pllvm_builder_catch_pad(void *opaque, uint64_t block, uint64_t type,
                                 const uint64_t *arguments, size_t count) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->catchPad(block, type,
                         llvm::ArrayRef<uint64_t>(arguments, count))
           : InvalidHandle;
}

uint64_t pllvm_catch_pad(uint64_t block, uint64_t type,
                         const uint64_t *arguments, size_t count) {
  Builder *b = Builder::getCurrent();
  return b ? b->catchPad(block, type,
                         llvm::ArrayRef<uint64_t>(arguments, count))
           : InvalidHandle;
}

uint64_t pllvm_builder_cleanup_pad(void *opaque, uint64_t block, uint64_t type,
                                   const uint64_t *arguments, size_t count) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->cleanupPad(block, type,
                           llvm::ArrayRef<uint64_t>(arguments, count))
           : InvalidHandle;
}

uint64_t pllvm_cleanup_pad(uint64_t block, uint64_t type,
                           const uint64_t *arguments, size_t count) {
  Builder *b = Builder::getCurrent();
  return b ? b->cleanupPad(block, type,
                           llvm::ArrayRef<uint64_t>(arguments, count))
           : InvalidHandle;
}

uint64_t pllvm_builder_catch_switch(void *opaque, uint64_t block,
                                    uint64_t parentPad, uint64_t defaultPad,
                                    const uint64_t *handlers, size_t count) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->catchSwitch(block, parentPad, defaultPad,
                            llvm::ArrayRef<uint64_t>(handlers, count))
           : InvalidHandle;
}

uint64_t pllvm_catch_switch(uint64_t block, uint64_t parentPad,
                            uint64_t defaultPad, const uint64_t *handlers,
                            size_t count) {
  Builder *b = Builder::getCurrent();
  return b ? b->catchSwitch(block, parentPad, defaultPad,
                            llvm::ArrayRef<uint64_t>(handlers, count))
           : InvalidHandle;
}

uint64_t pllvm_builder_catch_ret(void *opaque, uint64_t block,
                                 uint64_t catchPad, uint64_t target) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->catchRet(block, catchPad, target) : InvalidHandle;
}

uint64_t pllvm_catch_ret(uint64_t block, uint64_t catchPad, uint64_t target) {
  Builder *b = Builder::getCurrent();
  return b ? b->catchRet(block, catchPad, target) : InvalidHandle;
}

uint64_t pllvm_builder_cleanup_ret(void *opaque, uint64_t block,
                                   uint64_t cleanupPad, uint64_t unwindTarget) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->cleanupRet(block, cleanupPad, unwindTarget) : InvalidHandle;
}

uint64_t pllvm_cleanup_ret(uint64_t block, uint64_t cleanupPad,
                           uint64_t unwindTarget) {
  Builder *b = Builder::getCurrent();
  return b ? b->cleanupRet(block, cleanupPad, unwindTarget) : InvalidHandle;
}

uint64_t pllvm_builder_freeze(void *opaque, uint64_t block, uint64_t value,
                              const char *name, size_t nameLength) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->freeze(block, value,
                       llvm::StringRef(name ? name : "", nameLength))
           : InvalidHandle;
}

uint64_t pllvm_freeze(uint64_t block, uint64_t value, const char *name,
                      size_t nameLength) {
  Builder *b = Builder::getCurrent();
  return b ? b->freeze(block, value,
                       llvm::StringRef(name ? name : "", nameLength))
           : InvalidHandle;
}

uint64_t pllvm_builder_constant_zero(void *opaque, uint64_t type) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->constantZero(type) : InvalidHandle;
}

uint64_t pllvm_constant_zero(uint64_t type) {
  Builder *b = Builder::getCurrent();
  return b ? b->constantZero(type) : InvalidHandle;
}

uint64_t pllvm_builder_constant_null(void *opaque, uint64_t type) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->constantNull(type) : InvalidHandle;
}

uint64_t pllvm_constant_null(uint64_t type) {
  Builder *b = Builder::getCurrent();
  return b ? b->constantNull(type) : InvalidHandle;
}

uint64_t pllvm_builder_undef(void *opaque, uint64_t type) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->undef(type) : InvalidHandle;
}

uint64_t pllvm_undef(uint64_t type) {
  Builder *b = Builder::getCurrent();
  return b ? b->undef(type) : InvalidHandle;
}

uint64_t pllvm_builder_poison(void *opaque, uint64_t type) {
  auto *b = static_cast<Builder *>(opaque);
  return b ? b->poison(type) : InvalidHandle;
}

uint64_t pllvm_poison(uint64_t type) {
  Builder *b = Builder::getCurrent();
  return b ? b->poison(type) : InvalidHandle;
}

} // extern "C"

} // namespace pllvm::builder
