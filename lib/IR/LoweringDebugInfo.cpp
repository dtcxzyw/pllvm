// SPDX-License-Identifier: Apache-2.0
#include "LoweringInternal.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/IR/DIBuilder.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"

#include <string>

namespace pllvm::lowering {

llvm::DIType *Lowering::getDebugTypeFor(llvm::Type *Ty) {
  if (!DebugBuilder || !Ty)
    return nullptr;
  auto Found = DebugTypes.find(Ty);
  if (Found != DebugTypes.end())
    return Found->second;
  const llvm::DataLayout &Layout = Out->getDataLayout();
  llvm::DIType *Result = nullptr;
  if (auto *Integer = llvm::dyn_cast<llvm::IntegerType>(Ty)) {
    uint64_t Bits = Integer->getBitWidth();
    Result = DebugBuilder->createBasicType(
        ("i" + llvm::Twine(Bits)).str(), Bits,
        Bits == 1 ? llvm::dwarf::DW_ATE_boolean : llvm::dwarf::DW_ATE_signed);
  } else if (Ty->isHalfTy() || Ty->isBFloatTy() || Ty->isFloatTy() ||
             Ty->isDoubleTy() || Ty->isX86_FP80Ty() || Ty->isFP128Ty() ||
             Ty->isPPC_FP128Ty()) {
    llvm::StringRef Name = "float";
    if (Ty->isHalfTy())
      Name = "half";
    else if (Ty->isBFloatTy())
      Name = "bfloat";
    else if (Ty->isFloatTy())
      Name = "float";
    else if (Ty->isDoubleTy())
      Name = "double";
    else if (Ty->isX86_FP80Ty())
      Name = "x86_fp80";
    else if (Ty->isFP128Ty())
      Name = "fp128";
    else
      Name = "ppc_fp128";
    Result = DebugBuilder->createBasicType(
        Name, Ty->getPrimitiveSizeInBits().getFixedValue(),
        llvm::dwarf::DW_ATE_float);
  } else if (auto *Pointer = llvm::dyn_cast<llvm::PointerType>(Ty)) {
    Result = DebugBuilder->createBasicType(
        "ptr", Layout.getPointerSizeInBits(Pointer->getAddressSpace()),
        llvm::dwarf::DW_ATE_address);
  } else if (auto *Array = llvm::dyn_cast<llvm::ArrayType>(Ty)) {
    if (llvm::DIType *Element = getDebugTypeFor(Array->getElementType())) {
      llvm::Metadata *Subscripts[] = {
          DebugBuilder->getOrCreateSubrange(0, Array->getNumElements())};
      Result = DebugBuilder->createArrayType(
          Layout.getTypeAllocSizeInBits(Ty).getFixedValue(),
          static_cast<uint32_t>(Layout.getABITypeAlign(Ty).value() * 8),
          Element, DebugBuilder->getOrCreateArray(Subscripts));
    }
  } else if (auto *Vector = llvm::dyn_cast<llvm::FixedVectorType>(Ty)) {
    if (llvm::DIType *Element = getDebugTypeFor(Vector->getElementType())) {
      llvm::Metadata *Subscripts[] = {
          DebugBuilder->getOrCreateSubrange(0, Vector->getNumElements())};
      Result = DebugBuilder->createVectorType(
          Layout.getTypeAllocSizeInBits(Ty).getFixedValue(),
          static_cast<uint32_t>(Layout.getABITypeAlign(Ty).value() * 8),
          Element, DebugBuilder->getOrCreateArray(Subscripts));
    }
  } else if (auto *Struct = llvm::dyn_cast<llvm::StructType>(Ty)) {
    Result = DebugBuilder->createStructType(
        DebugFile, Struct->hasName() ? Struct->getName() : "struct", DebugFile,
        0, Layout.getTypeAllocSizeInBits(Ty).getFixedValue(),
        static_cast<uint32_t>(Layout.getABITypeAlign(Ty).value() * 8),
        llvm::DINode::FlagFwdDecl, nullptr, llvm::DINodeArray());
  } else {
    std::string Printed;
    llvm::raw_string_ostream Stream(Printed);
    Ty->print(Stream);
    Result = DebugBuilder->createUnspecifiedType(Stream.str());
  }
  DebugTypes[Ty] = Result;
  return Result;
}

void Lowering::insertDbgValue(llvm::Value *Value,
                              llvm::DILocalVariable *Variable,
                              llvm::DIExpression *Expression,
                              const llvm::DILocation *Location,
                              llvm::InsertPosition Position) {
#if LLVM_VERSION_MAJOR >= 24
  DebugBuilder->insertDbgValue(Value, Variable, Expression, Location, Position);
#else
  DebugBuilder->insertDbgValueIntrinsic(Value, Variable, Expression, Location,
                                        Position);
#endif
}

void Lowering::emitValueDebugInfo(llvm::StringRef Name,
                                  llvm::Instruction *Lowered,
                                  llvm::Value *Value,
                                  llvm::DISubprogram *Subprogram, unsigned Line,
                                  unsigned Column) {
  if (!DebugBuilder || Options.DebugLineTablesOnly || !Subprogram ||
      Name.empty() || !Value)
    return;
  if (Lowered->isTerminator())
    return;
  if (llvm::isa<llvm::PHINode>(Lowered)) {
    PendingDebugValues.push_back({Value, Subprogram, Name.str(), Line, Column});
    return;
  }
  llvm::Type *StorageType = Value->getType();
  if (!StorageType->isSized())
    return;
  bool Declare = false;
  if (auto *Alloca = llvm::dyn_cast<llvm::AllocaInst>(Lowered)) {
    StorageType = Alloca->getAllocatedType();
    Declare = true;
  }
  llvm::DIType *Type = getDebugTypeFor(StorageType);
  if (!Type)
    return;
  unsigned VarLine = Line ? Line : Subprogram->getLine();
  if (VarLine == 0)
    VarLine = 1;
  llvm::DILocalVariable *Variable = DebugBuilder->createAutoVariable(
      Subprogram, Name, DebugFile, VarLine, Type);
  llvm::DIExpression *Expression = DebugBuilder->createExpression();
  const llvm::DILocation *Location = Lowered->getDebugLoc().get();
  if (!Location)
    Location = llvm::DILocation::get(Context, VarLine, Column ? Column : 1,
                                     Subprogram);
  llvm::Instruction *InsertBefore = Lowered->getNextNode();
  llvm::InsertPosition Position =
      InsertBefore ? llvm::InsertPosition(InsertBefore->getIterator())
                   : llvm::InsertPosition(Lowered->getParent());
  if (Declare)
    DebugBuilder->insertDeclare(Value, Variable, Expression, Location,
                                Position);
  else
    insertDbgValue(Value, Variable, Expression, Location, Position);
}

void Lowering::emitParameterDebugInfo(semir::Function &Function,
                                      llvm::Function *LlvmFn,
                                      llvm::DISubprogram *Subprogram) {
  if (!DebugBuilder || Options.DebugLineTablesOnly || !Subprogram)
    return;
  unsigned Line = Function.DebugLine ? Function.DebugLine : 1;
  llvm::BasicBlock &Entry = LlvmFn->getEntryBlock();
  // Insert from the last parameter so the records read in declaration order.
  size_t Count = std::min(Function.ParamNames.size(), LlvmFn->arg_size());
  for (size_t I = Count; I-- > 0;) {
    if (!Function.ParamNames[I].isValid())
      continue;
    llvm::StringRef Name = Sem.Names.get(Function.ParamNames[I]);
    if (Name.empty())
      continue;
    llvm::Argument *Argument = LlvmFn->getArg(I);
    llvm::DIType *Type = getDebugTypeFor(Argument->getType());
    if (!Type)
      continue;
    llvm::DILocalVariable *Variable = DebugBuilder->createParameterVariable(
        Subprogram, Name, static_cast<unsigned>(I + 1), DebugFile, Line, Type,
        true);
    insertDbgValue(Argument, Variable, DebugBuilder->createExpression(),
                   llvm::DILocation::get(Context, Line, 1, Subprogram),
                   Entry.begin());
  }
}

void Lowering::flushPendingDebugValues(llvm::BasicBlock *Block) {
  if (PendingDebugValues.empty())
    return;
  llvm::InsertPosition Position = Block->getFirstNonPHIIt();
  for (const PendingDebugValue &Pending : PendingDebugValues) {
    if (!Pending.Value->getType()->isSized())
      continue;
    llvm::DIType *Type = getDebugTypeFor(Pending.Value->getType());
    if (!Type)
      continue;
    unsigned Line = Pending.Line ? Pending.Line : Pending.Subprogram->getLine();
    if (Line == 0)
      Line = 1;
    llvm::DILocalVariable *Variable = DebugBuilder->createAutoVariable(
        Pending.Subprogram, Pending.Name, DebugFile, Line, Type);
    const llvm::DILocation *Location = llvm::DILocation::get(
        Context, Line, Pending.Column ? Pending.Column : 1, Pending.Subprogram);
    insertDbgValue(Pending.Value, Variable, DebugBuilder->createExpression(),
                   Location, Position);
  }
  PendingDebugValues.clear();
}

} // namespace pllvm::lowering
