// SPDX-License-Identifier: Apache-2.0
#include "BuilderInternal.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"

namespace pllvm::builder {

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

llvm::CmpInst::Predicate decodeICmpPredicate(unsigned Predicate) {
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

llvm::CmpInst::Predicate decodeFCmpPredicate(unsigned Predicate) {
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
  return Type && Type->isIntOrIntVectorTy();
}

static bool isFloatLike(llvm::Type *Type) {
  return Type && Type->isFPOrFPVectorTy();
}

static bool isConditionType(llvm::Type *Type) {
  return Type && Type->isIntOrIntVectorTy(1);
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
      Error = ("call argument " + llvm::Twine(I) +
               " does not match the function type")
                  .str();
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

bool Builder::addOperandBundle(Handle CallHandle, llvm::StringRef Tag,
                               llvm::ArrayRef<Handle> Inputs) {
  auto *Call =
      llvm::dyn_cast_or_null<llvm::CallBase>(P->Store.value(CallHandle));
  if (!Call) {
    P->setError("operand bundle requires a call");
    return false;
  }
  llvm::SmallVector<llvm::Value *, 4> Values;
  for (Handle Input : Inputs) {
    llvm::Value *Value = P->Store.value(Input);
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
  for (size_t I = 0; I != P->Store.values().size(); ++I)
    if (P->Store.values()[I] == Call)
      P->Store.values()[I] = Replacement;
  Call->eraseFromParent();
  return true;
}

unsigned Builder::instructionOperandCount(Handle InstructionHandle) const {
  auto *Instruction = llvm::dyn_cast_or_null<llvm::Instruction>(
      P->Store.value(InstructionHandle));
  return Instruction ? Instruction->getNumOperands() : 0;
}

Handle Builder::instructionOperand(Handle InstructionHandle,
                                   unsigned Index) const {
  auto *Instruction = llvm::dyn_cast_or_null<llvm::Instruction>(
      P->Store.value(InstructionHandle));
  if (!Instruction || Index >= Instruction->getNumOperands())
    return InvalidHandle;
  return P->Store.addValue(Instruction->getOperand(Index));
}

unsigned Builder::instructionOpcode(Handle InstructionHandle) const {
  auto *Instruction = llvm::dyn_cast_or_null<llvm::Instruction>(
      P->Store.value(InstructionHandle));
  return Instruction ? Instruction->getOpcode() : ~0u;
}

uint16_t Builder::instructionFlags(Handle InstructionHandle) const {
  auto *Instruction = llvm::dyn_cast_or_null<llvm::Instruction>(
      P->Store.value(InstructionHandle));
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
      P->Store.value(InstructionHandle));
  if (!Instruction || Instruction->getType()->isVoidTy())
    return InvalidHandle;
  return P->Store.addType(Instruction->getType());
}

Handle Builder::instruction(unsigned Opcode, Handle BlockHandle,
                            llvm::ArrayRef<Handle> Operands, Handle ResultType,
                            llvm::StringRef Name) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  if (!Block) {
    P->setError("invalid block handle");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Value *, 8> Values;
  for (Handle Operand : Operands) {
    llvm::Value *Value = P->Store.value(Operand);
    if (!Value &&
        kindOf(Operand) == static_cast<uint32_t>(ObjectKind::Function))
      Value = P->Store.function(Operand);
    if (!Value && kindOf(Operand) == static_cast<uint32_t>(ObjectKind::Global))
      Value = P->Store.global(Operand);
    if (!Value && kindOf(Operand) == static_cast<uint32_t>(ObjectKind::Block))
      Value = P->Store.block(Operand);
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
  llvm::Type *Type = P->Store.type(ResultType);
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
  return P->Store.addValue(Result);
}

Handle Builder::instruction(unsigned Opcode, Handle Block,
                            llvm::ArrayRef<Handle> Operands, Handle ResultType,
                            llvm::StringRef Name,
                            const InstructionFacts &Facts) {
  Handle Handle = instruction(Opcode, Block, Operands, ResultType, Name);
  llvm::Instruction *Instruction = P->LastInstruction;
  if (!Instruction) {
    llvm::Value *Value = P->Store.value(Handle);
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
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *Left = P->Store.value(Lhs);
  llvm::Value *Right = P->Store.value(Rhs);
  if (!Block || !Left || !Right) {
    P->setError("invalid icmp operand");
    return InvalidHandle;
  }
  auto PredicateValue = static_cast<llvm::CmpInst::Predicate>(Predicate);
  if (!llvm::CmpInst::isIntPredicate(PredicateValue)) {
    P->setError("invalid integer comparison predicate");
    return InvalidHandle;
  }
  llvm::Type *OperandType = Left->getType();
  if (OperandType != Right->getType() || (!OperandType->isIntOrIntVectorTy() &&
                                          !OperandType->isPtrOrPtrVectorTy())) {
    P->setError("icmp operands must have the same integer or pointer type");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->Store.addValue(Builder.CreateICmp(PredicateValue, Left, Right));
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
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *CalleeValue = P->Store.value(Callee);
  if (!Block || !CalleeValue) {
    P->setError("invalid call operand");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Value *, 8> Values;
  for (Handle Argument : Arguments) {
    llvm::Value *Value = P->Store.value(Argument);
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
    FunctionType =
        llvm::dyn_cast_or_null<llvm::FunctionType>(P->Store.type(Facts.Extra0));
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
  return P->Store.addValue(Call);
}

Handle Builder::fneg(Handle BlockHandle, Handle ValueHandle,
                     llvm::StringRef Name) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *Value = P->Store.value(ValueHandle);
  if (!Block || !Value) {
    P->setError("invalid fneg operand");
    return InvalidHandle;
  }
  if (!isFloatLike(Value->getType())) {
    P->setError("fneg requires a floating-point operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->Store.addValue(Builder.CreateFNeg(Value, Name));
}

Handle Builder::fcmp(unsigned Predicate, Handle BlockHandle, Handle Lhs,
                     Handle Rhs) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *Left = P->Store.value(Lhs);
  llvm::Value *Right = P->Store.value(Rhs);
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
  return P->Store.addValue(Builder.CreateFCmp(PredicateValue, Left, Right));
}

Handle Builder::createAlloca(Handle BlockHandle, Handle AllocatedType,
                             Handle Count, uint32_t Alignment,
                             uint32_t AddressSpace, uint16_t Flags) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Type *Type = P->Store.type(AllocatedType);
  llvm::Value *CountValue =
      Count == InvalidHandle ? nullptr : P->Store.value(Count);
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
  return P->Store.addValue(Result);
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
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Type *Type = P->Store.type(SourceType);
  llvm::Value *Address = P->Store.value(Pointer);
  if (!Block || !Type || !Address) {
    P->setError("invalid getelementptr operand");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Value *, 8> Values;
  for (Handle Index : Indices) {
    llvm::Value *Value = P->Store.value(Index);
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
  return P->Store.addValue(Result);
}

Handle Builder::cast(unsigned Opcode, Handle BlockHandle, Handle ValueHandle,
                     Handle TargetType) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *Value = P->Store.value(ValueHandle);
  llvm::Type *Type = P->Store.type(TargetType);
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
  return P->Store.addValue(Result);
}

Handle Builder::select(Handle BlockHandle, Handle Condition, Handle TrueValue,
                       Handle FalseValue) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *Cond = P->Store.value(Condition);
  llvm::Value *TrueV = P->Store.value(TrueValue);
  llvm::Value *FalseV = P->Store.value(FalseValue);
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
  return P->Store.addValue(Builder.CreateSelect(Cond, TrueV, FalseV));
}

Handle Builder::phi(Handle BlockHandle, Handle TypeHandle,
                    llvm::ArrayRef<Handle> IncomingValues,
                    llvm::ArrayRef<Handle> IncomingBlocks) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Type *Type = P->Store.type(TypeHandle);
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
    llvm::Value *Value = P->Store.value(IncomingValues[I]);
    llvm::BasicBlock *Incoming = P->Store.block(IncomingBlocks[I]);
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
  return P->Store.addValue(Phi);
}

bool Builder::setPhiIncoming(Handle PhiHandle, unsigned Index,
                             Handle ValueHandle) {
  llvm::PHINode *Phi =
      llvm::dyn_cast_or_null<llvm::PHINode>(P->Store.value(PhiHandle));
  llvm::Value *Value = P->Store.value(ValueHandle);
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
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *Cond = P->Store.value(Condition);
  llvm::BasicBlock *DefaultDest = P->Store.block(DefaultBlock);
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
    auto *Value =
        llvm::dyn_cast<llvm::ConstantInt>(P->Store.value(CaseValues[I]));
    llvm::BasicBlock *Dest = P->Store.block(CaseBlocks[I]);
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
  return P->Store.addValue(Result);
}

Handle Builder::indirectBr(Handle BlockHandle, Handle Address,
                           llvm::ArrayRef<Handle> Destinations) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *Value = P->Store.value(Address);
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
    llvm::BasicBlock *Dest = P->Store.block(Destination);
    if (!Dest) {
      P->setError("invalid indirectbr destination");
      return InvalidHandle;
    }
    Result->addDestination(Dest);
  }
  return P->Store.addValue(Result);
}

Handle Builder::invoke(Handle BlockHandle, Handle Callee,
                       llvm::ArrayRef<Handle> Arguments, Handle NormalBlock,
                       Handle UnwindBlock, llvm::StringRef Name,
                       Handle FunctionTypeHandle) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *CalleeValue = P->Store.value(Callee);
  llvm::BasicBlock *Normal = P->Store.block(NormalBlock);
  llvm::BasicBlock *Unwind = P->Store.block(UnwindBlock);
  auto *Function = llvm::dyn_cast_or_null<llvm::Function>(CalleeValue);
  llvm::FunctionType *FunctionType =
      Function ? Function->getFunctionType()
               : llvm::dyn_cast_or_null<llvm::FunctionType>(
                     P->Store.type(FunctionTypeHandle));
  if (!Block || !CalleeValue || !FunctionType || !Normal || !Unwind) {
    P->setError("invalid invoke operand");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Value *, 8> Values;
  for (Handle Argument : Arguments) {
    llvm::Value *Value = P->Store.value(Argument);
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
  return P->Store.addValue(Result);
}

Handle Builder::callBr(Handle BlockHandle, Handle Callee,
                       llvm::ArrayRef<Handle> Arguments,
                       Handle FallthroughBlock,
                       llvm::ArrayRef<Handle> IndirectBlocks,
                       llvm::StringRef Name, Handle FunctionTypeHandle) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *CalleeValue = P->Store.value(Callee);
  llvm::BasicBlock *FallthroughDest = P->Store.block(FallthroughBlock);
  auto *Function = llvm::dyn_cast_or_null<llvm::Function>(CalleeValue);
  llvm::FunctionType *FunctionType =
      Function ? Function->getFunctionType()
               : llvm::dyn_cast_or_null<llvm::FunctionType>(
                     P->Store.type(FunctionTypeHandle));
  if (!Block || !CalleeValue || !FunctionType || !FallthroughDest) {
    P->setError("invalid callbr operand");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Value *, 8> Values;
  for (Handle Argument : Arguments) {
    llvm::Value *Value = P->Store.value(Argument);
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
    llvm::BasicBlock *Dest = P->Store.block(Destination);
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
  return P->Store.addValue(Result);
}

Handle Builder::resume(Handle BlockHandle, Handle ValueHandle) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *Value = P->Store.value(ValueHandle);
  if (!Block || !Value) {
    P->setError("invalid resume operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->Store.addValue(Builder.CreateResume(Value));
}

Handle Builder::unreachable(Handle BlockHandle) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  if (!Block) {
    P->setError("invalid unreachable block");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->Store.addValue(Builder.CreateUnreachable());
}

Handle Builder::fence(Handle BlockHandle, unsigned Ordering,
                      llvm::StringRef SyncScope) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  if (!Block) {
    P->setError("invalid fence block");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  llvm::SyncScope::ID Scope =
      Module->getContext().getOrInsertSyncScopeID(SyncScope);
  return P->Store.addValue(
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
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *Ptr = P->Store.value(Pointer);
  llvm::Value *Cmp = P->Store.value(Compare);
  llvm::Value *NewV = P->Store.value(NewValue);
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
  return P->Store.addValue(Result);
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
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *Ptr = P->Store.value(Pointer);
  llvm::Value *Operand = P->Store.value(Value);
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
  return P->Store.addValue(Result);
}

Handle Builder::extractElement(Handle BlockHandle, Handle Vector,
                               Handle Index) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *Vec = P->Store.value(Vector);
  llvm::Value *Idx = P->Store.value(Index);
  if (!Block || !Vec || !Idx) {
    P->setError("invalid extractelement operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->Store.addValue(Builder.CreateExtractElement(Vec, Idx));
}

Handle Builder::insertElement(Handle BlockHandle, Handle Vector, Handle Value,
                              Handle Index) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *Vec = P->Store.value(Vector);
  llvm::Value *Val = P->Store.value(Value);
  llvm::Value *Idx = P->Store.value(Index);
  if (!Block || !Vec || !Val || !Idx) {
    P->setError("invalid insertelement operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->Store.addValue(Builder.CreateInsertElement(Vec, Val, Idx));
}

Handle Builder::bitExtract(Handle BlockHandle, Handle TypeHandle, Handle Source,
                           Handle Offset) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Type *Type = P->Store.type(TypeHandle);
  llvm::Value *Value = P->Store.value(Source);
  llvm::Value *OffsetValue = P->Store.value(Offset);
  if (!Block || !Type || !Value || !OffsetValue) {
    P->setError("invalid bit extract operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->Store.addValue(Builder.CreateBitExtract(Type, Value, OffsetValue));
}

Handle Builder::bitInsert(Handle BlockHandle, Handle Base, Handle Value,
                          Handle Offset) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *BaseValue = P->Store.value(Base);
  llvm::Value *Inserted = P->Store.value(Value);
  llvm::Value *OffsetValue = P->Store.value(Offset);
  if (!Block || !BaseValue || !Inserted || !OffsetValue) {
    P->setError("invalid bit insert operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->Store.addValue(
      Builder.CreateBitInsert(BaseValue, Inserted, OffsetValue));
}

Handle Builder::shuffleVector(Handle BlockHandle, Handle First, Handle Second,
                              Handle Mask) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *A = P->Store.value(First);
  llvm::Value *B = P->Store.value(Second);
  llvm::Value *M = P->Store.value(Mask);
  if (!Block || !A || !B || !M) {
    P->setError("invalid shufflevector operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->Store.addValue(Builder.CreateShuffleVector(A, B, M));
}

Handle Builder::extractValue(Handle BlockHandle, Handle Aggregate,
                             unsigned Index) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *Value = P->Store.value(Aggregate);
  if (!Block || !Value) {
    P->setError("invalid extractvalue operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->Store.addValue(Builder.CreateExtractValue(Value, {Index}));
}

Handle Builder::insertValue(Handle BlockHandle, Handle Aggregate, Handle Value,
                            unsigned Index) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *Agg = P->Store.value(Aggregate);
  llvm::Value *Val = P->Store.value(Value);
  if (!Block || !Agg || !Val) {
    P->setError("invalid insertvalue operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->Store.addValue(Builder.CreateInsertValue(Agg, Val, {Index}));
}

Handle Builder::vaArg(Handle BlockHandle, Handle List, Handle TypeHandle) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *Value = P->Store.value(List);
  llvm::Type *Type = P->Store.type(TypeHandle);
  if (!Block || !Value || !Type) {
    P->setError("invalid va_arg operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->Store.addValue(Builder.CreateVAArg(Value, Type));
}

Handle Builder::landingPad(Handle BlockHandle, Handle TypeHandle,
                           Handle Personality, Handle Clause) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Type *Type = P->Store.type(TypeHandle);
  llvm::Value *PersonalityValue = P->Store.value(Personality);
  llvm::Value *ClauseValue = P->Store.value(Clause);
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
  return P->Store.addValue(Result);
}

Handle Builder::catchPad(Handle BlockHandle, Handle ParentHandle,
                         llvm::ArrayRef<Handle> Arguments) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *Parent = P->Store.value(ParentHandle);
  if (!Block || !Parent || !Parent->getType()->isTokenTy()) {
    P->setError("catchpad requires a token parent");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Value *, 8> Values;
  for (Handle Argument : Arguments) {
    llvm::Value *Value = P->Store.value(Argument);
    if (!Value) {
      P->setError("invalid catchpad argument");
      return InvalidHandle;
    }
    Values.push_back(Value);
  }
  llvm::IRBuilder<> Builder(Block);
  return P->Store.addValue(Builder.CreateCatchPad(Parent, Values));
}

Handle Builder::cleanupPad(Handle BlockHandle, Handle ParentHandle,
                           llvm::ArrayRef<Handle> Arguments) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *Parent = P->Store.value(ParentHandle);
  if (!Block || !Parent || !Parent->getType()->isTokenTy()) {
    P->setError("cleanuppad requires a token parent");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Value *, 8> Values;
  for (Handle Argument : Arguments) {
    llvm::Value *Value = P->Store.value(Argument);
    if (!Value) {
      P->setError("invalid cleanuppad argument");
      return InvalidHandle;
    }
    Values.push_back(Value);
  }
  llvm::IRBuilder<> Builder(Block);
  return P->Store.addValue(Builder.CreateCleanupPad(Parent, Values));
}

Handle Builder::catchSwitch(Handle BlockHandle, Handle ParentPad,
                            Handle DefaultPad,
                            llvm::ArrayRef<Handle> Handlers) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *Parent = P->Store.value(ParentPad);
  llvm::BasicBlock *DefaultDest = P->Store.block(DefaultPad);
  if (!Block || !Parent || !DefaultDest) {
    P->setError("invalid catchswitch operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  llvm::CatchSwitchInst *Result =
      Builder.CreateCatchSwitch(Parent, DefaultDest, Handlers.size());
  for (Handle Handler : Handlers) {
    llvm::BasicBlock *Dest = P->Store.block(Handler);
    if (!Dest) {
      P->setError("invalid catchswitch handler");
      return InvalidHandle;
    }
    Result->addHandler(Dest);
  }
  return P->Store.addValue(Result);
}

Handle Builder::catchRet(Handle BlockHandle, Handle CatchPadHandle,
                         Handle Target) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *Pad = P->Store.value(CatchPadHandle);
  llvm::BasicBlock *Dest = P->Store.block(Target);
  auto *CatchPadInst = llvm::dyn_cast_or_null<llvm::CatchPadInst>(Pad);
  if (!Block || !CatchPadInst || !Dest) {
    P->setError("invalid catchret operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->Store.addValue(Builder.CreateCatchRet(CatchPadInst, Dest));
}

Handle Builder::cleanupRet(Handle BlockHandle, Handle CleanupPadHandle,
                           Handle UnwindTarget) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *Pad = P->Store.value(CleanupPadHandle);
  llvm::BasicBlock *Dest =
      UnwindTarget == InvalidHandle ? nullptr : P->Store.block(UnwindTarget);
  auto *CleanupPadInst = llvm::dyn_cast_or_null<llvm::CleanupPadInst>(Pad);
  if (!Block || !CleanupPadInst) {
    P->setError("invalid cleanupret operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->Store.addValue(Builder.CreateCleanupRet(CleanupPadInst, Dest));
}

Handle Builder::freeze(Handle BlockHandle, Handle ValueHandle,
                       llvm::StringRef Name) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  llvm::Value *Value = P->Store.value(ValueHandle);
  if (!Block || !Value) {
    P->setError("invalid freeze operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> Builder(Block);
  return P->Store.addValue(Builder.CreateFreeze(Value, Name));
}

} // namespace pllvm::builder
