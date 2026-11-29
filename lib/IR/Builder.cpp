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

} // namespace

static constexpr uint32_t kindOf(Handle Handle) {
  return static_cast<uint32_t>(Handle >> 32);
}

static constexpr uint32_t slotOf(Handle Handle) {
  return static_cast<uint32_t>(Handle & 0xffffffffu) - 1;
}

static Handle makeHandle(ObjectKind Kind, uint32_t Index) {
  return (static_cast<uint64_t>(Kind) << 32) | (Index + 1);
}

template <typename T>
static T *lookup(llvm::SmallVectorImpl<T *> &Objects, Handle Handle,
                 ObjectKind Kind) {
  if (Handle == InvalidHandle || kindOf(Handle) != static_cast<uint32_t>(Kind))
    return nullptr;
  uint32_t Index = slotOf(Handle);
  if (Index >= Objects.size())
    return nullptr;
  return Objects[Index];
}

namespace {

thread_local Builder *CurrentBuilder = nullptr;

} // namespace

static bool validLinkage(unsigned Linkage) {
  return Linkage <= llvm::GlobalValue::CommonLinkage;
}

static bool validVisibility(unsigned Visibility) {
  return Visibility <= llvm::GlobalValue::ProtectedVisibility;
}

static bool validDLLStorage(unsigned Storage) {
  return Storage <= llvm::GlobalValue::DLLExportStorageClass;
}

static bool validUnnamedAddr(unsigned Kind) { return Kind <= 2; }

static uint64_t copyString(llvm::StringRef Text, char *Buffer,
                           size_t Capacity) {
  if (Buffer && Capacity) {
    size_t Copy = Text.size() < Capacity - 1 ? Text.size() : Capacity - 1;
    std::memcpy(Buffer, Text.data(), Copy);
    Buffer[Copy] = '\0';
  }
  return Text.size();
}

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
  /// Slot of the first appearance of every metadata node. Lookups by pointer
  /// would otherwise scan the whole table, which is quadratic for clients that
  /// build many debug-info nodes.
  llvm::DenseMap<llvm::Metadata *, uint32_t> MetadataSlots;

  template <typename T>
  T *get(llvm::SmallVectorImpl<T *> &Objects, Handle Handle, ObjectKind Kind) {
    return lookup(Objects, Handle, Kind);
  }

  void setError(llvm::StringRef Message) { Error = Message.str(); }

  llvm::Value *value(Handle Handle) {
    llvm::Value *Value = get(Values, Handle, ObjectKind::Value);
    if (!Value && kindOf(Handle) == static_cast<uint32_t>(ObjectKind::Function))
      Value = get(Functions, Handle, ObjectKind::Function);
    if (!Value && kindOf(Handle) == static_cast<uint32_t>(ObjectKind::Block))
      Value = get(Blocks, Handle, ObjectKind::Block);
    if (!Value && kindOf(Handle) == static_cast<uint32_t>(ObjectKind::Global))
      Value = get(Globals, Handle, ObjectKind::Global);
    return Value;
  }

  llvm::BasicBlock *block(Handle Handle) {
    return get(Blocks, Handle, ObjectKind::Block);
  }

  Handle addValue(llvm::Value *Value) {
    if (!Value)
      return InvalidHandle;
    Values.push_back(Value);
    return makeHandle(ObjectKind::Value,
                      static_cast<uint32_t>(Values.size() - 1));
  }

  /// Appends a slot for `MetadataPtr` without checking whether the node is
  /// already present.
  Handle pushMetadata(llvm::Metadata *MetadataPtr) {
    Metadata.push_back(MetadataPtr);
    MetadataSlots.try_emplace(MetadataPtr,
                              static_cast<uint32_t>(Metadata.size() - 1));
    return makeHandle(ObjectKind::Metadata,
                      static_cast<uint32_t>(Metadata.size() - 1));
  }

  /// Returns the handle of the first slot that already holds `MetadataPtr`, or
  /// appends a new slot.
  Handle addMetadata(llvm::Metadata *MetadataPtr) {
    if (!MetadataPtr)
      return InvalidHandle;
    auto Inserted = MetadataSlots.try_emplace(
        MetadataPtr, static_cast<uint32_t>(Metadata.size()));
    if (Inserted.second)
      Metadata.push_back(MetadataPtr);
    return makeHandle(ObjectKind::Metadata, Inserted.first->second);
  }
};

static void applyInstructionFacts(llvm::Module &Module, llvm::Instruction *Inst,
                                  const InstructionFacts &Facts) {
  if (auto *Binary = llvm::dyn_cast<llvm::BinaryOperator>(Inst)) {
    if (Facts.Flags & 1)
      Binary->setHasNoUnsignedWrap(true);
    if (Facts.Flags & 2)
      Binary->setHasNoSignedWrap(true);
    if (Facts.Flags & 4)
      Binary->setIsExact(true);
  }
  if (auto *Disjoint = llvm::dyn_cast<llvm::PossiblyDisjointInst>(Inst)) {
    if (Facts.Flags & (1u << 11))
      Disjoint->setIsDisjoint(true);
  }
  if (Facts.Flags & (1u << 10)) {
    if (llvm::isa<llvm::PossiblyNonNegInst>(Inst))
      Inst->setNonNeg(true);
  }
  if (auto *Trunc = llvm::dyn_cast<llvm::TruncInst>(Inst)) {
    if (Facts.Flags & 1)
      Trunc->setHasNoUnsignedWrap(true);
    if (Facts.Flags & 2)
      Trunc->setHasNoSignedWrap(true);
  }
  if (auto *Compare = llvm::dyn_cast<llvm::ICmpInst>(Inst)) {
    Compare->setPredicate(
        static_cast<llvm::CmpInst::Predicate>(Facts.Predicate));
    if (Facts.Flags & (1u << 12))
      Compare->setSameSign(true);
  } else if (auto *Compare = llvm::dyn_cast<llvm::FCmpInst>(Inst)) {
    Compare->setPredicate(
        static_cast<llvm::CmpInst::Predicate>(Facts.Predicate));
  }
  llvm::FastMathFlags FastMath;
  if (Facts.FastMathFlags & 1)
    FastMath.setAllowReassoc(true);
  if (Facts.FastMathFlags & (1 << 1))
    FastMath.setNoNaNs(true);
  if (Facts.FastMathFlags & (1 << 2))
    FastMath.setNoInfs(true);
  if (Facts.FastMathFlags & (1 << 3))
    FastMath.setNoSignedZeros(true);
  if (Facts.FastMathFlags & (1 << 4))
    FastMath.setAllowReciprocal(true);
  if (Facts.FastMathFlags & (1 << 5))
    FastMath.setAllowContract(true);
  if (Facts.FastMathFlags & (1 << 6))
    FastMath.setApproxFunc(true);
  if (llvm::isa<llvm::FPMathOperator>(Inst))
    Inst->setFastMathFlags(FastMath);
  if (auto *Gep = llvm::dyn_cast<llvm::GetElementPtrInst>(Inst)) {
    unsigned Raw = 0;
    if (Facts.Flags & 8)
      Raw |= 1 | 2;
    if (Facts.Flags & (1 << 9))
      Raw |= 2;
    if (Facts.Flags & 1)
      Raw |= 4;
    if (Raw)
      Gep->setNoWrapFlags(llvm::GEPNoWrapFlags::fromRaw(Raw));
  }
  if (auto *Load = llvm::dyn_cast<llvm::LoadInst>(Inst)) {
    if (Facts.Alignment)
      Load->setAlignment(llvm::Align(Facts.Alignment));
    Load->setVolatile((Facts.Flags & 16) != 0);
    Load->setElementwise((Facts.Flags & (1u << 13)) != 0);
    if (Facts.Flags & 32)
      Load->setAtomic(static_cast<llvm::AtomicOrdering>(Facts.Predicate),
                      Facts.SyncScope == ~0u
                          ? llvm::SyncScope::System
                          : static_cast<llvm::SyncScope::ID>(Facts.SyncScope));
  }
  if (auto *Store = llvm::dyn_cast<llvm::StoreInst>(Inst)) {
    if (Facts.Alignment)
      Store->setAlignment(llvm::Align(Facts.Alignment));
    Store->setVolatile((Facts.Flags & 16) != 0);
    Store->setElementwise((Facts.Flags & (1u << 13)) != 0);
    if (Facts.Flags & 32)
      Store->setAtomic(static_cast<llvm::AtomicOrdering>(Facts.Predicate),
                       Facts.SyncScope == ~0u
                           ? llvm::SyncScope::System
                           : static_cast<llvm::SyncScope::ID>(Facts.SyncScope));
  }
  if (auto *Call = llvm::dyn_cast<llvm::CallBase>(Inst)) {
    Call->setCallingConv(static_cast<llvm::CallingConv::ID>(Facts.CallingConv));
    if (auto *CallInst = llvm::dyn_cast<llvm::CallInst>(Inst))
      CallInst->setTailCallKind(
          static_cast<llvm::CallInst::TailCallKind>(Facts.TailCallKind));
    if (Facts.AddressSpace != ~0u) {
      auto *Callee = Call->getCalledOperand();
      llvm::Type *Target =
          llvm::PointerType::get(Module.getContext(), Facts.AddressSpace);
      if (Callee->getType() != Target) {
        llvm::IRBuilder<> Builder(Call);
        Call->setCalledOperand(Builder.CreateAddrSpaceCast(Callee, Target));
      }
    }
  }
  if (auto *Atomic = llvm::dyn_cast<llvm::AtomicRMWInst>(Inst)) {
    if (Facts.Alignment)
      Atomic->setAlignment(llvm::Align(Facts.Alignment));
    Atomic->setOrdering(static_cast<llvm::AtomicOrdering>(Facts.Predicate));
    Atomic->setVolatile((Facts.Flags & 16) != 0);
    Atomic->setElementwise((Facts.Flags & (1u << 13)) != 0);
    if (Facts.SyncScope != ~0u)
      Atomic->setSyncScopeID(Facts.SyncScope);
  }
  if (auto *Cmpxchg = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(Inst)) {
    if (Facts.Alignment)
      Cmpxchg->setAlignment(llvm::Align(Facts.Alignment));
    Cmpxchg->setSuccessOrdering(
        static_cast<llvm::AtomicOrdering>(Facts.Predicate));
    Cmpxchg->setFailureOrdering(
        static_cast<llvm::AtomicOrdering>(Facts.Extra0));
    Cmpxchg->setVolatile((Facts.Flags & 16) != 0);
    if (Facts.SyncScope != ~0u)
      Cmpxchg->setSyncScopeID(Facts.SyncScope);
  }
}

static llvm::CmpInst::Predicate decodeICmpPredicate(unsigned Predicate) {
  switch (Predicate) {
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

static llvm::CmpInst::Predicate decodeFCmpPredicate(unsigned Predicate) {
  switch (Predicate) {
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

static bool isIntegerLike(llvm::Type *Type) {
  return Type && (Type->isIntegerTy() ||
                  (Type->isVectorTy() && llvm::cast<llvm::VectorType>(Type)
                                             ->getElementType()
                                             ->isIntegerTy()));
}

static bool isFloatLike(llvm::Type *Type) {
  return Type && (Type->isFloatingPointTy() ||
                  (Type->isVectorTy() && llvm::cast<llvm::VectorType>(Type)
                                             ->getElementType()
                                             ->isFloatingPointTy()));
}

static bool isConditionType(llvm::Type *Type) {
  if (!Type)
    return false;
  if (Type->isIntegerTy(1))
    return true;
  return Type->isVectorTy() &&
         llvm::cast<llvm::VectorType>(Type)->getElementType()->isIntegerTy(1);
}

static bool validateCallArguments(llvm::FunctionType *FunctionType,
                                  llvm::ArrayRef<llvm::Value *> Arguments,
                                  std::string &Error) {
  if (!FunctionType) {
    Error = "callee does not have a function type";
    return false;
  }
  if (!FunctionType->isVarArg() &&
      Arguments.size() != FunctionType->getNumParams()) {
    Error = "call argument count does not match the function type";
    return false;
  }
  size_t Fixed = FunctionType->getNumParams();
  for (size_t I = 0; I != Arguments.size() && I < Fixed; ++I) {
    if (Arguments[I]->getType() != FunctionType->getParamType(I)) {
      Error = "call argument " + std::to_string(I) +
              " does not match the function type";
      return false;
    }
  }
  return true;
}

static bool validateInstructionOperands(unsigned Opcode,
                                        llvm::ArrayRef<llvm::Value *> Values,
                                        llvm::Type *ResultType,
                                        llvm::BasicBlock *Block,
                                        std::string &Error) {
  auto Fail = [&](const llvm::Twine &Message) {
    Error = ("invalid operand for '" +
             llvm::StringRef(llvm::Instruction::getOpcodeName(Opcode)) +
             "': " + Message)
                .str();
    return false;
  };
  auto Require = [&](size_t Count) {
    if (Values.size() != Count)
      return Fail("expected " + llvm::Twine(Count) + " operands, got " +
                  llvm::Twine(Values.size()));
    return true;
  };
  switch (Opcode) {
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
    if (!Require(2))
      return false;
    if (Values[0]->getType() != Values[1]->getType())
      return Fail("both operands must have the same type");
    if (!isIntegerLike(Values[0]->getType()))
      return Fail("operands must be integers or integer vectors");
    if (ResultType && ResultType != Values[0]->getType())
      return Fail("result type does not match the operand type");
    return true;
  case llvm::Instruction::FAdd:
  case llvm::Instruction::FSub:
  case llvm::Instruction::FMul:
  case llvm::Instruction::FDiv:
  case llvm::Instruction::FRem:
    if (!Require(2))
      return false;
    if (Values[0]->getType() != Values[1]->getType())
      return Fail("both operands must have the same type");
    if (!isFloatLike(Values[0]->getType()))
      return Fail("operands must be floating-point values");
    if (ResultType && ResultType != Values[0]->getType())
      return Fail("result type does not match the operand type");
    return true;
  case llvm::Instruction::Store:
    if (!Require(2))
      return false;
    if (!Values[1]->getType()->isPointerTy())
      return Fail("the destination must be a pointer");
    return true;
  case llvm::Instruction::Load:
    if (!Require(1))
      return false;
    if (!Values[0]->getType()->isPointerTy())
      return Fail("the address must be a pointer");
    if (!ResultType || ResultType->isVoidTy() || ResultType->isFunctionTy() ||
        ResultType->isLabelTy() || ResultType->isMetadataTy() ||
        ResultType->isTokenTy())
      return Fail("load requires a first-class result type");
    return true;
  case llvm::Instruction::Select:
    if (!Require(3))
      return false;
    if (!isConditionType(Values[0]->getType()))
      return Fail("the condition must be i1 or a vector of i1");
    if (Values[1]->getType() != Values[2]->getType())
      return Fail("both selected values must have the same type");
    if (ResultType && ResultType != Values[1]->getType())
      return Fail("result type does not match the selected values");
    return true;
  case llvm::Instruction::Freeze:
    if (!Require(1))
      return false;
    if (ResultType && ResultType != Values[0]->getType())
      return Fail("result type does not match the frozen value");
    return true;
  case llvm::Instruction::UncondBr:
    if (!Require(1))
      return false;
    if (!llvm::isa<llvm::BasicBlock>(Values[0]))
      return Fail("the target must be a basic block");
    return true;
  case llvm::Instruction::CondBr:
    if (!Require(3))
      return false;
    if (!isConditionType(Values[0]->getType()))
      return Fail("the condition must be i1 or a vector of i1");
    if (!llvm::isa<llvm::BasicBlock>(Values[1]) ||
        !llvm::isa<llvm::BasicBlock>(Values[2]))
      return Fail("branch targets must be basic blocks");
    return true;
  case llvm::Instruction::Ret: {
    llvm::Function *Function = Block ? Block->getParent() : nullptr;
    if (!Function)
      return Fail("the block has no parent function");
    if (Function->getReturnType()->isVoidTy())
      return Values.empty() ? true
                            : Fail("a void function must return no value");
    if (Values.size() != 1)
      return Fail("a non-void function must return exactly one value");
    if (Values[0]->getType() != Function->getReturnType())
      return Fail("returned value does not match the function return type");
    return true;
  }
  case llvm::Instruction::ZExt:
  case llvm::Instruction::SExt:
  case llvm::Instruction::Trunc:
  case llvm::Instruction::PtrToInt:
  case llvm::Instruction::IntToPtr:
  case llvm::Instruction::BitCast:
    if (!Require(1))
      return false;
    if (!ResultType)
      return Fail("a cast requires a result type");
    if (!llvm::CastInst::castIsValid(
            static_cast<llvm::Instruction::CastOps>(Opcode), Values[0],
            ResultType))
      return Fail("the source and destination types are not cast-compatible");
    return true;
  case llvm::Instruction::Call: {
    if (Values.empty())
      return Fail("a call requires a callee");
    auto *Function = llvm::dyn_cast<llvm::Function>(Values[0]);
    if (!Function)
      return Fail("the generic call instruction requires a direct function");
    llvm::ArrayRef<llvm::Value *> Arguments(Values.begin() + 1, Values.end());
    std::string Message;
    if (!validateCallArguments(Function->getFunctionType(), Arguments, Message))
      return Fail(Message);
    return true;
  }
  default:
    return true;
  }
}

Builder::Builder(llvm::LLVMContext &Context, llvm::StringRef ModuleName,
                 llvm::StringRef Triple)
    : P(std::make_unique<Impl>()),
      Module(std::make_unique<llvm::Module>(ModuleName, Context)) {
  if (!Triple.empty())
    Module->setTargetTriple(llvm::Triple(Triple));
}

Builder::~Builder() {
  if (CurrentBuilder == this)
    CurrentBuilder = nullptr;
}

Builder *Builder::createWithOwnedContext(llvm::StringRef ModuleName,
                                         llvm::StringRef Triple) {
  auto *Builder =
      new class Builder(*new llvm::LLVMContext(), ModuleName, Triple);
  Builder->OwnedContext =
      std::unique_ptr<llvm::LLVMContext>(&Builder->Module->getContext());
  return Builder;
}

Handle Builder::module() const { return makeHandle(ObjectKind::Module, 0); }

Handle Builder::integerType(unsigned Bits) {
  if (Bits == 0 || Bits > (1u << 23)) {
    P->setError("invalid integer bit width");
    return InvalidHandle;
  }
  P->Types.push_back(llvm::IntegerType::get(Module->getContext(), Bits));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::floatType(unsigned Kind) {
  llvm::Type *Type = nullptr;
  switch (Kind) {
  case 0:
    Type = llvm::Type::getHalfTy(Module->getContext());
    break;
  case 1:
    Type = llvm::Type::getBFloatTy(Module->getContext());
    break;
  case 2:
    Type = llvm::Type::getFloatTy(Module->getContext());
    break;
  case 3:
    Type = llvm::Type::getDoubleTy(Module->getContext());
    break;
  case 4:
    Type = llvm::Type::getX86_FP80Ty(Module->getContext());
    break;
  case 5:
    Type = llvm::Type::getFP128Ty(Module->getContext());
    break;
  case 6:
    Type = llvm::Type::getPPC_FP128Ty(Module->getContext());
    break;
  default:
    P->setError("unknown floating-point kind");
    return InvalidHandle;
  }
  P->Types.push_back(Type);
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::pointerType(unsigned AddressSpace) {
  P->Types.push_back(
      llvm::PointerType::get(Module->getContext(), AddressSpace));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::arrayType(Handle Element, uint64_t Count) {
  llvm::Type *Type = P->get(P->Types, Element, ObjectKind::Type);
  if (!Type) {
    P->setError("invalid array element type handle");
    return InvalidHandle;
  }
  P->Types.push_back(llvm::ArrayType::get(Type, Count));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::vectorType(Handle Element, uint64_t Count, bool Scalable) {
  llvm::Type *Type = P->get(P->Types, Element, ObjectKind::Type);
  if (!Type) {
    P->setError("invalid vector element type handle");
    return InvalidHandle;
  }
  P->Types.push_back(Scalable ? static_cast<llvm::Type *>(
                                    llvm::ScalableVectorType::get(Type, Count))
                              : static_cast<llvm::Type *>(
                                    llvm::FixedVectorType::get(Type, Count)));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::structType(llvm::ArrayRef<Handle> Fields, bool Packed,
                           llvm::StringRef Name) {
  llvm::SmallVector<llvm::Type *, 8> FieldTypes;
  for (Handle Field : Fields) {
    llvm::Type *Type = P->get(P->Types, Field, ObjectKind::Type);
    if (!Type) {
      P->setError("invalid struct field type handle");
      return InvalidHandle;
    }
    FieldTypes.push_back(Type);
  }
  llvm::StructType *Type =
      Name.empty()
          ? llvm::StructType::get(Module->getContext(), FieldTypes, Packed)
          : llvm::StructType::create(Module->getContext(), Name);
  if (!Name.empty())
    Type->setBody(FieldTypes, Packed);
  P->Types.push_back(Type);
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::functionType(Handle Result, llvm::ArrayRef<Handle> Params,
                             bool VarArg) {
  llvm::Type *ReturnType = P->get(P->Types, Result, ObjectKind::Type);
  if (!ReturnType) {
    P->setError("invalid function result type handle");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Type *, 8> ParameterTypes;
  for (Handle Parameter : Params) {
    llvm::Type *Type = P->get(P->Types, Parameter, ObjectKind::Type);
    if (!Type) {
      P->setError("invalid function parameter type handle");
      return InvalidHandle;
    }
    ParameterTypes.push_back(Type);
  }
  P->Types.push_back(
      llvm::FunctionType::get(ReturnType, ParameterTypes, VarArg));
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

Handle Builder::byteType(unsigned Bits) {
  if (Bits == 0 || Bits > (1u << 23)) {
    P->setError("invalid byte bit width");
    return InvalidHandle;
  }
  P->Types.push_back(llvm::Type::getByteNTy(Module->getContext(), Bits));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::targetExtType(llvm::StringRef Name,
                              llvm::ArrayRef<Handle> Params,
                              llvm::ArrayRef<uint32_t> Integers) {
  llvm::SmallVector<llvm::Type *, 4> ParameterTypes;
  for (Handle Parameter : Params) {
    llvm::Type *Type = P->get(P->Types, Parameter, ObjectKind::Type);
    if (!Type) {
      P->setError("invalid target extension parameter type");
      return InvalidHandle;
    }
    ParameterTypes.push_back(Type);
  }
  auto TargetExt = llvm::TargetExtType::getOrError(Module->getContext(), Name,
                                                   ParameterTypes, Integers);
  if (!TargetExt) {
    P->setError(llvm::toString(TargetExt.takeError()).c_str());
    return InvalidHandle;
  }
  P->Types.push_back(*TargetExt);
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::function(Handle Type, llvm::StringRef Name, unsigned Linkage) {
  auto *FunctionType = llvm::dyn_cast_or_null<llvm::FunctionType>(
      P->get(P->Types, Type, ObjectKind::Type));
  if (!FunctionType) {
    P->setError("function handle requires a function type");
    return InvalidHandle;
  }
  if (!validLinkage(Linkage)) {
    P->setError("invalid linkage");
    return InvalidHandle;
  }
  auto *Function = llvm::Function::Create(
      FunctionType, static_cast<llvm::GlobalValue::LinkageTypes>(Linkage), Name,
      Module.get());
  P->Functions.push_back(Function);
  return makeHandle(ObjectKind::Function,
                    static_cast<uint32_t>(P->Functions.size() - 1));
}

Handle Builder::functionInAddressSpace(Handle Type, llvm::StringRef Name,
                                       unsigned Linkage,
                                       unsigned AddressSpace) {
  auto *FunctionType = llvm::dyn_cast_or_null<llvm::FunctionType>(
      P->get(P->Types, Type, ObjectKind::Type));
  if (!FunctionType) {
    P->setError("function handle requires a function type");
    return InvalidHandle;
  }
  auto *Function = llvm::Function::Create(
      FunctionType, static_cast<llvm::GlobalValue::LinkageTypes>(Linkage),
      AddressSpace, Name, Module.get());
  P->Functions.push_back(Function);
  return makeHandle(ObjectKind::Function,
                    static_cast<uint32_t>(P->Functions.size() - 1));
}

Handle Builder::global(Handle Type, llvm::StringRef Name, bool IsConstant) {
  llvm::Type *ValueType = P->get(P->Types, Type, ObjectKind::Type);
  if (!ValueType) {
    P->setError("invalid global type handle");
    return InvalidHandle;
  }
  auto *Global = new llvm::GlobalVariable(*Module, ValueType, IsConstant,
                                          llvm::GlobalValue::ExternalLinkage,
                                          nullptr, Name);
  P->Globals.push_back(Global);
  return makeHandle(ObjectKind::Global,
                    static_cast<uint32_t>(P->Globals.size() - 1));
}

Handle Builder::globalInAddressSpace(Handle Type, llvm::StringRef Name,
                                     bool IsConstant, unsigned AddressSpace) {
  llvm::Type *ValueType = P->get(P->Types, Type, ObjectKind::Type);
  if (!ValueType) {
    P->setError("invalid global type handle");
    return InvalidHandle;
  }
  auto *Global = new llvm::GlobalVariable(
      *Module, ValueType, IsConstant, llvm::GlobalValue::ExternalLinkage,
      nullptr, Name, nullptr, llvm::GlobalValue::NotThreadLocal, AddressSpace);
  P->Globals.push_back(Global);
  return makeHandle(ObjectKind::Global,
                    static_cast<uint32_t>(P->Globals.size() - 1));
}

Handle Builder::alias(Handle Type, llvm::StringRef Name, Handle Aliasee,
                      unsigned Linkage) {
  llvm::Type *AliasType = P->get(P->Types, Type, ObjectKind::Type);
  llvm::Constant *Target =
      llvm::dyn_cast_or_null<llvm::Constant>(P->value(Aliasee));
  if (!AliasType || !Target) {
    P->setError("alias requires a type and a constant aliasee");
    return InvalidHandle;
  }
  llvm::GlobalAlias *Alias = llvm::GlobalAlias::create(
      AliasType, 0, static_cast<llvm::GlobalValue::LinkageTypes>(Linkage), Name,
      Target, Module.get());
  return P->addValue(Alias);
}

Handle Builder::ifunc(Handle Type, llvm::StringRef Name, Handle Resolver,
                      unsigned Linkage) {
  llvm::Type *IfuncType = P->get(P->Types, Type, ObjectKind::Type);
  llvm::Constant *Target =
      llvm::dyn_cast_or_null<llvm::Constant>(P->value(Resolver));
  if (!IfuncType || !Target) {
    P->setError("ifunc requires a type and a constant resolver");
    return InvalidHandle;
  }
  llvm::GlobalIFunc *Ifunc = llvm::GlobalIFunc::create(
      IfuncType, 0, static_cast<llvm::GlobalValue::LinkageTypes>(Linkage), Name,
      Target, Module.get());
  return P->addValue(Ifunc);
}

bool Builder::setFunctionLinkage(Handle FunctionHandle, unsigned Linkage) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  if (!validLinkage(Linkage)) {
    P->setError("invalid linkage");
    return false;
  }
  Function->setLinkage(static_cast<llvm::GlobalValue::LinkageTypes>(Linkage));
  return true;
}

bool Builder::setFunctionVisibility(Handle FunctionHandle,
                                    unsigned Visibility) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  if (!validVisibility(Visibility)) {
    P->setError("invalid visibility");
    return false;
  }
  Function->setVisibility(
      static_cast<llvm::GlobalValue::VisibilityTypes>(Visibility));
  return true;
}

bool Builder::setFunctionCallingConv(Handle FunctionHandle,
                                     unsigned Convention) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  Function->setCallingConv(static_cast<llvm::CallingConv::ID>(Convention));
  return true;
}

bool Builder::setFunctionDSOLocal(Handle FunctionHandle, bool DsoLocal) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  Function->setDSOLocal(DsoLocal);
  return true;
}

bool Builder::setFunctionUnnamedAddr(Handle FunctionHandle, unsigned Kind) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  if (!validUnnamedAddr(Kind)) {
    P->setError("invalid unnamed address kind");
    return false;
  }
  Function->setUnnamedAddr(static_cast<llvm::GlobalValue::UnnamedAddr>(Kind));
  return true;
}

bool Builder::setFunctionSection(Handle FunctionHandle,
                                 llvm::StringRef Section) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  Function->setSection(Section);
  return true;
}

bool Builder::setFunctionComdat(Handle FunctionHandle, llvm::StringRef Name) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  if (Name.empty()) {
    Function->setComdat(nullptr);
    return true;
  }
  Function->setComdat(Module->getOrInsertComdat(Name));
  return true;
}

bool Builder::setFunctionPartition(Handle FunctionHandle,
                                   llvm::StringRef Partition) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  Function->setPartition(Partition);
  return true;
}

bool Builder::setFunctionDLLStorage(Handle FunctionHandle, unsigned Storage) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  if (!validDLLStorage(Storage)) {
    P->setError("invalid DLL storage class");
    return false;
  }
  Function->setDLLStorageClass(
      static_cast<llvm::GlobalValue::DLLStorageClassTypes>(Storage));
  return true;
}

bool Builder::setFunctionPersonality(Handle FunctionHandle,
                                     Handle Personality) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  auto *Value = llvm::dyn_cast_or_null<llvm::Constant>(P->value(Personality));
  if (!Function || !Value) {
    P->setError("personality requires a function and a constant");
    return false;
  }
  Function->setPersonalityFn(Value);
  return true;
}

bool Builder::setFunctionGC(Handle FunctionHandle, llvm::StringRef Gc) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  Function->setGC(Gc.str());
  return true;
}

bool Builder::setFunctionPrefixData(Handle FunctionHandle, Handle Data) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  auto *Value = llvm::dyn_cast_or_null<llvm::Constant>(P->value(Data));
  if (!Function || !Value) {
    P->setError("prefix data requires a function and a constant");
    return false;
  }
  Function->setPrefixData(Value);
  return true;
}

bool Builder::setFunctionPrologueData(Handle FunctionHandle, Handle Data) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  auto *Value = llvm::dyn_cast_or_null<llvm::Constant>(P->value(Data));
  if (!Function || !Value) {
    P->setError("prologue data requires a function and a constant");
    return false;
  }
  Function->setPrologueData(Value);
  return true;
}

bool Builder::setFunctionAlignment(Handle FunctionHandle, uint64_t Alignment) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  Function->setAlignment(llvm::Align(Alignment ? Alignment : 1));
  return true;
}

bool Builder::setFunctionPreferredAlignment(Handle FunctionHandle,
                                            uint64_t Alignment) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  Function->setPreferredAlignment(llvm::MaybeAlign(Alignment));
  return true;
}

bool Builder::setFunctionTargetCPU(Handle FunctionHandle, llvm::StringRef Cpu) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  Function->addFnAttr("target-cpu", Cpu);
  return true;
}

bool Builder::setFunctionTargetFeatures(Handle FunctionHandle,
                                        llvm::StringRef Features) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  Function->addFnAttr("target-features", Features);
  return true;
}

bool Builder::setFunctionTuneCPU(Handle FunctionHandle, llvm::StringRef Cpu) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  Function->addFnAttr("tune-cpu", Cpu);
  return true;
}

bool Builder::setGlobalPartition(Handle GlobalHandle,
                                 llvm::StringRef Partition) {
  llvm::GlobalVariable *Global =
      P->get(P->Globals, GlobalHandle, ObjectKind::Global);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  Global->setPartition(Partition);
  return true;
}

bool Builder::setGlobalDLLStorage(Handle GlobalHandle, unsigned Storage) {
  llvm::GlobalVariable *Global =
      P->get(P->Globals, GlobalHandle, ObjectKind::Global);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  if (!validDLLStorage(Storage)) {
    P->setError("invalid DLL storage class");
    return false;
  }
  Global->setDLLStorageClass(
      static_cast<llvm::GlobalValue::DLLStorageClassTypes>(Storage));
  return true;
}

static llvm::GlobalValue *aliasValue(llvm::Value *Value) {
  if (llvm::isa_and_nonnull<llvm::GlobalAlias>(Value) ||
      llvm::isa_and_nonnull<llvm::GlobalIFunc>(Value))
    return llvm::cast<llvm::GlobalValue>(Value);
  return nullptr;
}

bool Builder::setAliasLinkage(Handle AliasHandle, unsigned Linkage) {
  llvm::GlobalValue *Alias = aliasValue(P->value(AliasHandle));
  if (!Alias) {
    P->setError("invalid alias handle");
    return false;
  }
  Alias->setLinkage(static_cast<llvm::GlobalValue::LinkageTypes>(Linkage));
  return true;
}

bool Builder::setAliasVisibility(Handle AliasHandle, unsigned Visibility) {
  llvm::GlobalValue *Alias = aliasValue(P->value(AliasHandle));
  if (!Alias) {
    P->setError("invalid alias handle");
    return false;
  }
  Alias->setVisibility(
      static_cast<llvm::GlobalValue::VisibilityTypes>(Visibility));
  return true;
}

bool Builder::setAliasDSOLocal(Handle AliasHandle, bool DsoLocal) {
  llvm::GlobalValue *Alias = aliasValue(P->value(AliasHandle));
  if (!Alias) {
    P->setError("invalid alias handle");
    return false;
  }
  Alias->setDSOLocal(DsoLocal);
  return true;
}

bool Builder::setAliasUnnamedAddr(Handle AliasHandle, unsigned Kind) {
  llvm::GlobalValue *Alias = aliasValue(P->value(AliasHandle));
  if (!Alias) {
    P->setError("invalid alias handle");
    return false;
  }
  if (!validUnnamedAddr(Kind)) {
    P->setError("invalid unnamed address kind");
    return false;
  }
  Alias->setUnnamedAddr(static_cast<llvm::GlobalValue::UnnamedAddr>(Kind));
  return true;
}

bool Builder::setAliasPartition(Handle AliasHandle, llvm::StringRef Partition) {
  llvm::GlobalValue *Alias = aliasValue(P->value(AliasHandle));
  if (!Alias) {
    P->setError("invalid alias handle");
    return false;
  }
  Alias->setPartition(Partition);
  return true;
}

bool Builder::setAliasThreadLocal(Handle AliasHandle, bool ThreadLocal,
                                  unsigned Model) {
  llvm::GlobalValue *Alias = aliasValue(P->value(AliasHandle));
  if (!Alias) {
    P->setError("invalid alias handle");
    return false;
  }
  Alias->setThreadLocal(ThreadLocal);
  if (ThreadLocal)
    Alias->setThreadLocalMode(
        static_cast<llvm::GlobalValue::ThreadLocalMode>(Model));
  return true;
}

bool Builder::setGlobalLinkage(Handle GlobalHandle, unsigned Linkage) {
  llvm::GlobalVariable *Global =
      P->get(P->Globals, GlobalHandle, ObjectKind::Global);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  if (!validLinkage(Linkage)) {
    P->setError("invalid linkage");
    return false;
  }
  Global->setLinkage(static_cast<llvm::GlobalValue::LinkageTypes>(Linkage));
  return true;
}

bool Builder::setGlobalVisibility(Handle GlobalHandle, unsigned Visibility) {
  llvm::GlobalVariable *Global =
      P->get(P->Globals, GlobalHandle, ObjectKind::Global);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  if (!validVisibility(Visibility)) {
    P->setError("invalid visibility");
    return false;
  }
  Global->setVisibility(
      static_cast<llvm::GlobalValue::VisibilityTypes>(Visibility));
  return true;
}

bool Builder::setGlobalThreadLocal(Handle GlobalHandle, bool ThreadLocal,
                                   unsigned Model) {
  llvm::GlobalVariable *Global =
      P->get(P->Globals, GlobalHandle, ObjectKind::Global);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  Global->setThreadLocalMode(
      ThreadLocal ? static_cast<llvm::GlobalValue::ThreadLocalMode>(Model + 1)
                  : llvm::GlobalValue::NotThreadLocal);
  return true;
}

bool Builder::setGlobalDSOLocal(Handle GlobalHandle, bool DsoLocal) {
  llvm::GlobalVariable *Global =
      P->get(P->Globals, GlobalHandle, ObjectKind::Global);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  Global->setDSOLocal(DsoLocal);
  return true;
}

bool Builder::setGlobalUnnamedAddr(Handle GlobalHandle, unsigned Kind) {
  llvm::GlobalVariable *Global =
      P->get(P->Globals, GlobalHandle, ObjectKind::Global);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  if (!validUnnamedAddr(Kind)) {
    P->setError("invalid unnamed address kind");
    return false;
  }
  Global->setUnnamedAddr(static_cast<llvm::GlobalValue::UnnamedAddr>(Kind));
  return true;
}

bool Builder::setGlobalSection(Handle GlobalHandle, llvm::StringRef Section) {
  llvm::GlobalVariable *Global =
      P->get(P->Globals, GlobalHandle, ObjectKind::Global);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  Global->setSection(Section);
  return true;
}

bool Builder::setGlobalComdat(Handle GlobalHandle, llvm::StringRef Name) {
  llvm::GlobalVariable *Global =
      P->get(P->Globals, GlobalHandle, ObjectKind::Global);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  if (Name.empty()) {
    Global->setComdat(nullptr);
    return true;
  }
  Global->setComdat(Module->getOrInsertComdat(Name));
  return true;
}

bool Builder::setGlobalAlignment(Handle GlobalHandle, uint64_t Alignment) {
  llvm::GlobalVariable *Global =
      P->get(P->Globals, GlobalHandle, ObjectKind::Global);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  if (Alignment != 0 && !llvm::isPowerOf2_64(Alignment)) {
    P->setError("global alignment must be a power of two");
    return false;
  }
  Global->setAlignment(Alignment ? llvm::Align(Alignment) : llvm::Align());
  return true;
}

bool Builder::setGlobalExternallyInitialized(Handle GlobalHandle, bool Value) {
  llvm::GlobalVariable *Global =
      P->get(P->Globals, GlobalHandle, ObjectKind::Global);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  Global->setExternallyInitialized(Value);
  return true;
}

bool Builder::setGlobalInitializer(Handle GlobalHandle, Handle ValueHandle) {
  llvm::GlobalVariable *Global =
      P->get(P->Globals, GlobalHandle, ObjectKind::Global);
  llvm::Constant *Value =
      llvm::dyn_cast_or_null<llvm::Constant>(P->value(ValueHandle));
  if (!Global || !Value) {
    P->setError("setGlobalInitializer requires a constant value");
    return false;
  }
  if (Value->getType() != Global->getValueType()) {
    P->setError("global initializer type mismatch");
    return false;
  }
  Global->setInitializer(Value);
  return true;
}

Handle Builder::block(Handle FunctionHandle, llvm::StringRef Name) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  if (!Function) {
    P->setError("invalid function handle");
    return InvalidHandle;
  }
  llvm::BasicBlock *Block =
      llvm::BasicBlock::Create(Module->getContext(), Name, Function);
  P->Blocks.push_back(Block);
  return makeHandle(ObjectKind::Block,
                    static_cast<uint32_t>(P->Blocks.size() - 1));
}

Handle Builder::parameter(Handle BlockHandle, Handle Type,
                          llvm::StringRef Name) {
  llvm::BasicBlock *Block = P->get(P->Blocks, BlockHandle, ObjectKind::Block);
  if (!Block) {
    P->setError("invalid block handle");
    return InvalidHandle;
  }
  if (!P->get(P->Types, Type, ObjectKind::Type)) {
    P->setError("invalid parameter type handle");
    return InvalidHandle;
  }
  llvm::Function *Function = Block->getParent();
  unsigned &Index = P->ParameterCounts[Function];
  if (Index >= Function->arg_size()) {
    P->setError("function has no remaining parameter slots");
    return InvalidHandle;
  }
  llvm::Argument *Argument = Function->getArg(Index++);
  if (!Name.empty())
    Argument->setName(Name);
  return P->addValue(Argument);
}

Handle Builder::attributeEnum(llvm::StringRef Name) {
  llvm::Attribute Attribute = llvm::Attribute::get(Module->getContext(), Name);
  P->Attributes.push_back(Attribute);
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

bool Builder::addFunctionAttribute(Handle FunctionHandle, Handle Attribute) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  if (!Function ||
      kindOf(Attribute) != static_cast<uint32_t>(ObjectKind::Attribute) ||
      slotOf(Attribute) >= P->Attributes.size()) {
    P->setError("invalid function attribute handle");
    return false;
  }
  Function->addFnAttr(P->Attributes[slotOf(Attribute)]);
  return true;
}

bool Builder::addReturnAttribute(Handle FunctionHandle, Handle Attribute) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  if (!Function ||
      kindOf(Attribute) != static_cast<uint32_t>(ObjectKind::Attribute) ||
      slotOf(Attribute) >= P->Attributes.size()) {
    P->setError("invalid return attribute handle");
    return false;
  }
  Function->addRetAttr(P->Attributes[slotOf(Attribute)]);
  return true;
}

bool Builder::addParameterAttribute(Handle FunctionHandle, unsigned Index,
                                    Handle Attribute) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  if (!Function || Index >= Function->arg_size() ||
      kindOf(Attribute) != static_cast<uint32_t>(ObjectKind::Attribute) ||
      slotOf(Attribute) >= P->Attributes.size()) {
    P->setError("invalid parameter attribute handle");
    return false;
  }
  Function->addParamAttr(Index, P->Attributes[slotOf(Attribute)]);
  return true;
}

bool Builder::addGlobalAttribute(Handle GlobalHandle, Handle Attribute) {
  llvm::GlobalVariable *Global =
      P->get(P->Globals, GlobalHandle, ObjectKind::Global);
  if (!Global ||
      kindOf(Attribute) != static_cast<uint32_t>(ObjectKind::Attribute) ||
      slotOf(Attribute) >= P->Attributes.size()) {
    P->setError("invalid global attribute handle");
    return false;
  }
  llvm::AttrBuilder Builder(Module->getContext());
  Builder.addAttribute(P->Attributes[slotOf(Attribute)]);
  Global->addAttributes(Builder);
  return true;
}

Handle Builder::constantString(Handle Type, llvm::StringRef Value) {
  llvm::Type *ConstantType = P->get(P->Types, Type, ObjectKind::Type);
  if (!ConstantType) {
    P->setError("invalid constant type handle");
    return InvalidHandle;
  }
  llvm::Constant *Constant = nullptr;
  if (auto *ArrayType = llvm::dyn_cast<llvm::ArrayType>(ConstantType)) {
    if (ArrayType->getElementType()->isIntegerTy(8)) {
      Constant = llvm::ConstantDataArray::getString(
          Module->getContext(), Value,
          ArrayType->getNumElements() != Value.size());
      if (Constant->getType() != ArrayType) {
        llvm::Type *I8 = llvm::Type::getInt8Ty(Module->getContext());
        llvm::Constant *Zero = llvm::ConstantInt::get(I8, 0);
        llvm::SmallVector<llvm::Constant *, 16> Elements;
        Elements.reserve(ArrayType->getNumElements());
        for (char C : Value)
          Elements.push_back(
              llvm::ConstantInt::get(I8, static_cast<unsigned char>(C)));
        if (Elements.size() < ArrayType->getNumElements())
          Elements.append(ArrayType->getNumElements() - Elements.size(), Zero);
        Constant = llvm::ConstantArray::get(ArrayType, Elements);
      }
    }
  }
  if (!Constant) {
    P->setError("constantString requires an array of i8");
    return InvalidHandle;
  }
  return P->addValue(Constant);
}

Handle Builder::constantArray(Handle Type, llvm::ArrayRef<Handle> Elements) {
  auto *ArrayType = llvm::dyn_cast_or_null<llvm::ArrayType>(
      P->get(P->Types, Type, ObjectKind::Type));
  if (!ArrayType) {
    P->setError("constantArray requires an array type");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Constant *, 8> Values;
  for (Handle Element : Elements) {
    auto *Constant = llvm::dyn_cast_or_null<llvm::Constant>(P->value(Element));
    if (!Constant) {
      P->setError("array elements must be constants");
      return InvalidHandle;
    }
    Values.push_back(Constant);
  }
  return P->addValue(llvm::ConstantArray::get(ArrayType, Values));
}

Handle Builder::constantStruct(Handle Type, llvm::ArrayRef<Handle> Elements) {
  auto *StructType = llvm::dyn_cast_or_null<llvm::StructType>(
      P->get(P->Types, Type, ObjectKind::Type));
  if (!StructType) {
    P->setError("constantStruct requires a struct type");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Constant *, 8> Values;
  for (Handle Element : Elements) {
    auto *Constant = llvm::dyn_cast_or_null<llvm::Constant>(P->value(Element));
    if (!Constant) {
      P->setError("struct elements must be constants");
      return InvalidHandle;
    }
    Values.push_back(Constant);
  }
  return P->addValue(llvm::ConstantStruct::get(StructType, Values));
}

Handle Builder::constantVector(Handle Type, llvm::ArrayRef<Handle> Elements) {
  auto *VectorType = llvm::dyn_cast_or_null<llvm::VectorType>(
      P->get(P->Types, Type, ObjectKind::Type));
  if (!VectorType) {
    P->setError("constantVector requires a vector type");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Constant *, 8> Values;
  for (Handle Element : Elements) {
    auto *Constant = llvm::dyn_cast_or_null<llvm::Constant>(P->value(Element));
    if (!Constant) {
      P->setError("vector elements must be constants");
      return InvalidHandle;
    }
    Values.push_back(Constant);
  }
  return P->addValue(llvm::ConstantVector::get(Values));
}

Handle Builder::constantInlineAsm(Handle FunctionType,
                                  llvm::StringRef AsmString,
                                  llvm::StringRef Constraints,
                                  bool SideEffects) {
  auto *Type = llvm::dyn_cast_or_null<llvm::FunctionType>(
      P->get(P->Types, FunctionType, ObjectKind::Type));
  if (!Type) {
    P->setError("inline asm requires a function type");
    return InvalidHandle;
  }
  return P->addValue(
      llvm::InlineAsm::get(Type, AsmString, Constraints, SideEffects));
}

Handle Builder::constantBlockAddress(Handle FunctionHandle,
                                     Handle BlockHandle) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  llvm::BasicBlock *Block = P->get(P->Blocks, BlockHandle, ObjectKind::Block);
  if (!Function || !Block || Block->getParent() != Function) {
    P->setError("block address requires a block owned by the function");
    return InvalidHandle;
  }
  return P->addValue(llvm::BlockAddress::get(Function, Block));
}

bool Builder::addCallSiteAttribute(Handle CallHandle, Handle AttributeHandle) {
  auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(P->value(CallHandle));
  if (!Call ||
      kindOf(AttributeHandle) != static_cast<uint32_t>(ObjectKind::Attribute) ||
      slotOf(AttributeHandle) >= P->Attributes.size()) {
    P->setError("call-site attribute requires a call and an attribute");
    return false;
  }
  Call->addFnAttr(P->Attributes[slotOf(AttributeHandle)]);
  return true;
}

bool Builder::addOperandBundle(Handle CallHandle, llvm::StringRef Tag,
                               llvm::ArrayRef<Handle> Inputs) {
  auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(P->value(CallHandle));
  if (!Call) {
    P->setError("operand bundle requires a call");
    return false;
  }
  llvm::SmallVector<llvm::Value *, 4> Values;
  for (Handle Input : Inputs) {
    llvm::Value *Value = P->value(Input);
    if (!Value) {
      P->setError("invalid operand bundle input");
      return false;
    }
    Values.push_back(Value);
  }
  unsigned Id = 0;
  if (Tag == "deopt")
    Id = llvm::LLVMContext::OB_deopt;
  else if (Tag == "funclet")
    Id = llvm::LLVMContext::OB_funclet;
  else if (Tag == "clang.arc.attachedcall")
    Id = llvm::LLVMContext::OB_clang_arc_attachedcall;
  else if (Tag == "ptrauth")
    Id = llvm::LLVMContext::OB_ptrauth;
  else if (Tag == "kcfi")
    Id = llvm::LLVMContext::OB_kcfi;
  else {
    P->setError("unknown operand bundle tag");
    return false;
  }
  llvm::OperandBundleDef Bundle(Tag.str(), Values);
  llvm::CallBase *Replacement =
      llvm::CallBase::addOperandBundle(Call, Id, Bundle, Call->getIterator());
  Call->replaceAllUsesWith(Replacement);
  for (size_t I = 0; I != P->Values.size(); ++I)
    if (P->Values[I] == Call)
      P->Values[I] = Replacement;
  Call->eraseFromParent();
  return true;
}

Handle Builder::metadataString(llvm::StringRef Text) {
  return P->pushMetadata(llvm::MDString::get(Module->getContext(), Text));
}

Handle Builder::metadataInteger(uint32_t Value) {
  llvm::Metadata *Metadata =
      llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(
          llvm::Type::getInt32Ty(Module->getContext()), Value));
  return P->pushMetadata(Metadata);
}

llvm::DIBuilder &Builder::debugBuilder() {
  if (!DebugBuilder)
    DebugBuilder = std::make_unique<llvm::DIBuilder>(*Module);
  return *DebugBuilder;
}

Handle Builder::diFile(llvm::StringRef Filename, llvm::StringRef Directory) {
  return P->addMetadata(debugBuilder().createFile(Filename, Directory));
}

Handle Builder::diCompileUnit(Handle FileHandle, llvm::StringRef Producer,
                              unsigned Language, bool IsOptimized,
                              llvm::StringRef Flags, unsigned RuntimeVersion,
                              unsigned EmissionKind) {
  auto *File = P->get(P->Metadata, FileHandle, ObjectKind::Metadata);
  auto *DiFile = llvm::dyn_cast_or_null<llvm::DIFile>(File);
  if (!DiFile) {
    P->setError("compile unit requires a DIFile");
    return InvalidHandle;
  }
  if (Language == 0)
    Language = llvm::dwarf::DW_LANG_C11;
  auto Kind = static_cast<llvm::DICompileUnit::DebugEmissionKind>(EmissionKind);
  if (Kind > llvm::DICompileUnit::LastEmissionKind)
    Kind = llvm::DICompileUnit::FullDebug;
  return P->addMetadata(debugBuilder().createCompileUnit(
      llvm::DISourceLanguageName(static_cast<uint16_t>(Language)), DiFile,
      Producer, IsOptimized, Flags, RuntimeVersion, "", Kind));
}

static unsigned toDwarfEncoding(DIBasicTypeEncoding Encoding) {
  switch (Encoding) {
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

Handle Builder::diBasicType(llvm::StringRef Name, uint64_t SizeInBits,
                            DIBasicTypeEncoding Encoding, unsigned Flags) {
  return diBasicType(Name, SizeInBits, toDwarfEncoding(Encoding), Flags);
}

Handle Builder::diBasicType(llvm::StringRef Name, uint64_t SizeInBits,
                            unsigned Encoding, unsigned Flags) {
  return P->addMetadata(debugBuilder().createBasicType(
      Name, SizeInBits, Encoding, static_cast<llvm::DINode::DIFlags>(Flags)));
}

Handle Builder::diSubroutineType(llvm::ArrayRef<Handle> Types, unsigned Flags) {
  llvm::SmallVector<llvm::Metadata *, 8> Entries;
  for (Handle Handle : Types) {
    auto *Metadata = P->get(P->Metadata, Handle, ObjectKind::Metadata);
    if (!Metadata || !llvm::isa<llvm::DIType>(Metadata)) {
      P->setError("subroutine type requires DI type handles");
      return InvalidHandle;
    }
    Entries.push_back(Metadata);
  }
  return P->addMetadata(debugBuilder().createSubroutineType(
      debugBuilder().getOrCreateTypeArray(Entries),
      static_cast<llvm::DINode::DIFlags>(Flags)));
}

Handle Builder::diCompositeType(DICompositeTypeKind Kind, Handle ScopeHandle,
                                llvm::StringRef Name, Handle FileHandle,
                                unsigned Line, uint64_t SizeInBits,
                                uint32_t AlignInBits, unsigned Flags,
                                llvm::ArrayRef<Handle> Elements) {
  auto *Scope = ScopeHandle == InvalidHandle
                    ? nullptr
                    : llvm::dyn_cast_or_null<llvm::DIScope>(P->get(
                          P->Metadata, ScopeHandle, ObjectKind::Metadata));
  auto *File = llvm::dyn_cast_or_null<llvm::DIFile>(
      P->get(P->Metadata, FileHandle, ObjectKind::Metadata));
  llvm::SmallVector<llvm::Metadata *, 8> Entries;
  for (Handle Handle : Elements) {
    auto *Metadata = P->get(P->Metadata, Handle, ObjectKind::Metadata);
    if (!Metadata || !llvm::isa<llvm::DINode>(Metadata)) {
      P->setError("composite type requires DI node elements");
      return InvalidHandle;
    }
    Entries.push_back(Metadata);
  }
  llvm::DINodeArray Array = debugBuilder().getOrCreateArray(Entries);
  auto Diflags = static_cast<llvm::DINode::DIFlags>(Flags);
  if (Kind == DICompositeTypeKind::Union)
    return P->addMetadata(debugBuilder().createUnionType(
        Scope, Name, File, Line, SizeInBits, AlignInBits, Diflags, Array));
  return P->addMetadata(
      debugBuilder().createStructType(Scope, Name, File, Line, SizeInBits,
                                      AlignInBits, Diflags, nullptr, Array));
}

Handle Builder::diMemberType(Handle ScopeHandle, llvm::StringRef Name,
                             Handle FileHandle, unsigned Line,
                             uint64_t SizeInBits, uint32_t AlignInBits,
                             uint64_t OffsetInBits, unsigned Flags,
                             Handle TypeHandle) {
  auto *Scope = llvm::dyn_cast_or_null<llvm::DIScope>(
      P->get(P->Metadata, ScopeHandle, ObjectKind::Metadata));
  auto *File = llvm::dyn_cast_or_null<llvm::DIFile>(
      P->get(P->Metadata, FileHandle, ObjectKind::Metadata));
  auto *Type = llvm::dyn_cast_or_null<llvm::DIType>(
      P->get(P->Metadata, TypeHandle, ObjectKind::Metadata));
  if (!Scope || !File || !Type) {
    P->setError("member type requires a scope, file, and DI type");
    return InvalidHandle;
  }
  return P->addMetadata(debugBuilder().createMemberType(
      Scope, Name, File, Line, SizeInBits, AlignInBits, OffsetInBits,
      static_cast<llvm::DINode::DIFlags>(Flags), Type));
}

Handle Builder::diDerivedType(DIDerivedTypeKind Kind, Handle BaseHandle,
                              llvm::StringRef Name, Handle FileHandle,
                              unsigned Line, uint64_t SizeInBits,
                              uint32_t AlignInBits, unsigned Flags,
                              Handle ScopeHandle) {
  auto *Base = llvm::dyn_cast_or_null<llvm::DIType>(
      P->get(P->Metadata, BaseHandle, ObjectKind::Metadata));
  auto *File = llvm::dyn_cast_or_null<llvm::DIFile>(
      P->get(P->Metadata, FileHandle, ObjectKind::Metadata));
  auto *Scope = ScopeHandle == InvalidHandle
                    ? nullptr
                    : llvm::dyn_cast_or_null<llvm::DIScope>(P->get(
                          P->Metadata, ScopeHandle, ObjectKind::Metadata));
  if (!Base) {
    P->setError("derived type requires a DI base type");
    return InvalidHandle;
  }
  if (Kind == DIDerivedTypeKind::Pointer)
    return P->addMetadata(debugBuilder().createPointerType(
        Base, SizeInBits, AlignInBits, std::nullopt, Name));
  if (!File) {
    P->setError("typedef requires a DIFile");
    return InvalidHandle;
  }
  return P->addMetadata(
      debugBuilder().createTypedef(Base, Name, File, Line, Scope, AlignInBits,
                                   static_cast<llvm::DINode::DIFlags>(Flags)));
}

Handle Builder::diSubprogram(Handle ScopeHandle, llvm::StringRef Name,
                             llvm::StringRef LinkageName, Handle FileHandle,
                             unsigned Line, Handle TypeHandle,
                             unsigned ScopeLine, unsigned Flags,
                             unsigned SpFlags) {
  auto *Scope = llvm::dyn_cast_or_null<llvm::DIScope>(
      P->get(P->Metadata, ScopeHandle, ObjectKind::Metadata));
  auto *File = llvm::dyn_cast_or_null<llvm::DIFile>(
      P->get(P->Metadata, FileHandle, ObjectKind::Metadata));
  auto *Type = llvm::dyn_cast_or_null<llvm::DISubroutineType>(
      P->get(P->Metadata, TypeHandle, ObjectKind::Metadata));
  if (!Scope || !File || !Type) {
    P->setError("subprogram requires a scope, file, and subroutine type");
    return InvalidHandle;
  }
  return P->addMetadata(debugBuilder().createFunction(
      Scope, Name, LinkageName, File, Line, Type, ScopeLine,
      static_cast<llvm::DINode::DIFlags>(Flags),
      static_cast<llvm::DISubprogram::DISPFlags>(SpFlags)));
}

Handle Builder::diLocation(unsigned Line, unsigned Column, Handle ScopeHandle,
                           Handle InlinedAtHandle) {
  auto *Scope = llvm::dyn_cast_or_null<llvm::DILocalScope>(
      P->get(P->Metadata, ScopeHandle, ObjectKind::Metadata));
  auto *InlinedAt =
      InlinedAtHandle == InvalidHandle
          ? nullptr
          : llvm::dyn_cast_or_null<llvm::DILocation>(
                P->get(P->Metadata, InlinedAtHandle, ObjectKind::Metadata));
  if (!Scope || (InlinedAtHandle != InvalidHandle && !InlinedAt)) {
    P->setError("location requires a local scope");
    return InvalidHandle;
  }
  return P->addMetadata(llvm::DILocation::get(Module->getContext(), Line,
                                              Column, Scope, InlinedAt));
}

Handle Builder::diLexicalBlock(Handle ScopeHandle, Handle FileHandle,
                               unsigned Line, unsigned Column) {
  auto *Scope = llvm::dyn_cast_or_null<llvm::DIScope>(
      P->get(P->Metadata, ScopeHandle, ObjectKind::Metadata));
  auto *File = llvm::dyn_cast_or_null<llvm::DIFile>(
      P->get(P->Metadata, FileHandle, ObjectKind::Metadata));
  if (!Scope || !File) {
    P->setError("lexical block requires a scope and file");
    return InvalidHandle;
  }
  return P->addMetadata(
      debugBuilder().createLexicalBlock(Scope, File, Line, Column));
}

Handle Builder::diLocalVariable(Handle ScopeHandle, llvm::StringRef Name,
                                Handle FileHandle, unsigned Line,
                                Handle TypeHandle, unsigned ArgNumber,
                                unsigned Flags) {
  auto *Scope = llvm::dyn_cast_or_null<llvm::DIScope>(
      P->get(P->Metadata, ScopeHandle, ObjectKind::Metadata));
  auto *File = llvm::dyn_cast_or_null<llvm::DIFile>(
      P->get(P->Metadata, FileHandle, ObjectKind::Metadata));
  auto *Type = llvm::dyn_cast_or_null<llvm::DIType>(
      P->get(P->Metadata, TypeHandle, ObjectKind::Metadata));
  if (!Scope || !File || !Type) {
    P->setError("local variable requires a scope, file, and DI type");
    return InvalidHandle;
  }
  auto Diflags = static_cast<llvm::DINode::DIFlags>(Flags);
  if (ArgNumber != 0)
    return P->addMetadata(debugBuilder().createParameterVariable(
        Scope, Name, ArgNumber, File, Line, Type, true, Diflags));
  return P->addMetadata(debugBuilder().createAutoVariable(
      Scope, Name, File, Line, Type, true, Diflags));
}

bool Builder::attachDebugLocation(Handle InstructionHandle,
                                  Handle LocationHandle) {
  auto *Instruction =
      llvm::dyn_cast_or_null<llvm::Instruction>(P->value(InstructionHandle));
  auto *Location = llvm::dyn_cast_or_null<llvm::DILocation>(
      P->get(P->Metadata, LocationHandle, ObjectKind::Metadata));
  if (!Instruction || !Location) {
    P->setError("debug location attachment requires an instruction and a "
                "DILocation");
    return false;
  }
  Instruction->setDebugLoc(llvm::DebugLoc(Location));
  return true;
}

bool Builder::attachSubprogram(Handle FunctionHandle, Handle SubprogramHandle) {
  auto *Function = P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  auto *Subprogram = llvm::dyn_cast_or_null<llvm::DISubprogram>(
      P->get(P->Metadata, SubprogramHandle, ObjectKind::Metadata));
  if (!Function || !Subprogram) {
    P->setError("subprogram attachment requires a function and a "
                "DISubprogram");
    return false;
  }
  Function->setSubprogram(Subprogram);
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

llvm::StringRef Builder::metadataKind(Handle MetadataHandle) const {
  auto *Metadata = P->get(P->Metadata, MetadataHandle, ObjectKind::Metadata);
  if (!Metadata)
    return {};
  if (llvm::isa<llvm::DIFile>(Metadata))
    return "di_file";
  if (llvm::isa<llvm::DICompileUnit>(Metadata))
    return "di_compile_unit";
  if (llvm::isa<llvm::DISubroutineType>(Metadata))
    return "di_subroutine_type";
  if (llvm::isa<llvm::DISubprogram>(Metadata))
    return "di_subprogram";
  if (llvm::isa<llvm::DICompositeType>(Metadata))
    return "di_composite_type";
  if (llvm::isa<llvm::DIBasicType>(Metadata))
    return "di_basic_type";
  if (llvm::isa<llvm::DIDerivedType>(Metadata))
    return "di_derived_type";
  if (llvm::isa<llvm::DILocalVariable>(Metadata))
    return "di_local_variable";
  if (llvm::isa<llvm::DILexicalBlock>(Metadata))
    return "di_lexical_block";
  if (llvm::isa<llvm::DILocation>(Metadata))
    return "di_location";
  if (llvm::isa<llvm::DIType>(Metadata))
    return "di_type";
  if (llvm::isa<llvm::DINode>(Metadata))
    return "di_node";
  if (llvm::isa<llvm::MDString>(Metadata))
    return "md_string";
  if (llvm::isa<llvm::ValueAsMetadata>(Metadata))
    return "value";
  if (llvm::isa<llvm::MDNode>(Metadata))
    return "md_node";
  return "metadata";
}

unsigned Builder::metadataOperandCount(Handle MetadataHandle) const {
  auto *Node = llvm::dyn_cast_or_null<llvm::MDNode>(
      P->get(P->Metadata, MetadataHandle, ObjectKind::Metadata));
  return Node ? Node->getNumOperands() : 0;
}

Handle Builder::metadataOperand(Handle MetadataHandle, unsigned Index) const {
  auto *Node = llvm::dyn_cast_or_null<llvm::MDNode>(
      P->get(P->Metadata, MetadataHandle, ObjectKind::Metadata));
  if (!Node || Index >= Node->getNumOperands())
    return InvalidHandle;
  return P->addMetadata(Node->getOperand(Index).get());
}

llvm::StringRef Builder::metadataStringValue(Handle MetadataHandle) const {
  auto *String = llvm::dyn_cast_or_null<llvm::MDString>(
      P->get(P->Metadata, MetadataHandle, ObjectKind::Metadata));
  return String ? String->getString() : llvm::StringRef();
}

uint64_t Builder::metadataIntegerValue(Handle MetadataHandle) const {
  auto *Value = llvm::dyn_cast_or_null<llvm::ValueAsMetadata>(
      P->get(P->Metadata, MetadataHandle, ObjectKind::Metadata));
  auto *Integer =
      Value ? llvm::dyn_cast<llvm::ConstantInt>(Value->getValue()) : nullptr;
  return Integer ? Integer->getZExtValue() : 0;
}

Handle Builder::instructionMetadata(Handle InstructionHandle,
                                    llvm::StringRef Kind) const {
  auto *Instruction =
      llvm::dyn_cast_or_null<llvm::Instruction>(P->value(InstructionHandle));
  if (!Instruction)
    return InvalidHandle;
  return P->addMetadata(Instruction->getMetadata(Kind));
}

bool Builder::addModuleFlag(Handle Metadata, llvm::StringRef Name,
                            unsigned Behavior) {
  if (kindOf(Metadata) != static_cast<uint32_t>(ObjectKind::Metadata) ||
      slotOf(Metadata) >= P->Metadata.size()) {
    P->setError("invalid metadata handle");
    return false;
  }
  Module->addModuleFlag(static_cast<llvm::Module::ModFlagBehavior>(Behavior),
                        Name, P->Metadata[slotOf(Metadata)]);
  return true;
}

llvm::StringRef Builder::functionName(Handle FunctionHandle) const {
  auto *Function = lookup(const_cast<Impl *>(P.get())->Functions,
                          FunctionHandle, ObjectKind::Function);
  return Function ? Function->getName() : llvm::StringRef();
}

TypeKind Builder::typeKind(Handle TypeHandle) const {
  llvm::Type *Type =
      lookup(const_cast<Impl *>(P.get())->Types, TypeHandle, ObjectKind::Type);
  if (!Type)
    return TypeKind::Other;
  switch (Type->getTypeID()) {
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

uint64_t Builder::typeSize(Handle TypeHandle) const {
  llvm::Type *Type =
      lookup(const_cast<Impl *>(P.get())->Types, TypeHandle, ObjectKind::Type);
  if (!Type || !Type->isSized() || !Module)
    return 0;
  return Module->getDataLayout().getTypeAllocSize(Type);
}

uint32_t Builder::typeAlign(Handle TypeHandle) const {
  llvm::Type *Type =
      lookup(const_cast<Impl *>(P.get())->Types, TypeHandle, ObjectKind::Type);
  if (!Type || !Type->isSized() || !Module)
    return 1;
  return Module->getDataLayout().getABITypeAlign(Type).value();
}

unsigned Builder::structFieldCount(Handle TypeHandle) const {
  auto *Type = llvm::dyn_cast_or_null<llvm::StructType>(
      lookup(const_cast<Impl *>(P.get())->Types, TypeHandle, ObjectKind::Type));
  return Type ? Type->getNumElements() : 0;
}

Handle Builder::structField(Handle TypeHandle, unsigned Index) const {
  auto *Type = llvm::dyn_cast_or_null<llvm::StructType>(
      lookup(const_cast<Impl *>(P.get())->Types, TypeHandle, ObjectKind::Type));
  if (!Type || Index >= Type->getNumElements())
    return InvalidHandle;
  P->Types.push_back(Type->getElementType(Index));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

uint64_t Builder::arrayLength(Handle TypeHandle) const {
  auto *Type = llvm::dyn_cast_or_null<llvm::ArrayType>(
      lookup(const_cast<Impl *>(P.get())->Types, TypeHandle, ObjectKind::Type));
  return Type ? Type->getNumElements() : 0;
}

Handle Builder::arrayElement(Handle TypeHandle) const {
  auto *Type = llvm::dyn_cast_or_null<llvm::ArrayType>(
      lookup(const_cast<Impl *>(P.get())->Types, TypeHandle, ObjectKind::Type));
  if (!Type)
    return InvalidHandle;
  P->Types.push_back(Type->getElementType());
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::functionReturn(Handle TypeHandle) const {
  auto *Type = llvm::dyn_cast_or_null<llvm::FunctionType>(
      lookup(const_cast<Impl *>(P.get())->Types, TypeHandle, ObjectKind::Type));
  if (!Type)
    return InvalidHandle;
  P->Types.push_back(Type->getReturnType());
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

unsigned Builder::functionParameterCount(Handle TypeHandle) const {
  auto *Type = llvm::dyn_cast_or_null<llvm::FunctionType>(
      lookup(const_cast<Impl *>(P.get())->Types, TypeHandle, ObjectKind::Type));
  return Type ? Type->getNumParams() : 0;
}

Handle Builder::functionParameter(Handle TypeHandle, unsigned Index) const {
  auto *Type = llvm::dyn_cast_or_null<llvm::FunctionType>(
      lookup(const_cast<Impl *>(P.get())->Types, TypeHandle, ObjectKind::Type));
  if (!Type || Index >= Type->getNumParams())
    return InvalidHandle;
  P->Types.push_back(Type->getParamType(Index));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

bool Builder::isFunctionVarArg(Handle TypeHandle) const {
  auto *Type = llvm::dyn_cast_or_null<llvm::FunctionType>(
      lookup(const_cast<Impl *>(P.get())->Types, TypeHandle, ObjectKind::Type));
  return Type && Type->isVarArg();
}

llvm::StringRef Builder::typeName(Handle TypeHandle) const {
  auto *Type = llvm::dyn_cast_or_null<llvm::StructType>(
      lookup(const_cast<Impl *>(P.get())->Types, TypeHandle, ObjectKind::Type));
  return Type && Type->hasName() ? Type->getName() : llvm::StringRef();
}

bool Builder::eraseFunction(Handle FunctionHandle) {
  llvm::Function *Function =
      P->get(P->Functions, FunctionHandle, ObjectKind::Function);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  for (llvm::BasicBlock &Block : *Function)
    for (size_t I = 0; I != P->Blocks.size(); ++I)
      if (P->Blocks[I] == &Block)
        P->Blocks[I] = nullptr;
  for (llvm::BasicBlock &Block : *Function)
    for (llvm::Instruction &Instruction : Block)
      for (size_t I = 0; I != P->Values.size(); ++I)
        if (P->Values[I] == &Instruction)
          P->Values[I] = nullptr;
  for (llvm::Argument &Argument : Function->args())
    for (size_t I = 0; I != P->Values.size(); ++I)
      if (P->Values[I] == &Argument)
        P->Values[I] = nullptr;
  P->Functions[slotOf(FunctionHandle)] = nullptr;
  Function->eraseFromParent();
  return true;
}

bool Builder::eraseInstruction(Handle InstructionHandle) {
  auto *Instruction =
      llvm::dyn_cast_or_null<llvm::Instruction>(P->value(InstructionHandle));
  if (!Instruction) {
    P->setError("invalid instruction handle");
    return false;
  }
  if (kindOf(InstructionHandle) == static_cast<uint32_t>(ObjectKind::Value))
    P->Values[slotOf(InstructionHandle)] = nullptr;
  Instruction->eraseFromParent();
  return true;
}

bool Builder::eraseBlock(Handle BlockHandle) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  if (!Block) {
    P->setError("invalid block handle");
    return false;
  }
  for (llvm::Instruction &Instruction : *Block)
    for (size_t I = 0; I != P->Values.size(); ++I)
      if (P->Values[I] == &Instruction)
        P->Values[I] = nullptr;
  P->Blocks[slotOf(BlockHandle)] = nullptr;
  Block->eraseFromParent();
  return true;
}

bool Builder::eraseGlobal(Handle GlobalHandle) {
  llvm::GlobalVariable *Global =
      P->get(P->Globals, GlobalHandle, ObjectKind::Global);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  P->Globals[slotOf(GlobalHandle)] = nullptr;
  Global->eraseFromParent();
  return true;
}

bool Builder::eraseMetadata(Handle MetadataHandle) {
  llvm::Metadata *Metadata =
      P->get(P->Metadata, MetadataHandle, ObjectKind::Metadata);
  if (!Metadata) {
    P->setError("invalid metadata handle");
    return false;
  }
  P->Metadata[slotOf(MetadataHandle)] = nullptr;
  // Another slot may still refer to the same node, and handles resolve to the
  // first one.
  P->MetadataSlots.erase(Metadata);
  for (size_t I = 0; I != P->Metadata.size(); ++I)
    if (P->Metadata[I] == Metadata) {
      P->MetadataSlots[Metadata] = static_cast<uint32_t>(I);
      break;
    }
  return true;
}

bool Builder::eraseNamedMetadata(Handle MetadataHandle) {
  llvm::NamedMDNode *Node =
      P->get(P->NamedMetadata, MetadataHandle, ObjectKind::NamedMetadata);
  if (!Node) {
    P->setError("invalid named metadata handle");
    return false;
  }
  P->NamedMetadata[slotOf(MetadataHandle)] = nullptr;
  Node->eraseFromParent();
  return true;
}

bool Builder::replaceAllUsesWith(Handle ValueHandle, Handle ReplacementHandle) {
  llvm::Value *Value = P->value(ValueHandle);
  llvm::Value *Replacement = P->value(ReplacementHandle);
  if (!Value || !Replacement) {
    P->setError("replaceAllUsesWith requires two values");
    return false;
  }
  if (Value->getType() != Replacement->getType()) {
    P->setError("replacement value has a different type");
    return false;
  }
  Value->replaceAllUsesWith(Replacement);
  return true;
}

bool Builder::addCallFunctionAttribute(Handle CallHandle, Handle Attribute) {
  auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(P->value(CallHandle));
  if (!Call ||
      kindOf(Attribute) != static_cast<uint32_t>(ObjectKind::Attribute) ||
      slotOf(Attribute) >= P->Attributes.size()) {
    P->setError("call-site function attribute requires a call and attribute");
    return false;
  }
  Call->addFnAttr(P->Attributes[slotOf(Attribute)]);
  return true;
}

bool Builder::addCallReturnAttribute(Handle CallHandle, Handle Attribute) {
  auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(P->value(CallHandle));
  if (!Call ||
      kindOf(Attribute) != static_cast<uint32_t>(ObjectKind::Attribute) ||
      slotOf(Attribute) >= P->Attributes.size()) {
    P->setError("call-site return attribute requires a call and attribute");
    return false;
  }
  Call->addRetAttr(P->Attributes[slotOf(Attribute)]);
  return true;
}

bool Builder::addCallParameterAttribute(Handle CallHandle, unsigned Index,
                                        Handle Attribute) {
  auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(P->value(CallHandle));
  if (!Call ||
      kindOf(Attribute) != static_cast<uint32_t>(ObjectKind::Attribute) ||
      slotOf(Attribute) >= P->Attributes.size() || Index >= Call->arg_size()) {
    P->setError("call-site parameter attribute requires a valid call, index, "
                "and attribute");
    return false;
  }
  Call->addParamAttr(Index, P->Attributes[slotOf(Attribute)]);
  return true;
}

unsigned Builder::functionArgumentCount(Handle FunctionHandle) const {
  auto *Function = lookup(const_cast<Impl *>(P.get())->Functions,
                          FunctionHandle, ObjectKind::Function);
  return Function ? Function->arg_size() : 0;
}

Handle Builder::functionArgument(Handle FunctionHandle, unsigned Index) const {
  auto *Function = lookup(const_cast<Impl *>(P.get())->Functions,
                          FunctionHandle, ObjectKind::Function);
  if (!Function || Index >= Function->arg_size())
    return InvalidHandle;
  return const_cast<Impl *>(P.get())->addValue(Function->getArg(Index));
}

unsigned Builder::functionBlockCount(Handle FunctionHandle) const {
  auto *Function = lookup(const_cast<Impl *>(P.get())->Functions,
                          FunctionHandle, ObjectKind::Function);
  return Function ? Function->size() : 0;
}

Handle Builder::functionBlock(Handle FunctionHandle, unsigned Index) const {
  auto *Function = lookup(const_cast<Impl *>(P.get())->Functions,
                          FunctionHandle, ObjectKind::Function);
  if (!Function || Index >= Function->size())
    return InvalidHandle;
  llvm::BasicBlock *Block = &*std::next(Function->begin(), Index);
  const_cast<Impl *>(P.get())->Blocks.push_back(Block);
  return makeHandle(ObjectKind::Block,
                    static_cast<uint32_t>(P->Blocks.size() - 1));
}

unsigned Builder::blockInstructionCount(Handle BlockHandle) const {
  auto *Block = lookup(const_cast<Impl *>(P.get())->Blocks, BlockHandle,
                       ObjectKind::Block);
  return Block ? Block->size() : 0;
}

Handle Builder::blockInstruction(Handle BlockHandle, unsigned Index) const {
  auto *Block = lookup(const_cast<Impl *>(P.get())->Blocks, BlockHandle,
                       ObjectKind::Block);
  if (!Block || Index >= Block->size())
    return InvalidHandle;
  auto It = Block->begin();
  std::advance(It, Index);
  return const_cast<Impl *>(P.get())->addValue(&*It);
}

unsigned Builder::instructionOperandCount(Handle InstructionHandle) const {
  auto *Instruction = llvm::dyn_cast_or_null<llvm::Instruction>(
      const_cast<Impl *>(P.get())->value(InstructionHandle));
  return Instruction ? Instruction->getNumOperands() : 0;
}

Handle Builder::instructionOperand(Handle InstructionHandle,
                                   unsigned Index) const {
  auto *Instruction = llvm::dyn_cast_or_null<llvm::Instruction>(
      const_cast<Impl *>(P.get())->value(InstructionHandle));
  if (!Instruction || Index >= Instruction->getNumOperands())
    return InvalidHandle;
  return const_cast<Impl *>(P.get())->addValue(Instruction->getOperand(Index));
}

unsigned Builder::instructionOpcode(Handle InstructionHandle) const {
  auto *Instruction = llvm::dyn_cast_or_null<llvm::Instruction>(
      const_cast<Impl *>(P.get())->value(InstructionHandle));
  return Instruction ? Instruction->getOpcode() : ~0u;
}

uint16_t Builder::instructionFlags(Handle InstructionHandle) const {
  auto *Instruction = llvm::dyn_cast_or_null<llvm::Instruction>(
      const_cast<Impl *>(P.get())->value(InstructionHandle));
  if (!Instruction)
    return 0;
  uint16_t Flags = 0;
  if (auto *Binary = llvm::dyn_cast<llvm::BinaryOperator>(Instruction)) {
    if (Binary->hasNoUnsignedWrap())
      Flags |= 1;
    if (Binary->hasNoSignedWrap())
      Flags |= 2;
    if (Binary->isExact())
      Flags |= 4;
  }
  if (auto *Gep = llvm::dyn_cast<llvm::GetElementPtrInst>(Instruction)) {
    if (Gep->isInBounds())
      Flags |= 8;
  }
  if (auto *Load = llvm::dyn_cast<llvm::LoadInst>(Instruction)) {
    if (Load->isVolatile())
      Flags |= 16;
    if (Load->isAtomic())
      Flags |= 32;
  }
  if (auto *Store = llvm::dyn_cast<llvm::StoreInst>(Instruction)) {
    if (Store->isVolatile())
      Flags |= 16;
    if (Store->isAtomic())
      Flags |= 32;
  }
  return Flags;
}

Handle Builder::instructionResultType(Handle InstructionHandle) const {
  auto *Instruction = llvm::dyn_cast_or_null<llvm::Instruction>(
      const_cast<Impl *>(P.get())->value(InstructionHandle));
  if (!Instruction || Instruction->getType()->isVoidTy())
    return InvalidHandle;
  const_cast<Impl *>(P.get())->Types.push_back(Instruction->getType());
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

unsigned Builder::valueUseCount(Handle ValueHandle) const {
  llvm::Value *Value = const_cast<Impl *>(P.get())->value(ValueHandle);
  return Value ? static_cast<unsigned>(Value->getNumUses()) : 0;
}

Handle Builder::valueUse(Handle ValueHandle, unsigned Index) const {
  llvm::Value *Value = const_cast<Impl *>(P.get())->value(ValueHandle);
  if (!Value || Index >= Value->getNumUses())
    return InvalidHandle;
  auto It = Value->user_begin();
  std::advance(It, Index);
  llvm::User *User = *It;
  return const_cast<Impl *>(P.get())->addValue(User);
}

unsigned Builder::functionAttributeCount(Handle FunctionHandle) const {
  auto *Function = lookup(const_cast<Impl *>(P.get())->Functions,
                          FunctionHandle, ObjectKind::Function);
  return Function ? Function->getAttributes().getFnAttrs().getNumAttributes()
                  : 0;
}

Handle Builder::functionAttribute(Handle FunctionHandle, unsigned Index) const {
  auto *Function = lookup(const_cast<Impl *>(P.get())->Functions,
                          FunctionHandle, ObjectKind::Function);
  if (!Function ||
      Index >= Function->getAttributes().getFnAttrs().getNumAttributes())
    return InvalidHandle;
  const llvm::Attribute &Attribute =
      Function->getAttributes().getFnAttrs().begin()[Index];
  auto *Impl = const_cast<struct Impl *>(P.get());
  Impl->Attributes.push_back(Attribute);
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(Impl->Attributes.size() - 1));
}

unsigned Builder::returnAttributeCount(Handle FunctionHandle) const {
  auto *Function = lookup(const_cast<Impl *>(P.get())->Functions,
                          FunctionHandle, ObjectKind::Function);
  return Function ? Function->getAttributes().getRetAttrs().getNumAttributes()
                  : 0;
}

Handle Builder::returnAttribute(Handle FunctionHandle, unsigned Index) const {
  auto *Function = lookup(const_cast<Impl *>(P.get())->Functions,
                          FunctionHandle, ObjectKind::Function);
  if (!Function ||
      Index >= Function->getAttributes().getRetAttrs().getNumAttributes())
    return InvalidHandle;
  const llvm::Attribute &Attribute =
      Function->getAttributes().getRetAttrs().begin()[Index];
  auto *Impl = const_cast<struct Impl *>(P.get());
  Impl->Attributes.push_back(Attribute);
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(Impl->Attributes.size() - 1));
}

unsigned Builder::parameterAttributeCount(Handle FunctionHandle,
                                          unsigned Parameter) const {
  auto *Function = lookup(const_cast<Impl *>(P.get())->Functions,
                          FunctionHandle, ObjectKind::Function);
  if (!Function || Parameter >= Function->arg_size())
    return 0;
  return Function->getAttributes().getParamAttrs(Parameter).getNumAttributes();
}

Handle Builder::parameterAttribute(Handle FunctionHandle, unsigned Parameter,
                                   unsigned Index) const {
  auto *Function = lookup(const_cast<Impl *>(P.get())->Functions,
                          FunctionHandle, ObjectKind::Function);
  if (!Function || Parameter >= Function->arg_size())
    return InvalidHandle;
  llvm::AttributeSet Attributes =
      Function->getAttributes().getParamAttrs(Parameter);
  if (Index >= Attributes.getNumAttributes())
    return InvalidHandle;
  auto *Impl = const_cast<struct Impl *>(P.get());
  Impl->Attributes.push_back(Attributes.begin()[Index]);
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(Impl->Attributes.size() - 1));
}

unsigned Builder::globalAttributeCount(Handle) const { return 0; }

Handle Builder::globalAttribute(Handle, unsigned) const {
  return InvalidHandle;
}

unsigned Builder::instructionAttributeCount(Handle InstructionHandle) const {
  auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(
      const_cast<Impl *>(P.get())->value(InstructionHandle));
  return Call ? Call->getAttributes().getFnAttrs().getNumAttributes() : 0;
}

Handle Builder::instructionAttribute(Handle InstructionHandle,
                                     unsigned Index) const {
  auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(
      const_cast<Impl *>(P.get())->value(InstructionHandle));
  if (!Call || Index >= Call->getAttributes().getFnAttrs().getNumAttributes())
    return InvalidHandle;
  auto *Impl = const_cast<struct Impl *>(P.get());
  Impl->Attributes.push_back(Call->getAttributes().getFnAttrs().begin()[Index]);
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(Impl->Attributes.size() - 1));
}

Handle Builder::lookupFunction(llvm::StringRef Name) const {
  llvm::Function *Function = Module->getFunction(Name);
  if (!Function)
    return InvalidHandle;
  for (size_t I = 0; I != P->Functions.size(); ++I)
    if (P->Functions[I] == Function)
      return makeHandle(ObjectKind::Function, static_cast<uint32_t>(I));
  return const_cast<Impl *>(P.get())->addValue(Function);
}

Handle Builder::lookupGlobal(llvm::StringRef Name) const {
  llvm::GlobalVariable *Global = Module->getNamedGlobal(Name);
  if (!Global)
    return InvalidHandle;
  for (size_t I = 0; I != P->Globals.size(); ++I)
    if (P->Globals[I] == Global)
      return makeHandle(ObjectKind::Global, static_cast<uint32_t>(I));
  return const_cast<Impl *>(P.get())->addValue(Global);
}

bool Builder::structIsPacked(Handle TypeHandle) const {
  auto *Type = llvm::dyn_cast_or_null<llvm::StructType>(
      lookup(const_cast<Impl *>(P.get())->Types, TypeHandle, ObjectKind::Type));
  return Type && Type->isPacked();
}

bool Builder::structIsOpaque(Handle TypeHandle) const {
  auto *Type = llvm::dyn_cast_or_null<llvm::StructType>(
      lookup(const_cast<Impl *>(P.get())->Types, TypeHandle, ObjectKind::Type));
  return Type && Type->isOpaque();
}

bool Builder::vectorIsScalable(Handle TypeHandle) const {
  auto *Type = llvm::dyn_cast_or_null<llvm::VectorType>(
      lookup(const_cast<Impl *>(P.get())->Types, TypeHandle, ObjectKind::Type));
  return Type && Type->getElementCount().isScalable();
}

Handle Builder::attributeString(llvm::StringRef Name, llvm::StringRef Value) {
  P->Attributes.push_back(
      llvm::Attribute::get(Module->getContext(), Name, Value));
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

Handle Builder::attributeInteger(llvm::StringRef Name, uint64_t Value) {
  llvm::Attribute Attribute;
  if (Name == "align")
    Attribute = llvm::Attribute::getWithAlignment(
        Module->getContext(), llvm::Align(Value ? Value : 1));
  else if (Name == "stackalign")
    Attribute = llvm::Attribute::getWithStackAlignment(
        Module->getContext(), llvm::Align(Value ? Value : 1));
  else if (Name == "dereferenceable")
    Attribute = llvm::Attribute::getWithDereferenceableBytes(
        Module->getContext(), Value);
  else if (Name == "dereferenceable_or_null")
    Attribute = llvm::Attribute::getWithDereferenceableOrNullBytes(
        Module->getContext(), Value);
  else if (Name == "allocsize")
    Attribute = llvm::Attribute::getWithAllocSizeArgs(
        Module->getContext(), static_cast<unsigned>(Value), std::nullopt);
  else if (Name == "nofpclass")
    Attribute = llvm::Attribute::getWithNoFPClass(
        Module->getContext(), static_cast<llvm::FPClassTest>(Value));
  else if (Name == "uwtable")
    Attribute = llvm::Attribute::getWithUWTableKind(
        Module->getContext(), static_cast<llvm::UWTableKind>(Value));
  else if (Name == "allockind")
    Attribute = llvm::Attribute::getWithAllocKind(
        Module->getContext(), static_cast<llvm::AllocFnKind>(Value));
  else if (Name == "memory")
    Attribute = llvm::Attribute::getWithMemoryEffects(
        Module->getContext(),
        llvm::MemoryEffects::createFromIntValue(static_cast<uint32_t>(Value)));
  else {
    llvm::Attribute::AttrKind Kind = llvm::Attribute::getAttrKindFromName(Name);
    if (Kind != llvm::Attribute::None)
      Attribute = llvm::Attribute::get(Module->getContext(), Kind, Value);
    else
      Attribute = llvm::Attribute::get(Module->getContext(), Name);
  }
  P->Attributes.push_back(Attribute);
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

Handle Builder::attributeType(llvm::StringRef Name, Handle Type) {
  llvm::Type *ValueType = P->get(P->Types, Type, ObjectKind::Type);
  if (!ValueType) {
    P->setError("invalid attribute type handle");
    return InvalidHandle;
  }
  llvm::Attribute Attribute = llvm::Attribute::get(Module->getContext(), Name);
  if (Name == "byval")
    Attribute =
        llvm::Attribute::getWithByValType(Module->getContext(), ValueType);
  else if (Name == "byref")
    Attribute =
        llvm::Attribute::getWithByRefType(Module->getContext(), ValueType);
  else if (Name == "sret")
    Attribute =
        llvm::Attribute::getWithStructRetType(Module->getContext(), ValueType);
  else if (Name == "preallocated")
    Attribute = llvm::Attribute::getWithPreallocatedType(Module->getContext(),
                                                         ValueType);
  else if (Name == "elementtype")
    Attribute = llvm::Attribute::get(Module->getContext(),
                                     llvm::Attribute::ElementType, ValueType);
  P->Attributes.push_back(Attribute);
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

Handle Builder::attributeAlignment(uint64_t Alignment) {
  return attributeInteger("align", Alignment);
}

Handle Builder::attributeMemory(unsigned Kind) {
  llvm::MemoryEffects Effects = llvm::MemoryEffects::none();
  switch (Kind) {
  case 1:
    Effects = llvm::MemoryEffects::readOnly();
    break;
  case 2:
    Effects = llvm::MemoryEffects::writeOnly();
    break;
  case 3:
    Effects = llvm::MemoryEffects::argMemOnly();
    break;
  case 4:
    Effects = llvm::MemoryEffects::inaccessibleMemOnly();
    break;
  case 5:
    Effects = llvm::MemoryEffects::otherMemOnly();
    break;
  default:
    Effects = llvm::MemoryEffects::none();
    break;
  }
  P->Attributes.push_back(
      llvm::Attribute::getWithMemoryEffects(Module->getContext(), Effects));
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

Handle Builder::attributeCaptures(unsigned Captures) {
  llvm::CaptureInfo Info =
      Captures ? llvm::CaptureInfo::all() : llvm::CaptureInfo::none();
  P->Attributes.push_back(
      llvm::Attribute::getWithCaptureInfo(Module->getContext(), Info));
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

Handle Builder::attributeAllocSize(llvm::ArrayRef<uint32_t> Sizes) {
  if (Sizes.empty() || Sizes.size() > 2) {
    P->setError("allocsize expects one or two indices");
    return InvalidHandle;
  }
  P->Attributes.push_back(llvm::Attribute::getWithAllocSizeArgs(
      Module->getContext(), Sizes[0],
      Sizes.size() == 2 ? std::optional<unsigned>(Sizes[1]) : std::nullopt));
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

Handle Builder::attributeAllocFamily(llvm::StringRef Family) {
  return attributeString("alloc-family", Family);
}

Handle Builder::attributeRange(uint64_t Start, uint64_t End) {
  llvm::ConstantRange Range(llvm::APInt(64, Start), llvm::APInt(64, End));
  P->Attributes.push_back(llvm::Attribute::get(Module->getContext(),
                                               llvm::Attribute::Range, Range));
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

Handle Builder::attributeVScaleRange(uint32_t Min, uint32_t Max) {
  P->Attributes.push_back(
      llvm::Attribute::getWithVScaleRangeArgs(Module->getContext(), Min, Max));
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

Handle Builder::attributeUWTable(unsigned Kind) {
  P->Attributes.push_back(llvm::Attribute::getWithUWTableKind(
      Module->getContext(), static_cast<llvm::UWTableKind>(Kind)));
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

Handle Builder::attributeNoFPClass(uint64_t Mask) {
  P->Attributes.push_back(llvm::Attribute::getWithNoFPClass(
      Module->getContext(), static_cast<llvm::FPClassTest>(Mask)));
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

Handle Builder::attributeDenormal(llvm::StringRef Mode) {
  return attributeString("denormal-fp-math", Mode);
}

Handle Builder::attributeAllocKind(uint64_t Mask) {
  P->Attributes.push_back(llvm::Attribute::getWithAllocKind(
      Module->getContext(), static_cast<llvm::AllocFnKind>(Mask)));
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

Handle Builder::metadataIntegerWidth(unsigned Bits, uint64_t Value) {
  return P->pushMetadata(llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(
      llvm::IntegerType::get(Module->getContext(), Bits ? Bits : 1), Value)));
}

Handle Builder::metadataNode(llvm::ArrayRef<Handle> Operands) {
  llvm::SmallVector<llvm::Metadata *, 8> Metadata;
  for (Handle Operand : Operands) {
    if (kindOf(Operand) != static_cast<uint32_t>(ObjectKind::Metadata) ||
        slotOf(Operand) >= P->Metadata.size()) {
      P->setError("invalid metadata operand handle");
      return InvalidHandle;
    }
    Metadata.push_back(P->Metadata[slotOf(Operand)]);
  }
  return P->pushMetadata(llvm::MDNode::get(Module->getContext(), Metadata));
}

Handle Builder::metadataDistinctNode(llvm::ArrayRef<Handle> Operands) {
  llvm::SmallVector<llvm::Metadata *, 8> Values;
  for (Handle Operand : Operands) {
    llvm::Metadata *Metadata =
        P->get(P->Metadata, Operand, ObjectKind::Metadata);
    if (!Metadata) {
      P->setError("invalid metadata operand");
      return InvalidHandle;
    }
    Values.push_back(Metadata);
  }
  return P->addMetadata(
      llvm::MDNode::getDistinct(Module->getContext(), Values));
}

Handle Builder::metadataFloat(double Value) {
  return P->addMetadata(llvm::ConstantAsMetadata::get(
      llvm::ConstantFP::get(Module->getContext(), llvm::APFloat(Value))));
}

Handle Builder::metadataNull() {
  return P->addMetadata(
      llvm::ConstantAsMetadata::get(llvm::ConstantPointerNull::get(
          llvm::PointerType::get(Module->getContext(), 0))));
}

Handle Builder::metadataGlobal(Handle ValueHandle) {
  llvm::Value *Value = P->value(ValueHandle);
  if (!Value || !llvm::isa<llvm::GlobalValue>(Value)) {
    P->setError("metadataGlobal requires a global value");
    return InvalidHandle;
  }
  return P->addMetadata(llvm::ValueAsMetadata::get(Value));
}

bool Builder::attachValueMetadata(Handle ValueHandle, llvm::StringRef Kind,
                                  Handle MetadataHandle) {
  llvm::Value *Value = P->value(ValueHandle);
  auto *Metadata = P->get(P->Metadata, MetadataHandle, ObjectKind::Metadata);
  auto *Node = llvm::dyn_cast_or_null<llvm::MDNode>(Metadata);
  if (!Value || !Node) {
    P->setError("attachValueMetadata requires a value and an MDNode");
    return false;
  }
  if (auto *Instruction = llvm::dyn_cast<llvm::Instruction>(Value))
    Instruction->setMetadata(Kind, Node);
  else if (auto *Global = llvm::dyn_cast<llvm::GlobalObject>(Value))
    Global->setMetadata(Kind, Node);
  else {
    P->setError("attachValueMetadata requires an instruction or global value");
    return false;
  }
  return true;
}

bool Builder::attachMetadata(Handle Instruction, llvm::StringRef Kind,
                             Handle Metadata) {
  llvm::Value *Value = P->get(P->Values, Instruction, ObjectKind::Value);
  auto *Inst = llvm::dyn_cast_or_null<llvm::Instruction>(Value);
  if (!Inst ||
      kindOf(Metadata) != static_cast<uint32_t>(ObjectKind::Metadata) ||
      slotOf(Metadata) >= P->Metadata.size()) {
    P->setError("invalid metadata attachment");
    return false;
  }
  auto *Node = llvm::dyn_cast<llvm::MDNode>(P->Metadata[slotOf(Metadata)]);
  if (!Node) {
    P->setError("metadata attachment requires an MDNode");
    return false;
  }
  Inst->setMetadata(Kind, Node);
  return true;
}

Handle Builder::namedMetadata(llvm::StringRef Name,
                              llvm::ArrayRef<Handle> Operands) {
  llvm::NamedMDNode *Named = Module->getOrInsertNamedMetadata(Name);
  for (Handle Operand : Operands) {
    if (kindOf(Operand) != static_cast<uint32_t>(ObjectKind::Metadata) ||
        slotOf(Operand) >= P->Metadata.size()) {
      P->setError("invalid named metadata operand");
      return InvalidHandle;
    }
    auto *Node = llvm::dyn_cast<llvm::MDNode>(P->Metadata[slotOf(Operand)]);
    if (!Node) {
      P->setError("named metadata requires MDNode operands");
      return InvalidHandle;
    }
    Named->addOperand(Node);
  }
  if (P->NamedMetadata.empty() || P->NamedMetadata.back() != Named) {
    P->NamedMetadata.push_back(Named);
  }
  for (size_t I = 0; I < P->NamedMetadata.size(); ++I)
    if (P->NamedMetadata[I] == Named)
      return makeHandle(ObjectKind::NamedMetadata, static_cast<uint32_t>(I));
  return InvalidHandle;
}

bool Builder::isValidHandle(Handle Handle) const {
  switch (static_cast<ObjectKind>(kindOf(Handle))) {
  case ObjectKind::Module:
    return slotOf(Handle) == 0;
  case ObjectKind::Type:
    return slotOf(Handle) < P->Types.size();
  case ObjectKind::Function:
    return slotOf(Handle) < P->Functions.size() &&
           P->Functions[slotOf(Handle)] != nullptr;
  case ObjectKind::Global:
    return slotOf(Handle) < P->Globals.size() &&
           P->Globals[slotOf(Handle)] != nullptr;
  case ObjectKind::Block:
    return slotOf(Handle) < P->Blocks.size() &&
           P->Blocks[slotOf(Handle)] != nullptr;
  case ObjectKind::Value:
    return slotOf(Handle) < P->Values.size() &&
           P->Values[slotOf(Handle)] != nullptr;
  case ObjectKind::Attribute:
    return slotOf(Handle) < P->Attributes.size();
  case ObjectKind::Metadata:
    return slotOf(Handle) < P->Metadata.size() &&
           P->Metadata[slotOf(Handle)] != nullptr;
  case ObjectKind::NamedMetadata:
    return slotOf(Handle) < P->NamedMetadata.size() &&
           P->NamedMetadata[slotOf(Handle)] != nullptr;
  }
  return false;
}

Handle Builder::constantInteger(Handle Type, uint64_t Value) {
  auto *IntegerType = llvm::dyn_cast_or_null<llvm::IntegerType>(
      P->get(P->Types, Type, ObjectKind::Type));
  if (!IntegerType) {
    P->setError("constantInteger requires an integer type");
    return InvalidHandle;
  }
  return P->addValue(llvm::ConstantInt::get(
      IntegerType, llvm::APInt(IntegerType->getBitWidth(), Value, true)));
}
Handle Builder::constantInteger(Handle Type, const llvm::APInt &Value) {
  auto *IntegerType = llvm::dyn_cast_or_null<llvm::IntegerType>(
      P->get(P->Types, Type, ObjectKind::Type));
  if (!IntegerType) {
    P->setError("constantInteger requires an integer type");
    return InvalidHandle;
  }
  return P->addValue(llvm::ConstantInt::get(
      IntegerType, Value.sextOrTrunc(IntegerType->getBitWidth())));
}

Handle Builder::constantByte(Handle TypeHandle, const llvm::APInt &Value) {
  llvm::Type *Type = P->get(P->Types, TypeHandle, ObjectKind::Type);
  auto *ByteType = llvm::dyn_cast_or_null<llvm::ByteType>(Type);
  if (!ByteType) {
    P->setError("constantByte requires a byte type");
    return InvalidHandle;
  }
  return P->addValue(llvm::ConstantByte::get(ByteType, Value));
}

Handle Builder::constantFloat(Handle Type, double Value) {
  llvm::Type *ConstantType = P->get(P->Types, Type, ObjectKind::Type);
  if (!ConstantType || !ConstantType->isFloatingPointTy()) {
    P->setError("constantFloat requires a floating-point type");
    return InvalidHandle;
  }
  return P->addValue(llvm::ConstantFP::get(ConstantType, Value));
}

Handle Builder::constantFloatBits(Handle Type, const llvm::APInt &Bits) {
  llvm::Type *ConstantType = P->get(P->Types, Type, ObjectKind::Type);
  if (!ConstantType || !ConstantType->isFloatingPointTy()) {
    P->setError("constantFloatBits requires a floating-point type");
    return InvalidHandle;
  }
  const llvm::fltSemantics &Semantics = ConstantType->getFltSemantics();
  unsigned Width = llvm::APFloat::semanticsSizeInBits(Semantics);
  return P->addValue(llvm::ConstantFP::get(
      Module->getContext(), llvm::APFloat(Semantics, Bits.sextOrTrunc(Width))));
}

Handle Builder::constantGEP(Handle SourceType, Handle Pointer,
                            llvm::ArrayRef<Handle> Indices, bool Inbounds) {
  llvm::Type *Type = P->get(P->Types, SourceType, ObjectKind::Type);
  auto *Base = llvm::dyn_cast_or_null<llvm::Constant>(P->value(Pointer));
  if (!Type || !Base) {
    P->setError("constant gep requires a source type and pointer");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Constant *, 4> Values;
  for (Handle Index : Indices) {
    auto *Constant = llvm::dyn_cast_or_null<llvm::Constant>(P->value(Index));
    if (!Constant) {
      P->setError("constant gep indices must be constants");
      return InvalidHandle;
    }
    Values.push_back(Constant);
  }
  return P->addValue(llvm::ConstantExpr::getGetElementPtr(
      Module->getDataLayout(), Type, Base, Values,
      Inbounds ? llvm::GEPNoWrapFlags::inBounds()
               : llvm::GEPNoWrapFlags::none()));
}

Handle Builder::constantICmp(unsigned Predicate, Handle Lhs, Handle Rhs) {
  auto *Left = llvm::dyn_cast_or_null<llvm::Constant>(P->value(Lhs));
  auto *Right = llvm::dyn_cast_or_null<llvm::Constant>(P->value(Rhs));
  if (!Left || !Right) {
    P->setError("constant icmp requires constants");
    return InvalidHandle;
  }
  return P->addValue(llvm::ConstantFoldCompareInstruction(
      static_cast<llvm::CmpInst::Predicate>(Predicate), Left, Right));
}

Handle Builder::constantSelect(Handle Condition, Handle TrueValue,
                               Handle FalseValue) {
  auto *Cond = llvm::dyn_cast_or_null<llvm::Constant>(P->value(Condition));
  auto *IfTrue = llvm::dyn_cast_or_null<llvm::Constant>(P->value(TrueValue));
  auto *IfFalse = llvm::dyn_cast_or_null<llvm::Constant>(P->value(FalseValue));
  if (!Cond || !IfTrue || !IfFalse) {
    P->setError("constant select requires constants");
    return InvalidHandle;
  }
  return P->addValue(
      llvm::ConstantFoldSelectInstruction(Cond, IfTrue, IfFalse));
}

Handle Builder::constantZero(Handle Type) {
  llvm::Type *ValueType = P->get(P->Types, Type, ObjectKind::Type);
  if (!ValueType) {
    P->setError("invalid constant type handle");
    return InvalidHandle;
  }
  if (auto *TargetExt = llvm::dyn_cast<llvm::TargetExtType>(ValueType)) {
    if (!TargetExt->hasProperty(llvm::TargetExtType::HasZeroInit)) {
      std::string Spelling;
      llvm::raw_string_ostream Stream(Spelling);
      TargetExt->print(Stream);
      Stream.flush();
      P->setError(("target extension type '" + Spelling +
                   "' does not support zero initialization")
                      .c_str());
      return InvalidHandle;
    }
  }
  return P->addValue(llvm::Constant::getNullValue(ValueType));
}

Handle Builder::constantNull(Handle Type) { return constantZero(Type); }

Handle Builder::undef(Handle Type) {
  llvm::Type *ValueType = P->get(P->Types, Type, ObjectKind::Type);
  if (!ValueType) {
    P->setError("invalid undef type handle");
    return InvalidHandle;
  }
  return P->addValue(llvm::UndefValue::get(ValueType));
}

Handle Builder::poison(Handle Type) {
  llvm::Type *ValueType = P->get(P->Types, Type, ObjectKind::Type);
  if (!ValueType) {
    P->setError("invalid poison type handle");
    return InvalidHandle;
  }
  return P->addValue(llvm::PoisonValue::get(ValueType));
}

Handle Builder::constantExpr(unsigned Opcode, Handle TypeHandle,
                             llvm::ArrayRef<Handle> Operands,
                             unsigned Predicate) {
  llvm::Type *Type = P->get(P->Types, TypeHandle, ObjectKind::Type);
  if (!Type) {
    P->setError("constant expression requires a result type");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Constant *, 4> Values;
  for (Handle Operand : Operands) {
    auto *Constant = llvm::dyn_cast_or_null<llvm::Constant>(P->value(Operand));
    if (!Constant) {
      P->setError("constant expression operands must be constants");
      return InvalidHandle;
    }
    Values.push_back(Constant);
  }
  llvm::Constant *Result = nullptr;
  switch (Opcode) {
  case llvm::Instruction::Add:
    if (Values.size() == 2)
      Result = llvm::ConstantExpr::getAdd(Values[0], Values[1]);
    break;
  case llvm::Instruction::Sub:
    if (Values.size() == 2)
      Result = llvm::ConstantExpr::getSub(Values[0], Values[1]);
    break;
  case llvm::Instruction::Xor:
    if (Values.size() == 2)
      Result = llvm::ConstantExpr::getXor(Values[0], Values[1]);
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
    if (Values.size() == 1)
      Result = llvm::ConstantExpr::getCast(
          static_cast<llvm::Instruction::CastOps>(Opcode), Values[0], Type);
    break;
  case llvm::Instruction::GetElementPtr:
    if (!Values.empty())
      Result = llvm::ConstantExpr::getGetElementPtr(
          Module->getDataLayout(), Type, Values[0],
          llvm::ArrayRef<llvm::Constant *>(Values).drop_front(),
          llvm::GEPNoWrapFlags::none());
    break;
  case llvm::Instruction::ICmp:
    if (Values.size() == 2 &&
        llvm::CmpInst::isIntPredicate(
            static_cast<llvm::CmpInst::Predicate>(Predicate)))
      Result = llvm::ConstantFoldCompareInstruction(
          static_cast<llvm::CmpInst::Predicate>(Predicate), Values[0],
          Values[1]);
    break;
  case llvm::Instruction::FCmp:
    if (Values.size() == 2 &&
        llvm::CmpInst::isFPPredicate(
            static_cast<llvm::CmpInst::Predicate>(Predicate)))
      Result = llvm::ConstantFoldCompareInstruction(
          static_cast<llvm::CmpInst::Predicate>(Predicate), Values[0],
          Values[1]);
    break;
  case llvm::Instruction::Select:
    if (Values.size() == 3)
      Result =
          llvm::ConstantFoldSelectInstruction(Values[0], Values[1], Values[2]);
    break;
  case llvm::Instruction::ShuffleVector:
    if (Values.size() == 3) {
      auto *Mask = llvm::dyn_cast<llvm::ConstantDataVector>(Values[2]);
      if (Mask) {
        llvm::SmallVector<int, 8> MaskValues;
        for (unsigned I = 0; I != Mask->getNumElements(); ++I)
          MaskValues.push_back(
              static_cast<int>(Mask->getElementAsAPInt(I).getSExtValue()));
        Result = llvm::ConstantExpr::getShuffleVector(Values[0], Values[1],
                                                      MaskValues);
      }
    }
    break;
  default:
    break;
  }
  if (!Result) {
    P->setError("unsupported constant expression opcode or operands");
    return InvalidHandle;
  }
  if (Opcode != llvm::Instruction::GetElementPtr && Result->getType() != Type) {
    P->setError("constant expression result type does not match");
    return InvalidHandle;
  }
  return P->addValue(Result);
}

Handle Builder::instruction(unsigned Opcode, Handle BlockHandle,
                            llvm::ArrayRef<Handle> Operands, Handle ResultType,
                            llvm::StringRef Name) {
  llvm::BasicBlock *Block = P->get(P->Blocks, BlockHandle, ObjectKind::Block);
  if (!Block) {
    P->setError("invalid block handle");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Value *, 8> Values;
  for (Handle Operand : Operands) {
    llvm::Value *Value = P->get(P->Values, Operand, ObjectKind::Value);
    if (!Value &&
        kindOf(Operand) == static_cast<uint32_t>(ObjectKind::Function))
      Value = P->get(P->Functions, Operand, ObjectKind::Function);
    if (!Value && kindOf(Operand) == static_cast<uint32_t>(ObjectKind::Global))
      Value = P->get(P->Globals, Operand, ObjectKind::Global);
    if (!Value && kindOf(Operand) == static_cast<uint32_t>(ObjectKind::Block))
      Value = P->get(P->Blocks, Operand, ObjectKind::Block);
    if (!Value) {
      P->setError("invalid operand handle");
      return InvalidHandle;
    }
    Values.push_back(Value);
  }
  unsigned RequiredOperands = 0;
  switch (Opcode) {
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
    RequiredOperands = 2;
    break;
  case llvm::Instruction::Select:
  case llvm::Instruction::CondBr:
    RequiredOperands = 3;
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
    RequiredOperands = 1;
    break;
  default:
    break;
  }
  if (Values.size() < RequiredOperands) {
    P->setError("not enough operands for the instruction");
    return InvalidHandle;
  }
  llvm::Type *Type = P->get(P->Types, ResultType, ObjectKind::Type);
  if (ResultType != InvalidHandle && !Type) {
    P->setError("invalid result type handle");
    return InvalidHandle;
  }
  std::string OperandError;
  if (!validateInstructionOperands(Opcode, Values, Type, Block, OperandError)) {
    P->setError(OperandError);
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  llvm::Value *Result = nullptr;
  switch (Opcode) {
  case llvm::Instruction::Add:
    Result = Builder.CreateAdd(Values[0], Values[1], Name);
    break;
  case llvm::Instruction::Sub:
    Result = Builder.CreateSub(Values[0], Values[1], Name);
    break;
  case llvm::Instruction::Mul:
    Result = Builder.CreateMul(Values[0], Values[1], Name);
    break;
  case llvm::Instruction::UDiv:
    Result = Builder.CreateUDiv(Values[0], Values[1], Name);
    break;
  case llvm::Instruction::SDiv:
    Result = Builder.CreateSDiv(Values[0], Values[1], Name);
    break;
  case llvm::Instruction::URem:
    Result = Builder.CreateURem(Values[0], Values[1], Name);
    break;
  case llvm::Instruction::SRem:
    Result = Builder.CreateSRem(Values[0], Values[1], Name);
    break;
  case llvm::Instruction::And:
    Result = Builder.CreateAnd(Values[0], Values[1], Name);
    break;
  case llvm::Instruction::Or:
    Result = Builder.CreateOr(Values[0], Values[1], Name);
    break;
  case llvm::Instruction::Xor:
    Result = Builder.CreateXor(Values[0], Values[1], Name);
    break;
  case llvm::Instruction::Shl:
    Result = Builder.CreateShl(Values[0], Values[1], Name);
    break;
  case llvm::Instruction::LShr:
    Result = Builder.CreateLShr(Values[0], Values[1], Name);
    break;
  case llvm::Instruction::AShr:
    Result = Builder.CreateAShr(Values[0], Values[1], Name);
    break;
  case llvm::Instruction::FAdd:
    Result = Builder.CreateFAdd(Values[0], Values[1], Name);
    break;
  case llvm::Instruction::FSub:
    Result = Builder.CreateFSub(Values[0], Values[1], Name);
    break;
  case llvm::Instruction::FMul:
    Result = Builder.CreateFMul(Values[0], Values[1], Name);
    break;
  case llvm::Instruction::FDiv:
    Result = Builder.CreateFDiv(Values[0], Values[1], Name);
    break;
  case llvm::Instruction::FRem:
    Result = Builder.CreateFRem(Values[0], Values[1], Name);
    break;
  case llvm::Instruction::ZExt:
    Result = Builder.CreateZExt(Values[0], Type, Name);
    break;
  case llvm::Instruction::SExt:
    Result = Builder.CreateSExt(Values[0], Type, Name);
    break;
  case llvm::Instruction::Trunc:
    Result = Builder.CreateTrunc(Values[0], Type, Name);
    break;
  case llvm::Instruction::PtrToInt:
    Result = Builder.CreatePtrToInt(Values[0], Type, Name);
    break;
  case llvm::Instruction::IntToPtr:
    Result = Builder.CreateIntToPtr(Values[0], Type, Name);
    break;
  case llvm::Instruction::BitCast:
    Result = Builder.CreateBitCast(Values[0], Type, Name);
    break;
  case llvm::Instruction::Load:
    Result = Builder.CreateLoad(Type, Values[0], Name);
    break;
  case llvm::Instruction::Store:
    Result = Builder.CreateStore(Values[0], Values[1]);
    break;
  case llvm::Instruction::Select:
    Result = Builder.CreateSelect(Values[0], Values[1], Values[2], Name);
    break;
  case llvm::Instruction::Freeze:
    Result = Builder.CreateFreeze(Values[0], Name);
    break;
  case llvm::Instruction::Ret:
    Result =
        Values.empty() ? Builder.CreateRetVoid() : Builder.CreateRet(Values[0]);
    break;
  case llvm::Instruction::UncondBr:
    Result = Builder.CreateBr(llvm::cast<llvm::BasicBlock>(Values[0]));
    break;
  case llvm::Instruction::CondBr:
    Result =
        Builder.CreateCondBr(Values[0], llvm::cast<llvm::BasicBlock>(Values[1]),
                             llvm::cast<llvm::BasicBlock>(Values[2]));
    break;
  case llvm::Instruction::Call: {
    if (Values.empty()) {
      P->setError("call requires a callee");
      return InvalidHandle;
    }
    llvm::Value *Callee = Values[0];
    llvm::FunctionType *FunctionType = nullptr;
    if (auto *Function = llvm::dyn_cast<llvm::Function>(Callee))
      FunctionType = Function->getFunctionType();
    else if (auto *Function = llvm::dyn_cast<llvm::Function>(Values[0]))
      FunctionType = Function->getFunctionType();
    if (!FunctionType) {
      P->setError("call callee has no function type");
      return InvalidHandle;
    }
    llvm::SmallVector<llvm::Value *, 8> Arguments(Values.begin() + 1,
                                                  Values.end());
    Result = Builder.CreateCall(FunctionType, Callee, Arguments, Name);
    break;
  }
  default:
    P->setError("unsupported builder opcode");
    return InvalidHandle;
  }
  if (!Result)
    return InvalidHandle;
  P->LastInstruction = llvm::dyn_cast<llvm::Instruction>(Result);
  if (llvm::isa<llvm::Instruction>(Result) && Result->getType()->isVoidTy())
    return InvalidHandle;
  return P->addValue(Result);
}

Handle Builder::instruction(unsigned Opcode, Handle Block,
                            llvm::ArrayRef<Handle> Operands, Handle ResultType,
                            llvm::StringRef Name,
                            const InstructionFacts &Facts) {
  Handle Handle = instruction(Opcode, Block, Operands, ResultType, Name);
  llvm::Instruction *Instruction = P->LastInstruction;
  if (!Instruction) {
    llvm::Value *Value = P->value(Handle);
    Instruction = llvm::dyn_cast_or_null<llvm::Instruction>(Value);
  }
  if (Instruction)
    applyInstructionFacts(*Module, Instruction, Facts);
  return Handle;
}

Handle Builder::ret(Handle BlockHandle, Handle Value) {
  return instruction(llvm::Instruction::Ret, BlockHandle,
                     Value == InvalidHandle ? llvm::ArrayRef<Handle>()
                                            : llvm::ArrayRef<Handle>(&Value, 1),
                     InvalidHandle);
}

Handle Builder::br(Handle BlockHandle, Handle Target) {
  return instruction(llvm::Instruction::UncondBr, BlockHandle,
                     llvm::ArrayRef<Handle>(&Target, 1), InvalidHandle);
}

Handle Builder::condBr(Handle BlockHandle, Handle Condition, Handle TrueTarget,
                       Handle FalseTarget) {
  Handle Operands[] = {Condition, TrueTarget, FalseTarget};
  return instruction(llvm::Instruction::CondBr, BlockHandle, Operands,
                     InvalidHandle);
}

Handle Builder::add(Handle Block, Handle Lhs, Handle Rhs, llvm::StringRef Name,
                    uint16_t Flags) {
  Handle Operands[] = {Lhs, Rhs};
  InstructionFacts Facts;
  Facts.Flags = Flags;
  return instruction(llvm::Instruction::Add, Block, Operands, InvalidHandle,
                     Name, Facts);
}

Handle Builder::sub(Handle Block, Handle Lhs, Handle Rhs, llvm::StringRef Name,
                    uint16_t Flags) {
  Handle Operands[] = {Lhs, Rhs};
  InstructionFacts Facts;
  Facts.Flags = Flags;
  return instruction(llvm::Instruction::Sub, Block, Operands, InvalidHandle,
                     Name, Facts);
}

Handle Builder::mul(Handle Block, Handle Lhs, Handle Rhs, llvm::StringRef Name,
                    uint16_t Flags) {
  Handle Operands[] = {Lhs, Rhs};
  InstructionFacts Facts;
  Facts.Flags = Flags;
  return instruction(llvm::Instruction::Mul, Block, Operands, InvalidHandle,
                     Name, Facts);
}

Handle Builder::icmp(unsigned Predicate, Handle BlockHandle, Handle Lhs,
                     Handle Rhs) {
  llvm::BasicBlock *Block = P->get(P->Blocks, BlockHandle, ObjectKind::Block);
  llvm::Value *Left = P->get(P->Values, Lhs, ObjectKind::Value);
  llvm::Value *Right = P->get(P->Values, Rhs, ObjectKind::Value);
  if (!Block || !Left || !Right) {
    P->setError("invalid icmp operand");
    return InvalidHandle;
  }
  auto PredicateValue = static_cast<llvm::CmpInst::Predicate>(Predicate);
  if (!llvm::CmpInst::isIntPredicate(PredicateValue)) {
    P->setError("invalid integer comparison predicate");
    return InvalidHandle;
  }
  if (Left->getType() != Right->getType() ||
      !(Left->getType()->isIntegerTy() || Left->getType()->isPointerTy() ||
        (Left->getType()->isVectorTy() &&
         (llvm::cast<llvm::VectorType>(Left->getType())
              ->getElementType()
              ->isIntegerTy() ||
          llvm::cast<llvm::VectorType>(Left->getType())
              ->getElementType()
              ->isPointerTy())))) {
    P->setError("icmp operands must have the same integer or pointer type");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->addValue(Builder.CreateICmp(PredicateValue, Left, Right));
}

Handle Builder::call(Handle Block, Handle Callee,
                     llvm::ArrayRef<Handle> Arguments, llvm::StringRef Name) {
  llvm::SmallVector<Handle, 8> Operands;
  Operands.push_back(Callee);
  Operands.append(Arguments.begin(), Arguments.end());
  return instruction(llvm::Instruction::Call, Block, Operands, InvalidHandle,
                     Name);
}

Handle Builder::callWithFacts(Handle BlockHandle, Handle Callee,
                              llvm::ArrayRef<Handle> Arguments,
                              const InstructionFacts &Facts,
                              llvm::StringRef Name) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *CalleeValue = P->value(Callee);
  if (!Block || !CalleeValue) {
    P->setError("invalid call operand");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Value *, 8> Values;
  for (Handle Argument : Arguments) {
    llvm::Value *Value = P->value(Argument);
    if (!Value) {
      P->setError("invalid call argument");
      return InvalidHandle;
    }
    Values.push_back(Value);
  }
  llvm::FunctionType *FunctionType = nullptr;
  if (auto *Function = llvm::dyn_cast<llvm::Function>(CalleeValue))
    FunctionType = Function->getFunctionType();
  else if (Facts.Extra0 != 0)
    FunctionType = llvm::dyn_cast_or_null<llvm::FunctionType>(
        P->get(P->Types, Facts.Extra0, ObjectKind::Type));
  if (!FunctionType) {
    P->setError("call needs a direct function or a function type");
    return InvalidHandle;
  }
  std::string ArgumentError;
  if (!validateCallArguments(FunctionType, Values, ArgumentError)) {
    P->setError(ArgumentError);
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  llvm::CallInst *Call =
      Builder.CreateCall(FunctionType, CalleeValue, Values, Name);
  applyInstructionFacts(*Module, Call, Facts);
  P->LastInstruction = Call;
  return P->addValue(Call);
}

Handle Builder::fneg(Handle BlockHandle, Handle ValueHandle,
                     llvm::StringRef Name) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *Value = P->value(ValueHandle);
  if (!Block || !Value) {
    P->setError("invalid fneg operand");
    return InvalidHandle;
  }
  if (!isFloatLike(Value->getType())) {
    P->setError("fneg requires a floating-point operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->addValue(Builder.CreateFNeg(Value, Name));
}

Handle Builder::fcmp(unsigned Predicate, Handle BlockHandle, Handle Lhs,
                     Handle Rhs) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *Left = P->value(Lhs);
  llvm::Value *Right = P->value(Rhs);
  if (!Block || !Left || !Right) {
    P->setError("invalid fcmp operand");
    return InvalidHandle;
  }
  auto PredicateValue = static_cast<llvm::CmpInst::Predicate>(Predicate);
  if (!llvm::CmpInst::isFPPredicate(PredicateValue)) {
    P->setError("invalid floating-point comparison predicate");
    return InvalidHandle;
  }
  if (Left->getType() != Right->getType() || !isFloatLike(Left->getType())) {
    P->setError("fcmp operands must have the same floating-point type");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->addValue(Builder.CreateFCmp(PredicateValue, Left, Right));
}

Handle Builder::createAlloca(Handle BlockHandle, Handle AllocatedType,
                             Handle Count, uint32_t Alignment,
                             uint32_t AddressSpace, uint16_t Flags) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Type *Type = P->get(P->Types, AllocatedType, ObjectKind::Type);
  llvm::Value *CountValue = Count == InvalidHandle ? nullptr : P->value(Count);
  if (!Block || !Type || (Count != InvalidHandle && !CountValue)) {
    P->setError("invalid alloca operand");
    return InvalidHandle;
  }
  if (!Type->isSized() || Type->isVoidTy() || Type->isFunctionTy()) {
    P->setError("alloca requires a sized first-class allocated type");
    return InvalidHandle;
  }
  if (CountValue && (!CountValue->getType()->isIntegerTy() ||
                     CountValue->getType()->getIntegerBitWidth() < 32)) {
    P->setError("alloca count must be an integer of at least 32 bits");
    return InvalidHandle;
  }
  if (Alignment != 0 && !llvm::isPowerOf2_32(Alignment)) {
    P->setError("alloca alignment must be a power of two");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  llvm::AllocaInst *Result =
      Builder.CreateAlloca(Type, AddressSpace, CountValue);
  if (Alignment)
    Result->setAlignment(llvm::Align(Alignment));
  Result->setUsedWithInAlloca((Flags & (1 << 6)) != 0);
  Result->setSwiftError((Flags & (1 << 8)) != 0);
  P->LastInstruction = Result;
  return P->addValue(Result);
}

Handle Builder::load(Handle Block, Handle Type, Handle Pointer,
                     uint32_t Alignment, bool IsVolatile) {
  InstructionFacts Facts;
  Facts.Alignment = Alignment;
  if (IsVolatile)
    Facts.Flags |= 16;
  return loadWithFacts(Block, Type, Pointer, Facts);
}

Handle Builder::loadWithFacts(Handle Block, Handle Type, Handle Pointer,
                              const InstructionFacts &Facts) {
  return instruction(llvm::Instruction::Load, Block, {Pointer}, Type, "",
                     Facts);
}

Handle Builder::store(Handle Block, Handle Value, Handle Pointer,
                      uint32_t Alignment, bool IsVolatile) {
  InstructionFacts Facts;
  Facts.Alignment = Alignment;
  if (IsVolatile)
    Facts.Flags |= 16;
  return storeWithFacts(Block, Value, Pointer, Facts);
}

Handle Builder::storeWithFacts(Handle Block, Handle Value, Handle Pointer,
                               const InstructionFacts &Facts) {
  instruction(llvm::Instruction::Store, Block, {Value, Pointer}, InvalidHandle,
              "", Facts);
  return InvalidHandle;
}

Handle Builder::gep(Handle Block, Handle SourceType, Handle Pointer,
                    llvm::ArrayRef<Handle> Indices, bool Inbounds) {
  InstructionFacts Facts;
  if (Inbounds)
    Facts.Flags |= 8;
  return gepWithFacts(Block, SourceType, Pointer, Indices, Facts);
}

Handle Builder::gepWithFacts(Handle BlockHandle, Handle SourceType,
                             Handle Pointer, llvm::ArrayRef<Handle> Indices,
                             const InstructionFacts &Facts) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Type *Type = P->get(P->Types, SourceType, ObjectKind::Type);
  llvm::Value *Address = P->value(Pointer);
  if (!Block || !Type || !Address) {
    P->setError("invalid getelementptr operand");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Value *, 8> Values;
  for (Handle Index : Indices) {
    llvm::Value *Value = P->value(Index);
    if (!Value) {
      P->setError("invalid getelementptr index");
      return InvalidHandle;
    }
    Values.push_back(Value);
  }
  llvm::IRBuilder<> Builder(Block);
  unsigned Raw = 0;
  if (Facts.Flags & 8)
    Raw |= 1 | 2;
  if (Facts.Flags & (1 << 9))
    Raw |= 2;
  if (Facts.Flags & 1)
    Raw |= 4;
  llvm::Value *Result = Builder.CreateGEP(Type, Address, Values, "",
                                          llvm::GEPNoWrapFlags::fromRaw(Raw));
  P->LastInstruction = llvm::dyn_cast<llvm::Instruction>(Result);
  return P->addValue(Result);
}

Handle Builder::cast(unsigned Opcode, Handle BlockHandle, Handle ValueHandle,
                     Handle TargetType) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *Value = P->value(ValueHandle);
  llvm::Type *Type = P->get(P->Types, TargetType, ObjectKind::Type);
  if (!Block || !Value || !Type) {
    P->setError("invalid cast operand");
    return InvalidHandle;
  }
  if (Opcode != llvm::Instruction::PtrToAddr &&
      !llvm::CastInst::castIsValid(
          static_cast<llvm::Instruction::CastOps>(Opcode), Value, Type)) {
    P->setError("cast source and destination types are not compatible");
    return InvalidHandle;
  }
  if (Opcode == llvm::Instruction::PtrToAddr &&
      !Value->getType()->isPointerTy()) {
    P->setError("ptrtoaddr requires a pointer operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  llvm::Value *Result = nullptr;
  switch (Opcode) {
  case llvm::Instruction::Trunc:
    Result = Builder.CreateTrunc(Value, Type);
    break;
  case llvm::Instruction::ZExt:
    Result = Builder.CreateZExt(Value, Type);
    break;
  case llvm::Instruction::SExt:
    Result = Builder.CreateSExt(Value, Type);
    break;
  case llvm::Instruction::FPTrunc:
    Result = Builder.CreateFPTrunc(Value, Type);
    break;
  case llvm::Instruction::FPExt:
    Result = Builder.CreateFPExt(Value, Type);
    break;
  case llvm::Instruction::FPToUI:
    Result = Builder.CreateFPToUI(Value, Type);
    break;
  case llvm::Instruction::FPToSI:
    Result = Builder.CreateFPToSI(Value, Type);
    break;
  case llvm::Instruction::UIToFP:
    Result = Builder.CreateUIToFP(Value, Type);
    break;
  case llvm::Instruction::SIToFP:
    Result = Builder.CreateSIToFP(Value, Type);
    break;
  case llvm::Instruction::PtrToInt:
    Result = Builder.CreatePtrToInt(Value, Type);
    break;
  case llvm::Instruction::PtrToAddr:
    Result = Builder.CreatePtrToAddr(Value);
    break;
  case llvm::Instruction::IntToPtr:
    Result = Builder.CreateIntToPtr(Value, Type);
    break;
  case llvm::Instruction::BitCast:
    Result = Builder.CreateBitCast(Value, Type);
    break;
  case llvm::Instruction::AddrSpaceCast:
    Result = Builder.CreateAddrSpaceCast(Value, Type);
    break;
  default:
    P->setError("unsupported cast opcode");
    return InvalidHandle;
  }
  return P->addValue(Result);
}

Handle Builder::select(Handle BlockHandle, Handle Condition, Handle TrueValue,
                       Handle FalseValue) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *Cond = P->value(Condition);
  llvm::Value *TrueV = P->value(TrueValue);
  llvm::Value *FalseV = P->value(FalseValue);
  if (!Block || !Cond || !TrueV || !FalseV) {
    P->setError("invalid select operand");
    return InvalidHandle;
  }
  if (!isConditionType(Cond->getType()) ||
      TrueV->getType() != FalseV->getType()) {
    P->setError("select requires an i1 condition and matching value types");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->addValue(Builder.CreateSelect(Cond, TrueV, FalseV));
}

Handle Builder::phi(Handle BlockHandle, Handle TypeHandle,
                    llvm::ArrayRef<Handle> IncomingValues,
                    llvm::ArrayRef<Handle> IncomingBlocks) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Type *Type = P->get(P->Types, TypeHandle, ObjectKind::Type);
  if (!Block || !Type || IncomingValues.size() != IncomingBlocks.size()) {
    P->setError("invalid phi operand");
    return InvalidHandle;
  }
  if (!Type->isFirstClassType() || Type->isVoidTy()) {
    P->setError("phi requires a first-class value type");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  llvm::PHINode *Phi = Builder.CreatePHI(Type, IncomingValues.size());
  for (size_t I = 0; I != IncomingValues.size(); ++I) {
    llvm::Value *Value = P->value(IncomingValues[I]);
    llvm::BasicBlock *Incoming = P->block(IncomingBlocks[I]);
    if (!Value || !Incoming) {
      P->setError("invalid phi incoming edge");
      return InvalidHandle;
    }
    if (Value->getType() != Type) {
      P->setError("phi incoming value does not match the result type");
      return InvalidHandle;
    }
    Phi->addIncoming(Value, Incoming);
  }
  return P->addValue(Phi);
}

bool Builder::setPhiIncoming(Handle PhiHandle, unsigned Index,
                             Handle ValueHandle) {
  llvm::PHINode *Phi =
      llvm::dyn_cast_or_null<llvm::PHINode>(P->value(PhiHandle));
  llvm::Value *Value = P->value(ValueHandle);
  if (!Phi || !Value) {
    P->setError("setPhiIncoming requires a phi and a value");
    return false;
  }
  if (Index >= Phi->getNumIncomingValues()) {
    P->setError("phi incoming index out of range");
    return false;
  }
  if (Value->getType() != Phi->getType()) {
    P->setError("phi incoming value type mismatch");
    return false;
  }
  Phi->setIncomingValue(Index, Value);
  return true;
}

Handle Builder::switchInst(Handle BlockHandle, Handle Condition,
                           Handle DefaultBlock,
                           llvm::ArrayRef<Handle> CaseValues,
                           llvm::ArrayRef<Handle> CaseBlocks) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *Cond = P->value(Condition);
  llvm::BasicBlock *DefaultDest = P->block(DefaultBlock);
  if (!Block || !Cond || !DefaultDest ||
      CaseValues.size() != CaseBlocks.size()) {
    P->setError("invalid switch operand");
    return InvalidHandle;
  }
  if (!Cond->getType()->isIntegerTy()) {
    P->setError("switch condition must be an integer");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  llvm::SwitchInst *Result = Builder.CreateSwitch(Cond, DefaultDest);
  for (size_t I = 0; I != CaseValues.size(); ++I) {
    auto *Value = llvm::dyn_cast<llvm::ConstantInt>(P->value(CaseValues[I]));
    llvm::BasicBlock *Dest = P->block(CaseBlocks[I]);
    if (!Value || !Dest) {
      P->setError("invalid switch case");
      return InvalidHandle;
    }
    if (Value->getType() != Cond->getType()) {
      P->setError("switch case value type does not match the condition");
      return InvalidHandle;
    }
    Result->addCase(Value, Dest);
  }
  return P->addValue(Result);
}

Handle Builder::indirectBr(Handle BlockHandle, Handle Address,
                           llvm::ArrayRef<Handle> Destinations) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *Value = P->value(Address);
  if (!Block || !Value) {
    P->setError("invalid indirectbr operand");
    return InvalidHandle;
  }
  if (!Value->getType()->isPointerTy()) {
    P->setError("indirectbr address must be a pointer");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  llvm::IndirectBrInst *Result =
      Builder.CreateIndirectBr(Value, Destinations.size());
  for (Handle Destination : Destinations) {
    llvm::BasicBlock *Dest = P->block(Destination);
    if (!Dest) {
      P->setError("invalid indirectbr destination");
      return InvalidHandle;
    }
    Result->addDestination(Dest);
  }
  return P->addValue(Result);
}

Handle Builder::invoke(Handle BlockHandle, Handle Callee,
                       llvm::ArrayRef<Handle> Arguments, Handle NormalBlock,
                       Handle UnwindBlock, llvm::StringRef Name,
                       Handle FunctionTypeHandle) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *CalleeValue = P->value(Callee);
  llvm::BasicBlock *Normal = P->block(NormalBlock);
  llvm::BasicBlock *Unwind = P->block(UnwindBlock);
  auto *Function = llvm::dyn_cast_or_null<llvm::Function>(CalleeValue);
  llvm::FunctionType *FunctionType =
      Function ? Function->getFunctionType()
               : llvm::dyn_cast_or_null<llvm::FunctionType>(
                     P->get(P->Types, FunctionTypeHandle, ObjectKind::Type));
  if (!Block || !CalleeValue || !FunctionType || !Normal || !Unwind) {
    P->setError("invalid invoke operand");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Value *, 8> Values;
  for (Handle Argument : Arguments) {
    llvm::Value *Value = P->value(Argument);
    if (!Value) {
      P->setError("invalid invoke argument");
      return InvalidHandle;
    }
    Values.push_back(Value);
  }
  std::string ArgumentError;
  if (!validateCallArguments(FunctionType, Values, ArgumentError)) {
    P->setError(ArgumentError);
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  llvm::InvokeInst *Result = Builder.CreateInvoke(FunctionType, CalleeValue,
                                                  Normal, Unwind, Values, Name);
  if (Function)
    Result->setAttributes(Function->getAttributes());
  return P->addValue(Result);
}

Handle Builder::callBr(Handle BlockHandle, Handle Callee,
                       llvm::ArrayRef<Handle> Arguments,
                       Handle FallthroughBlock,
                       llvm::ArrayRef<Handle> IndirectBlocks,
                       llvm::StringRef Name, Handle FunctionTypeHandle) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *CalleeValue = P->value(Callee);
  llvm::BasicBlock *FallthroughDest = P->block(FallthroughBlock);
  auto *Function = llvm::dyn_cast_or_null<llvm::Function>(CalleeValue);
  llvm::FunctionType *FunctionType =
      Function ? Function->getFunctionType()
               : llvm::dyn_cast_or_null<llvm::FunctionType>(
                     P->get(P->Types, FunctionTypeHandle, ObjectKind::Type));
  if (!Block || !CalleeValue || !FunctionType || !FallthroughDest) {
    P->setError("invalid callbr operand");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Value *, 8> Values;
  for (Handle Argument : Arguments) {
    llvm::Value *Value = P->value(Argument);
    if (!Value) {
      P->setError("invalid callbr argument");
      return InvalidHandle;
    }
    Values.push_back(Value);
  }
  std::string ArgumentError;
  if (!validateCallArguments(FunctionType, Values, ArgumentError)) {
    P->setError(ArgumentError);
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::BasicBlock *, 8> Destinations;
  for (Handle Destination : IndirectBlocks) {
    llvm::BasicBlock *Dest = P->block(Destination);
    if (!Dest) {
      P->setError("invalid callbr destination");
      return InvalidHandle;
    }
    Destinations.push_back(Dest);
  }
  llvm::IRBuilder<> Builder(Block);
  llvm::CallBrInst *Result = Builder.CreateCallBr(
      FunctionType, CalleeValue, FallthroughDest, Destinations, Values, Name);
  if (Function)
    Result->setAttributes(Function->getAttributes());
  return P->addValue(Result);
}

Handle Builder::resume(Handle BlockHandle, Handle ValueHandle) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *Value = P->value(ValueHandle);
  if (!Block || !Value) {
    P->setError("invalid resume operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->addValue(Builder.CreateResume(Value));
}

Handle Builder::unreachable(Handle BlockHandle) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  if (!Block) {
    P->setError("invalid unreachable block");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->addValue(Builder.CreateUnreachable());
}

Handle Builder::fence(Handle BlockHandle, unsigned Ordering,
                      llvm::StringRef SyncScope) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  if (!Block) {
    P->setError("invalid fence block");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  llvm::SyncScope::ID Scope =
      Module->getContext().getOrInsertSyncScopeID(SyncScope);
  return P->addValue(
      Builder.CreateFence(static_cast<llvm::AtomicOrdering>(Ordering), Scope));
}

Handle Builder::cmpxchg(Handle Block, Handle Pointer, Handle Compare,
                        Handle NewValue, unsigned SuccessOrdering,
                        unsigned FailureOrdering, bool Weak) {
  InstructionFacts Facts;
  Facts.Predicate = static_cast<uint16_t>(SuccessOrdering);
  Facts.Extra0 = FailureOrdering;
  if (Weak)
    Facts.Extra1 = 1;
  return cmpxchgWithFacts(Block, Pointer, Compare, NewValue, SuccessOrdering,
                          FailureOrdering, Weak, Facts);
}

Handle Builder::cmpxchgWithFacts(Handle BlockHandle, Handle Pointer,
                                 Handle Compare, Handle NewValue,
                                 unsigned SuccessOrdering,
                                 unsigned FailureOrdering, bool Weak,
                                 const InstructionFacts &Facts) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *Ptr = P->value(Pointer);
  llvm::Value *Cmp = P->value(Compare);
  llvm::Value *NewV = P->value(NewValue);
  if (!Block || !Ptr || !Cmp || !NewV) {
    P->setError("invalid cmpxchg operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  llvm::AtomicCmpXchgInst *Result = Builder.CreateAtomicCmpXchg(
      Ptr, Cmp, NewV,
      Facts.Alignment ? llvm::MaybeAlign(Facts.Alignment) : llvm::MaybeAlign(),
      static_cast<llvm::AtomicOrdering>(SuccessOrdering),
      static_cast<llvm::AtomicOrdering>(FailureOrdering));
  Result->setWeak(Weak);
  applyInstructionFacts(*Module, Result, Facts);
  P->LastInstruction = Result;
  return P->addValue(Result);
}

Handle Builder::atomicrmw(Handle Block, unsigned Operation, Handle Pointer,
                          Handle Value, unsigned Ordering, bool VolatileFlag) {
  InstructionFacts Facts;
  Facts.Predicate = static_cast<uint16_t>(Ordering);
  if (VolatileFlag)
    Facts.Flags |= 16;
  return atomicrmwWithFacts(Block, Operation, Pointer, Value, Facts);
}

Handle Builder::atomicrmwWithFacts(Handle BlockHandle, unsigned Operation,
                                   Handle Pointer, Handle Value,
                                   const InstructionFacts &Facts) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *Ptr = P->value(Pointer);
  llvm::Value *Operand = P->value(Value);
  if (!Block || !Ptr || !Operand) {
    P->setError("invalid atomicrmw operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  llvm::AtomicRMWInst *Result = Builder.CreateAtomicRMW(
      static_cast<llvm::AtomicRMWInst::BinOp>(Operation), Ptr, Operand,
      Facts.Alignment ? llvm::MaybeAlign(Facts.Alignment) : llvm::MaybeAlign(),
      static_cast<llvm::AtomicOrdering>(Facts.Predicate));
  Result->setVolatile((Facts.Flags & 16) != 0);
  applyInstructionFacts(*Module, Result, Facts);
  P->LastInstruction = Result;
  return P->addValue(Result);
}

Handle Builder::extractElement(Handle BlockHandle, Handle Vector,
                               Handle Index) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *Vec = P->value(Vector);
  llvm::Value *Idx = P->value(Index);
  if (!Block || !Vec || !Idx) {
    P->setError("invalid extractelement operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->addValue(Builder.CreateExtractElement(Vec, Idx));
}

Handle Builder::insertElement(Handle BlockHandle, Handle Vector, Handle Value,
                              Handle Index) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *Vec = P->value(Vector);
  llvm::Value *Val = P->value(Value);
  llvm::Value *Idx = P->value(Index);
  if (!Block || !Vec || !Val || !Idx) {
    P->setError("invalid insertelement operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->addValue(Builder.CreateInsertElement(Vec, Val, Idx));
}

Handle Builder::bitExtract(Handle BlockHandle, Handle TypeHandle, Handle Source,
                           Handle Offset) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Type *Type = P->get(P->Types, TypeHandle, ObjectKind::Type);
  llvm::Value *Value = P->value(Source);
  llvm::Value *OffsetValue = P->value(Offset);
  if (!Block || !Type || !Value || !OffsetValue) {
    P->setError("invalid bit extract operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->addValue(Builder.CreateBitExtract(Type, Value, OffsetValue));
}

Handle Builder::bitInsert(Handle BlockHandle, Handle Base, Handle Value,
                          Handle Offset) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *BaseValue = P->value(Base);
  llvm::Value *Inserted = P->value(Value);
  llvm::Value *OffsetValue = P->value(Offset);
  if (!Block || !BaseValue || !Inserted || !OffsetValue) {
    P->setError("invalid bit insert operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->addValue(Builder.CreateBitInsert(BaseValue, Inserted, OffsetValue));
}

Handle Builder::shuffleVector(Handle BlockHandle, Handle First, Handle Second,
                              Handle Mask) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *A = P->value(First);
  llvm::Value *B = P->value(Second);
  llvm::Value *M = P->value(Mask);
  if (!Block || !A || !B || !M) {
    P->setError("invalid shufflevector operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->addValue(Builder.CreateShuffleVector(A, B, M));
}

Handle Builder::extractValue(Handle BlockHandle, Handle Aggregate,
                             unsigned Index) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *Value = P->value(Aggregate);
  if (!Block || !Value) {
    P->setError("invalid extractvalue operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->addValue(Builder.CreateExtractValue(Value, {Index}));
}

Handle Builder::insertValue(Handle BlockHandle, Handle Aggregate, Handle Value,
                            unsigned Index) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *Agg = P->value(Aggregate);
  llvm::Value *Val = P->value(Value);
  if (!Block || !Agg || !Val) {
    P->setError("invalid insertvalue operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->addValue(Builder.CreateInsertValue(Agg, Val, {Index}));
}

Handle Builder::vaArg(Handle BlockHandle, Handle List, Handle TypeHandle) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *Value = P->value(List);
  llvm::Type *Type = P->get(P->Types, TypeHandle, ObjectKind::Type);
  if (!Block || !Value || !Type) {
    P->setError("invalid va_arg operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->addValue(Builder.CreateVAArg(Value, Type));
}

Handle Builder::landingPad(Handle BlockHandle, Handle TypeHandle,
                           Handle Personality, Handle Clause) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Type *Type = P->get(P->Types, TypeHandle, ObjectKind::Type);
  llvm::Value *PersonalityValue = P->value(Personality);
  llvm::Value *ClauseValue = P->value(Clause);
  if (!Block || !Type || !PersonalityValue || !ClauseValue) {
    P->setError("invalid landingpad operand");
    return InvalidHandle;
  }
  if (auto *Constant = llvm::dyn_cast<llvm::Constant>(PersonalityValue))
    Block->getParent()->setPersonalityFn(Constant);
  llvm::IRBuilder<> Builder(Block);
  llvm::LandingPadInst *Result = Builder.CreateLandingPad(Type, 1);
  if (auto *Constant = llvm::dyn_cast<llvm::Constant>(ClauseValue))
    Result->addClause(Constant);
  return P->addValue(Result);
}

Handle Builder::catchPad(Handle BlockHandle, Handle ParentHandle,
                         llvm::ArrayRef<Handle> Arguments) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *Parent = P->value(ParentHandle);
  if (!Block || !Parent || !Parent->getType()->isTokenTy()) {
    P->setError("catchpad requires a token parent");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Value *, 8> Values;
  for (Handle Argument : Arguments) {
    llvm::Value *Value = P->value(Argument);
    if (!Value) {
      P->setError("invalid catchpad argument");
      return InvalidHandle;
    }
    Values.push_back(Value);
  }
  llvm::IRBuilder<> Builder(Block);
  return P->addValue(Builder.CreateCatchPad(Parent, Values));
}

Handle Builder::cleanupPad(Handle BlockHandle, Handle ParentHandle,
                           llvm::ArrayRef<Handle> Arguments) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *Parent = P->value(ParentHandle);
  if (!Block || !Parent || !Parent->getType()->isTokenTy()) {
    P->setError("cleanuppad requires a token parent");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Value *, 8> Values;
  for (Handle Argument : Arguments) {
    llvm::Value *Value = P->value(Argument);
    if (!Value) {
      P->setError("invalid cleanuppad argument");
      return InvalidHandle;
    }
    Values.push_back(Value);
  }
  llvm::IRBuilder<> Builder(Block);
  return P->addValue(Builder.CreateCleanupPad(Parent, Values));
}

Handle Builder::catchSwitch(Handle BlockHandle, Handle ParentPad,
                            Handle DefaultPad,
                            llvm::ArrayRef<Handle> Handlers) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *Parent = P->value(ParentPad);
  llvm::BasicBlock *DefaultDest = P->block(DefaultPad);
  if (!Block || !Parent || !DefaultDest) {
    P->setError("invalid catchswitch operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  llvm::CatchSwitchInst *Result =
      Builder.CreateCatchSwitch(Parent, DefaultDest, Handlers.size());
  for (Handle Handler : Handlers) {
    llvm::BasicBlock *Dest = P->block(Handler);
    if (!Dest) {
      P->setError("invalid catchswitch handler");
      return InvalidHandle;
    }
    Result->addHandler(Dest);
  }
  return P->addValue(Result);
}

Handle Builder::catchRet(Handle BlockHandle, Handle CatchPadHandle,
                         Handle Target) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *Pad = P->value(CatchPadHandle);
  llvm::BasicBlock *Dest = P->block(Target);
  auto *CatchPadInst = llvm::dyn_cast_or_null<llvm::CatchPadInst>(Pad);
  if (!Block || !CatchPadInst || !Dest) {
    P->setError("invalid catchret operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->addValue(Builder.CreateCatchRet(CatchPadInst, Dest));
}

Handle Builder::cleanupRet(Handle BlockHandle, Handle CleanupPadHandle,
                           Handle UnwindTarget) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *Pad = P->value(CleanupPadHandle);
  llvm::BasicBlock *Dest =
      UnwindTarget == InvalidHandle ? nullptr : P->block(UnwindTarget);
  auto *CleanupPadInst = llvm::dyn_cast_or_null<llvm::CleanupPadInst>(Pad);
  if (!Block || !CleanupPadInst) {
    P->setError("invalid cleanupret operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->addValue(Builder.CreateCleanupRet(CleanupPadInst, Dest));
}

Handle Builder::freeze(Handle BlockHandle, Handle ValueHandle,
                       llvm::StringRef Name) {
  llvm::BasicBlock *Block = P->block(BlockHandle);
  llvm::Value *Value = P->value(ValueHandle);
  if (!Block || !Value) {
    P->setError("invalid freeze operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->addValue(Builder.CreateFreeze(Value, Name));
}

bool Builder::verify(std::string &Error) {
  finalizeDebugInfoImpl();
  llvm::raw_string_ostream Stream(Error);
  bool Broken = llvm::verifyModule(*Module, &Stream);
  Stream.flush();
  return !Broken;
}

std::string Builder::print() {
  finalizeDebugInfoImpl();
  std::string Text;
  llvm::raw_string_ostream Stream(Text);
  Module->print(Stream, nullptr);
  return Text;
}

llvm::StringRef Builder::lastError() const { return P->Error; }

void Builder::setError(llvm::StringRef Message) { P->setError(Message); }

void Builder::clearError() { P->Error.clear(); }

std::unique_ptr<llvm::Module> Builder::takeModule() {
  finalizeDebugInfoImpl();
  DebugBuilder.reset();
  std::unique_ptr<llvm::Module> Result = std::move(Module);
  return Result;
}

Builder *Builder::setCurrent() {
  Builder *Previous = CurrentBuilder;
  CurrentBuilder = this;
  return Previous;
}

Builder *Builder::getCurrent() { return CurrentBuilder; }

//===----------------------------------------------------------------------===//
// C ABI for JIT-compiled meta code and external builder clients.
//===----------------------------------------------------------------------===//

extern "C" {

void *pllvmBuilderCreate(const char *Name, size_t NameLength,
                         const char *Triple, size_t TripleLength) {
  Builder *Builder = Builder::createWithOwnedContext(
      llvm::StringRef(Name ? Name : "", NameLength),
      llvm::StringRef(Triple ? Triple : "", TripleLength));
  if (Builder)
    Builder->setCurrent();
  return Builder;
}

void pllvmBuilderDestroy(void *Opaque) {
  delete static_cast<Builder *>(Opaque);
}

void pllvmBuilderSetCurrent(void *Opaque) {
  if (Opaque)
    static_cast<Builder *>(Opaque)->setCurrent();
}

uint64_t pllvmBuilderModule(void *Opaque) {
  return Opaque ? static_cast<Builder *>(Opaque)->module() : InvalidHandle;
}

uint64_t pllvmBuilderIntegerType(void *Opaque, unsigned Bits) {
  return Opaque ? static_cast<Builder *>(Opaque)->integerType(Bits)
                : InvalidHandle;
}

uint64_t pllvmBuilderFloatType(void *Opaque, unsigned Kind) {
  return Opaque ? static_cast<Builder *>(Opaque)->floatType(Kind)
                : InvalidHandle;
}

uint64_t pllvmBuilderPointerType(void *Opaque, unsigned AddressSpace) {
  return Opaque ? static_cast<Builder *>(Opaque)->pointerType(AddressSpace)
                : InvalidHandle;
}

uint64_t pllvmBuilderArrayType(void *Opaque, uint64_t Element, uint64_t Count) {
  return Opaque ? static_cast<Builder *>(Opaque)->arrayType(Element, Count)
                : InvalidHandle;
}

uint64_t pllvmBuilderVectorType(void *Opaque, uint64_t Element, uint64_t Count,
                                int Scalable) {
  return Opaque ? static_cast<Builder *>(Opaque)->vectorType(Element, Count,
                                                             Scalable != 0)
                : InvalidHandle;
}

uint64_t pllvmBuilderStructType(void *Opaque, const uint64_t *Fields,
                                size_t Count, int Packed) {
  if (!Opaque)
    return InvalidHandle;
  return static_cast<Builder *>(Opaque)->structType(
      llvm::ArrayRef<uint64_t>(Fields, Count), Packed != 0);
}

uint64_t pllvmBuilderStructTypeNamed(void *Opaque, const uint64_t *Fields,
                                     size_t Count, int Packed, const char *Name,
                                     size_t NameLength) {
  if (!Opaque)
    return InvalidHandle;
  return static_cast<Builder *>(Opaque)->structType(
      llvm::ArrayRef<uint64_t>(Fields, Count), Packed != 0,
      llvm::StringRef(Name ? Name : "", NameLength));
}

uint64_t pllvmBuilderFunctionType(void *Opaque, uint64_t Result,
                                  const uint64_t *Params, size_t Count,
                                  int VarArg) {
  if (!Opaque)
    return InvalidHandle;
  return static_cast<Builder *>(Opaque)->functionType(
      Result, llvm::ArrayRef<uint64_t>(Params, Count), VarArg != 0);
}

uint64_t pllvmBuilderFunction(void *Opaque, uint64_t Type, const char *Name,
                              size_t NameLength, unsigned Linkage) {
  if (!Opaque)
    return InvalidHandle;
  return static_cast<Builder *>(Opaque)->function(
      Type, llvm::StringRef(Name ? Name : "", NameLength), Linkage);
}

uint64_t pllvmBuilderGlobal(void *Opaque, uint64_t Type, const char *Name,
                            size_t NameLength, int IsConstant) {
  if (!Opaque)
    return InvalidHandle;
  return static_cast<Builder *>(Opaque)->global(
      Type, llvm::StringRef(Name ? Name : "", NameLength), IsConstant != 0);
}

uint64_t pllvmBuilderBlock(void *Opaque, uint64_t Function, const char *Name,
                           size_t NameLength) {
  if (!Opaque)
    return InvalidHandle;
  return static_cast<Builder *>(Opaque)->block(
      Function, llvm::StringRef(Name ? Name : "", NameLength));
}

uint64_t pllvmBuilderParam(void *Opaque, uint64_t Block, uint64_t Type,
                           const char *Name, size_t NameLength) {
  if (!Opaque)
    return InvalidHandle;
  return static_cast<Builder *>(Opaque)->parameter(
      Block, Type, llvm::StringRef(Name ? Name : "", NameLength));
}

uint64_t pllvmBuilderAlias(void *Opaque, uint64_t Type, const char *Name,
                           size_t NameLength, uint64_t Aliasee,
                           unsigned Linkage) {
  return Opaque ? static_cast<Builder *>(Opaque)->alias(
                      Type, llvm::StringRef(Name ? Name : "", NameLength),
                      Aliasee, Linkage)
                : InvalidHandle;
}

uint64_t pllvmBuilderIfunc(void *Opaque, uint64_t Type, const char *Name,
                           size_t NameLength, uint64_t Resolver,
                           unsigned Linkage) {
  return Opaque ? static_cast<Builder *>(Opaque)->ifunc(
                      Type, llvm::StringRef(Name ? Name : "", NameLength),
                      Resolver, Linkage)
                : InvalidHandle;
}

int pllvmBuilderSetFunctionLinkage(void *Opaque, uint64_t Function,
                                   unsigned Linkage) {
  return Opaque && static_cast<Builder *>(Opaque)->setFunctionLinkage(Function,
                                                                      Linkage)
             ? 1
             : 0;
}

int pllvmBuilderSetFunctionVisibility(void *Opaque, uint64_t Function,
                                      unsigned Visibility) {
  return Opaque && static_cast<Builder *>(Opaque)->setFunctionVisibility(
                       Function, Visibility)
             ? 1
             : 0;
}

int pllvmBuilderSetFunctionCallingConv(void *Opaque, uint64_t Function,
                                       unsigned Convention) {
  return Opaque && static_cast<Builder *>(Opaque)->setFunctionCallingConv(
                       Function, Convention)
             ? 1
             : 0;
}

int pllvmBuilderSetFunctionDsoLocal(void *Opaque, uint64_t Function,
                                    int DsoLocal) {
  return Opaque && static_cast<Builder *>(Opaque)->setFunctionDSOLocal(
                       Function, DsoLocal != 0)
             ? 1
             : 0;
}

int pllvmBuilderSetFunctionUnnamedAddr(void *Opaque, uint64_t Function,
                                       unsigned Kind) {
  return Opaque && static_cast<Builder *>(Opaque)->setFunctionUnnamedAddr(
                       Function, Kind)
             ? 1
             : 0;
}

int pllvmBuilderSetFunctionSection(void *Opaque, uint64_t Function,
                                   const char *Section, size_t SectionLength) {
  return Opaque && static_cast<Builder *>(Opaque)->setFunctionSection(
                       Function,
                       llvm::StringRef(Section ? Section : "", SectionLength))
             ? 1
             : 0;
}

int pllvmBuilderSetFunctionComdat(void *Opaque, uint64_t Function,
                                  const char *Name, size_t NameLength) {
  return Opaque && static_cast<Builder *>(Opaque)->setFunctionComdat(
                       Function, llvm::StringRef(Name ? Name : "", NameLength))
             ? 1
             : 0;
}

int pllvmBuilderSetGlobalLinkage(void *Opaque, uint64_t Global,
                                 unsigned Linkage) {
  return Opaque && static_cast<Builder *>(Opaque)->setGlobalLinkage(Global,
                                                                    Linkage)
             ? 1
             : 0;
}

int pllvmBuilderSetGlobalVisibility(void *Opaque, uint64_t Global,
                                    unsigned Visibility) {
  return Opaque && static_cast<Builder *>(Opaque)->setGlobalVisibility(
                       Global, Visibility)
             ? 1
             : 0;
}

int pllvmBuilderSetGlobalThreadLocal(void *Opaque, uint64_t Global,
                                     int ThreadLocal, unsigned Model) {
  return Opaque && static_cast<Builder *>(Opaque)->setGlobalThreadLocal(
                       Global, ThreadLocal != 0, Model)
             ? 1
             : 0;
}

int pllvmBuilderSetGlobalDsoLocal(void *Opaque, uint64_t Global, int DsoLocal) {
  return Opaque && static_cast<Builder *>(Opaque)->setGlobalDSOLocal(
                       Global, DsoLocal != 0)
             ? 1
             : 0;
}

int pllvmBuilderSetGlobalUnnamedAddr(void *Opaque, uint64_t Global,
                                     unsigned Kind) {
  return Opaque && static_cast<Builder *>(Opaque)->setGlobalUnnamedAddr(Global,
                                                                        Kind)
             ? 1
             : 0;
}

int pllvmBuilderSetGlobalSection(void *Opaque, uint64_t Global,
                                 const char *Section, size_t SectionLength) {
  return Opaque && static_cast<Builder *>(Opaque)->setGlobalSection(
                       Global,
                       llvm::StringRef(Section ? Section : "", SectionLength))
             ? 1
             : 0;
}

int pllvmBuilderSetGlobalComdat(void *Opaque, uint64_t Global, const char *Name,
                                size_t NameLength) {
  return Opaque && static_cast<Builder *>(Opaque)->setGlobalComdat(
                       Global, llvm::StringRef(Name ? Name : "", NameLength))
             ? 1
             : 0;
}

int pllvmBuilderSetGlobalAlignment(void *Opaque, uint64_t Global,
                                   uint64_t Alignment) {
  return Opaque && static_cast<Builder *>(Opaque)->setGlobalAlignment(Global,
                                                                      Alignment)
             ? 1
             : 0;
}

int pllvmBuilderSetGlobalExternallyInitialized(void *Opaque, uint64_t Global,
                                               int Value) {
  return Opaque &&
                 static_cast<Builder *>(Opaque)->setGlobalExternallyInitialized(
                     Global, Value != 0)
             ? 1
             : 0;
}

int pllvmBuilderSetGlobalInitializer(void *Opaque, uint64_t Global,
                                     uint64_t Value) {
  return Opaque && static_cast<Builder *>(Opaque)->setGlobalInitializer(Global,
                                                                        Value)
             ? 1
             : 0;
}

int pllvmBuilderAddReturnAttr(void *Opaque, uint64_t Function,
                              uint64_t Attribute) {
  return Opaque && static_cast<Builder *>(Opaque)->addReturnAttribute(Function,
                                                                      Attribute)
             ? 1
             : 0;
}

int pllvmBuilderAddParamAttr(void *Opaque, uint64_t Function, unsigned Index,
                             uint64_t Attribute) {
  return Opaque && static_cast<Builder *>(Opaque)->addParameterAttribute(
                       Function, Index, Attribute)
             ? 1
             : 0;
}

int pllvmBuilderAddGlobalAttr(void *Opaque, uint64_t Global,
                              uint64_t Attribute) {
  return Opaque && static_cast<Builder *>(Opaque)->addGlobalAttribute(Global,
                                                                      Attribute)
             ? 1
             : 0;
}

uint64_t pllvmBuilderConstantFloatBits(void *Opaque, uint64_t Type,
                                       uint64_t Bits, unsigned Width) {
  if (!Opaque)
    return InvalidHandle;
  return static_cast<Builder *>(Opaque)->constantFloatBits(
      Type, llvm::APInt(Width ? Width : 64, Bits));
}

uint64_t pllvmBuilderConstantString(void *Opaque, uint64_t Type,
                                    const char *Value, size_t ValueLength) {
  return Opaque ? static_cast<Builder *>(Opaque)->constantString(
                      Type, llvm::StringRef(Value ? Value : "", ValueLength))
                : InvalidHandle;
}

uint64_t pllvmBuilderConstantArray(void *Opaque, uint64_t Type,
                                   const uint64_t *Elements, size_t Count) {
  return Opaque ? static_cast<Builder *>(Opaque)->constantArray(
                      Type, llvm::ArrayRef<uint64_t>(Elements, Count))
                : InvalidHandle;
}

uint64_t pllvmBuilderConstantStruct(void *Opaque, uint64_t Type,
                                    const uint64_t *Elements, size_t Count) {
  return Opaque ? static_cast<Builder *>(Opaque)->constantStruct(
                      Type, llvm::ArrayRef<uint64_t>(Elements, Count))
                : InvalidHandle;
}

uint64_t pllvmBuilderConstantVector(void *Opaque, uint64_t Type,
                                    const uint64_t *Elements, size_t Count) {
  return Opaque ? static_cast<Builder *>(Opaque)->constantVector(
                      Type, llvm::ArrayRef<uint64_t>(Elements, Count))
                : InvalidHandle;
}

uint64_t pllvmBuilderConstantInlineAsm(void *Opaque, uint64_t FunctionType,
                                       const char *AsmString, size_t AsmLength,
                                       const char *Constraints,
                                       size_t ConstraintsLength,
                                       int SideEffects) {
  return Opaque ? static_cast<Builder *>(Opaque)->constantInlineAsm(
                      FunctionType,
                      llvm::StringRef(AsmString ? AsmString : "", AsmLength),
                      llvm::StringRef(Constraints ? Constraints : "",
                                      ConstraintsLength),
                      SideEffects != 0)
                : InvalidHandle;
}

uint64_t pllvmBuilderConstantBlockAddress(void *Opaque, uint64_t Function,
                                          uint64_t Block) {
  return Opaque ? static_cast<Builder *>(Opaque)->constantBlockAddress(Function,
                                                                       Block)
                : InvalidHandle;
}

uint64_t pllvmBuilderConstantExpr(void *Opaque, unsigned Opcode, uint64_t Type,
                                  const uint64_t *Operands, size_t Count,
                                  unsigned Predicate) {
  return Opaque ? static_cast<Builder *>(Opaque)->constantExpr(
                      Opcode, Type, llvm::ArrayRef<uint64_t>(Operands, Count),
                      Predicate)
                : InvalidHandle;
}

uint64_t pllvmBuilderMetadataDistinctNode(void *Opaque,
                                          const uint64_t *Operands,
                                          size_t Count) {
  return Opaque ? static_cast<Builder *>(Opaque)->metadataDistinctNode(
                      llvm::ArrayRef<uint64_t>(Operands, Count))
                : InvalidHandle;
}

uint64_t pllvmBuilderMetadataFloat(void *Opaque, double Value) {
  return Opaque ? static_cast<Builder *>(Opaque)->metadataFloat(Value)
                : InvalidHandle;
}

uint64_t pllvmBuilderMetadataNull(void *Opaque) {
  return Opaque ? static_cast<Builder *>(Opaque)->metadataNull()
                : InvalidHandle;
}

uint64_t pllvmBuilderMetadataGlobal(void *Opaque, uint64_t Value) {
  return Opaque ? static_cast<Builder *>(Opaque)->metadataGlobal(Value)
                : InvalidHandle;
}

int pllvmBuilderAttachValueMetadata(void *Opaque, uint64_t Value,
                                    const char *Kind, size_t KindLength,
                                    uint64_t Metadata) {
  return Opaque && static_cast<Builder *>(Opaque)->attachValueMetadata(
                       Value, llvm::StringRef(Kind ? Kind : "", KindLength),
                       Metadata)
             ? 1
             : 0;
}

uint64_t pllvmBuilderGlobalInAddressSpace(void *Opaque, uint64_t Type,
                                          const char *Name, size_t NameLength,
                                          int IsConstant,
                                          unsigned AddressSpace) {
  return Opaque ? static_cast<Builder *>(Opaque)->globalInAddressSpace(
                      Type, llvm::StringRef(Name ? Name : "", NameLength),
                      IsConstant != 0, AddressSpace)
                : InvalidHandle;
}

uint64_t pllvmBuilderConstantFloat(void *Opaque, uint64_t Type, double Value) {
  return Opaque ? static_cast<Builder *>(Opaque)->constantFloat(Type, Value)
                : InvalidHandle;
}

uint64_t pllvmBuilderConstantInt(void *Opaque, uint64_t Type, uint64_t Value) {
  return Opaque ? static_cast<Builder *>(Opaque)->constantInteger(Type, Value)
                : InvalidHandle;
}

uint64_t pllvmBuilderInstruction(void *Opaque, unsigned Opcode, uint64_t Block,
                                 const uint64_t *Operands, size_t Count,
                                 uint64_t Type) {
  if (!Opaque)
    return InvalidHandle;
  return static_cast<Builder *>(Opaque)->instruction(
      Opcode, Block, llvm::ArrayRef<uint64_t>(Operands, Count), Type);
}

uint64_t pllvmBuilderAttributeString(void *Opaque, const char *Name,
                                     size_t NameLength, const char *Value,
                                     size_t ValueLength) {
  return Opaque ? static_cast<Builder *>(Opaque)->attributeString(
                      llvm::StringRef(Name ? Name : "", NameLength),
                      llvm::StringRef(Value ? Value : "", ValueLength))
                : InvalidHandle;
}

uint64_t pllvmBuilderAttributeInt(void *Opaque, const char *Name,
                                  size_t NameLength, uint64_t Value) {
  return Opaque ? static_cast<Builder *>(Opaque)->attributeInteger(
                      llvm::StringRef(Name ? Name : "", NameLength), Value)
                : InvalidHandle;
}

uint64_t pllvmBuilderAttributeType(void *Opaque, const char *Name,
                                   size_t NameLength, uint64_t Type) {
  return Opaque ? static_cast<Builder *>(Opaque)->attributeType(
                      llvm::StringRef(Name ? Name : "", NameLength), Type)
                : InvalidHandle;
}

uint64_t pllvmBuilderMetadataNode(void *Opaque, const uint64_t *Operands,
                                  size_t Count) {
  return Opaque ? static_cast<Builder *>(Opaque)->metadataNode(
                      llvm::ArrayRef<uint64_t>(Operands, Count))
                : InvalidHandle;
}

uint64_t pllvmBuilderAttachMetadata(void *Opaque, uint64_t Instruction,
                                    const char *Kind, size_t KindLength,
                                    uint64_t Metadata) {
  return Opaque && static_cast<Builder *>(Opaque)->attachMetadata(
                       Instruction,
                       llvm::StringRef(Kind ? Kind : "", KindLength), Metadata)
             ? 1
             : 0;
}

uint64_t pllvmBuilderNamedMetadata(void *Opaque, const char *Name,
                                   size_t NameLength, const uint64_t *Operands,
                                   size_t Count) {
  return Opaque ? static_cast<Builder *>(Opaque)->namedMetadata(
                      llvm::StringRef(Name ? Name : "", NameLength),
                      llvm::ArrayRef<uint64_t>(Operands, Count))
                : InvalidHandle;
}

uint64_t pllvmBuilderDiFile(void *Opaque, const char *Filename,
                            size_t FilenameLength, const char *Directory,
                            size_t DirectoryLength) {
  return Opaque
             ? static_cast<Builder *>(Opaque)->diFile(
                   llvm::StringRef(Filename ? Filename : "", FilenameLength),
                   llvm::StringRef(Directory ? Directory : "", DirectoryLength))
             : InvalidHandle;
}

uint64_t pllvmBuilderDiCompileUnit(void *Opaque, uint64_t File,
                                   const char *Producer, size_t ProducerLength,
                                   unsigned Language, int IsOptimized,
                                   const char *Flags, size_t FlagsLength,
                                   unsigned RuntimeVersion,
                                   unsigned EmissionKind) {
  return Opaque ? static_cast<Builder *>(Opaque)->diCompileUnit(
                      File,
                      llvm::StringRef(Producer ? Producer : "", ProducerLength),
                      Language, IsOptimized != 0,
                      llvm::StringRef(Flags ? Flags : "", FlagsLength),
                      RuntimeVersion, EmissionKind)
                : InvalidHandle;
}

uint64_t pllvmBuilderDiBasicType(void *Opaque, const char *Name,
                                 size_t NameLength, uint64_t SizeInBits,
                                 unsigned Encoding, unsigned Flags) {
  return Opaque ? static_cast<Builder *>(Opaque)->diBasicType(
                      llvm::StringRef(Name ? Name : "", NameLength), SizeInBits,
                      Encoding, Flags)
                : InvalidHandle;
}

uint64_t pllvmBuilderDiSubroutineType(void *Opaque, const uint64_t *Types,
                                      size_t Count, unsigned Flags) {
  return Opaque ? static_cast<Builder *>(Opaque)->diSubroutineType(
                      llvm::ArrayRef<uint64_t>(Types, Count), Flags)
                : InvalidHandle;
}

uint64_t pllvmBuilderDiCompositeType(void *Opaque, unsigned Kind,
                                     uint64_t Scope, const char *Name,
                                     size_t NameLength, uint64_t File,
                                     unsigned Line, uint64_t SizeInBits,
                                     unsigned AlignInBits, unsigned Flags,
                                     const uint64_t *Elements, size_t Count) {
  return Opaque ? static_cast<Builder *>(Opaque)->diCompositeType(
                      static_cast<DICompositeTypeKind>(Kind), Scope,
                      llvm::StringRef(Name ? Name : "", NameLength), File, Line,
                      SizeInBits, AlignInBits, Flags,
                      llvm::ArrayRef<uint64_t>(Elements, Count))
                : InvalidHandle;
}

uint64_t pllvmBuilderDiMemberType(void *Opaque, uint64_t Scope,
                                  const char *Name, size_t NameLength,
                                  uint64_t File, unsigned Line,
                                  uint64_t SizeInBits, unsigned AlignInBits,
                                  uint64_t OffsetInBits, unsigned Flags,
                                  uint64_t Type) {
  return Opaque
             ? static_cast<Builder *>(Opaque)->diMemberType(
                   Scope, llvm::StringRef(Name ? Name : "", NameLength), File,
                   Line, SizeInBits, AlignInBits, OffsetInBits, Flags, Type)
             : InvalidHandle;
}

uint64_t pllvmBuilderDiDerivedType(void *Opaque, unsigned Kind, uint64_t Base,
                                   const char *Name, size_t NameLength,
                                   uint64_t File, unsigned Line,
                                   uint64_t SizeInBits, unsigned AlignInBits,
                                   unsigned Flags, uint64_t Scope) {
  return Opaque ? static_cast<Builder *>(Opaque)->diDerivedType(
                      static_cast<DIDerivedTypeKind>(Kind), Base,
                      llvm::StringRef(Name ? Name : "", NameLength), File, Line,
                      SizeInBits, AlignInBits, Flags, Scope)
                : InvalidHandle;
}

uint64_t pllvmBuilderDiSubprogram(void *Opaque, uint64_t Scope,
                                  const char *Name, size_t NameLength,
                                  const char *LinkageName, size_t LinkageLength,
                                  uint64_t File, unsigned Line, uint64_t Type,
                                  unsigned ScopeLine, unsigned Flags,
                                  unsigned SpFlags) {
  return Opaque ? static_cast<Builder *>(Opaque)->diSubprogram(
                      Scope, llvm::StringRef(Name ? Name : "", NameLength),
                      llvm::StringRef(LinkageName ? LinkageName : "",
                                      LinkageLength),
                      File, Line, Type, ScopeLine, Flags, SpFlags)
                : InvalidHandle;
}

uint64_t pllvmBuilderDiLocation(void *Opaque, unsigned Line, unsigned Column,
                                uint64_t Scope, uint64_t InlinedAt) {
  return Opaque ? static_cast<Builder *>(Opaque)->diLocation(Line, Column,
                                                             Scope, InlinedAt)
                : InvalidHandle;
}

uint64_t pllvmBuilderDiLexicalBlock(void *Opaque, uint64_t Scope, uint64_t File,
                                    unsigned Line, unsigned Column) {
  return Opaque ? static_cast<Builder *>(Opaque)->diLexicalBlock(Scope, File,
                                                                 Line, Column)
                : InvalidHandle;
}

uint64_t pllvmBuilderDiLocalVariable(void *Opaque, uint64_t Scope,
                                     const char *Name, size_t NameLength,
                                     uint64_t File, unsigned Line,
                                     uint64_t Type, unsigned ArgNumber,
                                     unsigned Flags) {
  return Opaque ? static_cast<Builder *>(Opaque)->diLocalVariable(
                      Scope, llvm::StringRef(Name ? Name : "", NameLength),
                      File, Line, Type, ArgNumber, Flags)
                : InvalidHandle;
}

int pllvmBuilderAttachDebugLocation(void *Opaque, uint64_t Instruction,
                                    uint64_t Location) {
  return Opaque && static_cast<Builder *>(Opaque)->attachDebugLocation(
                       Instruction, Location)
             ? 1
             : 0;
}

int pllvmBuilderAttachSubprogram(void *Opaque, uint64_t Function,
                                 uint64_t Subprogram) {
  return Opaque && static_cast<Builder *>(Opaque)->attachSubprogram(Function,
                                                                    Subprogram)
             ? 1
             : 0;
}

int pllvmBuilderFinalizeDebugInfo(void *Opaque) {
  return Opaque && static_cast<Builder *>(Opaque)->finalizeDebugInfo() ? 1 : 0;
}

uint64_t pllvmBuilderMetadataKind(void *Opaque, uint64_t Metadata, char *Buffer,
                                  size_t Capacity) {
  if (!Opaque)
    return 0;
  llvm::StringRef Kind = static_cast<Builder *>(Opaque)->metadataKind(Metadata);
  if (Buffer && Capacity)
    std::memcpy(Buffer, Kind.data(), std::min(Kind.size(), Capacity - 1));
  if (Buffer && Capacity)
    Buffer[std::min(Kind.size(), Capacity - 1)] = '\0';
  return Kind.size();
}

uint64_t pllvmBuilderMetadataOperandCount(void *Opaque, uint64_t Metadata) {
  return Opaque ? static_cast<Builder *>(Opaque)->metadataOperandCount(Metadata)
                : 0;
}

uint64_t pllvmBuilderMetadataOperand(void *Opaque, uint64_t Metadata,
                                     unsigned Index) {
  return Opaque
             ? static_cast<Builder *>(Opaque)->metadataOperand(Metadata, Index)
             : InvalidHandle;
}

uint64_t pllvmBuilderMetadataStringValue(void *Opaque, uint64_t Metadata,
                                         char *Buffer, size_t Capacity) {
  if (!Opaque)
    return 0;
  llvm::StringRef Value =
      static_cast<Builder *>(Opaque)->metadataStringValue(Metadata);
  if (Buffer && Capacity)
    std::memcpy(Buffer, Value.data(), std::min(Value.size(), Capacity - 1));
  if (Buffer && Capacity)
    Buffer[std::min(Value.size(), Capacity - 1)] = '\0';
  return Value.size();
}

uint64_t pllvmBuilderMetadataIntValue(void *Opaque, uint64_t Metadata) {
  return Opaque ? static_cast<Builder *>(Opaque)->metadataIntegerValue(Metadata)
                : 0;
}

uint64_t pllvmBuilderInstructionMetadata(void *Opaque, uint64_t Instruction,
                                         const char *Kind, size_t KindLength) {
  return Opaque
             ? static_cast<Builder *>(Opaque)->instructionMetadata(
                   Instruction, llvm::StringRef(Kind ? Kind : "", KindLength))
             : InvalidHandle;
}

uint64_t pllvmBuilderRet(void *Opaque, uint64_t Block, uint64_t Value) {
  return Opaque ? static_cast<Builder *>(Opaque)->ret(Block, Value)
                : InvalidHandle;
}

int pllvmBuilderVerify(void *Opaque) {
  if (!Opaque)
    return 0;
  std::string Error;
  bool Valid = static_cast<Builder *>(Opaque)->verify(Error);
  if (!Valid)
    static_cast<Builder *>(Opaque)->setError(Error);
  return Valid ? 1 : 0;
}

uint64_t pllvmBuilderAttributeEnum(void *Opaque, const char *Name,
                                   size_t NameLength) {
  return Opaque ? static_cast<Builder *>(Opaque)->attributeEnum(
                      llvm::StringRef(Name ? Name : "", NameLength))
                : InvalidHandle;
}

int pllvmBuilderAddFunctionAttr(void *Opaque, uint64_t Function,
                                uint64_t Attribute) {
  return Opaque && static_cast<Builder *>(Opaque)->addFunctionAttribute(
                       Function, Attribute)
             ? 1
             : 0;
}

uint64_t pllvmBuilderMetadataInt(void *Opaque, uint32_t Value) {
  return Opaque ? static_cast<Builder *>(Opaque)->metadataInteger(Value)
                : InvalidHandle;
}

uint64_t pllvmBuilderMetadataString(void *Opaque, const char *Text,
                                    size_t TextLength) {
  return Opaque ? static_cast<Builder *>(Opaque)->metadataString(
                      llvm::StringRef(Text ? Text : "", TextLength))
                : InvalidHandle;
}

int pllvmBuilderAddModuleFlag(void *Opaque, uint64_t Metadata, const char *Name,
                              size_t NameLength, unsigned Behavior) {
  return Opaque && static_cast<Builder *>(Opaque)->addModuleFlag(
                       Metadata, llvm::StringRef(Name ? Name : "", NameLength),
                       Behavior)
             ? 1
             : 0;
}

uint64_t pllvmBuilderFunctionName(void *Opaque, uint64_t Function, char *Buffer,
                                  size_t Capacity) {
  if (!Opaque)
    return 0;
  llvm::StringRef Name = static_cast<Builder *>(Opaque)->functionName(Function);
  if (Buffer && Capacity)
    std::memcpy(Buffer, Name.data(), std::min(Name.size(), Capacity - 1));
  if (Buffer && Capacity)
    Buffer[std::min(Name.size(), Capacity - 1)] = '\0';
  return Name.size();
}

// JIT-facing functions use the current builder. The JIT registers aliases with
// dots as well, matching the documented @pllvm.* spelling.
uint64_t pllvmCurrentModule() {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->module() : InvalidHandle;
}

uint64_t pllvmIntegerType(unsigned Bits) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->integerType(Bits) : InvalidHandle;
}

uint64_t pllvmFunctionType(uint64_t Result, const uint64_t *Params,
                           size_t Count, int VarArg) {
  Builder *Builder = Builder::getCurrent();
  return Builder
             ? Builder->functionType(
                   Result, llvm::ArrayRef<uint64_t>(Params, Count), VarArg != 0)
             : InvalidHandle;
}

uint64_t pllvmFunction(uint64_t Type, const char *Name, size_t NameLength) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->function(
                       Type, llvm::StringRef(Name ? Name : "", NameLength))
                 : InvalidHandle;
}

uint64_t pllvmGlobal(uint64_t Type, const char *Name, size_t NameLength,
                     int IsConstant) {
  Builder *Builder = Builder::getCurrent();
  return Builder
             ? Builder->global(Type,
                               llvm::StringRef(Name ? Name : "", NameLength),
                               IsConstant != 0)
             : InvalidHandle;
}

uint64_t pllvmBlock(uint64_t Function, const char *Name, size_t NameLength) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->block(Function,
                                  llvm::StringRef(Name ? Name : "", NameLength))
                 : InvalidHandle;
}

uint64_t pllvmParam(uint64_t Block, uint64_t Type, const char *Name,
                    size_t NameLength) {
  Builder *Builder = Builder::getCurrent();
  return Builder
             ? Builder->parameter(Block, Type,
                                  llvm::StringRef(Name ? Name : "", NameLength))
             : InvalidHandle;
}

uint64_t pllvmAdd(uint64_t Block, uint64_t Lhs, uint64_t Rhs, const char *Name,
                  size_t NameLength) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->add(Block, Lhs, Rhs,
                                llvm::StringRef(Name ? Name : "", NameLength))
                 : InvalidHandle;
}

uint64_t pllvmSub(uint64_t Block, uint64_t Lhs, uint64_t Rhs, const char *Name,
                  size_t NameLength) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->sub(Block, Lhs, Rhs,
                                llvm::StringRef(Name ? Name : "", NameLength))
                 : InvalidHandle;
}

uint64_t pllvmMul(uint64_t Block, uint64_t Lhs, uint64_t Rhs, const char *Name,
                  size_t NameLength) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->mul(Block, Lhs, Rhs,
                                llvm::StringRef(Name ? Name : "", NameLength))
                 : InvalidHandle;
}

uint64_t pllvmAttribute(const char *Name, size_t NameLength) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->attributeEnum(
                       llvm::StringRef(Name ? Name : "", NameLength))
                 : InvalidHandle;
}

uint64_t pllvmMetadataInt(uint32_t Value) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->metadataInteger(Value) : InvalidHandle;
}

uint64_t pllvmMetadataString(const char *Text, size_t TextLength) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->metadataString(
                       llvm::StringRef(Text ? Text : "", TextLength))
                 : InvalidHandle;
}

uint64_t pllvmInstruction(unsigned Opcode, uint64_t Block,
                          const uint64_t *Operands, size_t Count,
                          uint64_t Type) {
  Builder *Builder = Builder::getCurrent();
  return Builder
             ? Builder->instruction(Opcode, Block,
                                    llvm::ArrayRef<uint64_t>(Operands, Count),
                                    Type)
             : InvalidHandle;
}

uint64_t pllvmAttributeString(const char *Name, size_t NameLength,
                              const char *Value, size_t ValueLength) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->attributeString(
                       llvm::StringRef(Name ? Name : "", NameLength),
                       llvm::StringRef(Value ? Value : "", ValueLength))
                 : InvalidHandle;
}

uint64_t pllvmAttributeInt(const char *Name, size_t NameLength,
                           uint64_t Value) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->attributeInteger(
                       llvm::StringRef(Name ? Name : "", NameLength), Value)
                 : InvalidHandle;
}

uint64_t pllvmAttributeType(const char *Name, size_t NameLength,
                            uint64_t Type) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->attributeType(
                       llvm::StringRef(Name ? Name : "", NameLength), Type)
                 : InvalidHandle;
}

uint64_t pllvmMetadataNode(const uint64_t *Operands, size_t Count) {
  Builder *Builder = Builder::getCurrent();
  return Builder
             ? Builder->metadataNode(llvm::ArrayRef<uint64_t>(Operands, Count))
             : InvalidHandle;
}

uint64_t pllvmAttachMetadata(uint64_t Instruction, const char *Kind,
                             size_t KindLength, uint64_t Metadata) {
  Builder *Builder = Builder::getCurrent();
  return Builder && Builder->attachMetadata(
                        Instruction,
                        llvm::StringRef(Kind ? Kind : "", KindLength), Metadata)
             ? 1
             : 0;
}

uint64_t pllvmNamedMetadata(const char *Name, size_t NameLength,
                            const uint64_t *Operands, size_t Count) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->namedMetadata(
                       llvm::StringRef(Name ? Name : "", NameLength),
                       llvm::ArrayRef<uint64_t>(Operands, Count))
                 : InvalidHandle;
}

uint64_t pllvmDiFile(const char *Filename, size_t FilenameLength,
                     const char *Directory, size_t DirectoryLength) {
  return pllvmBuilderDiFile(Builder::getCurrent(), Filename, FilenameLength,
                            Directory, DirectoryLength);
}

uint64_t pllvmDiCompileUnit(uint64_t File, const char *Producer,
                            size_t ProducerLength, unsigned Language,
                            int IsOptimized, const char *Flags,
                            size_t FlagsLength, unsigned RuntimeVersion,
                            unsigned EmissionKind) {
  return pllvmBuilderDiCompileUnit(Builder::getCurrent(), File, Producer,
                                   ProducerLength, Language, IsOptimized, Flags,
                                   FlagsLength, RuntimeVersion, EmissionKind);
}

uint64_t pllvmDiBasicType(const char *Name, size_t NameLength,
                          uint64_t SizeInBits, unsigned Encoding,
                          unsigned Flags) {
  return pllvmBuilderDiBasicType(Builder::getCurrent(), Name, NameLength,
                                 SizeInBits, Encoding, Flags);
}

uint64_t pllvmDiSubroutineType(const uint64_t *Types, size_t Count,
                               unsigned Flags) {
  return pllvmBuilderDiSubroutineType(Builder::getCurrent(), Types, Count,
                                      Flags);
}

uint64_t pllvmDiCompositeType(unsigned Kind, uint64_t Scope, const char *Name,
                              size_t NameLength, uint64_t File, unsigned Line,
                              uint64_t SizeInBits, unsigned AlignInBits,
                              unsigned Flags, const uint64_t *Elements,
                              size_t Count) {
  return pllvmBuilderDiCompositeType(Builder::getCurrent(), Kind, Scope, Name,
                                     NameLength, File, Line, SizeInBits,
                                     AlignInBits, Flags, Elements, Count);
}

uint64_t pllvmDiMemberType(uint64_t Scope, const char *Name, size_t NameLength,
                           uint64_t File, unsigned Line, uint64_t SizeInBits,
                           unsigned AlignInBits, uint64_t OffsetInBits,
                           unsigned Flags, uint64_t Type) {
  return pllvmBuilderDiMemberType(Builder::getCurrent(), Scope, Name,
                                  NameLength, File, Line, SizeInBits,
                                  AlignInBits, OffsetInBits, Flags, Type);
}

uint64_t pllvmDiDerivedType(unsigned Kind, uint64_t Base, const char *Name,
                            size_t NameLength, uint64_t File, unsigned Line,
                            uint64_t SizeInBits, unsigned AlignInBits,
                            unsigned Flags, uint64_t Scope) {
  return pllvmBuilderDiDerivedType(Builder::getCurrent(), Kind, Base, Name,
                                   NameLength, File, Line, SizeInBits,
                                   AlignInBits, Flags, Scope);
}

uint64_t pllvmDiSubprogram(uint64_t Scope, const char *Name, size_t NameLength,
                           const char *LinkageName, size_t LinkageLength,
                           uint64_t File, unsigned Line, uint64_t Type,
                           unsigned ScopeLine, unsigned Flags,
                           unsigned SpFlags) {
  return pllvmBuilderDiSubprogram(Builder::getCurrent(), Scope, Name,
                                  NameLength, LinkageName, LinkageLength, File,
                                  Line, Type, ScopeLine, Flags, SpFlags);
}

uint64_t pllvmDiLocation(unsigned Line, unsigned Column, uint64_t Scope,
                         uint64_t InlinedAt) {
  return pllvmBuilderDiLocation(Builder::getCurrent(), Line, Column, Scope,
                                InlinedAt);
}

uint64_t pllvmDiLexicalBlock(uint64_t Scope, uint64_t File, unsigned Line,
                             unsigned Column) {
  return pllvmBuilderDiLexicalBlock(Builder::getCurrent(), Scope, File, Line,
                                    Column);
}

uint64_t pllvmDiLocalVariable(uint64_t Scope, const char *Name,
                              size_t NameLength, uint64_t File, unsigned Line,
                              uint64_t Type, unsigned ArgNumber,
                              unsigned Flags) {
  return pllvmBuilderDiLocalVariable(Builder::getCurrent(), Scope, Name,
                                     NameLength, File, Line, Type, ArgNumber,
                                     Flags);
}

int pllvmAttachDebugLocation(uint64_t Instruction, uint64_t Location) {
  return pllvmBuilderAttachDebugLocation(Builder::getCurrent(), Instruction,
                                         Location);
}

int pllvmAttachSubprogram(uint64_t Function, uint64_t Subprogram) {
  return pllvmBuilderAttachSubprogram(Builder::getCurrent(), Function,
                                      Subprogram);
}

int pllvmFinalizeDebugInfo() {
  return pllvmBuilderFinalizeDebugInfo(Builder::getCurrent());
}

uint64_t pllvmMetadataKind(uint64_t Metadata, char *Buffer, size_t Capacity) {
  return pllvmBuilderMetadataKind(Builder::getCurrent(), Metadata, Buffer,
                                  Capacity);
}

uint64_t pllvmMetadataOperandCount(uint64_t Metadata) {
  return pllvmBuilderMetadataOperandCount(Builder::getCurrent(), Metadata);
}

uint64_t pllvmMetadataOperand(uint64_t Metadata, unsigned Index) {
  return pllvmBuilderMetadataOperand(Builder::getCurrent(), Metadata, Index);
}

uint64_t pllvmMetadataStringValue(uint64_t Metadata, char *Buffer,
                                  size_t Capacity) {
  return pllvmBuilderMetadataStringValue(Builder::getCurrent(), Metadata,
                                         Buffer, Capacity);
}

uint64_t pllvmMetadataIntValue(uint64_t Metadata) {
  return pllvmBuilderMetadataIntValue(Builder::getCurrent(), Metadata);
}

uint64_t pllvmInstructionMetadata(uint64_t Instruction, const char *Kind,
                                  size_t KindLength) {
  return pllvmBuilderInstructionMetadata(Builder::getCurrent(), Instruction,
                                         Kind, KindLength);
}

uint64_t pllvmRet(uint64_t Block, uint64_t Value) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->ret(Block, Value) : InvalidHandle;
}

uint64_t pllvmError(const char *Message, size_t Length) {
  Builder *Builder = Builder::getCurrent();
  if (Message && Length != 0) {
    PendingJITError.assign(Message, Length);
    if (Builder)
      Builder->setError(PendingJITError);
  } else {
    PendingJITError.clear();
    if (Builder)
      Builder->clearError();
  }
  return 0;
}

void pllvmResetPendingError(void) { PendingJITError.clear(); }

uint64_t pllvmPendingError(char *Buffer, size_t Capacity) {
  return copyString(PendingJITError, Buffer, Capacity);
}

uint64_t pllvmVerifyModule() {
  Builder *Builder = Builder::getCurrent();
  if (!Builder)
    return 0;
  std::string Error;
  return Builder->verify(Error) ? 1 : 0;
}

int pllvmBuilderEraseFunction(void *Opaque, uint64_t Function) {
  auto *B = static_cast<Builder *>(Opaque);
  return B && B->eraseFunction(Function) ? 1 : 0;
}

int pllvmBuilderEraseInstruction(void *Opaque, uint64_t Instruction) {
  auto *B = static_cast<Builder *>(Opaque);
  return B && B->eraseInstruction(Instruction) ? 1 : 0;
}

int pllvmBuilderEraseBlock(void *Opaque, uint64_t Block) {
  auto *B = static_cast<Builder *>(Opaque);
  return B && B->eraseBlock(Block) ? 1 : 0;
}

int pllvmBuilderEraseGlobal(void *Opaque, uint64_t Global) {
  auto *B = static_cast<Builder *>(Opaque);
  return B && B->eraseGlobal(Global) ? 1 : 0;
}

int pllvmBuilderEraseMetadata(void *Opaque, uint64_t Metadata) {
  auto *B = static_cast<Builder *>(Opaque);
  return B && B->eraseMetadata(Metadata) ? 1 : 0;
}

int pllvmBuilderEraseNamedMetadata(void *Opaque, uint64_t Metadata) {
  auto *B = static_cast<Builder *>(Opaque);
  return B && B->eraseNamedMetadata(Metadata) ? 1 : 0;
}

int pllvmBuilderReplaceAllUses(void *Opaque, uint64_t Value,
                               uint64_t Replacement) {
  auto *B = static_cast<Builder *>(Opaque);
  return B && B->replaceAllUsesWith(Value, Replacement) ? 1 : 0;
}

uint64_t pllvmBuilderModuleTriple(void *Opaque, char *Buffer, size_t Capacity) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return 0;
  return copyString(B->getModule()->getTargetTriple().str(), Buffer, Capacity);
}

uint64_t pllvmBuilderModuleDataLayout(void *Opaque, char *Buffer,
                                      size_t Capacity) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return 0;
  return copyString(B->getModule()->getDataLayoutStr(), Buffer, Capacity);
}

void pllvmBuilderSetModuleDataLayout(void *Opaque, const char *Layout,
                                     size_t Length) {
  auto *B = static_cast<Builder *>(Opaque);
  if (B)
    B->getModule()->setDataLayout(
        llvm::StringRef(Layout ? Layout : "", Length));
}

int pllvmBuilderAddCallFunctionAttr(void *Opaque, uint64_t Call,
                                    uint64_t Attribute) {
  auto *B = static_cast<Builder *>(Opaque);
  return B && B->addCallFunctionAttribute(Call, Attribute) ? 1 : 0;
}

int pllvmBuilderAddCallReturnAttr(void *Opaque, uint64_t Call,
                                  uint64_t Attribute) {
  auto *B = static_cast<Builder *>(Opaque);
  return B && B->addCallReturnAttribute(Call, Attribute) ? 1 : 0;
}

int pllvmBuilderAddCallParamAttr(void *Opaque, uint64_t Call, unsigned Index,
                                 uint64_t Attribute) {
  auto *B = static_cast<Builder *>(Opaque);
  return B && B->addCallParameterAttribute(Call, Index, Attribute) ? 1 : 0;
}

uint64_t pllvmBuilderAddOperandBundle(void *Opaque, uint64_t Call,
                                      const char *Tag, size_t TagLength,
                                      const uint64_t *Inputs, size_t Count) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return InvalidHandle;
  llvm::ArrayRef<uint64_t> InputHandles(
      Inputs ? llvm::ArrayRef<uint64_t>(Inputs, Count)
             : llvm::ArrayRef<uint64_t>());
  return B->addOperandBundle(Call, llvm::StringRef(Tag ? Tag : "", TagLength),
                             InputHandles)
             ? Call
             : InvalidHandle;
}

int pllvmBuilderIsValid(void *Opaque, uint64_t Handle) {
  auto *B = static_cast<Builder *>(Opaque);
  return B && B->isValidHandle(Handle) ? 1 : 0;
}

uint64_t pllvmBuilderPrint(void *Opaque, char *Buffer, size_t Capacity) {
  if (!Opaque)
    return 0;
  std::string Text = static_cast<Builder *>(Opaque)->print();
  return copyString(Text, Buffer, Capacity);
}

uint64_t pllvmBuilderLastError(void *Opaque, char *Buffer, size_t Capacity) {
  if (!Opaque)
    return 0;
  return copyString(static_cast<Builder *>(Opaque)->lastError(), Buffer,
                    Capacity);
}

void pllvmBuilderClearError(void *Opaque) {
  if (Opaque)
    static_cast<Builder *>(Opaque)->clearError();
}

uint64_t pllvmBuilderTypeKind(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return 0;
  return static_cast<uint64_t>(B->typeKind(Type));
}

uint64_t pllvmTypeKind(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  if (!B)
    return 0;
  return static_cast<uint64_t>(B->typeKind(Type));
}

uint64_t pllvmBuilderTypeSize(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return 0;
  return B->typeSize(Type);
}

uint64_t pllvmTypeSize(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  if (!B)
    return 0;
  return B->typeSize(Type);
}

uint64_t pllvmBuilderTypeAlign(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return 0;
  return B->typeAlign(Type);
}

uint64_t pllvmTypeAlign(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  if (!B)
    return 0;
  return B->typeAlign(Type);
}

uint64_t pllvmBuilderStructFieldCount(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return 0;
  return B->structFieldCount(Type);
}

uint64_t pllvmStructFieldCount(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  if (!B)
    return 0;
  return B->structFieldCount(Type);
}

uint64_t pllvmBuilderStructField(void *Opaque, uint64_t Type, unsigned Index) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return InvalidHandle;
  return B->structField(Type, Index);
}

uint64_t pllvmStructField(uint64_t Type, unsigned Index) {
  Builder *B = Builder::getCurrent();
  if (!B)
    return InvalidHandle;
  return B->structField(Type, Index);
}

uint64_t pllvmBuilderArrayLength(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return 0;
  return B->arrayLength(Type);
}

uint64_t pllvmArrayLength(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  if (!B)
    return 0;
  return B->arrayLength(Type);
}

uint64_t pllvmBuilderArrayElement(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return InvalidHandle;
  return B->arrayElement(Type);
}

uint64_t pllvmArrayElement(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  if (!B)
    return InvalidHandle;
  return B->arrayElement(Type);
}

uint64_t pllvmBuilderFunctionReturn(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return InvalidHandle;
  return B->functionReturn(Type);
}

uint64_t pllvmFunctionReturn(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  if (!B)
    return InvalidHandle;
  return B->functionReturn(Type);
}

uint64_t pllvmBuilderFunctionParamCount(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return 0;
  return B->functionParameterCount(Type);
}

uint64_t pllvmFunctionParamCount(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  if (!B)
    return 0;
  return B->functionParameterCount(Type);
}

uint64_t pllvmBuilderFunctionParam(void *Opaque, uint64_t Type,
                                   unsigned Index) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return InvalidHandle;
  return B->functionParameter(Type, Index);
}

uint64_t pllvmFunctionParam(uint64_t Type, unsigned Index) {
  Builder *B = Builder::getCurrent();
  if (!B)
    return InvalidHandle;
  return B->functionParameter(Type, Index);
}

uint64_t pllvmBuilderFunctionVararg(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return 0;
  return B->isFunctionVarArg(Type) ? 1 : 0;
}

uint64_t pllvmFunctionVararg(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  if (!B)
    return 0;
  return B->isFunctionVarArg(Type) ? 1 : 0;
}

uint64_t pllvmBuilderTypeName(void *Opaque, uint64_t Type, char *Buffer,
                              size_t Capacity) {
  if (!Opaque)
    return 0;
  llvm::StringRef Name = static_cast<Builder *>(Opaque)->typeName(Type);
  if (Buffer && Capacity) {
    size_t Copy = Name.size() < Capacity - 1 ? Name.size() : Capacity - 1;
    std::memcpy(Buffer, Name.data(), Copy);
    Buffer[Copy] = '\0';
  }
  return Name.size();
}

uint64_t pllvmTypeName(uint64_t Type, char *Buffer, size_t Capacity) {
  Builder *Builder = Builder::getCurrent();
  if (!Builder)
    return 0;
  llvm::StringRef Name = Builder->typeName(Type);
  if (Buffer && Capacity) {
    size_t Copy = Name.size() < Capacity - 1 ? Name.size() : Capacity - 1;
    std::memcpy(Buffer, Name.data(), Copy);
    Buffer[Copy] = '\0';
  }
  return Name.size();
}

uint64_t pllvmBuilderBr(void *Opaque, uint64_t Block, uint64_t Target) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->br(Block, Target) : InvalidHandle;
}

uint64_t pllvmBr(uint64_t Block, uint64_t Target) {
  Builder *B = Builder::getCurrent();
  return B ? B->br(Block, Target) : InvalidHandle;
}

uint64_t pllvmBuilderCondBr(void *Opaque, uint64_t Block, uint64_t Condition,
                            uint64_t TrueBlock, uint64_t FalseBlock) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->condBr(Block, Condition, TrueBlock, FalseBlock) : InvalidHandle;
}

uint64_t pllvmCondBr(uint64_t Block, uint64_t Condition, uint64_t TrueBlock,
                     uint64_t FalseBlock) {
  Builder *B = Builder::getCurrent();
  return B ? B->condBr(Block, Condition, TrueBlock, FalseBlock) : InvalidHandle;
}

uint64_t pllvmBuilderIcmp(void *Opaque, unsigned Predicate, uint64_t Block,
                          uint64_t Lhs, uint64_t Rhs) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->icmp(decodeICmpPredicate(Predicate), Block, Lhs, Rhs)
           : InvalidHandle;
}

uint64_t pllvmIcmp(unsigned Predicate, uint64_t Block, uint64_t Lhs,
                   uint64_t Rhs) {
  Builder *B = Builder::getCurrent();
  return B ? B->icmp(decodeICmpPredicate(Predicate), Block, Lhs, Rhs)
           : InvalidHandle;
}

uint64_t pllvmBuilderFcmp(void *Opaque, unsigned Predicate, uint64_t Block,
                          uint64_t Lhs, uint64_t Rhs) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->fcmp(decodeFCmpPredicate(Predicate), Block, Lhs, Rhs)
           : InvalidHandle;
}

uint64_t pllvmFcmp(unsigned Predicate, uint64_t Block, uint64_t Lhs,
                   uint64_t Rhs) {
  Builder *B = Builder::getCurrent();
  return B ? B->fcmp(decodeFCmpPredicate(Predicate), Block, Lhs, Rhs)
           : InvalidHandle;
}

uint64_t pllvmBuilderFneg(void *Opaque, uint64_t Block, uint64_t Value,
                          const char *Name, size_t NameLength) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->fneg(Block, Value,
                     llvm::StringRef(Name ? Name : "", NameLength))
           : InvalidHandle;
}

uint64_t pllvmFneg(uint64_t Block, uint64_t Value, const char *Name,
                   size_t NameLength) {
  Builder *B = Builder::getCurrent();
  return B ? B->fneg(Block, Value,
                     llvm::StringRef(Name ? Name : "", NameLength))
           : InvalidHandle;
}

uint64_t pllvmBuilderCall(void *Opaque, uint64_t Block, uint64_t Callee,
                          const uint64_t *Arguments, size_t Count,
                          const char *Name, size_t NameLength) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->call(Block, Callee, llvm::ArrayRef<uint64_t>(Arguments, Count),
                     llvm::StringRef(Name ? Name : "", NameLength))
           : InvalidHandle;
}

uint64_t pllvmCall(uint64_t Block, uint64_t Callee, const uint64_t *Arguments,
                   size_t Count, const char *Name, size_t NameLength) {
  Builder *B = Builder::getCurrent();
  return B ? B->call(Block, Callee, llvm::ArrayRef<uint64_t>(Arguments, Count),
                     llvm::StringRef(Name ? Name : "", NameLength))
           : InvalidHandle;
}

uint64_t pllvmBuilderAlloca(void *Opaque, uint64_t Block, uint64_t Type,
                            uint64_t Count, uint32_t Alignment) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->createAlloca(Block, Type, Count, Alignment) : InvalidHandle;
}

uint64_t pllvmAlloca(uint64_t Block, uint64_t Type, uint64_t Count,
                     uint32_t Alignment) {
  Builder *B = Builder::getCurrent();
  return B ? B->createAlloca(Block, Type, Count, Alignment) : InvalidHandle;
}

uint64_t pllvmBuilderLoad(void *Opaque, uint64_t Block, uint64_t Type,
                          uint64_t Pointer, uint32_t Alignment,
                          int IsVolatile) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->load(Block, Type, Pointer, Alignment, IsVolatile != 0)
           : InvalidHandle;
}

uint64_t pllvmLoad(uint64_t Block, uint64_t Type, uint64_t Pointer,
                   uint32_t Alignment, int IsVolatile) {
  Builder *B = Builder::getCurrent();
  return B ? B->load(Block, Type, Pointer, Alignment, IsVolatile != 0)
           : InvalidHandle;
}

uint64_t pllvmBuilderStore(void *Opaque, uint64_t Block, uint64_t Value,
                           uint64_t Pointer, uint32_t Alignment,
                           int IsVolatile) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->store(Block, Value, Pointer, Alignment, IsVolatile != 0)
           : InvalidHandle;
}

uint64_t pllvmStore(uint64_t Block, uint64_t Value, uint64_t Pointer,
                    uint32_t Alignment, int IsVolatile) {
  Builder *B = Builder::getCurrent();
  return B ? B->store(Block, Value, Pointer, Alignment, IsVolatile != 0)
           : InvalidHandle;
}

uint64_t pllvmBuilderGep(void *Opaque, uint64_t Block, uint64_t SourceType,
                         uint64_t Pointer, const uint64_t *Indices,
                         size_t Count, int Inbounds) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->gep(Block, SourceType, Pointer,
                    llvm::ArrayRef<uint64_t>(Indices, Count), Inbounds != 0)
           : InvalidHandle;
}

uint64_t pllvmGep(uint64_t Block, uint64_t SourceType, uint64_t Pointer,
                  const uint64_t *Indices, size_t Count, int Inbounds) {
  Builder *B = Builder::getCurrent();
  return B ? B->gep(Block, SourceType, Pointer,
                    llvm::ArrayRef<uint64_t>(Indices, Count), Inbounds != 0)
           : InvalidHandle;
}

uint64_t pllvmBuilderCast(void *Opaque, unsigned Opcode, uint64_t Block,
                          uint64_t Value, uint64_t TargetType) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->cast(Opcode, Block, Value, TargetType) : InvalidHandle;
}

uint64_t pllvmCast(unsigned Opcode, uint64_t Block, uint64_t Value,
                   uint64_t TargetType) {
  Builder *B = Builder::getCurrent();
  return B ? B->cast(Opcode, Block, Value, TargetType) : InvalidHandle;
}

uint64_t pllvmBuilderSelect(void *Opaque, uint64_t Block, uint64_t Condition,
                            uint64_t TrueValue, uint64_t FalseValue) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->select(Block, Condition, TrueValue, FalseValue) : InvalidHandle;
}

uint64_t pllvmSelect(uint64_t Block, uint64_t Condition, uint64_t TrueValue,
                     uint64_t FalseValue) {
  Builder *B = Builder::getCurrent();
  return B ? B->select(Block, Condition, TrueValue, FalseValue) : InvalidHandle;
}

uint64_t pllvmBuilderPhi(void *Opaque, uint64_t Block, uint64_t Type,
                         const uint64_t *Values, const uint64_t *Blocks,
                         size_t Count) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->phi(Block, Type, llvm::ArrayRef<uint64_t>(Values, Count),
                    llvm::ArrayRef<uint64_t>(Blocks, Count))
           : InvalidHandle;
}

uint64_t pllvmPhi(uint64_t Block, uint64_t Type, const uint64_t *Values,
                  const uint64_t *Blocks, size_t Count) {
  Builder *B = Builder::getCurrent();
  return B ? B->phi(Block, Type, llvm::ArrayRef<uint64_t>(Values, Count),
                    llvm::ArrayRef<uint64_t>(Blocks, Count))
           : InvalidHandle;
}

uint64_t pllvmBuilderSwitch(void *Opaque, uint64_t Block, uint64_t Condition,
                            uint64_t DefaultBlock, const uint64_t *CaseValues,
                            const uint64_t *CaseBlocks, size_t Count) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->switchInst(Block, Condition, DefaultBlock,
                           llvm::ArrayRef<uint64_t>(CaseValues, Count),
                           llvm::ArrayRef<uint64_t>(CaseBlocks, Count))
           : InvalidHandle;
}

uint64_t pllvmSwitch(uint64_t Block, uint64_t Condition, uint64_t DefaultBlock,
                     const uint64_t *CaseValues, const uint64_t *CaseBlocks,
                     size_t Count) {
  Builder *B = Builder::getCurrent();
  return B ? B->switchInst(Block, Condition, DefaultBlock,
                           llvm::ArrayRef<uint64_t>(CaseValues, Count),
                           llvm::ArrayRef<uint64_t>(CaseBlocks, Count))
           : InvalidHandle;
}

uint64_t pllvmBuilderIndirectBr(void *Opaque, uint64_t Block, uint64_t Address,
                                const uint64_t *Destinations, size_t Count) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->indirectBr(Block, Address,
                           llvm::ArrayRef<uint64_t>(Destinations, Count))
           : InvalidHandle;
}

uint64_t pllvmIndirectBr(uint64_t Block, uint64_t Address,
                         const uint64_t *Destinations, size_t Count) {
  Builder *B = Builder::getCurrent();
  return B ? B->indirectBr(Block, Address,
                           llvm::ArrayRef<uint64_t>(Destinations, Count))
           : InvalidHandle;
}

uint64_t pllvmBuilderInvoke(void *Opaque, uint64_t Block, uint64_t Callee,
                            const uint64_t *Arguments, size_t Count,
                            uint64_t NormalBlock, uint64_t UnwindBlock,
                            const char *Name, size_t NameLength) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->invoke(Block, Callee,
                       llvm::ArrayRef<uint64_t>(Arguments, Count), NormalBlock,
                       UnwindBlock,
                       llvm::StringRef(Name ? Name : "", NameLength))
           : InvalidHandle;
}

uint64_t pllvmInvoke(uint64_t Block, uint64_t Callee, const uint64_t *Arguments,
                     size_t Count, uint64_t NormalBlock, uint64_t UnwindBlock,
                     const char *Name, size_t NameLength) {
  Builder *B = Builder::getCurrent();
  return B ? B->invoke(Block, Callee,
                       llvm::ArrayRef<uint64_t>(Arguments, Count), NormalBlock,
                       UnwindBlock,
                       llvm::StringRef(Name ? Name : "", NameLength))
           : InvalidHandle;
}

uint64_t pllvmBuilderCallbr(void *Opaque, uint64_t Block, uint64_t Callee,
                            const uint64_t *Arguments, size_t Count,
                            uint64_t FallthroughBlock,
                            const uint64_t *IndirectBlocks,
                            size_t IndirectCount, const char *Name,
                            size_t NameLength) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->callBr(Block, Callee,
                       llvm::ArrayRef<uint64_t>(Arguments, Count),
                       FallthroughBlock,
                       llvm::ArrayRef<uint64_t>(IndirectBlocks, IndirectCount),
                       llvm::StringRef(Name ? Name : "", NameLength))
           : InvalidHandle;
}

uint64_t pllvmCallbr(uint64_t Block, uint64_t Callee, const uint64_t *Arguments,
                     size_t Count, uint64_t FallthroughBlock,
                     const uint64_t *IndirectBlocks, size_t IndirectCount,
                     const char *Name, size_t NameLength) {
  Builder *B = Builder::getCurrent();
  return B ? B->callBr(Block, Callee,
                       llvm::ArrayRef<uint64_t>(Arguments, Count),
                       FallthroughBlock,
                       llvm::ArrayRef<uint64_t>(IndirectBlocks, IndirectCount),
                       llvm::StringRef(Name ? Name : "", NameLength))
           : InvalidHandle;
}

uint64_t pllvmBuilderResume(void *Opaque, uint64_t Block, uint64_t Value) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->resume(Block, Value) : InvalidHandle;
}

uint64_t pllvmResume(uint64_t Block, uint64_t Value) {
  Builder *B = Builder::getCurrent();
  return B ? B->resume(Block, Value) : InvalidHandle;
}

uint64_t pllvmBuilderUnreachable(void *Opaque, uint64_t Block) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->unreachable(Block) : InvalidHandle;
}

uint64_t pllvmUnreachable(uint64_t Block) {
  Builder *B = Builder::getCurrent();
  return B ? B->unreachable(Block) : InvalidHandle;
}

uint64_t pllvmBuilderFence(void *Opaque, uint64_t Block, unsigned Ordering,
                           const char *SyncScope, size_t ScopeLength) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->fence(Block, Ordering,
                      llvm::StringRef(SyncScope ? SyncScope : "", ScopeLength))
           : InvalidHandle;
}

uint64_t pllvmFence(uint64_t Block, unsigned Ordering, const char *SyncScope,
                    size_t ScopeLength) {
  Builder *B = Builder::getCurrent();
  return B ? B->fence(Block, Ordering,
                      llvm::StringRef(SyncScope ? SyncScope : "", ScopeLength))
           : InvalidHandle;
}

uint64_t pllvmBuilderCmpxchg(void *Opaque, uint64_t Block, uint64_t Pointer,
                             uint64_t Compare, uint64_t NewValue,
                             unsigned SuccessOrdering, unsigned FailureOrdering,
                             int Weak) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->cmpxchg(Block, Pointer, Compare, NewValue, SuccessOrdering,
                        FailureOrdering, Weak != 0)
           : InvalidHandle;
}

uint64_t pllvmCmpxchg(uint64_t Block, uint64_t Pointer, uint64_t Compare,
                      uint64_t NewValue, unsigned SuccessOrdering,
                      unsigned FailureOrdering, int Weak) {
  Builder *B = Builder::getCurrent();
  return B ? B->cmpxchg(Block, Pointer, Compare, NewValue, SuccessOrdering,
                        FailureOrdering, Weak != 0)
           : InvalidHandle;
}

uint64_t pllvmBuilderAtomicrmw(void *Opaque, uint64_t Block, unsigned Operation,
                               uint64_t Pointer, uint64_t Value,
                               unsigned Ordering, int IsVolatile) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->atomicrmw(Block, Operation, Pointer, Value, Ordering,
                          IsVolatile != 0)
           : InvalidHandle;
}

uint64_t pllvmAtomicrmw(uint64_t Block, unsigned Operation, uint64_t Pointer,
                        uint64_t Value, unsigned Ordering, int IsVolatile) {
  Builder *B = Builder::getCurrent();
  return B ? B->atomicrmw(Block, Operation, Pointer, Value, Ordering,
                          IsVolatile != 0)
           : InvalidHandle;
}

uint64_t pllvmBuilderExtractElement(void *Opaque, uint64_t Block,
                                    uint64_t Vector, uint64_t Index) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->extractElement(Block, Vector, Index) : InvalidHandle;
}

uint64_t pllvmExtractElement(uint64_t Block, uint64_t Vector, uint64_t Index) {
  Builder *B = Builder::getCurrent();
  return B ? B->extractElement(Block, Vector, Index) : InvalidHandle;
}

uint64_t pllvmBuilderInsertElement(void *Opaque, uint64_t Block,
                                   uint64_t Vector, uint64_t Value,
                                   uint64_t Index) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->insertElement(Block, Vector, Value, Index) : InvalidHandle;
}

uint64_t pllvmInsertElement(uint64_t Block, uint64_t Vector, uint64_t Value,
                            uint64_t Index) {
  Builder *B = Builder::getCurrent();
  return B ? B->insertElement(Block, Vector, Value, Index) : InvalidHandle;
}

uint64_t pllvmBuilderShuffleVector(void *Opaque, uint64_t Block, uint64_t First,
                                   uint64_t Second, uint64_t Mask) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->shuffleVector(Block, First, Second, Mask) : InvalidHandle;
}

uint64_t pllvmShuffleVector(uint64_t Block, uint64_t First, uint64_t Second,
                            uint64_t Mask) {
  Builder *B = Builder::getCurrent();
  return B ? B->shuffleVector(Block, First, Second, Mask) : InvalidHandle;
}

uint64_t pllvmBuilderExtractValue(void *Opaque, uint64_t Block,
                                  uint64_t Aggregate, unsigned Index) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->extractValue(Block, Aggregate, Index) : InvalidHandle;
}

uint64_t pllvmExtractValue(uint64_t Block, uint64_t Aggregate, unsigned Index) {
  Builder *B = Builder::getCurrent();
  return B ? B->extractValue(Block, Aggregate, Index) : InvalidHandle;
}

uint64_t pllvmBuilderInsertValue(void *Opaque, uint64_t Block,
                                 uint64_t Aggregate, uint64_t Value,
                                 unsigned Index) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->insertValue(Block, Aggregate, Value, Index) : InvalidHandle;
}

uint64_t pllvmInsertValue(uint64_t Block, uint64_t Aggregate, uint64_t Value,
                          unsigned Index) {
  Builder *B = Builder::getCurrent();
  return B ? B->insertValue(Block, Aggregate, Value, Index) : InvalidHandle;
}

uint64_t pllvmBuilderVaArg(void *Opaque, uint64_t Block, uint64_t List,
                           uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->vaArg(Block, List, Type) : InvalidHandle;
}

uint64_t pllvmVaArg(uint64_t Block, uint64_t List, uint64_t Type) {
  Builder *B = Builder::getCurrent();
  return B ? B->vaArg(Block, List, Type) : InvalidHandle;
}

uint64_t pllvmBuilderLandingPad(void *Opaque, uint64_t Block, uint64_t Type,
                                uint64_t Personality, uint64_t Clause) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->landingPad(Block, Type, Personality, Clause) : InvalidHandle;
}

uint64_t pllvmLandingPad(uint64_t Block, uint64_t Type, uint64_t Personality,
                         uint64_t Clause) {
  Builder *B = Builder::getCurrent();
  return B ? B->landingPad(Block, Type, Personality, Clause) : InvalidHandle;
}

uint64_t pllvmBuilderCatchPad(void *Opaque, uint64_t Block, uint64_t Type,
                              const uint64_t *Arguments, size_t Count) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->catchPad(Block, Type,
                         llvm::ArrayRef<uint64_t>(Arguments, Count))
           : InvalidHandle;
}

uint64_t pllvmCatchPad(uint64_t Block, uint64_t Type, const uint64_t *Arguments,
                       size_t Count) {
  Builder *B = Builder::getCurrent();
  return B ? B->catchPad(Block, Type,
                         llvm::ArrayRef<uint64_t>(Arguments, Count))
           : InvalidHandle;
}

uint64_t pllvmBuilderCleanupPad(void *Opaque, uint64_t Block, uint64_t Type,
                                const uint64_t *Arguments, size_t Count) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->cleanupPad(Block, Type,
                           llvm::ArrayRef<uint64_t>(Arguments, Count))
           : InvalidHandle;
}

uint64_t pllvmCleanupPad(uint64_t Block, uint64_t Type,
                         const uint64_t *Arguments, size_t Count) {
  Builder *B = Builder::getCurrent();
  return B ? B->cleanupPad(Block, Type,
                           llvm::ArrayRef<uint64_t>(Arguments, Count))
           : InvalidHandle;
}

uint64_t pllvmBuilderCatchSwitch(void *Opaque, uint64_t Block,
                                 uint64_t ParentPad, uint64_t DefaultPad,
                                 const uint64_t *Handlers, size_t Count) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->catchSwitch(Block, ParentPad, DefaultPad,
                            llvm::ArrayRef<uint64_t>(Handlers, Count))
           : InvalidHandle;
}

uint64_t pllvmCatchSwitch(uint64_t Block, uint64_t ParentPad,
                          uint64_t DefaultPad, const uint64_t *Handlers,
                          size_t Count) {
  Builder *B = Builder::getCurrent();
  return B ? B->catchSwitch(Block, ParentPad, DefaultPad,
                            llvm::ArrayRef<uint64_t>(Handlers, Count))
           : InvalidHandle;
}

uint64_t pllvmBuilderCatchRet(void *Opaque, uint64_t Block, uint64_t CatchPad,
                              uint64_t Target) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->catchRet(Block, CatchPad, Target) : InvalidHandle;
}

uint64_t pllvmCatchRet(uint64_t Block, uint64_t CatchPad, uint64_t Target) {
  Builder *B = Builder::getCurrent();
  return B ? B->catchRet(Block, CatchPad, Target) : InvalidHandle;
}

uint64_t pllvmBuilderCleanupRet(void *Opaque, uint64_t Block,
                                uint64_t CleanupPad, uint64_t UnwindTarget) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->cleanupRet(Block, CleanupPad, UnwindTarget) : InvalidHandle;
}

uint64_t pllvmCleanupRet(uint64_t Block, uint64_t CleanupPad,
                         uint64_t UnwindTarget) {
  Builder *B = Builder::getCurrent();
  return B ? B->cleanupRet(Block, CleanupPad, UnwindTarget) : InvalidHandle;
}

uint64_t pllvmBuilderFreeze(void *Opaque, uint64_t Block, uint64_t Value,
                            const char *Name, size_t NameLength) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->freeze(Block, Value,
                       llvm::StringRef(Name ? Name : "", NameLength))
           : InvalidHandle;
}

uint64_t pllvmFreeze(uint64_t Block, uint64_t Value, const char *Name,
                     size_t NameLength) {
  Builder *B = Builder::getCurrent();
  return B ? B->freeze(Block, Value,
                       llvm::StringRef(Name ? Name : "", NameLength))
           : InvalidHandle;
}

uint64_t pllvmBuilderConstantZero(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->constantZero(Type) : InvalidHandle;
}

uint64_t pllvmConstantZero(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  return B ? B->constantZero(Type) : InvalidHandle;
}

uint64_t pllvmBuilderConstantNull(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->constantNull(Type) : InvalidHandle;
}

uint64_t pllvmConstantNull(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  return B ? B->constantNull(Type) : InvalidHandle;
}

uint64_t pllvmBuilderUndef(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->undef(Type) : InvalidHandle;
}

uint64_t pllvmUndef(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  return B ? B->undef(Type) : InvalidHandle;
}

uint64_t pllvmBuilderPoison(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->poison(Type) : InvalidHandle;
}

uint64_t pllvmPoison(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  return B ? B->poison(Type) : InvalidHandle;
}

} // extern "C"

} // namespace pllvm::builder
