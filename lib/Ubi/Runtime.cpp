// SPDX-License-Identifier: Apache-2.0
#include "Runtime.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Alignment.h"

#include <cstdint>

namespace pllvm::ubi {

using namespace llvm;

static constexpr uint64_t AtexitCapacity = 64;

static Function *getDeclaration(Module &M, StringRef Name) {
  Function *F = M.getFunction(Name);
  return F && F->isDeclaration() ? F : nullptr;
}

static bool hasIntegerSize(Function &F, unsigned NmembIndex,
                           unsigned SizeIndex) {
  FunctionType *FT = F.getFunctionType();
  return NmembIndex < FT->getNumParams() && SizeIndex < FT->getNumParams() &&
         FT->getParamType(NmembIndex)->isIntegerTy() &&
         FT->getParamType(SizeIndex) == FT->getParamType(NmembIndex);
}

static bool hasPointerParams(Function &F,
                             std::initializer_list<unsigned> Indices) {
  FunctionType *FT = F.getFunctionType();
  for (unsigned I : Indices)
    if (I >= FT->getNumParams() || !FT->getParamType(I)->isPointerTy())
      return false;
  return true;
}

/// Builds an insertion sort definition. qsort is allowed to reorder equal
/// elements, so the simple stable implementation is sufficient and lets the
/// comparator run as guest code.
static void buildQsort(Function &F) {
  FunctionType *FT = F.getFunctionType();
  if (!FT->getReturnType()->isVoidTy() || FT->getNumParams() != 4 ||
      !hasPointerParams(F, {0, 3}) || !hasIntegerSize(F, 1, 2))
    return;

  LLVMContext &Ctx = F.getContext();
  IRBuilder<> B(*F.getParent());
  Value *Base = F.getArg(0);
  Value *Nmemb = F.getArg(1);
  Value *ElemSize = F.getArg(2);
  Value *Compar = F.getArg(3);
  Type *SizeTy = FT->getParamType(1);
  Type *PtrTy = Base->getType();

  BasicBlock *Entry = BasicBlock::Create(Ctx, "entry", &F);
  BasicBlock *Setup = BasicBlock::Create(Ctx, "setup", &F);
  BasicBlock *OuterCond = BasicBlock::Create(Ctx, "outer.cond", &F);
  BasicBlock *OuterBody = BasicBlock::Create(Ctx, "outer.body", &F);
  BasicBlock *InnerCond = BasicBlock::Create(Ctx, "inner.cond", &F);
  BasicBlock *InnerBody = BasicBlock::Create(Ctx, "inner.body", &F);
  BasicBlock *Shift = BasicBlock::Create(Ctx, "shift", &F);
  BasicBlock *Place = BasicBlock::Create(Ctx, "place", &F);
  BasicBlock *Done = BasicBlock::Create(Ctx, "done", &F);

  B.SetInsertPoint(Entry);
  Value *TooSmall = B.CreateICmpULT(Nmemb, ConstantInt::get(SizeTy, 2));
  Value *NoElements = B.CreateICmpEQ(ElemSize, ConstantInt::get(SizeTy, 0));
  B.CreateCondBr(B.CreateOr(TooSmall, NoElements), Done, Setup);

  B.SetInsertPoint(Setup);
  AllocaInst *Tmp = B.CreateAlloca(B.getInt8Ty(), ElemSize, "tmp");
  // qsort is element-type agnostic, so give the temporary the strongest
  // fundamental alignment a C object may require.
  Tmp->setAlignment(Align(64));
  Value *I = B.CreateAlloca(SizeTy, nullptr, "i");
  Value *J = B.CreateAlloca(SizeTy, nullptr, "j");
  B.CreateStore(ConstantInt::get(SizeTy, 1), I);
  B.CreateBr(OuterCond);

  B.SetInsertPoint(OuterCond);
  Value *IV = B.CreateLoad(SizeTy, I, "i");
  Value *OuterDone = B.CreateICmpUGE(IV, Nmemb);
  B.CreateCondBr(OuterDone, Done, OuterBody);

  B.SetInsertPoint(OuterBody);
  Value *ElemI =
      B.CreateInBoundsGEP(B.getInt8Ty(), Base, {B.CreateMul(IV, ElemSize)});
  B.CreateMemCpy(Tmp, Align(1), ElemI, Align(1), ElemSize);
  B.CreateStore(IV, J);
  B.CreateBr(InnerCond);

  B.SetInsertPoint(InnerCond);
  Value *JV = B.CreateLoad(SizeTy, J, "j");
  Value *InnerDone = B.CreateICmpEQ(JV, ConstantInt::get(SizeTy, 0));
  B.CreateCondBr(InnerDone, Place, InnerBody);

  B.SetInsertPoint(InnerBody);
  Value *JM1 = B.CreateSub(JV, ConstantInt::get(SizeTy, 1));
  Value *Prev =
      B.CreateInBoundsGEP(B.getInt8Ty(), Base, {B.CreateMul(JM1, ElemSize)});
  FunctionType *CmpTy =
      FunctionType::get(B.getInt32Ty(), {PtrTy, PtrTy}, /*isVarArg=*/false);
  Value *Cmp = B.CreateCall(CmpTy, Compar, {Prev, Tmp});
  Value *Move = B.CreateICmpSGT(Cmp, B.getInt32(0));
  B.CreateCondBr(Move, Shift, Place);

  B.SetInsertPoint(Shift);
  Value *Next =
      B.CreateInBoundsGEP(B.getInt8Ty(), Base, {B.CreateMul(JV, ElemSize)});
  B.CreateMemCpy(Next, Align(1), Prev, Align(1), ElemSize);
  B.CreateStore(JM1, J);
  B.CreateBr(InnerCond);

  B.SetInsertPoint(Place);
  Value *Dest =
      B.CreateInBoundsGEP(B.getInt8Ty(), Base, {B.CreateMul(JV, ElemSize)});
  B.CreateMemCpy(Dest, Align(1), Tmp, Align(1), ElemSize);
  B.CreateStore(B.CreateAdd(IV, ConstantInt::get(SizeTy, 1)), I);
  B.CreateBr(OuterCond);

  B.SetInsertPoint(Done);
  B.CreateRetVoid();
}

static void buildBsearch(Function &F) {
  FunctionType *FT = F.getFunctionType();
  if (!FT->getReturnType()->isPointerTy() || FT->getNumParams() != 5 ||
      !hasPointerParams(F, {0, 1, 4}) || !hasIntegerSize(F, 2, 3))
    return;

  LLVMContext &Ctx = F.getContext();
  IRBuilder<> B(*F.getParent());
  Value *Key = F.getArg(0);
  Value *Base = F.getArg(1);
  Value *Nmemb = F.getArg(2);
  Value *ElemSize = F.getArg(3);
  Value *Compar = F.getArg(4);
  Type *SizeTy = FT->getParamType(2);
  Type *PtrTy = Base->getType();

  BasicBlock *Entry = BasicBlock::Create(Ctx, "entry", &F);
  BasicBlock *Loop = BasicBlock::Create(Ctx, "loop", &F);
  BasicBlock *Body = BasicBlock::Create(Ctx, "body", &F);
  BasicBlock *Found = BasicBlock::Create(Ctx, "found", &F);
  BasicBlock *Less = BasicBlock::Create(Ctx, "less", &F);
  BasicBlock *Greater = BasicBlock::Create(Ctx, "greater", &F);
  BasicBlock *NotFound = BasicBlock::Create(Ctx, "not.found", &F);

  B.SetInsertPoint(Entry);
  Value *Low = B.CreateAlloca(SizeTy, nullptr, "low");
  Value *High = B.CreateAlloca(SizeTy, nullptr, "high");
  B.CreateStore(ConstantInt::get(SizeTy, 0), Low);
  B.CreateStore(Nmemb, High);
  B.CreateBr(Loop);

  B.SetInsertPoint(Loop);
  Value *LowV = B.CreateLoad(SizeTy, Low, "low");
  Value *HighV = B.CreateLoad(SizeTy, High, "high");
  Value *Empty = B.CreateICmpUGE(LowV, HighV);
  B.CreateCondBr(Empty, NotFound, Body);

  B.SetInsertPoint(Body);
  Value *Half =
      B.CreateUDiv(B.CreateSub(HighV, LowV), ConstantInt::get(SizeTy, 2));
  Value *Mid = B.CreateAdd(LowV, Half);
  Value *Elem =
      B.CreateInBoundsGEP(B.getInt8Ty(), Base, {B.CreateMul(Mid, ElemSize)});
  FunctionType *CmpTy =
      FunctionType::get(B.getInt32Ty(), {PtrTy, PtrTy}, /*isVarArg=*/false);
  Value *Cmp = B.CreateCall(CmpTy, Compar, {Key, Elem});
  Value *Equal = B.CreateICmpEQ(Cmp, B.getInt32(0));
  BasicBlock *CheckLess = BasicBlock::Create(Ctx, "check.less", &F);
  B.CreateCondBr(Equal, Found, CheckLess);

  B.SetInsertPoint(CheckLess);
  Value *IsLess = B.CreateICmpSLT(Cmp, B.getInt32(0));
  B.CreateCondBr(IsLess, Less, Greater);

  B.SetInsertPoint(Found);
  B.CreateRet(Elem);

  B.SetInsertPoint(Less);
  B.CreateStore(Mid, High);
  B.CreateBr(Loop);

  B.SetInsertPoint(Greater);
  B.CreateStore(B.CreateAdd(Mid, ConstantInt::get(SizeTy, 1)), Low);
  B.CreateBr(Loop);

  B.SetInsertPoint(NotFound);
  B.CreateRet(ConstantPointerNull::get(cast<PointerType>(FT->getReturnType())));
}

static void redirectExitCalls(Module &M, Function &Exit, Function &Wrapper) {
  SmallVector<CallBase *, 8> Calls;
  for (Function &F : M) {
    if (&F == &Wrapper)
      continue;
    for (BasicBlock &BB : F)
      for (Instruction &I : BB)
        if (auto *CB = dyn_cast<CallBase>(&I))
          if (CB->getCalledFunction() == &Exit)
            Calls.push_back(CB);
  }
  for (CallBase *CB : Calls)
    CB->setCalledFunction(&Wrapper);
}

static void buildAtexit(Module &M, Function &Atexit, Function &Entry) {
  FunctionType *FT = Atexit.getFunctionType();
  if (!FT->getReturnType()->isIntegerTy(32) || FT->getNumParams() != 1 ||
      !FT->getParamType(0)->isPointerTy())
    return;

  LLVMContext &Ctx = M.getContext();
  IRBuilder<> B(M);
  Type *PtrTy = FT->getParamType(0);
  auto *ArrayTy = ArrayType::get(PtrTy, AtexitCapacity);

  if (M.getNamedGlobal("__pllvm_atexit_handlers") ||
      M.getNamedGlobal("__pllvm_atexit_count") ||
      M.getNamedGlobal("__pllvm_atexit_running") ||
      M.getFunction("__pllvm_atexit_run") || M.getFunction("__pllvm_exit"))
    return;

  auto *Handlers = new GlobalVariable(
      M, ArrayTy, /*isConstant=*/false, GlobalValue::InternalLinkage,
      ConstantAggregateZero::get(ArrayTy), "__pllvm_atexit_handlers");
  auto *Count = new GlobalVariable(M, B.getInt32Ty(), /*isConstant=*/false,
                                   GlobalValue::InternalLinkage, B.getInt32(0),
                                   "__pllvm_atexit_count");
  auto *Running = new GlobalVariable(
      M, B.getInt1Ty(), /*isConstant=*/false, GlobalValue::InternalLinkage,
      ConstantInt::getFalse(Ctx), "__pllvm_atexit_running");

  BasicBlock *RegisterEntry = BasicBlock::Create(Ctx, "entry", &Atexit);
  BasicBlock *Store = BasicBlock::Create(Ctx, "store", &Atexit);
  BasicBlock *Full = BasicBlock::Create(Ctx, "full", &Atexit);
  B.SetInsertPoint(RegisterEntry);
  Value *OldCount = B.CreateLoad(B.getInt32Ty(), Count, "count");
  Value *IsFull = B.CreateICmpUGE(OldCount, B.getInt32(AtexitCapacity));
  B.CreateCondBr(IsFull, Full, Store);

  B.SetInsertPoint(Store);
  Value *Slot =
      B.CreateInBoundsGEP(ArrayTy, Handlers, {B.getInt32(0), OldCount});
  B.CreateStore(Atexit.getArg(0), Slot);
  B.CreateStore(B.CreateAdd(OldCount, B.getInt32(1)), Count);
  B.CreateRet(B.getInt32(0));

  B.SetInsertPoint(Full);
  B.CreateRet(B.getInt32(-1));

  auto *Run =
      Function::Create(FunctionType::get(B.getVoidTy(), false),
                       GlobalValue::InternalLinkage, "__pllvm_atexit_run", M);
  BasicBlock *RunEntry = BasicBlock::Create(Ctx, "entry", Run);
  BasicBlock *RunLoop = BasicBlock::Create(Ctx, "loop", Run);
  BasicBlock *RunFinish = BasicBlock::Create(Ctx, "finish", Run);
  BasicBlock *RunCall = BasicBlock::Create(Ctx, "call", Run);
  BasicBlock *RunReturn = BasicBlock::Create(Ctx, "return", Run);

  B.SetInsertPoint(RunEntry);
  Value *AlreadyRunning = B.CreateLoad(B.getInt1Ty(), Running, "running");
  B.CreateCondBr(AlreadyRunning, RunReturn, RunLoop);

  B.SetInsertPoint(RunLoop);
  Value *Remaining = B.CreateLoad(B.getInt32Ty(), Count, "count");
  Value *NoneLeft = B.CreateICmpEQ(Remaining, B.getInt32(0));
  B.CreateCondBr(NoneLeft, RunFinish, RunCall);

  B.SetInsertPoint(RunCall);
  Value *Index = B.CreateSub(Remaining, B.getInt32(1));
  Value *HandlerSlot =
      B.CreateInBoundsGEP(ArrayTy, Handlers, {B.getInt32(0), Index});
  Value *Handler = B.CreateLoad(PtrTy, HandlerSlot, "handler");
  B.CreateStore(ConstantPointerNull::get(cast<PointerType>(PtrTy)),
                HandlerSlot);
  B.CreateStore(Index, Count);
  Value *NoHandler = B.CreateICmpEQ(
      Handler, ConstantPointerNull::get(cast<PointerType>(PtrTy)));
  BasicBlock *CallHandler = BasicBlock::Create(Ctx, "call.handler", Run);
  B.CreateCondBr(NoHandler, RunLoop, CallHandler);

  B.SetInsertPoint(CallHandler);
  B.CreateCall(FunctionType::get(B.getVoidTy(), false), Handler);
  B.CreateBr(RunLoop);

  B.SetInsertPoint(RunFinish);
  B.CreateStore(ConstantInt::getFalse(Ctx), Running);
  B.CreateBr(RunReturn);

  B.SetInsertPoint(RunReturn);
  B.CreateRetVoid();

  // Atexit handlers run before exit() reports the process status.
  Function *Exit = getDeclaration(M, "exit");
  if (Exit && Exit->getFunctionType() ==
                  FunctionType::get(B.getVoidTy(), {B.getInt32Ty()}, false)) {
    auto *Wrapper =
        Function::Create(Exit->getFunctionType(), GlobalValue::InternalLinkage,
                         "__pllvm_exit", M);
    BasicBlock *ExitEntry = BasicBlock::Create(Ctx, "entry", Wrapper);
    B.SetInsertPoint(ExitEntry);
    B.CreateCall(Run);
    B.CreateCall(Exit, {Wrapper->getArg(0)});
    B.CreateRetVoid();
    redirectExitCalls(M, *Exit, *Wrapper);
  }

  // A normal return from the entry function also runs atexit handlers.
  SmallVector<ReturnInst *, 8> Returns;
  for (BasicBlock &BB : Entry)
    if (auto *RI = dyn_cast<ReturnInst>(BB.getTerminator()))
      Returns.push_back(RI);
  for (ReturnInst *RI : Returns) {
    B.SetInsertPoint(RI);
    B.CreateCall(Run);
  }
}

void installRuntime(Module &M, Function &Entry) {
  if (Function *Qsort = getDeclaration(M, "qsort");
      Qsort && !Qsort->use_empty())
    buildQsort(*Qsort);

  if (Function *Bsearch = getDeclaration(M, "bsearch");
      Bsearch && !Bsearch->use_empty())
    buildBsearch(*Bsearch);

  if (Function *Atexit = getDeclaration(M, "atexit");
      Atexit && !Atexit->use_empty())
    buildAtexit(M, *Atexit, Entry);
}

} // namespace pllvm::ubi
