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

namespace pllvm::lowering {

/// Describes a type that has no direct DWARF equivalent. Passing null to a
/// subroutine type would mean void or the variadic marker, so unsupported
/// types keep the printed LLVM spelling instead.
static llvm::DIType *createUnspecifiedDebugType(llvm::DIBuilder &Builder,
                                                llvm::Type *Ty) {
  std::string Printed;
  llvm::raw_string_ostream Stream(Printed);
  Ty->print(Stream);
  return Builder.createUnspecifiedType(Stream.str());
}

llvm::DIType *Lowering::getDebugTypeFor(llvm::Type *Ty) {
  if (!DebugBuilder || !Ty)
    return nullptr;
  auto Found = DebugTypes.find(Ty);
  if (Found != DebugTypes.end())
    return Found->second;
  const llvm::DataLayout &Layout = Out->getDataLayout();
  llvm::DIType *Result = nullptr;
  if (Ty->isVoidTy()) {
    Result = nullptr;
  } else if (auto *Integer = llvm::dyn_cast<llvm::IntegerType>(Ty)) {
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
  } else if (auto *Array = llvm::dyn_cast<llvm::ArrayType>(Ty)) {
    // An array of scalable vectors has a scalable size that DWARF cannot
    // express, and an array of an opaque type is unsized.
    if (Ty->isSized()) {
      llvm::TypeSize Size = Layout.getTypeAllocSizeInBits(Ty);
      if (!Size.isScalable()) {
        if (llvm::DIType *Element = getDebugTypeFor(Array->getElementType())) {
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
  } else if (auto *Vector = llvm::dyn_cast<llvm::FixedVectorType>(Ty)) {
    if (llvm::DIType *Element = getDebugTypeFor(Vector->getElementType())) {
      llvm::Metadata *Subscripts[] = {
          DebugBuilder->getOrCreateSubrange(0, Vector->getNumElements())};
      Result = DebugBuilder->createVectorType(
          Layout.getTypeAllocSizeInBits(Ty).getFixedValue(),
          static_cast<uint32_t>(Layout.getABITypeAlign(Ty).value() * 8),
          Element, DebugBuilder->getOrCreateArray(Subscripts));
    }
    if (!Result)
      Result = createUnspecifiedDebugType(*DebugBuilder, Ty);
  } else if (auto *Struct = llvm::dyn_cast<llvm::StructType>(Ty)) {
    // pllvm does not describe struct members. Keep a declaration so a
    // debugger can name the type without inventing a layout.
    llvm::StringRef Name = Struct->hasName() ? Struct->getName() : "struct";
    llvm::TypeSize Size = Struct->isSized()
                              ? Layout.getTypeAllocSizeInBits(Struct)
                              : llvm::TypeSize::getFixed(0);
    if (!Size.isScalable())
      Result = DebugBuilder->createStructType(
          DebugFile, Name, DebugFile, 0, Size.getFixedValue(),
          Struct->isSized() ? static_cast<uint32_t>(
                                  Layout.getABITypeAlign(Struct).value() * 8)
                            : 0,
          llvm::DINode::FlagFwdDecl, nullptr, llvm::DINodeArray());
    else
      Result = DebugBuilder->createForwardDecl(
          llvm::dwarf::DW_TAG_structure_type, Name, DebugFile, DebugFile, 0);
  } else {
    Result = createUnspecifiedDebugType(*DebugBuilder, Ty);
  }
  DebugTypes[Ty] = Result;
  return Result;
}

llvm::DISubroutineType *
Lowering::getDebugSubroutineType(llvm::FunctionType *FunctionType) {
  llvm::SmallVector<llvm::Metadata *, 8> Types;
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
  auto *Invoke = llvm::dyn_cast<llvm::InvokeInst>(Lowered);
  auto *CallBr = llvm::dyn_cast<llvm::CallBrInst>(Lowered);
  if (!Invoke && !CallBr && Lowered->isTerminator())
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
  if (Invoke || CallBr) {
    // The result exists only on some outgoing edges. Record it at the start of
    // each destination once every block is available.
    llvm::SmallVector<llvm::BasicBlock *, 2> Blocks;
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
  llvm::Instruction *InsertBefore = Lowered->getNextNode();
  llvm::InsertPosition Position =
      InsertBefore ? llvm::InsertPosition(InsertBefore->getIterator())
                   : llvm::InsertPosition(Lowered->getParent());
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
                                      llvm::DISubprogram *Subprogram) {
  if (!DebugBuilder || Options.DebugLineTablesOnly || !Subprogram ||
      LlvmFn->empty())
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
                   Entry.getFirstNonPHIIt());
    DebugValues[Argument] = Variable;
  }
}

void Lowering::emitUseDebugInfo(llvm::Function *LlvmFn,
                                llvm::DISubprogram *Subprogram) {
  if (!DebugBuilder || Options.DebugLineTablesOnly || !Subprogram ||
      (DebugValues.empty() && PendingEdgeDebugValues.empty()))
    return;
  for (const PendingEdgeDebugValue &Pending : PendingEdgeDebugValues) {
    for (llvm::BasicBlock *Block : Pending.Blocks)
      insertDbgValue(Pending.Value, Pending.Variable,
                     DebugBuilder->createExpression(), Pending.Location,
                     llvm::InsertPosition(Block->getFirstNonPHIIt()));
    DebugValues[Pending.Value] = Pending.Variable;
  }
  PendingEdgeDebugValues.clear();
  const llvm::DILocation *Fallback = nullptr;
  for (llvm::BasicBlock &Block : *LlvmFn) {
    for (llvm::Instruction &Inst : Block) {
      // Debug records cannot precede a phi. Pad instructions and catchswitch
      // must stay first in their block, so leave them alone as well.
      if (llvm::isa<llvm::PHINode>(Inst) || Inst.isEHPad() ||
          llvm::isa<llvm::CatchSwitchInst>(Inst))
        continue;
      llvm::SmallDenseSet<const llvm::Value *, 4> Refreshed;
      for (llvm::Value *Operand : Inst.operands()) {
        auto Found = DebugValues.find(Operand);
        if (Found == DebugValues.end() || !Refreshed.insert(Operand).second)
          continue;
        const llvm::DILocation *Location = Inst.getDebugLoc().get();
        if (!Location) {
          if (!Fallback) {
            unsigned Line = Subprogram->getLine();
            if (Line == 0)
              Line = 1;
            Fallback = llvm::DILocation::get(Context, Line, 1, Subprogram);
          }
          Location = Fallback;
        }
        insertDbgValue(Operand, Found->second, DebugBuilder->createExpression(),
                       Location, llvm::InsertPosition(Inst.getIterator()));
      }
    }
  }
}

void Lowering::emitGlobalDebugInfo(const semir::Global &Global,
                                   llvm::GlobalVariable *Variable) {
  if (!DebugBuilder || Options.DebugLineTablesOnly || !CompileUnit ||
      Global.IsDeclaration || Variable->getName().empty())
    return;
  // An explicit attachment controls the debug entry for this global.
  for (const semir::MetadataAttachment &Attachment : Global.MetadataAttachments)
    if (Sem.Names.get(Attachment.Kind) == "dbg")
      return;
  llvm::DIType *Type = getDebugTypeFor(Variable->getValueType());
  if (!Type)
    return;
  // SemIR does not record a source location for globals, so anchor them at
  // the start of the compile unit's file instead of inventing a precise line.
  llvm::DIGlobalVariableExpression *Expression =
      DebugBuilder->createGlobalVariableExpression(
          CompileUnit, Variable->getName(), Variable->getName(), DebugFile,
          /*LineNo=*/1, Type, Variable->hasLocalLinkage(),
          /*isDefined=*/true, DebugBuilder->createExpression());
  Variable->addDebugInfo(Expression);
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
    DebugValues[Pending.Value] = Variable;
  }
  PendingDebugValues.clear();
}

} // namespace pllvm::lowering
