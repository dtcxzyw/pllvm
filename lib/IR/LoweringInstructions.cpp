// SPDX-License-Identifier: Apache-2.0
#include "LoweringInternal.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DIBuilder.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/NoFolder.h"
#include "llvm/Support/Error.h"

namespace pllvm::lowering {

/// Returns true for the opcodes whose created instruction reads the
/// IRBuilder's fast-math flags: the floating-point arithmetic, comparison,
/// conversion, phi, and select instructions, which are LLVM float-math
/// operators.
static bool usesFastMath(semir::Opcode Opcode) {
  switch (Opcode) {
  case semir::Opcode::FAdd:
  case semir::Opcode::FSub:
  case semir::Opcode::FMul:
  case semir::Opcode::FDiv:
  case semir::Opcode::FRem:
  case semir::Opcode::FNeg:
  case semir::Opcode::FCmp:
  case semir::Opcode::FPTrunc:
  case semir::Opcode::FPExt:
  case semir::Opcode::UIToFP:
  case semir::Opcode::SIToFP:
  case semir::Opcode::Phi:
  case semir::Opcode::Select:
    return true;
  default:
    return false;
  }
}

/// Returns true for the opcodes that inherit the compiler-level fast-math
/// default.  File and function defaults are applied by the parser to the same
/// set, so conversions, `phi`, and `select` never inherit a default: their
/// fast-math flags are only written at the instruction or call site.
static bool usesDefaultFastMath(semir::Opcode Opcode) {
  switch (Opcode) {
  case semir::Opcode::FAdd:
  case semir::Opcode::FSub:
  case semir::Opcode::FMul:
  case semir::Opcode::FDiv:
  case semir::Opcode::FRem:
  case semir::Opcode::FNeg:
  case semir::Opcode::FCmp:
    return true;
  default:
    return false;
  }
}

template <typename BuilderT>
llvm::Value *
Lowering::lowerInstructionImpl(semir::InstId InstId, BuilderT &Builder,
                               semir::Function &Function, bool Reachable) {
  const semir::Inst &Inst = Sem.Insts.get(InstId);
  llvm::ArrayRef<semir::ValueId> Operands = Sem.Insts.getOperands(InstId);
  llvm::SmallVector<llvm::Value *, 8> Values;
  for (semir::ValueId Operand : Operands) {
    // Nearly every operand is a value that was already lowered, so check the
    // value table inline before calling the out-of-line resolver.
    uint32_t OperandIndex = Operand.getRawEncoding();
    llvm::Value *OperandValue = OperandIndex < this->Values.size()
                                    ? this->Values[OperandIndex]
                                    : nullptr;
    if (!OperandValue)
      OperandValue = getValue(Operand);
    if (!OperandValue && !Reachable && Inst.Kind != semir::Opcode::Phi) {
      // Dominance is only required in reachable blocks. Values defined by
      // other unreachable blocks may never be lowered, so use undef here.
      if (llvm::Type *OperandType = getType(Sem.Values.get(Operand).Type))
        OperandValue = llvm::UndefValue::get(OperandType);
    }
    Values.push_back(OperandValue);
  }
  const semir::InstExtra &Extra = Sem.Insts.getExtra(InstId);
  // A reachable instruction must have every operand lowered already, except
  // for a phi incoming value, which is patched after the whole function is
  // lowered. Passing a null value to the IRBuilder would crash, so report a
  // malformed SemIR instead.
  bool IsDebugRecord = Inst.Kind == semir::Opcode::DbgValue ||
                       Inst.Kind == semir::Opcode::DbgDeclare ||
                       Inst.Kind == semir::Opcode::DbgLabel;
  if (Reachable && Inst.Kind != semir::Opcode::Phi && !IsDebugRecord) {
    for (llvm::Value *OperandValue : Values) {
      if (!OperandValue) {
        setPendingError(llvm::createStringError(
            llvm::inconvertibleErrorCode(),
            "instruction '" + llvm::Twine(semir::getOpcodeName(Inst.Kind)) +
                "' has an operand that was not lowered"));
        return nullptr;
      }
    }
  }
  // The builder's fast-math flags are only read when a floating-point
  // instruction or a call is created. Calls must see the call-site flags (with
  // no defaults), and every other instruction never observes the flags, so
  // skip computing them there.
  if (Inst.Kind == semir::Opcode::Call || Inst.Kind == semir::Opcode::Invoke ||
      Inst.Kind == semir::Opcode::CallBr)
    Builder.setFastMathFlags(
        getFastMath(InstId, Function, /*AllowDefaults=*/false));
  else if (usesFastMath(Inst.Kind))
    Builder.setFastMathFlags(
        getFastMath(InstId, Function, usesDefaultFastMath(Inst.Kind)));
  llvm::Type *Type = getCachedType(Inst.Type);
  if (PendingError)
    return nullptr;

  auto Require = [&](size_t Count) -> bool {
    if (Values.size() < Count) {
      setPendingError(llvm::createStringError(
          llvm::inconvertibleErrorCode(),
          "instruction '" + llvm::Twine(semir::getOpcodeName(Inst.Kind)) +
              "' is missing operands"));
      return false;
    }
    return true;
  };
  auto Malformed = [&](llvm::StringRef What) -> llvm::Value * {
    setPendingError(llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "instruction '" + llvm::Twine(semir::getOpcodeName(Inst.Kind)) +
            "': " + What));
    return nullptr;
  };
  auto BlockOperand = [&](size_t Index) -> llvm::BasicBlock * {
    if (Index >= Values.size())
      return nullptr;
    auto *Block = llvm::dyn_cast_or_null<llvm::BasicBlock>(Values[Index]);
    if (!Block) {
      Malformed("basic block operand is missing");
      return nullptr;
    }
    return Block;
  };

  switch (Inst.Kind) {
  case semir::Opcode::Ret:
    if (Values.empty())
      return Builder.CreateRetVoid();
    return Builder.CreateRet(Values[0]);
  case semir::Opcode::Br:
    if (Extra.Extra0) {
      if (!Require(3))
        return nullptr;
      llvm::BasicBlock *TrueDest = BlockOperand(1);
      llvm::BasicBlock *FalseDest = BlockOperand(2);
      if (!TrueDest || !FalseDest)
        return nullptr;
      return Builder.CreateCondBr(Values[0], TrueDest, FalseDest);
    }
    if (!Require(1))
      return nullptr;
    if (llvm::BasicBlock *Dest = BlockOperand(0))
      return Builder.CreateBr(Dest);
    return nullptr;
  case semir::Opcode::Switch: {
    if (!Require(2))
      return nullptr;
    llvm::BasicBlock *DefaultDest = BlockOperand(1);
    if (!DefaultDest)
      return nullptr;
    llvm::SwitchInst *SwitchInst =
        Builder.CreateSwitch(Values[0], DefaultDest, Extra.Extra0);
    for (uint32_t I = 0; I != Extra.Extra0; ++I) {
      if (2 + I * 2 + 1 >= Values.size())
        break;
      auto *Case = llvm::dyn_cast_or_null<llvm::ConstantInt>(Values[2 + I * 2]);
      llvm::BasicBlock *CaseDest = BlockOperand(2 + I * 2 + 1);
      if (!Case)
        return Malformed("switch case value is not a constant integer");
      if (!CaseDest)
        return nullptr;
      SwitchInst->addCase(Case, CaseDest);
    }
    return SwitchInst;
  }
  case semir::Opcode::Unreachable:
    return Builder.CreateUnreachable();
  case semir::Opcode::IndirectBr: {
    if (Values.empty())
      return nullptr;
    llvm::IndirectBrInst *Branch = Builder.CreateIndirectBr(
        Values[0], static_cast<unsigned>(Values.size() - 1));
    for (size_t I = 1; I < Values.size(); ++I) {
      llvm::BasicBlock *Dest = BlockOperand(I);
      if (!Dest)
        return nullptr;
      Branch->addDestination(Dest);
    }
    return Branch;
  }
  case semir::Opcode::VAArg:
    if (!Require(1))
      return nullptr;
    return Builder.CreateVAArg(Values[0], Type);
  case semir::Opcode::CatchSwitch: {
    size_t Index = 0;
    llvm::Value *Parent =
        Extra.Extra0 ? Values[Index++] : llvm::ConstantTokenNone::get(Context);
    llvm::BasicBlock *Unwind = nullptr;
    if (Extra.Extra2)
      Unwind = BlockOperand(Index + Extra.Extra1);
    if (Extra.Extra2 && !Unwind)
      return nullptr;
    llvm::CatchSwitchInst *SwitchInst =
        Builder.CreateCatchSwitch(Parent, Unwind, Extra.Extra1);
    for (unsigned I = 0; I != Extra.Extra1; ++I) {
      llvm::BasicBlock *Handler = BlockOperand(Index + I);
      if (!Handler)
        return nullptr;
      SwitchInst->addHandler(Handler);
    }
    return SwitchInst;
  }
  case semir::Opcode::CatchPad:
  case semir::Opcode::CleanupPad: {
    size_t Index = 0;
    llvm::Value *Parent =
        Extra.Extra0 ? Values[Index++] : llvm::ConstantTokenNone::get(Context);
    llvm::SmallVector<llvm::Value *, 4> Arguments(Values.begin() + Index,
                                                  Values.end());
    if (Inst.Kind == semir::Opcode::CatchPad)
      return Builder.CreateCatchPad(Parent, Arguments);
    return Builder.CreateCleanupPad(Parent, Arguments);
  }
  case semir::Opcode::CatchRet: {
    if (!Require(2))
      return nullptr;
    auto *Pad = llvm::dyn_cast_or_null<llvm::CatchPadInst>(Values[0]);
    llvm::BasicBlock *Dest = BlockOperand(1);
    if (!Pad || !Dest)
      return Malformed("catchret operand is missing");
    return Builder.CreateCatchRet(Pad, Dest);
  }
  case semir::Opcode::CleanupRet: {
    if (Values.empty())
      return nullptr;
    auto *Pad = llvm::dyn_cast_or_null<llvm::CleanupPadInst>(Values[0]);
    if (!Pad)
      return Malformed("cleanupret operand is not a cleanuppad");
    llvm::BasicBlock *Unwind = nullptr;
    if (Extra.Extra0 && Values.size() > 1) {
      Unwind = BlockOperand(1);
      if (!Unwind)
        return nullptr;
    }
    return Builder.CreateCleanupRet(Pad, Unwind);
  }
  case semir::Opcode::LandingPad: {
    auto *StructType = llvm::dyn_cast<llvm::StructType>(getType(Inst.Type));
    if (!StructType)
      return nullptr;
    llvm::LandingPadInst *LandingPad =
        Builder.CreateLandingPad(StructType, Values.size());
    LandingPad->setCleanup(Extra.Extra0 != 0);
    for (llvm::Value *Clause : Values) {
      auto *ClauseConstant = llvm::dyn_cast_or_null<llvm::Constant>(Clause);
      if (!ClauseConstant)
        return Malformed("landingpad clause is not a constant");
      LandingPad->addClause(ClauseConstant);
    }
    return LandingPad;
  }
  case semir::Opcode::Resume:
    if (!Require(1))
      return nullptr;
    return Builder.CreateResume(Values[0]);
  case semir::Opcode::Add:
    return Builder.CreateAdd(Values[0], Values[1], "", (Inst.Flags & 1) != 0,
                             (Inst.Flags & 2) != 0);
  case semir::Opcode::Sub:
    return Builder.CreateSub(Values[0], Values[1], "", (Inst.Flags & 1) != 0,
                             (Inst.Flags & 2) != 0);
  case semir::Opcode::Mul:
    return Builder.CreateMul(Values[0], Values[1], "", (Inst.Flags & 1) != 0,
                             (Inst.Flags & 2) != 0);
  case semir::Opcode::UDiv:
    return Builder.CreateUDiv(Values[0], Values[1], "", (Inst.Flags & 4) != 0);
  case semir::Opcode::SDiv:
    return Builder.CreateSDiv(Values[0], Values[1], "", (Inst.Flags & 4) != 0);
  case semir::Opcode::URem:
    return Builder.CreateURem(Values[0], Values[1]);
  case semir::Opcode::SRem:
    return Builder.CreateSRem(Values[0], Values[1]);
  case semir::Opcode::Shl:
    return Builder.CreateShl(Values[0], Values[1], "", (Inst.Flags & 1) != 0,
                             (Inst.Flags & 2) != 0);
  case semir::Opcode::LShr:
    return Builder.CreateLShr(Values[0], Values[1], "", (Inst.Flags & 4) != 0);
  case semir::Opcode::AShr:
    return Builder.CreateAShr(Values[0], Values[1], "", (Inst.Flags & 4) != 0);
  case semir::Opcode::And:
    return Builder.CreateAnd(Values[0], Values[1]);
  case semir::Opcode::Or: {
    llvm::Value *Result = Builder.CreateOr(Values[0], Values[1]);
    if ((Inst.Flags & (1 << 11)) && llvm::isa<llvm::BinaryOperator>(Result))
      llvm::cast<llvm::PossiblyDisjointInst>(Result)->setIsDisjoint(true);
    return Result;
  }
  case semir::Opcode::Xor:
    return Builder.CreateXor(Values[0], Values[1]);
  case semir::Opcode::BitExtract:
#if LLVM_VERSION_MAJOR >= 24
    return Builder.CreateBitExtract(Type, Values[0], Values[1]);
#else
    setPendingError(llvm::createStringError(llvm::inconvertibleErrorCode(),
                                            "bitextract requires LLVM 24"));
    return nullptr;
#endif
  case semir::Opcode::BitInsert:
#if LLVM_VERSION_MAJOR >= 24
    return Builder.CreateBitInsert(Values[0], Values[1], Values[2]);
#else
    setPendingError(llvm::createStringError(llvm::inconvertibleErrorCode(),
                                            "bitinsert requires LLVM 24"));
    return nullptr;
#endif
  case semir::Opcode::FAdd: {
    return Builder.CreateFAdd(Values[0], Values[1]);
  }
  case semir::Opcode::FSub: {
    return Builder.CreateFSub(Values[0], Values[1]);
  }
  case semir::Opcode::FMul: {
    return Builder.CreateFMul(Values[0], Values[1]);
  }
  case semir::Opcode::FDiv: {
    return Builder.CreateFDiv(Values[0], Values[1]);
  }
  case semir::Opcode::FRem: {
    return Builder.CreateFRem(Values[0], Values[1]);
  }
  case semir::Opcode::FNeg: {
    return Builder.CreateFNeg(Values[0]);
  }
  case semir::Opcode::ICmp: {
    llvm::Value *Result =
        Builder.CreateICmp(static_cast<llvm::CmpInst::Predicate>(getPredicate(
                               semir::Opcode::ICmp, Extra.Predicate)),
                           Values[0], Values[1]);
    if ((Inst.Flags & (1 << 12)) && llvm::isa<llvm::ICmpInst>(Result))
      llvm::cast<llvm::ICmpInst>(Result)->setSameSign(true);
    return Result;
  }
  case semir::Opcode::FCmp: {
    return Builder.CreateFCmp(
        static_cast<llvm::CmpInst::Predicate>(
            getPredicate(semir::Opcode::FCmp, Extra.Predicate)),
        Values[0], Values[1]);
  }
  case semir::Opcode::Alloca: {
    llvm::Type *Allocated = getCachedType(semir::TypeId(Extra.Extra0));
    llvm::Value *Count = Values.empty() ? nullptr : Values[0];
    auto *PointerType = llvm::dyn_cast<llvm::PointerType>(getType(Inst.Type));
    unsigned AddressSpace = PointerType ? PointerType->getAddressSpace() : 0;
    llvm::AllocaInst *Alloca =
        Builder.CreateAlloca(Allocated, AddressSpace, Count);
    Alloca->setUsedWithInAlloca((Inst.Flags & (1u << 6)) != 0);
    Alloca->setSwiftError((Inst.Flags & (1u << 8)) != 0);
    if (Extra.Alignment)
      Alloca->setAlignment(llvm::Align(Extra.Alignment));
    return Alloca;
  }
  case semir::Opcode::Load: {
    if (!Require(1))
      return nullptr;
    llvm::LoadInst *Load = Builder.CreateLoad(Type, Values[0]);
    if (Extra.Alignment)
      Load->setAlignment(llvm::Align(Extra.Alignment));
    Load->setVolatile((Inst.Flags & 16) != 0);
#if LLVM_VERSION_MAJOR >= 24
    Load->setElementwise((Inst.Flags & semir::InstFlagElementwise) != 0);
#endif
    if (Inst.Flags & 32) {
      Load->setAtomic(getAtomicOrdering(Extra.Predicate));
      Load->setSyncScopeID(getSyncScope(Extra.Extra1));
    }
    return Load;
  }
  case semir::Opcode::Store: {
    if (!Require(2))
      return nullptr;
    llvm::StoreInst *Store = Builder.CreateStore(Values[0], Values[1]);
    if (Extra.Alignment)
      Store->setAlignment(llvm::Align(Extra.Alignment));
    Store->setVolatile((Inst.Flags & 16) != 0);
#if LLVM_VERSION_MAJOR >= 24
    Store->setElementwise((Inst.Flags & semir::InstFlagElementwise) != 0);
#endif
    if (Inst.Flags & 32) {
      Store->setAtomic(getAtomicOrdering(Extra.Predicate));
      Store->setSyncScopeID(getSyncScope(Extra.Extra1));
    }
    return Store;
  }
  case semir::Opcode::Fence:
    return Builder.CreateFence(getAtomicOrdering(Extra.Predicate),
                               getSyncScope(Extra.Extra1));
  case semir::Opcode::AtomicRMW: {
    if (!Require(2))
      return nullptr;
    auto Op = static_cast<llvm::AtomicRMWInst::BinOp>(Extra.Extra0);
    llvm::AtomicRMWInst *RMW = Builder.CreateAtomicRMW(
        Op, Values[0], Values[1],
        Extra.Alignment ? llvm::MaybeAlign(Extra.Alignment)
                        : llvm::MaybeAlign(),
        getAtomicOrdering(Extra.Predicate), getSyncScope(Extra.Extra1));
    RMW->setVolatile((Inst.Flags & 16) != 0);
    RMW->setElementwise((Inst.Flags & semir::InstFlagElementwise) != 0);
    return RMW;
  }
  case semir::Opcode::CmpXchg: {
    if (!Require(3))
      return nullptr;
    auto *Cmpxchg = Builder.CreateAtomicCmpXchg(
        Values[0], Values[1], Values[2],
        Extra.Alignment ? llvm::MaybeAlign(Extra.Alignment)
                        : llvm::MaybeAlign(),
        getAtomicOrdering(Extra.Predicate),
        getAtomicOrdering(static_cast<uint16_t>(Extra.Extra0)),
        getSyncScope(Extra.Extra2));
    Cmpxchg->setWeak(Extra.Extra1 != 0);
    Cmpxchg->setVolatile((Inst.Flags & 16) != 0);
    return Cmpxchg;
  }
  case semir::Opcode::GetElementPtr: {
    if (Values.empty())
      return nullptr;
    // The builder canonicalizes a multi-index GEP into a scaled GEP followed
    // by byte-offset GEPs, so the no-wrap flags must be present when the
    // instruction is created: setting them afterwards would leave the scaled
    // part, where wrapping is possible, without them.
    unsigned Raw = 0;
    if (Inst.Flags & 8)
      Raw |= 1 | 2;
    if (Inst.Flags & (1 << 9))
      Raw |= 2;
    if (Inst.Flags & 1)
      Raw |= 4;
    return Builder.CreateGEP(getCachedType(semir::TypeId(Extra.Extra0)),
                             Values[0],
                             llvm::ArrayRef<llvm::Value *>(Values).drop_front(),
                             "", llvm::GEPNoWrapFlags::fromRaw(Raw));
  }
  case semir::Opcode::Trunc:
    // Pass the flags to the builder: when the operand is constant, the cast
    // is folded and the result is not a `TruncInst`.
    return Builder.CreateTrunc(Values[0], Type, "", (Inst.Flags & 1) != 0,
                               (Inst.Flags & 2) != 0);
  case semir::Opcode::ZExt: {
    llvm::Value *Result = Builder.CreateZExt(Values[0], Type);
    if ((Inst.Flags & (1 << 10)) && llvm::isa<llvm::Instruction>(Result))
      llvm::cast<llvm::Instruction>(Result)->setNonNeg(true);
    return Result;
  }
  case semir::Opcode::SExt:
    return Builder.CreateSExt(Values[0], Type);
  case semir::Opcode::FPTrunc:
    return Builder.CreateFPTrunc(Values[0], Type);
  case semir::Opcode::FPExt:
    return Builder.CreateFPExt(Values[0], Type);
  case semir::Opcode::FPToUI:
    return Builder.CreateFPToUI(Values[0], Type);
  case semir::Opcode::FPToSI:
    return Builder.CreateFPToSI(Values[0], Type);
  case semir::Opcode::UIToFP:
    return Builder.CreateUIToFP(Values[0], Type, "",
                                (Inst.Flags & (1u << 10)) != 0);
  case semir::Opcode::SIToFP:
    return Builder.CreateSIToFP(Values[0], Type);
  case semir::Opcode::PtrToInt:
    return Builder.CreatePtrToInt(Values[0], Type);
  case semir::Opcode::PtrToAddr:
    return Builder.CreatePtrToAddr(Values[0]);
  case semir::Opcode::IntToPtr:
    return Builder.CreateIntToPtr(Values[0], Type);
  case semir::Opcode::BitCast:
    return Builder.CreateBitCast(Values[0], Type);
  case semir::Opcode::AddrSpaceCast:
    return Builder.CreateAddrSpaceCast(Values[0], Type);
  case semir::Opcode::Phi: {
    llvm::PHINode *Phi = Builder.CreatePHI(Type, Values.size() / 2);
    for (size_t I = 0; I + 1 < Values.size(); I += 2) {
      llvm::BasicBlock *IncomingBlock = BlockOperand(I + 1);
      if (!IncomingBlock)
        return nullptr;
      if (!Values[I]) {
        // The incoming value is defined by a block that has not been lowered
        // yet.  LLVM requires a real value here, so use undef and patch the
        // edge after the whole function has been lowered.
        unsigned IncomingIndex = Phi->getNumIncomingValues();
        Phi->addIncoming(llvm::UndefValue::get(Type), IncomingBlock);
        PendingPhiValues.push_back({Phi, IncomingIndex, Operands[I]});
      } else {
        Phi->addIncoming(Values[I], IncomingBlock);
      }
    }
    return Phi;
  }
  case semir::Opcode::Select:
    return Builder.CreateSelect(Values[0], Values[1], Values[2]);
  case semir::Opcode::Call:
  case semir::Opcode::Invoke:
  case semir::Opcode::CallBr: {
    if (Values.empty())
      return nullptr;
    llvm::Value *Callee = Values[0];
    if (Extra.CallAddressSpace != ~0u) {
      llvm::Type *TargetType =
          llvm::PointerType::get(Context, Extra.CallAddressSpace);
      if (Callee->getType() != TargetType)
        Callee = Builder.CreateAddrSpaceCast(Callee, TargetType);
    }
    // Use the function type written at the call site.  A direct callee may be
    // declared with a different signature, which LLVM permits through its
    // opaque pointer type.
    llvm::FunctionType *FunctionType =
        llvm::dyn_cast_or_null<llvm::FunctionType>(
            getType(semir::TypeId(Extra.Extra0)));
    if (!FunctionType) {
      if (auto *Fn = llvm::dyn_cast<llvm::Function>(Callee))
        FunctionType = Fn->getFunctionType();
    }
    if (!FunctionType) {
      setPendingError(llvm::createStringError(
          llvm::inconvertibleErrorCode(),
          "instruction '" + llvm::Twine(semir::getOpcodeName(Inst.Kind)) +
              "' has no function type"));
      return nullptr;
    }
    unsigned ArgumentCount = Extra.Extra1;
    if (Values.size() < 1 + ArgumentCount) {
      Malformed("call operand count is out of range");
      return nullptr;
    }
    llvm::ArrayRef<llvm::Value *> ArgumentValues(Values.data() + 1,
                                                 ArgumentCount);
    llvm::SmallVector<llvm::OperandBundleDef, 4> BundleDefs;
    for (const semir::OperandBundle &Bundle :
         Sem.Insts.getOperandBundles(InstId)) {
      llvm::SmallVector<llvm::Value *, 4> Inputs;
      for (semir::ValueId Input : Sem.Insts.getBundleInputs(Bundle)) {
        llvm::Value *InputValue = getValue(Input);
        if (!InputValue)
          return Malformed("operand bundle input was not lowered");
        Inputs.push_back(InputValue);
      }
      BundleDefs.emplace_back(Sem.Names.get(Bundle.Tag).str(), Inputs);
    }
    llvm::CallBase *Call = nullptr;
    if (Inst.Kind == semir::Opcode::Call) {
      Call =
          Builder.CreateCall(FunctionType, Callee, ArgumentValues, BundleDefs);
    } else if (Inst.Kind == semir::Opcode::Invoke) {
      if (Values.size() < 2 + ArgumentCount + 1) {
        Malformed("invoke destination operands are missing");
        return nullptr;
      }
      auto *Normal = BlockOperand(1 + ArgumentCount);
      auto *Unwind = BlockOperand(2 + ArgumentCount);
      if (!Normal || !Unwind)
        return nullptr;
      Call = Builder.CreateInvoke(FunctionType, Callee, Normal, Unwind,
                                  ArgumentValues, BundleDefs);
    } else {
      if (Values.size() < 2 + ArgumentCount) {
        Malformed("callbr destination operands are missing");
        return nullptr;
      }
      auto *DefaultDest = BlockOperand(1 + ArgumentCount);
      if (!DefaultDest)
        return nullptr;
      llvm::SmallVector<llvm::BasicBlock *, 4> IndirectDests;
      for (size_t I = 2 + ArgumentCount; I < Values.size(); ++I) {
        llvm::BasicBlock *Dest = BlockOperand(I);
        if (!Dest)
          return nullptr;
        IndirectDests.push_back(Dest);
      }
      Call = Builder.CreateCallBr(FunctionType, Callee, DefaultDest,
                                  IndirectDests, ArgumentValues, BundleDefs);
    }
    if (Extra.CallingConv != 0)
      Call->setCallingConv(
          static_cast<llvm::CallingConv::ID>(Extra.CallingConv));
    if (Inst.Kind == semir::Opcode::Call && Extra.TailCallKind != 0)
      llvm::cast<llvm::CallInst>(Call)->setTailCallKind(
          static_cast<llvm::CallInst::TailCallKind>(Extra.TailCallKind));
    if (llvm::isa<llvm::FPMathOperator>(Call))
      Call->setFastMathFlags(getFastMath(InstId, Function, false));
    if (auto *CalleeFunction = llvm::dyn_cast<llvm::Function>(Values[0])) {
      Call->setAttributes(CalleeFunction->getAttributes());
      Call->removeFnAttr(llvm::Attribute::Speculatable);
      Call->removeFnAttr(llvm::Attribute::AlwaysInline);
      Call->removeFnAttr(llvm::Attribute::NoInline);
      Call->removeFnAttr(llvm::Attribute::OptimizeNone);
    }
    auto IsPseudoAttribute = [&](semir::AttributeId Id) {
      return (getAttributeInfo(Id).Flags & AttributePseudo) != 0;
    };
    llvm::ArrayRef<semir::AttributeId> CallAttributes =
        Sem.Insts.getAttributes(InstId);
    bool SiteMayUnwind = false;
    for (semir::AttributeId Id : CallAttributes)
      SiteMayUnwind |= (getAttributeInfo(Id).Flags & AttributeMayUnwind) != 0;
    if (SiteMayUnwind || Inst.Kind == semir::Opcode::Invoke)
      Call->removeFnAttr(llvm::Attribute::NoUnwind);
    if (Options.DefaultNounwind && Inst.Kind == semir::Opcode::Call &&
        !SiteMayUnwind && !Call->hasFnAttr(llvm::Attribute::NoUnwind)) {
      if (auto *CalleeFunction = llvm::dyn_cast<llvm::Function>(Values[0])) {
        if (CalleeFunction->hasFnAttribute(llvm::Attribute::NoUnwind))
          Call->addFnAttr(llvm::Attribute::NoUnwind);
      } else {
        Call->addFnAttr(llvm::Attribute::NoUnwind);
      }
    }
    for (semir::AttributeId Id : CallAttributes) {
      if (IsPseudoAttribute(Id))
        continue;
      llvm::Attribute Attribute = getAttribute(Id);
      if (Attribute.isValid())
        Call->addFnAttr(Attribute);
    }
    for (semir::AttributeId Id : Sem.Insts.getReturnAttributes(InstId)) {
      if (IsPseudoAttribute(Id))
        continue;
      llvm::Attribute Attribute = getAttribute(Id);
      if (Attribute.isValid())
        Call->addRetAttr(Attribute);
    }
    for (size_t I = 0; I != ArgumentCount; ++I)
      for (semir::AttributeId Id : Sem.Insts.getArgumentAttributes(InstId, I)) {
        if (IsPseudoAttribute(Id))
          continue;
        llvm::Attribute Attribute = getAttribute(Id);
        if (Attribute.isValid())
          Call->addParamAttr(I, Attribute);
      }
    return Call;
  }
  case semir::Opcode::ExtractElement:
    return Builder.CreateExtractElement(Values[0], Values[1]);
  case semir::Opcode::InsertElement:
    return Builder.CreateInsertElement(Values[0], Values[1], Values[2]);
  case semir::Opcode::ShuffleVector:
    return Builder.CreateShuffleVector(Values[0], Values[1], Values[2]);
  case semir::Opcode::ExtractValue: {
    unsigned InlineIndex = Extra.Extra0;
    llvm::ArrayRef<unsigned> Indices = Sem.Insts.getIndices(InstId);
    if (Indices.empty())
      Indices = llvm::ArrayRef<unsigned>(&InlineIndex, 1);
    return Builder.CreateExtractValue(Values[0], Indices);
  }
  case semir::Opcode::InsertValue: {
    unsigned InlineIndex = Extra.Extra0;
    llvm::ArrayRef<unsigned> Indices = Sem.Insts.getIndices(InstId);
    if (Indices.empty())
      Indices = llvm::ArrayRef<unsigned>(&InlineIndex, 1);
    return Builder.CreateInsertValue(Values[0], Values[1], Indices);
  }
  case semir::Opcode::Freeze:
    return Builder.CreateFreeze(Values[0]);
  case semir::Opcode::DbgValue:
  case semir::Opcode::DbgDeclare:
  case semir::Opcode::DbgLabel: {
    if (!DebugBuilder)
      return nullptr;
    auto MetadataAt = [&](size_t Index) -> llvm::Metadata * {
      llvm::Value *MetadataValue = getValue(Operands[Index]);
      auto *Wrapper =
          llvm::dyn_cast_or_null<llvm::MetadataAsValue>(MetadataValue);
      return Wrapper ? Wrapper->getMetadata() : nullptr;
    };
    llvm::InsertPosition Position = Builder.GetInsertPoint();
    if (Inst.Kind == semir::Opcode::DbgLabel) {
      if (Operands.size() < 2)
        return nullptr;
      auto *Label = llvm::dyn_cast_or_null<llvm::DILabel>(MetadataAt(0));
      auto *Location = llvm::dyn_cast_or_null<llvm::DILocation>(MetadataAt(1));
      if (Label && Location)
        DebugBuilder->insertLabel(Label, Location, Position);
      return nullptr;
    }
    if (Operands.size() < 4)
      return nullptr;
    llvm::Value *Value = getValue(Operands[0]);
    auto *Variable =
        llvm::dyn_cast_or_null<llvm::DILocalVariable>(MetadataAt(1));
    auto *Expression =
        llvm::dyn_cast_or_null<llvm::DIExpression>(MetadataAt(2));
    auto *Location = llvm::dyn_cast_or_null<llvm::DILocation>(MetadataAt(3));
    if (!Value || !Variable || !Expression || !Location)
      return nullptr;
    if (Inst.Kind == semir::Opcode::DbgDeclare)
      DebugBuilder->insertDeclare(Value, Variable, Expression, Location,
                                  Position);
    else
      insertDbgValue(Value, Variable, Expression, Location, Position);
    return nullptr;
  }
  case semir::Opcode::DsoLocalEquivalent:
  case semir::Opcode::NoCFI:
  case semir::Opcode::PtrAuth:
    llvm_unreachable("constant-expression opcode cannot be an instruction");
  }
  llvm_unreachable("lowering does not support an accepted instruction");
}

/// Returns true when a metadata-carrying instruction of this opcode must be
/// built without folding. For these opcodes the IRBuilder creation path can
/// replace the instruction with a constant, which would drop its metadata
/// attachments.
static bool mayFoldWhenLowered(semir::Opcode Opcode) {
  switch (Opcode) {
  // Terminators, memory accesses, and other instructions whose builder
  // creation path always inserts a new instruction.
  case semir::Opcode::Ret:
  case semir::Opcode::Br:
  case semir::Opcode::Switch:
  case semir::Opcode::IndirectBr:
  case semir::Opcode::Unreachable:
  case semir::Opcode::Resume:
  case semir::Opcode::CatchSwitch:
  case semir::Opcode::CatchRet:
  case semir::Opcode::CleanupRet:
  case semir::Opcode::LandingPad:
  case semir::Opcode::Load:
  case semir::Opcode::Store:
  case semir::Opcode::Fence:
  case semir::Opcode::AtomicRMW:
  case semir::Opcode::CmpXchg:
  case semir::Opcode::Alloca:
  case semir::Opcode::VAArg:
  case semir::Opcode::Phi:
  case semir::Opcode::Freeze:
    return false;
  default:
    return true;
  }
}

llvm::Value *Lowering::lowerInstruction(semir::InstId InstId,
                                        llvm::IRBuilder<> &Builder,
                                        semir::Function &Function,
                                        bool Reachable) {
  // Constant folding would erase an instruction and its metadata attachments.
  // Build instructions that carry metadata without folding, matching LLVM IR.
  if (!Sem.Insts.getMetadataAttachments(InstId).empty() &&
      mayFoldWhenLowered(Sem.Insts.get(InstId).Kind)) {
#if LLVM_VERSION_MAJOR >= 24
    llvm::IRBuilder<llvm::NoFolder> NoFolderBuilder(Builder.GetInsertPoint());
#else
    llvm::IRBuilder<llvm::NoFolder> NoFolderBuilder(
        Builder.GetInsertBlock(), Builder.GetInsertPoint(), llvm::NoFolder());
#endif
    return lowerInstructionImpl(InstId, NoFolderBuilder, Function, Reachable);
  }
  return lowerInstructionImpl(InstId, Builder, Function, Reachable);
}

llvm::StringRef Lowering::getInstName(semir::InstId Id) {
  uint32_t Index = Id.getRawEncoding();
  if (Index >= Sem.InstNames.size())
    return {};
  semir::NameId Name = Sem.InstNames[Index];
  if (!Name.isValid())
    return {};
  return Sem.Names.get(Name);
}

} // namespace pllvm::lowering
