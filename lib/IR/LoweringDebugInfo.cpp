// SPDX-License-Identifier: Apache-2.0
#include "LoweringInternal.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/IR/DIBuilder.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"

#include <optional>
#include <string>

using namespace llvm;

namespace pllvm::lowering {

/// Describes a type that has no direct DWARF equivalent. Passing null to a
/// subroutine type would mean void or the variadic marker, so unsupported
/// types keep the printed LLVM spelling instead.
static DIType *createUnspecifiedDebugType(DIBuilder &Builder, llvm::Type *Ty) {
  std::string Printed;
  raw_string_ostream Stream(Printed);
  Ty->print(Stream);
  return Builder.createUnspecifiedType(Stream.str());
}

DIType *Lowering::getDebugTypeFor(llvm::Type *Ty) {
  if (!DebugBuilder || !Ty)
    return nullptr;
  auto Found = DebugTypes.find(Ty);
  if (Found != DebugTypes.end())
    return Found->second;
  const DataLayout &Layout = Out->getDataLayout();
  DIType *Result = nullptr;
  if (Ty->isVoidTy()) {
    Result = nullptr;
  } else if (auto *Integer = dyn_cast<llvm::IntegerType>(Ty)) {
    uint64_t Bits = Integer->getBitWidth();
    Result = DebugBuilder->createBasicType(("i" + Twine(Bits)).str(), Bits,
                                           Bits == 1 ? dwarf::DW_ATE_boolean
                                                     : dwarf::DW_ATE_signed);
  } else if (Ty->isHalfTy() || Ty->isBFloatTy() || Ty->isFloatTy() ||
             Ty->isDoubleTy() || Ty->isX86_FP80Ty() || Ty->isFP128Ty() ||
             Ty->isPPC_FP128Ty()) {
    StringRef Name = "float";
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
        dwarf::DW_ATE_float);
  } else if (auto *Pointer = dyn_cast<llvm::PointerType>(Ty)) {
    // LLVM IR has opaque pointers, so the pointee type is unknown. The size
    // and address space still describe the value accurately.
    unsigned AddressSpace = Pointer->getAddressSpace();
    std::optional<unsigned> DwarfAddressSpace;
    if (AddressSpace != 0)
      DwarfAddressSpace = AddressSpace;
    Result = DebugBuilder->createPointerType(
        nullptr, Layout.getPointerSizeInBits(AddressSpace),
        static_cast<uint32_t>(
            Layout.getPointerABIAlignment(AddressSpace).value() * 8),
        DwarfAddressSpace);
  } else if (auto *Array = dyn_cast<llvm::ArrayType>(Ty)) {
    // An array of scalable vectors has a scalable size that DWARF cannot
    // express, and an array of an opaque type is unsized.
    if (Ty->isSized()) {
      TypeSize Size = Layout.getTypeAllocSizeInBits(Ty);
      if (!Size.isScalable()) {
        if (DIType *Element = getDebugTypeFor(Array->getElementType())) {
          llvm::Metadata *Subscripts[] = {
              DebugBuilder->getOrCreateSubrange(0, Array->getNumElements())};
          Result = DebugBuilder->createArrayType(
              Size.getFixedValue(),
              static_cast<uint32_t>(Layout.getABITypeAlign(Ty).value() * 8),
              Element, DebugBuilder->getOrCreateArray(Subscripts));
        }
      }
    }
    if (!Result)
      Result = createUnspecifiedDebugType(*DebugBuilder, Ty);
  } else if (auto *Vector = dyn_cast<FixedVectorType>(Ty)) {
    if (DIType *Element = getDebugTypeFor(Vector->getElementType())) {
      llvm::Metadata *Subscripts[] = {
          DebugBuilder->getOrCreateSubrange(0, Vector->getNumElements())};
      Result = DebugBuilder->createVectorType(
          Layout.getTypeAllocSizeInBits(Ty).getFixedValue(),
          static_cast<uint32_t>(Layout.getABITypeAlign(Ty).value() * 8),
          Element, DebugBuilder->getOrCreateArray(Subscripts));
    }
    if (!Result)
      Result = createUnspecifiedDebugType(*DebugBuilder, Ty);
  } else if (auto *Struct = dyn_cast<llvm::StructType>(Ty)) {
    // pllvm does not describe struct members. Keep a declaration so a
    // debugger can name the type without inventing a layout.
    StringRef Name = Struct->hasName() ? Struct->getName() : "struct";
    TypeSize Size = Struct->isSized() ? Layout.getTypeAllocSizeInBits(Struct)
                                      : TypeSize::getFixed(0);
    if (!Size.isScalable())
      Result = DebugBuilder->createStructType(
          DebugFile, Name, DebugFile, 0, Size.getFixedValue(),
          Struct->isSized() ? static_cast<uint32_t>(
                                  Layout.getABITypeAlign(Struct).value() * 8)
                            : 0,
          DINode::FlagFwdDecl, nullptr, DINodeArray());
    else
      Result = DebugBuilder->createForwardDecl(dwarf::DW_TAG_structure_type,
                                               Name, DebugFile, DebugFile, 0);
  } else {
    Result = createUnspecifiedDebugType(*DebugBuilder, Ty);
  }
  DebugTypes[Ty] = Result;
  return Result;
}

DISubroutineType *Lowering::getDebugSubroutineType(FunctionType *FunctionType) {
  SmallVector<llvm::Metadata *, 8> Types;
  llvm::Type *ReturnType = FunctionType->getReturnType();
  Types.push_back(ReturnType->isVoidTy() ? nullptr
                                         : getDebugTypeFor(ReturnType));
  for (llvm::Type *Param : FunctionType->params())
    Types.push_back(getDebugTypeFor(Param));
  // A trailing null marks the start of the variadic arguments.
  if (FunctionType->isVarArg())
    Types.push_back(nullptr);
  return DebugBuilder->createSubroutineType(
      DebugBuilder->getOrCreateTypeArray(Types));
}

void Lowering::insertDbgValue(llvm::Value *Value, DILocalVariable *Variable,
                              DIExpression *Expression,
                              const DILocation *Location,
                              InsertPosition Position) {
#if LLVM_VERSION_MAJOR >= 24
  DebugBuilder->insertDbgValue(Value, Variable, Expression, Location, Position);
#else
  DebugBuilder->insertDbgValueIntrinsic(Value, Variable, Expression, Location,
                                        Position);
#endif
}

void Lowering::emitValueDebugInfo(StringRef Name, Instruction *Lowered,
                                  llvm::Value *Value, DISubprogram *Subprogram,
                                  unsigned Line, unsigned Column) {
  if (!DebugBuilder || Options.DebugLineTablesOnly || !Subprogram ||
      Name.empty() || !Value)
    return;
  auto *Invoke = dyn_cast<InvokeInst>(Lowered);
  auto *CallBr = dyn_cast<CallBrInst>(Lowered);
  if (!Invoke && !CallBr && Lowered->isTerminator())
    return;
  if (isa<PHINode>(Lowered)) {
    PendingDebugValues.push_back({Value, Subprogram, Name.str(), Line, Column});
    return;
  }
  llvm::Type *StorageType = Value->getType();
  if (!StorageType->isSized())
    return;
  bool Declare = false;
  if (auto *Alloca = dyn_cast<AllocaInst>(Lowered)) {
    StorageType = Alloca->getAllocatedType();
    Declare = true;
  }
  DIType *Type = getDebugTypeFor(StorageType);
  if (!Type)
    return;
  unsigned VarLine = Line ? Line : Subprogram->getLine();
  if (VarLine == 0)
    VarLine = 1;
  DILocalVariable *Variable = DebugBuilder->createAutoVariable(
      Subprogram, Name, DebugFile, VarLine, Type);
  DIExpression *Expression = DebugBuilder->createExpression();
  const DILocation *Location = Lowered->getDebugLoc().get();
  if (!Location)
    Location =
        DILocation::get(Context, VarLine, Column ? Column : 1, Subprogram);
  if (Invoke || CallBr) {
    // The result exists only on some outgoing edges. Record it at the start of
    // each destination once every block is available.
    SmallVector<BasicBlock *, 2> Blocks;
    if (Invoke) {
      Blocks.push_back(Invoke->getNormalDest());
    } else {
      Blocks.push_back(CallBr->getDefaultDest());
      for (unsigned I = 0, E = CallBr->getNumIndirectDests(); I != E; ++I)
        Blocks.push_back(CallBr->getIndirectDest(I));
    }
    PendingEdgeDebugValues.push_back(
        {Value, Variable, std::move(Blocks), Location});
    return;
  }
  Instruction *InsertBefore = Lowered->getNextNode();
  InsertPosition Position = InsertBefore
                                ? InsertPosition(InsertBefore->getIterator())
                                : InsertPosition(Lowered->getParent());
  if (Declare) {
    DebugBuilder->insertDeclare(Value, Variable, Expression, Location,
                                Position);
  } else {
    insertDbgValue(Value, Variable, Expression, Location, Position);
    // An alloca is the storage location itself, so it is not a value to
    // refresh at uses. Every other named value can be repeated on demand.
    DebugValues[Value] = Variable;
  }
}

void Lowering::emitParameterDebugInfo(semir::Function &Function,
                                      llvm::Function *LlvmFn,
                                      DISubprogram *Subprogram) {
  if (!DebugBuilder || Options.DebugLineTablesOnly || !Subprogram ||
      LlvmFn->empty())
    return;
  unsigned Line = Function.DebugLine ? Function.DebugLine : 1;
  BasicBlock &Entry = LlvmFn->getEntryBlock();
  // Insert from the last parameter so the records read in declaration order.
  size_t Count = std::min(Function.ParamNames.size(), LlvmFn->arg_size());
  for (size_t I = Count; I-- > 0;) {
    if (!Function.ParamNames[I].isValid())
      continue;
    StringRef Name = Sem.Names.get(Function.ParamNames[I]);
    if (Name.empty())
      continue;
    llvm::Argument *Argument = LlvmFn->getArg(I);
    DIType *Type = getDebugTypeFor(Argument->getType());
    if (!Type)
      continue;
    DILocalVariable *Variable = DebugBuilder->createParameterVariable(
        Subprogram, Name, static_cast<unsigned>(I + 1), DebugFile, Line, Type,
        true);
    insertDbgValue(Argument, Variable, DebugBuilder->createExpression(),
                   DILocation::get(Context, Line, 1, Subprogram),
                   Entry.getFirstNonPHIIt());
    DebugValues[Argument] = Variable;
  }
}

void Lowering::emitUseDebugInfo(llvm::Function *LlvmFn,
                                DISubprogram *Subprogram) {
  if (!DebugBuilder || Options.DebugLineTablesOnly || !Subprogram ||
      (DebugValues.empty() && PendingEdgeDebugValues.empty()))
    return;
  for (const PendingEdgeDebugValue &Pending : PendingEdgeDebugValues) {
    for (BasicBlock *Block : Pending.Blocks)
      insertDbgValue(Pending.Value, Pending.Variable,
                     DebugBuilder->createExpression(), Pending.Location,
                     InsertPosition(Block->getFirstNonPHIIt()));
    DebugValues[Pending.Value] = Pending.Variable;
  }
  PendingEdgeDebugValues.clear();
  const DILocation *Fallback = nullptr;
  for (BasicBlock &Block : *LlvmFn) {
    for (Instruction &Inst : Block) {
      // Debug records cannot precede a phi. Pad instructions and catchswitch
      // must stay first in their block, so leave them alone as well.
      if (isa<PHINode>(Inst) || Inst.isEHPad() || isa<CatchSwitchInst>(Inst))
        continue;
      SmallDenseSet<const llvm::Value *, 4> Refreshed;
      for (llvm::Value *Operand : Inst.operands()) {
        auto Found = DebugValues.find(Operand);
        if (Found == DebugValues.end() || !Refreshed.insert(Operand).second)
          continue;
        const DILocation *Location = Inst.getDebugLoc().get();
        if (!Location) {
          if (!Fallback) {
            unsigned Line = Subprogram->getLine();
            if (Line == 0)
              Line = 1;
            Fallback = DILocation::get(Context, Line, 1, Subprogram);
          }
          Location = Fallback;
        }
        insertDbgValue(Operand, Found->second, DebugBuilder->createExpression(),
                       Location, InsertPosition(Inst.getIterator()));
      }
    }
  }
}

void Lowering::emitGlobalDebugInfo(const semir::Global &Global,
                                   GlobalVariable *Variable) {
  if (!DebugBuilder || Options.DebugLineTablesOnly || !CompileUnit ||
      Global.IsDeclaration || Variable->getName().empty())
    return;
  // LLVM's special globals such as llvm.global_ctors and llvm.global_dtors are
  // consumed by the backend and have no object symbol. A debug reference to
  // them would leave an undefined symbol relocation in the object file.
  if (Variable->getName().starts_with("llvm."))
    return;
  // An explicit attachment controls the debug entry for this global.
  for (const semir::MetadataAttachment &Attachment : Global.MetadataAttachments)
    if (Sem.Names.get(Attachment.Kind) == "dbg")
      return;
  DIType *Type = getDebugTypeFor(Variable->getValueType());
  if (!Type)
    return;
  // SemIR does not record a source location for globals, so anchor them at
  // the start of the compile unit's file instead of inventing a precise line.
  DIGlobalVariableExpression *Expression =
      DebugBuilder->createGlobalVariableExpression(
          CompileUnit, Variable->getName(), Variable->getName(), DebugFile,
          /*LineNo=*/1, Type, Variable->hasLocalLinkage(),
          /*isDefined=*/true, DebugBuilder->createExpression());
  Variable->addDebugInfo(Expression);
}

void Lowering::flushPendingDebugValues(BasicBlock *Block) {
  if (PendingDebugValues.empty())
    return;
  InsertPosition Position = Block->getFirstNonPHIIt();
  for (const PendingDebugValue &Pending : PendingDebugValues) {
    if (!Pending.Value->getType()->isSized())
      continue;
    DIType *Type = getDebugTypeFor(Pending.Value->getType());
    if (!Type)
      continue;
    unsigned Line = Pending.Line ? Pending.Line : Pending.Subprogram->getLine();
    if (Line == 0)
      Line = 1;
    DILocalVariable *Variable = DebugBuilder->createAutoVariable(
        Pending.Subprogram, Pending.Name, DebugFile, Line, Type);
    const DILocation *Location = DILocation::get(
        Context, Line, Pending.Column ? Pending.Column : 1, Pending.Subprogram);
    insertDbgValue(Pending.Value, Variable, DebugBuilder->createExpression(),
                   Location, Position);
    DebugValues[Pending.Value] = Variable;
  }
  PendingDebugValues.clear();
}

} // namespace pllvm::lowering
