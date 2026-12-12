// SPDX-License-Identifier: Apache-2.0
#include "LoweringInternal.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/Twine.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/Support/Error.h"

using namespace llvm;

namespace pllvm::lowering {

void Lowering::lowerBlock(semir::Function &Function, semir::BlockId BlockId,
                          llvm::Function *LlvmFn, bool Reachable) {
  if (BlockId.getRawEncoding() >= Sem.Blocks.size()) {
    setPendingError(createStringError(inconvertibleErrorCode(),
                                      "block id " +
                                          Twine(BlockId.getRawEncoding()) +
                                          " is outside the block table"));
    return;
  }
  semir::Block &Block = Sem.Blocks.get(BlockId);
  BasicBlock *LlvmBlock = getBlock(BlockId);
  if (!LlvmBlock)
    return;
  IRBuilder<> Builder(LlvmBlock);
  // The subprogram of the enclosing function cannot change while its blocks
  // are lowered, so look it up once per block instead of per instruction.
  DISubprogram *Subprogram =
      DebugBuilder ? Subprograms.lookup(LlvmFn) : nullptr;
  // A debug record may name an instruction that appears later in the block.
  // Lower such a record after the block so the referenced value exists.
  SmallVector<semir::InstId, 2> DeferredDebugRecords;
  for (semir::InstId InstId : Block.Insts) {
    if (PendingError)
      return;
    if (InstId.getRawEncoding() >= Sem.Insts.size()) {
      setPendingError(
          createStringError(inconvertibleErrorCode(),
                            "instruction id " + Twine(InstId.getRawEncoding()) +
                                " is outside the instruction table"));
      return;
    }
    const semir::Inst &Inst = Sem.Insts.get(InstId);
    bool IsDebugRecord = Inst.Kind == semir::Opcode::DbgValue ||
                         Inst.Kind == semir::Opcode::DbgDeclare;
    if (IsDebugRecord) {
      ArrayRef<semir::ValueId> Operands = Sem.Insts.getOperands(InstId);
      if (!Operands.empty() && !getValue(Operands[0])) {
        DeferredDebugRecords.push_back(InstId);
        continue;
      }
    }
    llvm::Value *Value = lowerInstruction(InstId, Builder, Function, Reachable);
    if (Value) {
      if (auto *LoweredInstruction = dyn_cast<llvm::Instruction>(Value)) {
        LoweredInsts[LoweredInstruction] = InstId;
        if (DebugBuilder) {
          auto LocationIt = InstId.getRawEncoding() < Sem.InstDebugLocs.size()
                                ? Sem.InstDebugLocs[InstId.getRawEncoding()]
                                : semir::DebugLocation();
          if (InstId.getRawEncoding() < Sem.Insts.size()) {
            uint32_t DebugLocation = Sem.Insts.getExtra(InstId).DebugLocation;
            if (DebugLocation != ~0u) {
              if (auto *Location = dyn_cast_or_null<DILocation>(
                      getDebugNode(semir::DebugMetadataId(DebugLocation))))
                LoweredInstruction->setDebugLoc(Location);
            } else if (Subprogram) {
              unsigned Line = LocationIt.Line;
              if (Line == 0)
                Line = Subprogram->getLine();
              if (Line == 0)
                Line = 1;
              LoweredInstruction->setDebugLoc(DILocation::get(
                  Context, Line, LocationIt.Column ? LocationIt.Column : 1,
                  Subprogram));
            }
          }
          if (!Options.DebugLineTablesOnly) {
            StringRef Name = getInstName(InstId);
            if (!Name.empty()) {
              LoweredInstruction->setName(Name);
              if (!SuppressAutoDebugInfo) {
                unsigned Line = LocationIt.Line;
                unsigned Column = LocationIt.Column;
                if (Line == 0 && Subprogram)
                  Line = Subprogram->getLine();
                emitValueDebugInfo(Name, LoweredInstruction, Value, Subprogram,
                                   Line, Column);
              }
            }
          }
        }
        for (const semir::MetadataAttachment &Attachment :
             Sem.Insts.getMetadataAttachments(InstId)) {
          if (auto *Metadata =
                  dyn_cast_or_null<MDNode>(getMetadata(Attachment.ID)))
            LoweredInstruction->setMetadata(getMetadataKindID(Attachment.Kind),
                                            Metadata);
        }
      }
    }
    if (Value && Inst.Type.isValid() &&
        getTypeKind(Inst.Type) != semir::TypeKind::Void) {
      // Both the result value and any resolved forward-reference placeholders
      // point at this instruction, so update every alias.
      for (uint32_t Result = FirstResultValue[InstId.getRawEncoding()];
           Result != ~0u; Result = NextResultValue[Result])
        Values[Result] = Value;
    }
  }
  if (!DeferredDebugRecords.empty()) {
    // Records cannot trail a block, so anchor them before the terminator.
    IRBuilder<> TailBuilder(LlvmBlock);
    if (llvm::Instruction *Terminator = LlvmBlock->getTerminator())
      TailBuilder.SetInsertPoint(Terminator);
    for (semir::InstId InstId : DeferredDebugRecords)
      (void)lowerInstruction(InstId, TailBuilder, Function, Reachable);
  }
  flushPendingDebugValues(LlvmBlock);
}

void Lowering::orderBlocks(semir::Function &Function,
                           SmallVectorImpl<semir::BlockId> &Order,
                           DenseSet<uint32_t> &Unreachable) {
  Order.clear();
  Unreachable.clear();
  if (Function.Blocks.empty())
    return;
  for (semir::BlockId Block : Function.Blocks) {
    if (Block.getRawEncoding() >= Sem.Blocks.size()) {
      setPendingError(createStringError(inconvertibleErrorCode(),
                                        "block id " +
                                            Twine(Block.getRawEncoding()) +
                                            " is outside the block table"));
      return;
    }
  }

  // LLVM only requires definitions to dominate uses in reachable blocks, but
  // the SemIR block list follows the input order and a dominating definition
  // can appear in a later block after an unreachable predecessor. Lower blocks
  // in reverse postorder so dominating values exist before their uses.
  //
  // Every stack frame owns the successors of its block. Decoding the block
  // terminator requires a scan of its operands, so caching the result in the
  // frame keeps the traversal linear in the number of edges.
  struct Frame {
    semir::BlockId Id;
    unsigned Next = 0;
    SmallVector<semir::BlockId, 2> Successors;
  };
  auto CollectSuccessors = [&](semir::BlockId Id,
                               SmallVectorImpl<semir::BlockId> &Out) {
    const semir::Block &Block = Sem.Blocks.get(Id);
    if (Block.Insts.empty())
      return;
    semir::InstId Terminator = Block.Insts.back();
    if (Terminator.getRawEncoding() >= Sem.Insts.size()) {
      setPendingError(createStringError(
          inconvertibleErrorCode(), "instruction id " +
                                        Twine(Terminator.getRawEncoding()) +
                                        " is outside the instruction table"));
      return;
    }
    for (semir::ValueId Operand : Sem.Insts.getOperands(Terminator)) {
      if (Operand.getRawEncoding() >= Sem.Values.size()) {
        setPendingError(createStringError(inconvertibleErrorCode(),
                                          "value id " +
                                              Twine(Operand.getRawEncoding()) +
                                              " is outside the value table"));
        return;
      }
      const semir::Value &Value = Sem.Values.get(Operand);
      if (Value.Kind != semir::ValueKind::BasicBlock)
        continue;
      semir::BlockId Successor(Value.Data);
      if (Successor.getRawEncoding() >= Sem.Blocks.size()) {
        setPendingError(
            createStringError(inconvertibleErrorCode(),
                              "block id " + Twine(Successor.getRawEncoding()) +
                                  " is outside the block table"));
        return;
      }
      if (find(Out, Successor) == Out.end())
        Out.push_back(Successor);
    }
  };

  SmallVector<semir::BlockId, 0> PostOrder;
  PostOrder.reserve(Function.Blocks.size());
  DenseSet<uint32_t> Seen;
  Seen.reserve(Function.Blocks.size());
  SmallVector<Frame, 16> Stack;

  semir::BlockId Entry = Function.Blocks.front();
  Seen.insert(Entry.getRawEncoding());
  Stack.push_back({Entry, 0, {}});
  CollectSuccessors(Entry, Stack.back().Successors);
  while (!Stack.empty()) {
    if (PendingError)
      return;
    Frame &Top = Stack.back();
    bool Pushed = false;
    while (Top.Next != Top.Successors.size()) {
      semir::BlockId Successor = Top.Successors[Top.Next++];
      if (!Seen.insert(Successor.getRawEncoding()).second)
        continue;
      // Pushing may reallocate the stack, so `Top` is not used afterwards.
      Stack.push_back({Successor, 0, {}});
      CollectSuccessors(Successor, Stack.back().Successors);
      Pushed = true;
      break;
    }
    if (Pushed)
      continue;
    PostOrder.push_back(Top.Id);
    Stack.pop_back();
  }

  Order.assign(PostOrder.rbegin(), PostOrder.rend());
  for (semir::BlockId Block : Function.Blocks) {
    if (Seen.contains(Block.getRawEncoding()))
      continue;
    Unreachable.insert(Block.getRawEncoding());
    Order.push_back(Block);
  }
}

} // namespace pllvm::lowering
