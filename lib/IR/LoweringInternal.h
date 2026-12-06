// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_LIB_IR_LOWERINGINTERNAL_H
#define PLLVM_LIB_IR_LOWERINGINTERNAL_H

#include "pllvm/IR/IR.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/Twine.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/Support/AtomicOrdering.h"

#include <cstdint>
#include <memory>
#include <string>
#include <utility>

namespace llvm {
class BasicBlock;
class Constant;
class Comdat;
class DICompileUnit;
class DIBuilder;
class DIFile;
class DILocalVariable;
class DILocation;
class DIScope;
class DISubprogram;
class DIType;
class Function;
class GlobalVariable;
class InlineAsm;
class Instruction;
class MDNode;
class Metadata;
class Module;
class PHINode;
class Type;
class Value;
struct fltSemantics;
} // namespace llvm

namespace pllvm::lowering {

llvm::GlobalValue::LinkageTypes toLLVMLinkage(semir::Linkage Linkage);
const llvm::fltSemantics &getFloatSemantics(semir::FloatKind Kind);
llvm::GlobalValue::ThreadLocalMode toLLVMTLSModel(semir::TLSModel Model);
llvm::GlobalValue::VisibilityTypes
toLLVMVisibility(semir::Visibility Visibility);

/// Caches LLVM metadata built from SemIR metadata records.  A SemIR record may
/// refer to itself, so a record that is visited again before it is finished
/// returns a temporary placeholder; finishing the record patches the
/// placeholder and schedules unresolved nodes for one cycle-resolution pass
/// after the outermost lookup returns.
class MetadataCache {
public:
  /// Looks up a finished record.  Returns false when the record has not been
  /// built yet, including when it was built as null.
  bool lookup(uint32_t Index, llvm::Metadata *&Node) const;

  /// Returns the LLVMContext kind id for a SemIR metadata kind name, computing
  /// and caching it on first use.
  unsigned getKindID(llvm::LLVMContext &Context, uint32_t Index,
                     llvm::StringRef Name);

  bool isInProgress(uint32_t Index) const { return InProgress.contains(Index); }
  llvm::MDNode *lookupTemporary(uint32_t Index) const;
  /// Seeds the placeholder that cyclic references return while \p Index is
  /// being lowered.
  llvm::MDNode *createTemporary(llvm::LLVMContext &Context, uint32_t Index,
                                unsigned OperandCount);
  void begin(uint32_t Index) { InProgress.insert(Index); }
  /// Commits a finished record, patches its placeholder, and resolves pending
  /// cycles once the outermost lookup returns.
  void finish(uint32_t Index, llvm::Metadata *Node);

private:
  llvm::DenseMap<uint32_t, llvm::Metadata *> Nodes;
  llvm::DenseMap<uint32_t, unsigned> KindIDs;
  llvm::DenseMap<uint32_t, llvm::MDNode *> Temporaries;
  llvm::DenseSet<uint32_t> InProgress;
  llvm::SmallVector<llvm::MDNode *, 4> Unresolved;
};

class Lowering {
public:
  Lowering(semir::Module &Module, llvm::LLVMContext &Context,
           const LoweringOptions &Options,
           std::unique_ptr<llvm::Module> Output);
  ~Lowering();

  llvm::Expected<std::unique_ptr<llvm::Module>> run();

private:
  llvm::Type *getType(semir::TypeId Id);
  /// Returns the lowered form of an already-warmed type without an
  /// out-of-line call. The type table is filled before functions are lowered.
  llvm::Type *getCachedType(semir::TypeId Id) {
    uint32_t Index = Id.getRawEncoding();
    if (Index < Types.size() && Types[Index])
      return Types[Index];
    return getType(Id);
  }
  llvm::Constant *getConstant(semir::ConstantId Id);
  llvm::InlineAsm *getInlineAsm(semir::ConstantId Id);
  llvm::Value *getValue(semir::ValueId Id);
  llvm::Function *getFunction(semir::FunctionId Id);
  llvm::GlobalVariable *getGlobal(semir::GlobalId Id);
  llvm::BasicBlock *getBlock(semir::BlockId Id);
  /// Lazily computed facts about a SemIR attribute: the `llvm::Attribute`
  /// handle and the pseudo-attribute classification that call lowering
  /// consults at every use site.
  struct AttributeInfo {
    llvm::Attribute Value;
    uint8_t Flags = 0;
  };
  enum : uint8_t {
    AttributeInitialized = 1,
    AttributePseudo = 2,
    AttributeMayUnwind = 4,
  };
  AttributeInfo &getAttributeInfo(semir::AttributeId Id) {
    uint32_t Index = Id.getRawEncoding();
    if (Index >= Sem.Attributes.size()) {
      setPendingError(
          llvm::createStringError(llvm::inconvertibleErrorCode(),
                                  "attribute id " + llvm::Twine(Index) +
                                      " is outside the attribute table"));
      return InvalidAttribute;
    }
    if (Index < AttributeCache.size() &&
        (AttributeCache[Index].Flags & AttributeInitialized))
      return AttributeCache[Index];
    return computeAttributeInfo(Id);
  }
  AttributeInfo &computeAttributeInfo(semir::AttributeId Id);
  llvm::Attribute computeAttribute(semir::AttributeId Id);
  llvm::Attribute getAttribute(semir::AttributeId Id) {
    return getAttributeInfo(Id).Value;
  }
  /// Records the first lowering error. Later errors are discarded because one
  /// diagnostic is enough to reject the module.
  void setPendingError(llvm::Error Error);
  /// Returns a validated slice of the type store. A malformed type record that
  /// points outside the store records an error and yields an empty list.
  llvm::ArrayRef<semir::TypeId> getTypeList(uint32_t Start, uint32_t Count,
                                            llvm::StringRef What);
  semir::TypeKind getTypeKind(semir::TypeId Id);
  llvm::AttributeSet getAttributeSet(llvm::ArrayRef<semir::AttributeId>);
  llvm::AttributeList getAttributeList(const semir::Function &Function);
  void applyAttributes(const semir::Function &Function, llvm::Function *LlvmFn);
  void lowerFunction(semir::FunctionId Id);
  /// Verifies one lowered function. Reports a source-located diagnostic for
  /// the failing instruction when a diagnostic engine is available.
  llvm::Error verifyLoweredFunction(semir::Function &Function,
                                    llvm::Function &LlvmFn);
  /// Writes the current module to Options.EmitIROnError when set.
  void emitIROnError();
  void orderBlocks(semir::Function &Function,
                   llvm::SmallVectorImpl<semir::BlockId> &Order,
                   llvm::DenseSet<uint32_t> &Unreachable);
  void lowerBlock(semir::Function &Function, semir::BlockId Block,
                  llvm::Function *LlvmFn, bool Reachable);
  template <typename BuilderT>
  llvm::Value *lowerInstructionImpl(semir::InstId InstId, BuilderT &Builder,
                                    semir::Function &Function, bool Reachable);
  llvm::Value *lowerInstruction(semir::InstId InstId,
                                llvm::IRBuilder<> &Builder,
                                semir::Function &Function, bool Reachable);
  llvm::StringRef getInstName(semir::InstId Id);
  /// Returns the debug type describing \p Ty, or null for void. Types that
  /// LLVM IR cannot describe are emitted as DW_TAG_unspecified_type so that a
  /// subroutine type never uses null to mean anything but void or varargs.
  llvm::DIType *getDebugTypeFor(llvm::Type *Ty);
  /// Returns a subroutine type with the return type, parameter types, and a
  /// trailing null for a variadic signature.
  llvm::DISubroutineType *
  getDebugSubroutineType(llvm::FunctionType *FunctionType);
  void emitValueDebugInfo(llvm::StringRef Name, llvm::Instruction *Lowered,
                          llvm::Value *Value, llvm::DISubprogram *Subprogram,
                          unsigned Line, unsigned Column);
  void insertDbgValue(llvm::Value *Value, llvm::DILocalVariable *Variable,
                      llvm::DIExpression *Expression,
                      const llvm::DILocation *Location,
                      llvm::InsertPosition Position);
  void emitParameterDebugInfo(semir::Function &Function, llvm::Function *LlvmFn,
                              llvm::DISubprogram *Subprogram);
  /// Repeats a #dbg_value for every tracked value used by an instruction so a
  /// debugger can find named SSA values and parameters at their uses.
  void emitUseDebugInfo(llvm::Function *LlvmFn, llvm::DISubprogram *Subprogram);
  /// Adds a DIGlobalVariableExpression to a named global definition.
  void emitGlobalDebugInfo(const semir::Global &Global,
                           llvm::GlobalVariable *Variable);
  void flushPendingDebugValues(llvm::BasicBlock *Block);
  unsigned getPredicate(semir::Opcode Opcode, unsigned Predicate) const;
  llvm::FastMathFlags getFastMath(semir::InstId Id,
                                  const semir::Function &Function,
                                  bool AllowDefaults) const;
  llvm::AtomicOrdering getAtomicOrdering(uint16_t Encoded) const;
  llvm::SyncScope::ID getSyncScope(uint32_t Encoded) const;
  llvm::Metadata *getMetadata(semir::MetadataId Id);
  /// Returns the LLVMContext kind id of a SemIR metadata kind name. The
  /// context lookup takes a lock and hashes the name, and metadata is attached
  /// to a large fraction of the instructions.
  unsigned getMetadataKindID(semir::NameId Kind);
  llvm::Metadata *getDebugNode(semir::DebugMetadataId Id);
  llvm::DIType *getDebugType(semir::DebugMetadataId Id);
  llvm::DIScope *getDebugScope(semir::DebugMetadataId Id);
  llvm::DIFile *getDebugFile(semir::DebugMetadataId Id);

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
  /// Lazily computed `llvm::Attribute` handles, indexed by SemIR attribute.
  /// Call lowering consults the same handle at several points of one use site,
  /// and rebuilding a handle can parse an attribute payload.
  llvm::SmallVector<AttributeInfo, 0> AttributeCache;
  /// Returned for an attribute id outside the attribute table.
  AttributeInfo InvalidAttribute;
  llvm::Error PendingError = llvm::Error::success();
  std::unique_ptr<llvm::DIBuilder> DebugBuilder;
  llvm::DICompileUnit *CompileUnit = nullptr;
  llvm::DIFile *DebugFile = nullptr;
  llvm::DenseMap<const llvm::Function *, llvm::DISubprogram *> Subprograms;
  llvm::DenseMap<llvm::Type *, llvm::DIType *> DebugTypes;
  /// Named SSA values and parameters that have a #dbg_value, so their location
  /// can be repeated before instructions that use them.
  llvm::DenseMap<const llvm::Value *, llvm::DILocalVariable *> DebugValues;
  bool SuppressAutoDebugInfo = false;
  struct PendingDebugValue {
    llvm::Value *Value;
    llvm::DISubprogram *Subprogram;
    std::string Name;
    unsigned Line;
    unsigned Column;
  };
  llvm::SmallVector<PendingDebugValue, 4> PendingDebugValues;
  /// A result of an invoke or callbr is defined on some outgoing edges only,
  /// so its debug value is inserted at the start of those destinations after
  /// every block exists.
  struct PendingEdgeDebugValue {
    llvm::Value *Value;
    llvm::DILocalVariable *Variable;
    llvm::SmallVector<llvm::BasicBlock *, 2> Blocks;
    const llvm::DILocation *Location;
  };
  llvm::SmallVector<PendingEdgeDebugValue, 2> PendingEdgeDebugValues;
  MetadataCache Metadata;
  llvm::SmallVector<llvm::Metadata *, 0> DebugNodes;
  llvm::DenseMap<uint32_t, llvm::InlineAsm *> InlineAsms;
  /// Maps a lowered instruction back to its SemIR instruction, so verifier
  /// messages can be attributed to the source line that produced it.
  llvm::DenseMap<const llvm::Instruction *, semir::InstId> LoweredInsts;
  /// SemIR normally has one value per instruction, so the result of an
  /// instruction is found through a direct index. Values that alias the same
  /// instruction (forward references) are chained through `NextResultValue`.
  llvm::SmallVector<uint32_t, 0> FirstResultValue;
  llvm::SmallVector<uint32_t, 0> NextResultValue;
  struct PendingPhiValue {
    llvm::PHINode *Phi;
    unsigned Index;
    semir::ValueId Value;
  };
  llvm::SmallVector<PendingPhiValue, 0> PendingPhiValues;
};

} // namespace pllvm::lowering

#endif // PLLVM_LIB_IR_LOWERINGINTERNAL_H
