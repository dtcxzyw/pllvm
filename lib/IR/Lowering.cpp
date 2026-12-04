// SPDX-License-Identifier: Apache-2.0
#include "pllvm/IR/IR.h"

#include "pllvm/Support/Diagnostics.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/FloatingPointMode.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DIBuilder.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalAlias.h"
#include "llvm/IR/GlobalIFunc.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/NoFolder.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/ModRef.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"

#include <utility>

namespace pllvm {

static llvm::GlobalValue::LinkageTypes toLLVMLinkage(semir::Linkage Linkage) {
  switch (Linkage) {
  case semir::Linkage::External:
    return llvm::GlobalValue::ExternalLinkage;
  case semir::Linkage::AvailableExternally:
    return llvm::GlobalValue::AvailableExternallyLinkage;
  case semir::Linkage::LinkOnceAny:
    return llvm::GlobalValue::LinkOnceAnyLinkage;
  case semir::Linkage::LinkOnceODR:
    return llvm::GlobalValue::LinkOnceODRLinkage;
  case semir::Linkage::WeakAny:
    return llvm::GlobalValue::WeakAnyLinkage;
  case semir::Linkage::WeakODR:
    return llvm::GlobalValue::WeakODRLinkage;
  case semir::Linkage::Appending:
    return llvm::GlobalValue::AppendingLinkage;
  case semir::Linkage::Internal:
    return llvm::GlobalValue::InternalLinkage;
  case semir::Linkage::Private:
    return llvm::GlobalValue::PrivateLinkage;
  case semir::Linkage::ExternalWeak:
    return llvm::GlobalValue::ExternalWeakLinkage;
  case semir::Linkage::Common:
    return llvm::GlobalValue::CommonLinkage;
  }
  return llvm::GlobalValue::ExternalLinkage;
}

static const llvm::fltSemantics &getFloatSemantics(semir::FloatKind Kind) {
  switch (Kind) {
  case semir::FloatKind::Half:
    return llvm::APFloat::IEEEhalf();
  case semir::FloatKind::BFloat:
    return llvm::APFloat::BFloat();
  case semir::FloatKind::Float:
    return llvm::APFloat::IEEEsingle();
  case semir::FloatKind::Double:
    return llvm::APFloat::IEEEdouble();
  case semir::FloatKind::X86_FP80:
    return llvm::APFloat::x87DoubleExtended();
  case semir::FloatKind::FP128:
    return llvm::APFloat::IEEEquad();
  case semir::FloatKind::PPC_FP128:
    return llvm::APFloat::PPCDoubleDouble();
  }
  llvm_unreachable("unknown float kind");
}

static llvm::GlobalValue::ThreadLocalMode
toLLVMTLSModel(semir::TLSModel Model) {
  switch (Model) {
  case semir::TLSModel::GeneralDynamic:
    return llvm::GlobalValue::GeneralDynamicTLSModel;
  case semir::TLSModel::LocalDynamic:
    return llvm::GlobalValue::LocalDynamicTLSModel;
  case semir::TLSModel::InitialExec:
    return llvm::GlobalValue::InitialExecTLSModel;
  case semir::TLSModel::LocalExec:
    return llvm::GlobalValue::LocalExecTLSModel;
  }
  return llvm::GlobalValue::GeneralDynamicTLSModel;
}

static llvm::GlobalValue::VisibilityTypes
toLLVMVisibility(semir::Visibility Visibility) {
  switch (Visibility) {
  case semir::Visibility::Default:
    return llvm::GlobalValue::DefaultVisibility;
  case semir::Visibility::Hidden:
    return llvm::GlobalValue::HiddenVisibility;
  case semir::Visibility::Protected:
    return llvm::GlobalValue::ProtectedVisibility;
  }
  return llvm::GlobalValue::DefaultVisibility;
}

namespace {

class Lowering {
public:
  Lowering(semir::Module &Module, llvm::LLVMContext &Context,
           const LoweringOptions &Options, std::unique_ptr<llvm::Module> Output)
      : Sem(Module), Context(Context), Options(Options),
        Out(std::move(Output)) {
    InvalidAttribute.Flags = AttributeInitialized;
  }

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
  llvm::DIType *getDebugTypeFor(llvm::Type *Ty);
  void emitValueDebugInfo(llvm::StringRef Name, llvm::Instruction *Lowered,
                          llvm::Value *Value, llvm::DISubprogram *Subprogram,
                          unsigned Line, unsigned Column);
  void emitParameterDebugInfo(semir::Function &Function, llvm::Function *LlvmFn,
                              llvm::DISubprogram *Subprogram);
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
  llvm::DIType *getDebugType(semir::DebugMetadataId Id) {
    return llvm::dyn_cast_or_null<llvm::DIType>(getDebugNode(Id));
  }
  llvm::DIScope *getDebugScope(semir::DebugMetadataId Id) {
    return llvm::dyn_cast_or_null<llvm::DIScope>(getDebugNode(Id));
  }
  llvm::DIFile *getDebugFile(semir::DebugMetadataId Id) {
    return llvm::dyn_cast_or_null<llvm::DIFile>(getDebugNode(Id));
  }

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
  bool SuppressAutoDebugInfo = false;
  struct PendingDebugValue {
    llvm::Value *Value;
    llvm::DISubprogram *Subprogram;
    std::string Name;
    unsigned Line;
    unsigned Column;
  };
  llvm::SmallVector<PendingDebugValue, 4> PendingDebugValues;
  llvm::DenseMap<uint32_t, llvm::Metadata *> MetadataCache;
  /// Cached metadata kind ids, indexed by SemIR name id.
  llvm::DenseMap<uint32_t, unsigned> MetadataKindIDs;
  llvm::DenseMap<uint32_t, llvm::MDNode *> MetadataTemporaries;
  llvm::DenseSet<uint32_t> MetadataInProgress;
  /// Uniqued nodes that still contain unresolved placeholders after their
  /// operands were rebuilt. They need resolveCycles() once the outermost
  /// metadata lookup finishes.
  llvm::SmallVector<llvm::MDNode *, 4> UnresolvedMetadata;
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

} // namespace

static bool hasModuleFlag(llvm::Module &Module, llvm::StringRef Key) {
  llvm::NamedMDNode *Flags = Module.getModuleFlagsMetadata();
  if (!Flags)
    return false;
  for (llvm::MDNode *Flag : Flags->operands()) {
    if (Flag->getNumOperands() < 3)
      continue;
    auto *Name = llvm::dyn_cast_or_null<llvm::MDString>(Flag->getOperand(1));
    if (Name && Name->getString() == Key)
      return true;
  }
  return false;
}

void Lowering::setPendingError(llvm::Error Error) {
  if (!PendingError)
    PendingError = std::move(Error);
  else
    llvm::consumeError(std::move(Error));
}

llvm::ArrayRef<semir::TypeId>
Lowering::getTypeList(uint32_t Start, uint32_t Count, llvm::StringRef What) {
  if (Start > Sem.Types.typeListSize() ||
      Count > Sem.Types.typeListSize() - Start) {
    setPendingError(llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "malformed type record: " + What.str() + " list is out of range"));
    return {};
  }
  return Sem.Types.getTypeList(Start, Count);
}

semir::TypeKind Lowering::getTypeKind(semir::TypeId Id) {
  if (!Id.isValid() || Id.getRawEncoding() >= Sem.Types.size()) {
    if (Id.isValid())
      setPendingError(llvm::createStringError(
          llvm::inconvertibleErrorCode(), "type id " +
                                              llvm::Twine(Id.getRawEncoding()) +
                                              " is outside the type table"));
    return semir::TypeKind::Void;
  }
  return Sem.Types.get(Id).Kind;
}

llvm::Type *Lowering::getType(semir::TypeId Id) {
  if (!Id.isValid())
    return llvm::Type::getVoidTy(Context);
  uint32_t Index = Id.getRawEncoding();
  if (Index >= Sem.Types.size()) {
    setPendingError(llvm::createStringError(llvm::inconvertibleErrorCode(),
                                            "type id " + llvm::Twine(Index) +
                                                " is outside the type table"));
    return llvm::Type::getInt8Ty(Context);
  }
  if (Index < Types.size() && Types[Index])
    return Types[Index];
  if (Types.size() <= Index)
    Types.resize(Index + 1, nullptr);
  const semir::Type &Type = Sem.Types.get(Id);
  if (static_cast<uint8_t>(Type.Kind) >
      static_cast<uint8_t>(semir::TypeKind::X86AMX)) {
    setPendingError(
        llvm::createStringError(llvm::inconvertibleErrorCode(),
                                "malformed type record: unknown type kind"));
    Types[Index] = llvm::Type::getInt8Ty(Context);
    return Types[Index];
  }
  llvm::Type *Result = nullptr;
  switch (Type.Kind) {
  case semir::TypeKind::Void:
    Result = llvm::Type::getVoidTy(Context);
    break;
  case semir::TypeKind::Integer:
    Result = llvm::IntegerType::get(Context, Type.Data0);
    break;
  case semir::TypeKind::Byte:
    Result = llvm::Type::getByteNTy(Context, Type.Data0);
    break;
  case semir::TypeKind::Float:
    switch (static_cast<semir::FloatKind>(Type.Data0)) {
    case semir::FloatKind::Half:
      Result = llvm::Type::getHalfTy(Context);
      break;
    case semir::FloatKind::BFloat:
      Result = llvm::Type::getBFloatTy(Context);
      break;
    case semir::FloatKind::Float:
      Result = llvm::Type::getFloatTy(Context);
      break;
    case semir::FloatKind::Double:
      Result = llvm::Type::getDoubleTy(Context);
      break;
    case semir::FloatKind::X86_FP80:
      Result = llvm::Type::getX86_FP80Ty(Context);
      break;
    case semir::FloatKind::FP128:
      Result = llvm::Type::getFP128Ty(Context);
      break;
    case semir::FloatKind::PPC_FP128:
      Result = llvm::Type::getPPC_FP128Ty(Context);
      break;
    }
    break;
  case semir::TypeKind::Pointer:
    Result = llvm::PointerType::get(Context, Type.Data1);
    break;
  case semir::TypeKind::Array:
    Result =
        llvm::ArrayType::get(getType(semir::TypeId(Type.Data0)), Type.Data1);
    break;
  case semir::TypeKind::Vector: {
    llvm::Type *Element = getType(semir::TypeId(Type.Data0));
    Result = (Type.Flags & 1)
                 ? static_cast<llvm::Type *>(
                       llvm::ScalableVectorType::get(Element, Type.Data1))
                 : static_cast<llvm::Type *>(
                       llvm::FixedVectorType::get(Element, Type.Data1));
    break;
  }
  case semir::TypeKind::Struct: {
    if (semir::NameId(Type.Data2).isValid() &&
        !Sem.Names.get(semir::NameId(Type.Data2)).empty()) {
      Result = llvm::StructType::create(
          Context, Sem.Names.get(semir::NameId(Type.Data2)));
      Types[Index] = Result;
      if ((Type.Flags & 2) != 0)
        return Result;
      llvm::SmallVector<llvm::Type *, 0> Fields;
      for (semir::TypeId Field : getTypeList(Type.Data0, Type.Data1, "struct"))
        Fields.push_back(getType(Field));
      llvm::cast<llvm::StructType>(Result)->setBody(Fields,
                                                    (Type.Flags & 1) != 0);
    } else {
      llvm::SmallVector<llvm::Type *, 0> Fields;
      for (semir::TypeId Field : getTypeList(Type.Data0, Type.Data1, "struct"))
        Fields.push_back(getType(Field));
      Result = llvm::StructType::get(Context, Fields, (Type.Flags & 1) != 0);
    }
    break;
  }
  case semir::TypeKind::Function: {
    llvm::SmallVector<llvm::Type *, 0> Params;
    for (semir::TypeId Param :
         getTypeList(Type.Data1, Type.Data2, "function parameter"))
      Params.push_back(getType(Param));
    Result = llvm::FunctionType::get(getType(semir::TypeId(Type.Data0)), Params,
                                     (Type.Flags & 1) != 0);
    break;
  }
  case semir::TypeKind::Label:
    Result = llvm::Type::getLabelTy(Context);
    break;
  case semir::TypeKind::Token:
    Result = llvm::Type::getTokenTy(Context);
    break;
  case semir::TypeKind::Metadata:
    Result = llvm::Type::getMetadataTy(Context);
    break;
  case semir::TypeKind::X86AMX:
    Result = llvm::Type::getX86_AMXTy(Context);
    break;
  case semir::TypeKind::TargetExt: {
    llvm::SmallVector<llvm::Type *, 0> Parameters;
    for (semir::TypeId Parameter :
         getTypeList(Type.Data1, Type.Data2, "target extension parameter"))
      Parameters.push_back(getType(Parameter));
    llvm::SmallVector<unsigned, 0> Integers;
    if (Type.Data3 > Sem.Types.targetExtIntegerCount() ||
        Type.Reserved > Sem.Types.targetExtIntegerCount() - Type.Data3) {
      setPendingError(llvm::createStringError(
          llvm::inconvertibleErrorCode(),
          "malformed type record: target extension integer list is out of "
          "range"));
    } else {
      for (uint32_t Value : Sem.Types.getTargetExtIntegers(Id))
        Integers.push_back(Value);
    }
    auto TargetExt = llvm::TargetExtType::getOrError(
        Context, Sem.Names.get(semir::NameId(Type.Data0)), Parameters,
        Integers);
    if (!TargetExt) {
      setPendingError(TargetExt.takeError());
      Result = llvm::Type::getInt8Ty(Context);
      break;
    }
    Result = *TargetExt;
    break;
  }
  }
  Types[Index] = Result;
  return Result;
}

llvm::InlineAsm *Lowering::getInlineAsm(semir::ConstantId Id) {
  auto Cached = InlineAsms.find(Id.getRawEncoding());
  if (Cached != InlineAsms.end())
    return Cached->second;
  const semir::Constant &Constant = Sem.Constants.get(Id);
  auto *FunctionType =
      llvm::dyn_cast<llvm::FunctionType>(getType(Constant.Type));
  if (!FunctionType)
    return nullptr;
  llvm::InlineAsm *Result =
      llvm::InlineAsm::get(FunctionType, Sem.Constants.getString(Id),
                           Sem.Constants.getInlineAsmConstraints(Id),
                           (Constant.Data2 & 1) != 0, (Constant.Data2 & 2) != 0,
                           (Constant.Data2 & 4) != 0 ? llvm::InlineAsm::AD_Intel
                                                     : llvm::InlineAsm::AD_ATT,
                           (Constant.Data2 & 8) != 0);
  InlineAsms[Id.getRawEncoding()] = Result;
  return Result;
}

llvm::Constant *Lowering::getConstant(semir::ConstantId Id) {
  if (!Id.isValid())
    return llvm::Constant::getNullValue(llvm::Type::getInt8Ty(Context));
  uint32_t Index = Id.getRawEncoding();
  if (Index >= Sem.Constants.size()) {
    setPendingError(llvm::createStringError(
        llvm::inconvertibleErrorCode(), "constant id " + llvm::Twine(Index) +
                                            " is outside the constant table"));
    return llvm::Constant::getNullValue(llvm::Type::getInt8Ty(Context));
  }
  if (Index < Constants.size() && Constants[Index])
    return Constants[Index];
  if (Constants.size() <= Index)
    Constants.resize(Index + 1, nullptr);
  const semir::Constant &Constant = Sem.Constants.get(Id);
  if (static_cast<uint8_t>(Constant.Kind) >
      static_cast<uint8_t>(semir::ConstantKind::List)) {
    setPendingError(llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "malformed constant record: unknown constant kind"));
    return llvm::Constant::getNullValue(llvm::Type::getInt8Ty(Context));
  }
  llvm::Type *Type = getType(Constant.Type);
  llvm::Constant *Result = nullptr;
  switch (Constant.Kind) {
  case semir::ConstantKind::Integer:
    if (auto *ByteType = llvm::dyn_cast<llvm::ByteType>(Type))
      Result = llvm::ConstantByte::get(ByteType, Sem.Constants.getInteger(Id));
    else
      Result = llvm::ConstantInt::get(llvm::cast<llvm::IntegerType>(Type),
                                      Sem.Constants.getInteger(Id));
    break;
  case semir::ConstantKind::Float:
    Result = llvm::ConstantFP::get(Context, Sem.Constants.getFloat(Id));
    break;
  case semir::ConstantKind::Null:
  case semir::ConstantKind::Zero: {
    // LLVM's parser rejects a zero or null constant for a target extension type
    // that does not have the zero-initialization property, but the verifier
    // does not, so reject it before emitting unassemblable IR.
    if (auto *TargetExt = llvm::dyn_cast<llvm::TargetExtType>(Type)) {
      bool IsNull = Constant.Kind == semir::ConstantKind::Null;
      if (IsNull || !TargetExt->hasProperty(llvm::TargetExtType::HasZeroInit)) {
        std::string Spelling;
        llvm::raw_string_ostream Stream(Spelling);
        TargetExt->print(Stream);
        Stream.flush();
        setPendingError(llvm::createStringError(
            llvm::inconvertibleErrorCode(),
            IsNull ? "null constant is not valid for target extension type '" +
                         Spelling + "'"
                   : "target extension type '" + Spelling +
                         "' does not support zero initialization"));
        Result = llvm::PoisonValue::get(Type);
        break;
      }
    }
    Result = llvm::Constant::getNullValue(Type);
    break;
  }
  case semir::ConstantKind::Undef:
    Result = llvm::UndefValue::get(Type);
    break;
  case semir::ConstantKind::Poison:
    Result = llvm::PoisonValue::get(Type);
    break;
  case semir::ConstantKind::TokenNone:
    Result = llvm::ConstantTokenNone::get(Context);
    break;
  case semir::ConstantKind::String: {
    llvm::StringRef Text = Sem.Constants.getString(Id);
    llvm::ArrayType *ArrayType = llvm::dyn_cast<llvm::ArrayType>(Type);
    if (ArrayType && ArrayType->getElementType()->isIntegerTy(8)) {
      Result = llvm::ConstantDataArray::getString(
          Context, Text, ArrayType->getNumElements() != Text.size());
      if (Result->getType() != ArrayType) {
        llvm::Type *I8 = llvm::Type::getInt8Ty(Context);
        llvm::Constant *Zero = llvm::ConstantInt::get(I8, 0);
        llvm::SmallVector<llvm::Constant *, 16> Elements;
        Elements.reserve(ArrayType->getNumElements());
        for (char C : Text)
          Elements.push_back(
              llvm::ConstantInt::get(I8, static_cast<unsigned char>(C)));
        if (Elements.size() < ArrayType->getNumElements())
          Elements.append(ArrayType->getNumElements() - Elements.size(), Zero);
        Result = llvm::ConstantArray::get(ArrayType, Elements);
      }
    } else {
      Result = llvm::ConstantDataArray::getString(Context, Text, false);
    }
    break;
  }
  case semir::ConstantKind::Array:
  case semir::ConstantKind::Vector: {
    llvm::SmallVector<llvm::Constant *, 0> Elements;
    for (semir::ConstantId Element : Sem.Constants.getElements(Id))
      Elements.push_back(getConstant(Element));
    if (auto *ArrayType = llvm::dyn_cast<llvm::ArrayType>(Type))
      Result = llvm::ConstantArray::get(ArrayType, Elements);
    else
      Result = llvm::ConstantVector::get(Elements);
    break;
  }
  case semir::ConstantKind::Splat: {
    llvm::ArrayRef<semir::ConstantId> Elements = Sem.Constants.getElements(Id);
    auto *VectorType = llvm::dyn_cast<llvm::VectorType>(Type);
    if (Elements.size() == 1 && VectorType)
      Result = llvm::ConstantVector::getSplat(VectorType->getElementCount(),
                                              getConstant(Elements[0]));
    if (!Result)
      Result = llvm::Constant::getNullValue(Type);
    break;
  }
  case semir::ConstantKind::Struct: {
    llvm::SmallVector<llvm::Constant *, 0> Elements;
    for (semir::ConstantId Element : Sem.Constants.getElements(Id))
      Elements.push_back(getConstant(Element));
    auto *StructType = llvm::cast<llvm::StructType>(Type);
    Result = llvm::ConstantStruct::get(StructType, Elements);
    break;
  }
  case semir::ConstantKind::Global:
    Result = getGlobal(semir::GlobalId(Constant.Data0));
    break;
  case semir::ConstantKind::Function:
    Result = getFunction(semir::FunctionId(Constant.Data0));
    break;
  case semir::ConstantKind::Alias:
    if (Constant.Data0 < Aliases.size())
      Result = Aliases[Constant.Data0];
    if (!Result)
      Result = llvm::Constant::getNullValue(Type);
    break;
  case semir::ConstantKind::List:
  case semir::ConstantKind::InlineAsm:
    break;
  case semir::ConstantKind::BlockAddress: {
    llvm::StringRef FunctionName = Sem.Names.get(semir::NameId(Constant.Data0));
    llvm::StringRef BlockName = Sem.Names.get(semir::NameId(Constant.Data1));
    for (size_t I = 0; I != Sem.Functions.size(); ++I) {
      const semir::Function &Function = Sem.Functions[I];
      if (Function.IsPlaceholder ||
          Sem.Names.get(Function.Name) != FunctionName)
        continue;
      for (semir::BlockId BlockId : Function.Blocks) {
        const semir::Block &Block = Sem.Blocks.get(BlockId);
        if (Sem.Names.get(Block.Name) == BlockName) {
          Result = llvm::BlockAddress::get(
              getFunction(semir::FunctionId(static_cast<uint32_t>(I))),
              getBlock(BlockId));
          break;
        }
      }
      break;
    }
    if (!Result)
      Result = llvm::Constant::getNullValue(Type);
    break;
  }
  case semir::ConstantKind::Expr: {
    llvm::SmallVector<llvm::Constant *, 0> Operands;
    for (semir::ConstantId Operand : Sem.Constants.getElements(Id))
      Operands.push_back(getConstant(Operand));
    auto Opcode = static_cast<semir::Opcode>(Constant.Data0);
    auto Binary = [&](bool Arithmetic) -> llvm::Constant * {
      if (Operands.size() != 2)
        return nullptr;
      bool Nuw = (Constant.Data4 & 1) != 0;
      bool Nsw = (Constant.Data4 & 2) != 0;
      switch (Opcode) {
      case semir::Opcode::Add:
        return llvm::ConstantExpr::getAdd(Operands[0], Operands[1], Nuw, Nsw);
      case semir::Opcode::Sub:
        return llvm::ConstantExpr::getSub(Operands[0], Operands[1], Nuw, Nsw);
      case semir::Opcode::Xor:
        return llvm::ConstantExpr::getXor(Operands[0], Operands[1]);
      default:
        (void)Arithmetic;
        return nullptr;
      }
    };
    switch (Opcode) {
    case semir::Opcode::Add:
    case semir::Opcode::Sub:
    case semir::Opcode::Xor:
      Result = Binary(true);
      break;
    case semir::Opcode::InsertElement:
      if (Operands.size() == 3)
        Result = llvm::ConstantExpr::getInsertElement(Operands[0], Operands[1],
                                                      Operands[2]);
      break;
    case semir::Opcode::ExtractElement:
      if (Operands.size() == 2)
        Result =
            llvm::ConstantExpr::getExtractElement(Operands[0], Operands[1]);
      break;
    case semir::Opcode::Trunc:
    case semir::Opcode::ZExt:
    case semir::Opcode::SExt:
    case semir::Opcode::FPTrunc:
    case semir::Opcode::FPExt:
    case semir::Opcode::FPToUI:
    case semir::Opcode::FPToSI:
    case semir::Opcode::UIToFP:
    case semir::Opcode::SIToFP:
    case semir::Opcode::PtrToInt:
    case semir::Opcode::PtrToAddr:
    case semir::Opcode::IntToPtr:
    case semir::Opcode::BitCast:
    case semir::Opcode::AddrSpaceCast: {
      if (Operands.size() != 1)
        break;
      if (Opcode == semir::Opcode::PtrToAddr) {
        Result = llvm::ConstantExpr::getPtrToAddr(Operands[0], Type);
        break;
      }
      llvm::Instruction::CastOps CastOp = llvm::Instruction::BitCast;
      switch (Opcode) {
      case semir::Opcode::Trunc:
        CastOp = llvm::Instruction::Trunc;
        break;
      case semir::Opcode::ZExt:
        CastOp = llvm::Instruction::ZExt;
        break;
      case semir::Opcode::SExt:
        CastOp = llvm::Instruction::SExt;
        break;
      case semir::Opcode::FPTrunc:
        CastOp = llvm::Instruction::FPTrunc;
        break;
      case semir::Opcode::FPExt:
        CastOp = llvm::Instruction::FPExt;
        break;
      case semir::Opcode::FPToUI:
        CastOp = llvm::Instruction::FPToUI;
        break;
      case semir::Opcode::FPToSI:
        CastOp = llvm::Instruction::FPToSI;
        break;
      case semir::Opcode::UIToFP:
        CastOp = llvm::Instruction::UIToFP;
        break;
      case semir::Opcode::SIToFP:
        CastOp = llvm::Instruction::SIToFP;
        break;
      case semir::Opcode::PtrToInt:
        CastOp = llvm::Instruction::PtrToInt;
        break;
      case semir::Opcode::IntToPtr:
        CastOp = llvm::Instruction::IntToPtr;
        break;
      case semir::Opcode::AddrSpaceCast:
        CastOp = llvm::Instruction::AddrSpaceCast;
        break;
      default:
        break;
      }
      Result = llvm::ConstantExpr::getCast(CastOp, Operands[0], Type);
      break;
    }
    case semir::Opcode::GetElementPtr: {
      if (Operands.size() < 2)
        break;
      llvm::Type *SourceType =
          getTypeKind(semir::TypeId(Constant.Data3)) == semir::TypeKind::Void
              ? llvm::Type::getInt8Ty(Context)
              : getType(semir::TypeId(Constant.Data3));
      unsigned RawFlags = 0;
      if ((Constant.Data4 & 1) != 0)
        RawFlags |= 1 | 2;
      if ((Constant.Data4 & 2) != 0)
        RawFlags |= 4;
      if ((Constant.Data4 & 4) != 0)
        RawFlags |= 2;
      llvm::GEPNoWrapFlags GepFlags =
          RawFlags ? llvm::GEPNoWrapFlags::fromRaw(RawFlags)
                   : llvm::GEPNoWrapFlags::none();
      std::optional<llvm::ConstantRange> InRange;
      if (Constant.HasRange)
        InRange.emplace(llvm::APInt(64, Constant.RangeStart),
                        llvm::APInt(64, Constant.RangeEnd));
      Result = llvm::ConstantExpr::getGetElementPtr(
          Out->getDataLayout(), SourceType, Operands[0],
          llvm::ArrayRef<llvm::Constant *>(Operands).drop_front(), GepFlags,
          InRange);
      break;
    }
    case semir::Opcode::ShuffleVector: {
      if (Operands.size() != 3)
        break;
      auto *MaskType =
          llvm::dyn_cast<llvm::FixedVectorType>(Operands[2]->getType());
      if (!MaskType)
        break;
      llvm::SmallVector<int, 8> MaskValues;
      bool ValidMask = true;
      for (unsigned I = 0; I != MaskType->getNumElements(); ++I) {
        llvm::Constant *Element = Operands[2]->getAggregateElement(I);
        if (auto *Index = llvm::dyn_cast_or_null<llvm::ConstantInt>(Element))
          MaskValues.push_back(static_cast<int>(Index->getSExtValue()));
        else if (llvm::isa_and_nonnull<llvm::UndefValue>(Element))
          MaskValues.push_back(-1);
        else {
          ValidMask = false;
          break;
        }
      }
      if (ValidMask)
        Result = llvm::ConstantExpr::getShuffleVector(Operands[0], Operands[1],
                                                      MaskValues);
      break;
    }
    case semir::Opcode::DsoLocalEquivalent:
      if (Operands.size() == 1)
        if (auto *GlobalValue = llvm::dyn_cast<llvm::GlobalValue>(Operands[0]))
          Result = llvm::DSOLocalEquivalent::get(GlobalValue);
      break;
    case semir::Opcode::NoCFI:
      if (Operands.size() == 1)
        if (auto *GlobalValue = llvm::dyn_cast<llvm::GlobalValue>(Operands[0]))
          Result = llvm::NoCFIValue::get(GlobalValue);
      break;
    case semir::Opcode::PtrAuth:
      if (Operands.size() >= 3)
        Result = llvm::ConstantPtrAuth::get(
            Operands[0], llvm::cast<llvm::ConstantInt>(Operands[1]),
            llvm::cast<llvm::ConstantInt>(Operands[2]),
            Operands.size() > 3 ? Operands[3]
                                : llvm::ConstantPointerNull::get(
                                      llvm::PointerType::get(Context, 0)),
            Operands.size() > 4 ? Operands[4]
                                : llvm::ConstantPointerNull::get(
                                      llvm::PointerType::get(Context, 0)));
      break;
    default:
      break;
    }
    if (!Result)
      Result = llvm::Constant::getNullValue(Type);
    break;
  }
  }
  Constants[Index] = Result;
  return Result;
}

llvm::Function *Lowering::getFunction(semir::FunctionId Id) {
  if (!Id.isValid() || Id.getRawEncoding() >= Functions.size())
    return nullptr;
  return Functions[Id.getRawEncoding()];
}

llvm::GlobalVariable *Lowering::getGlobal(semir::GlobalId Id) {
  if (!Id.isValid() || Id.getRawEncoding() >= Globals.size())
    return nullptr;
  return Globals[Id.getRawEncoding()];
}

llvm::BasicBlock *Lowering::getBlock(semir::BlockId Id) {
  if (!Id.isValid() || Id.getRawEncoding() >= Blocks.size())
    return nullptr;
  return Blocks[Id.getRawEncoding()];
}

llvm::Value *Lowering::getValue(semir::ValueId Id) {
  if (!Id.isValid())
    return nullptr;
  uint32_t Index = Id.getRawEncoding();
  if (Index >= Sem.Values.size()) {
    setPendingError(llvm::createStringError(llvm::inconvertibleErrorCode(),
                                            "value id " + llvm::Twine(Index) +
                                                " is outside the value table"));
    return nullptr;
  }
  if (Index < Values.size() && Values[Index])
    return Values[Index];
  if (Values.size() <= Index)
    Values.resize(Index + 1, nullptr);
  const semir::Value &Value = Sem.Values.get(Id);
  llvm::Value *Result = nullptr;
  switch (Value.Kind) {
  case semir::ValueKind::Metadata:
    Result = llvm::MetadataAsValue::get(
        Context, getMetadata(semir::MetadataId(Value.Data)));
    break;
  case semir::ValueKind::Constant: {
    semir::ConstantId ConstantId(Value.Data);
    const semir::Constant &Constant = Sem.Constants.get(ConstantId);
    Result = Constant.Kind == semir::ConstantKind::InlineAsm
                 ? static_cast<llvm::Value *>(getInlineAsm(ConstantId))
                 : static_cast<llvm::Value *>(getConstant(ConstantId));
    break;
  }
  case semir::ValueKind::Global:
    Result = getGlobal(semir::GlobalId(Value.Data));
    break;
  case semir::ValueKind::Function:
    Result = getFunction(semir::FunctionId(Value.Data));
    break;
  case semir::ValueKind::BasicBlock:
    Result = getBlock(semir::BlockId(Value.Data));
    break;
  case semir::ValueKind::Instruction:
  case semir::ValueKind::Argument:
  case semir::ValueKind::BlockAddress:
    break;
  }
  Values[Index] = Result;
  return Result;
}

Lowering::AttributeInfo &Lowering::computeAttributeInfo(semir::AttributeId Id) {
  if (AttributeCache.empty())
    AttributeCache.resize(Sem.Attributes.size());
  AttributeInfo &Info = AttributeCache[Id.getRawEncoding()];
  llvm::StringRef Name = Sem.Names.get(Sem.Attributes.get(Id).Name);
  Info.Flags = AttributeInitialized;
  if (Name == "may_unwind") {
    Info.Flags |= AttributePseudo | AttributeMayUnwind;
  } else if (Name == "maybe_undef" || Name == "no_default_attributes") {
    Info.Flags |= AttributePseudo;
  }
  Info.Value = computeAttribute(Id);
  return Info;
}

llvm::Attribute Lowering::computeAttribute(semir::AttributeId Id) {
  const semir::Attribute &Attr = Sem.Attributes.get(Id);
  llvm::StringRef Name = Sem.Names.get(Attr.Name);
  switch (Attr.Kind) {
  case semir::AttributeKind::Enum: {
    llvm::Attribute::AttrKind Kind = llvm::Attribute::getAttrKindFromName(Name);
    if (Kind != llvm::Attribute::None)
      return llvm::Attribute::get(Context, Kind);
    return llvm::Attribute::get(Context, Name);
  }
  case semir::AttributeKind::String: {
    if (Attr.Text.isValid())
      return llvm::Attribute::get(Context, Name, Sem.Names.get(Attr.Text));
    llvm::StringRef ActualName = Name;
    llvm::StringRef Value;
    size_t Equals = Name.find('=');
    if (Equals != llvm::StringRef::npos) {
      ActualName = Name.take_front(Equals);
      Value = Name.drop_front(Equals + 1);
    }
    if (Value.empty())
      return llvm::Attribute::get(Context, Name);
    return llvm::Attribute::get(Context, ActualName, Value);
  }
  case semir::AttributeKind::Integer:
    if (Name == "align")
      return llvm::Attribute::getWithAlignment(
          Context, llvm::Align(Attr.Value ? Attr.Value : 1));
    if (Name == "alignstack")
      return llvm::Attribute::getWithStackAlignment(
          Context, llvm::Align(Attr.Value ? Attr.Value : 1));
    return llvm::Attribute::get(Context, Name);
  case semir::AttributeKind::Type:
    if (Name == "byval")
      return llvm::Attribute::getWithByValType(Context, getType(Attr.Type));
    if (Name == "sret")
      return llvm::Attribute::getWithStructRetType(Context, getType(Attr.Type));
    if (Name == "byref")
      return llvm::Attribute::getWithByRefType(Context, getType(Attr.Type));
    return llvm::Attribute::get(Context, Name);
  case semir::AttributeKind::Memory:
    return llvm::Attribute::getWithMemoryEffects(
        Context, llvm::MemoryEffects::createFromIntValue(Attr.Data0));
  case semir::AttributeKind::Captures:
    return llvm::Attribute::getWithCaptureInfo(
        Context, llvm::CaptureInfo::createFromIntValue(Attr.Data0));
  case semir::AttributeKind::AllocSize: {
    std::optional<unsigned> NumElems;
    if (!Attr.Values.empty())
      NumElems = static_cast<unsigned>(Attr.Values[0]);
    return llvm::Attribute::getWithAllocSizeArgs(
        Context, static_cast<unsigned>(Attr.Value), NumElems);
  }
  case semir::AttributeKind::Range: {
    llvm::Type *RangeType = getType(Attr.Type);
    auto *IntegerType = llvm::dyn_cast<llvm::IntegerType>(RangeType);
    if (!IntegerType)
      return llvm::Attribute();
    llvm::StringRef Payload = Sem.Names.get(Attr.Text);
    llvm::SmallVector<llvm::StringRef, 2> Parts;
    Payload.split(Parts, ' ', /*MaxSplit=*/-1, /*KeepEmpty=*/false);
    if (Parts.size() != 2)
      return llvm::Attribute();
    unsigned Width = IntegerType->getBitWidth();
    llvm::APInt Low(Width, Parts[0], 10);
    llvm::APInt High(Width, Parts[1], 10);
    llvm::ConstantRange Range(Low, High);
    return llvm::Attribute::get(Context, llvm::Attribute::Range, Range);
  }
  case semir::AttributeKind::VScaleRange: {
    unsigned Maximum = Attr.Values.empty() ? 0 : Attr.Values[0];
    if (Attr.Values.empty())
      Maximum = static_cast<unsigned>(Attr.Value);
    return llvm::Attribute::getWithVScaleRangeArgs(
        Context, static_cast<unsigned>(Attr.Value), Maximum);
  }
  case semir::AttributeKind::AllocKind: {
    uint64_t Kind = 0;
    llvm::StringRef Payload = Sem.Names.get(Attr.Text);
    llvm::SmallVector<llvm::StringRef, 4> Parts;
    Payload.split(Parts, ',', /*MaxSplit=*/-1, /*KeepEmpty=*/false);
    for (llvm::StringRef Part : Parts) {
      Part = Part.trim();
      Kind |=
          llvm::StringSwitch<uint64_t>(Part)
              .Case("alloc", static_cast<uint64_t>(llvm::AllocFnKind::Alloc))
              .Case("realloc",
                    static_cast<uint64_t>(llvm::AllocFnKind::Realloc))
              .Case("free", static_cast<uint64_t>(llvm::AllocFnKind::Free))
              .Case("uninitialized",
                    static_cast<uint64_t>(llvm::AllocFnKind::Uninitialized))
              .Case("zeroed", static_cast<uint64_t>(llvm::AllocFnKind::Zeroed))
              .Case("aligned",
                    static_cast<uint64_t>(llvm::AllocFnKind::Aligned))
              .Default(0);
    }
    return llvm::Attribute::getWithAllocKind(
        Context, static_cast<llvm::AllocFnKind>(Kind));
  }
  case semir::AttributeKind::NoFPClass:
    return llvm::Attribute::getWithNoFPClass(
        Context, static_cast<llvm::FPClassTest>(Attr.Data0));
  case semir::AttributeKind::Alignment:
    return llvm::Attribute::getWithAlignment(
        Context, llvm::Align(Attr.Value ? Attr.Value : 1));
  case semir::AttributeKind::StackAlignment:
    return llvm::Attribute::getWithStackAlignment(
        Context, llvm::Align(Attr.Value ? Attr.Value : 1));
  case semir::AttributeKind::Dereferenceable:
    return llvm::Attribute::getWithDereferenceableBytes(Context, Attr.Value);
  case semir::AttributeKind::DereferenceableOrNull:
    return llvm::Attribute::getWithDereferenceableOrNullBytes(Context,
                                                              Attr.Value);
  case semir::AttributeKind::ByVal:
    return llvm::Attribute::getWithByValType(Context, getType(Attr.Type));
  case semir::AttributeKind::ByRef:
    return llvm::Attribute::getWithByRefType(Context, getType(Attr.Type));
  case semir::AttributeKind::StructRet:
    return llvm::Attribute::getWithStructRetType(Context, getType(Attr.Type));
  case semir::AttributeKind::Preallocated:
    return llvm::Attribute::getWithPreallocatedType(Context,
                                                    getType(Attr.Type));
  case semir::AttributeKind::InAlloca:
    return llvm::Attribute::getWithInAllocaType(Context, getType(Attr.Type));
  case semir::AttributeKind::ElementType:
    return llvm::Attribute::get(Context, llvm::Attribute::ElementType,
                                getType(Attr.Type));
  case semir::AttributeKind::Initializes: {
    llvm::StringRef Payload = Sem.Names.get(Attr.Text);
    llvm::SmallVector<llvm::ConstantRange, 2> Ranges;
    while (!Payload.empty()) {
      Payload = Payload.drop_front(Payload.find_first_not_of(",()"));
      if (Payload.empty())
        break;
      size_t Close = Payload.find(')');
      llvm::StringRef RangeText = Payload.take_front(Close);
      llvm::StringRef LowText;
      llvm::StringRef HighText;
      std::tie(LowText, HighText) = RangeText.split(',');
      LowText = LowText.trim();
      HighText = HighText.trim();
      uint64_t Low = 0;
      uint64_t High = 0;
      if (LowText.getAsInteger(10, Low) || HighText.getAsInteger(10, High))
        break;
      Ranges.emplace_back(llvm::APInt(64, Low), llvm::APInt(64, High));
      Payload = Close == llvm::StringRef::npos ? llvm::StringRef()
                                               : Payload.drop_front(Close + 1);
    }
    if (Ranges.empty())
      return llvm::Attribute();
    return llvm::Attribute::get(Context, llvm::Attribute::Initializes,
                                llvm::ArrayRef<llvm::ConstantRange>(Ranges));
  }
  case semir::AttributeKind::UWTable:
    return llvm::Attribute::getWithUWTableKind(
        Context, static_cast<llvm::UWTableKind>(Attr.Value));
  case semir::AttributeKind::DenormalFPEnv: {
    llvm::StringRef Payload = Sem.Names.get(Attr.Text);
    auto ParseMode = [](llvm::StringRef Text) {
      llvm::DenormalMode::DenormalModeKind Output =
          llvm::StringSwitch<llvm::DenormalMode::DenormalModeKind>(Text)
              .Case("ieee", llvm::DenormalMode::IEEE)
              .Case("preservesign", llvm::DenormalMode::PreserveSign)
              .Case("positivezero", llvm::DenormalMode::PositiveZero)
              .Case("dynamic", llvm::DenormalMode::Dynamic)
              .Default(llvm::DenormalMode::Invalid);
      return Output;
    };
    auto ParseEntry = [&](llvm::StringRef Text) {
      llvm::StringRef OutputText;
      llvm::StringRef InputText;
      std::tie(OutputText, InputText) = Text.split('|');
      auto Output = ParseMode(OutputText.trim());
      auto Input = InputText.empty() ? Output : ParseMode(InputText.trim());
      return llvm::DenormalMode(Output, Input);
    };
    llvm::SmallVector<llvm::StringRef, 2> Entries;
    Payload.split(Entries, ',', /*MaxSplit=*/-1, /*KeepEmpty=*/false);
    llvm::DenormalMode DefaultMode = llvm::DenormalMode::getIEEE();
    llvm::DenormalMode FloatMode = llvm::DenormalMode::getInvalid();
    for (llvm::StringRef Entry : Entries) {
      Entry = Entry.trim();
      llvm::StringRef TypeText;
      llvm::StringRef ModeText;
      std::tie(TypeText, ModeText) = Entry.split(':');
      if (!ModeText.empty())
        FloatMode = ParseEntry(ModeText);
      else
        DefaultMode = ParseEntry(TypeText);
    }
    return llvm::Attribute::get(
        Context, llvm::Attribute::DenormalFPEnv,
        static_cast<uint64_t>(
            llvm::DenormalFPEnv(DefaultMode, FloatMode).toIntValue()));
  }
  case semir::AttributeKind::DeadOnReturn:
    return llvm::Attribute::getWithDeadOnReturnInfo(
        Context, Attr.Values.empty() ? llvm::DeadOnReturnInfo()
                                     : llvm::DeadOnReturnInfo(Attr.Value));
  }
  return llvm::Attribute();
}

llvm::AttributeSet
Lowering::getAttributeSet(llvm::ArrayRef<semir::AttributeId> Attributes) {
  llvm::AttrBuilder Builder(Context);
  for (semir::AttributeId Id : Attributes) {
    llvm::Attribute Attribute = getAttribute(Id);
    if (Attribute.isValid())
      Builder.addAttribute(Attribute);
  }
  return llvm::AttributeSet::get(Context, Builder);
}

llvm::AttributeList
Lowering::getAttributeList(const semir::Function &Function) {
  llvm::SmallVector<llvm::AttributeSet, 4> Sets;
  Sets.resize(
      std::max(Function.Params.size(), Function.ParamAttributes.size()) + 1);
  llvm::AttrBuilder ReturnBuilder(Context);
  for (semir::AttributeId Id : Function.ReturnAttributes)
    if (llvm::Attribute Attr = getAttribute(Id); Attr.isValid())
      ReturnBuilder.addAttribute(Attr);
  Sets[0] = llvm::AttributeSet::get(Context, ReturnBuilder);
  for (size_t I = 0; I != Function.ParamAttributes.size(); ++I) {
    llvm::AttrBuilder Builder(Context);
    bool Any = false;
    for (semir::AttributeId Id : Function.ParamAttributes[I]) {
      llvm::Attribute Attr = getAttribute(Id);
      if (!Attr.isValid())
        continue;
      Builder.addAttribute(Attr);
      Any = true;
    }
    if (Any)
      Sets[I + 1] = llvm::AttributeSet::get(Context, Builder);
  }
  llvm::AttrBuilder FunctionBuilder(Context);
  for (semir::AttributeId Id : Function.Attributes) {
    llvm::Attribute Attr = getAttribute(Id);
    if (Attr.isValid())
      FunctionBuilder.addAttribute(Attr);
  }
  llvm::AttributeSet FunctionSet =
      llvm::AttributeSet::get(Context, FunctionBuilder);
  return llvm::AttributeList::get(
      Context, FunctionSet, Sets[0],
      llvm::ArrayRef<llvm::AttributeSet>(Sets).drop_front());
}

void Lowering::applyAttributes(const semir::Function &Function,
                               llvm::Function *LlvmFn) {
  LlvmFn->setAttributes(getAttributeList(Function));
  if (Function.Alignment)
    LlvmFn->setAlignment(llvm::Align(Function.Alignment));
  if (Function.PreferredAlignment)
    LlvmFn->setPreferredAlignment(
        llvm::MaybeAlign(Function.PreferredAlignment));
  if (!Function.Section.isValid())
    return;
  // Sections are attached in lowerFunction because they are not attributes.
}

llvm::FastMathFlags Lowering::getFastMath(semir::InstId Id,
                                          const semir::Function &Function,
                                          bool AllowDefaults) const {
  llvm::FastMathFlags Flags;
  uint16_t Encoded = Sem.Insts.getExtra(Id).FastMathFlags;
  bool ExplicitFlags = (Sem.Insts.get(Id).Flags & (1 << 7)) != 0;
  if (!ExplicitFlags && AllowDefaults && !Function.HasFastMathDefaults &&
      !Function.NoDefaultAttributes)
    Encoded |= Options.DefaultFastMathFlags;
  if (Encoded & 1)
    Flags.setAllowReassoc();
  if (Encoded & 2)
    Flags.setNoNaNs();
  if (Encoded & 4)
    Flags.setNoInfs();
  if (Encoded & 8)
    Flags.setNoSignedZeros();
  if (Encoded & 16)
    Flags.setAllowReciprocal();
  if (Encoded & 32)
    Flags.setAllowContract();
  if (Encoded & 64)
    Flags.setApproxFunc();
  return Flags;
}

unsigned Lowering::getPredicate(semir::Opcode Opcode,
                                unsigned Predicate) const {
  if (Opcode == semir::Opcode::FCmp) {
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

llvm::AtomicOrdering Lowering::getAtomicOrdering(uint16_t Encoded) const {
  switch (Encoded) {
  case 1:
    return llvm::AtomicOrdering::Unordered;
  case 2:
    return llvm::AtomicOrdering::Monotonic;
  case 4:
    return llvm::AtomicOrdering::Acquire;
  case 5:
    return llvm::AtomicOrdering::Release;
  case 6:
    return llvm::AtomicOrdering::AcquireRelease;
  default:
    return llvm::AtomicOrdering::SequentiallyConsistent;
  }
}

llvm::SyncScope::ID Lowering::getSyncScope(uint32_t Encoded) const {
  if (Encoded == semir::NameId::Invalid)
    return llvm::SyncScope::System;
  return Context.getOrInsertSyncScopeID(Sem.Names.get(semir::NameId(Encoded)));
}

unsigned Lowering::getMetadataKindID(semir::NameId Kind) {
  uint32_t Index = Kind.getRawEncoding();
  auto It = MetadataKindIDs.find(Index);
  if (It != MetadataKindIDs.end())
    return It->second;
  unsigned ID = Context.getMDKindID(Sem.Names.get(Kind));
  MetadataKindIDs.try_emplace(Index, ID);
  return ID;
}

llvm::Metadata *Lowering::getMetadata(semir::MetadataId Id) {
  if (!Id.isValid())
    return nullptr;
  if (Id.getRawEncoding() >= Sem.Metadata.size()) {
    setPendingError(llvm::createStringError(
        llvm::inconvertibleErrorCode(), "metadata id " +
                                            llvm::Twine(Id.getRawEncoding()) +
                                            " is outside the metadata table"));
    return nullptr;
  }
  auto Cached = MetadataCache.find(Id.getRawEncoding());
  if (Cached != MetadataCache.end())
    return Cached->second;
  const semir::Metadata &Node = Sem.Metadata.get(Id);
  if (static_cast<uint8_t>(Node.Kind) >
      static_cast<uint8_t>(semir::MetadataKind::Debug)) {
    setPendingError(llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "malformed metadata record: unknown metadata kind"));
    return nullptr;
  }
  // Metadata may be cyclic (for example `!0 = distinct !{!0}` for loop
  // hints).  When a node is revisited before it is finished, hand out a
  // temporary placeholder and replace it with the final node afterwards.
  if (MetadataInProgress.contains(Id.getRawEncoding())) {
    auto Existing = MetadataTemporaries.find(Id.getRawEncoding());
    if (Existing != MetadataTemporaries.end())
      return Existing->second;
    if (Node.Kind != semir::MetadataKind::Node &&
        Node.Kind != semir::MetadataKind::DistinctNode &&
        Node.Kind != semir::MetadataKind::Named)
      return nullptr;
    llvm::SmallVector<llvm::Metadata *, 8> Placeholders(Node.Operands.size(),
                                                        nullptr);
    llvm::MDNode *Placeholder =
        llvm::MDNode::getTemporary(Context, Placeholders).release();
    MetadataTemporaries[Id.getRawEncoding()] = Placeholder;
    return Placeholder;
  }
  MetadataInProgress.insert(Id.getRawEncoding());
  llvm::Metadata *Result = nullptr;
  switch (Node.Kind) {
  case semir::MetadataKind::String:
    Result = llvm::MDString::get(Context, Sem.Names.get(Node.Name));
    break;
  case semir::MetadataKind::Integer: {
    unsigned Width = Node.Data0 ? Node.Data0 : 32;
    llvm::APInt Value = Node.IntValue.zextOrTrunc(Width);
    Result =
        llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(Context, Value));
    break;
  }
  case semir::MetadataKind::Float: {
    semir::FloatKind Kind = static_cast<semir::FloatKind>(Node.Data0);
    const llvm::fltSemantics &Semantics = getFloatSemantics(Kind);
    unsigned Width = llvm::APFloat::semanticsSizeInBits(Semantics);
    llvm::APInt Bits = Node.IntValue.zextOrTrunc(Width);
    llvm::APFloat Value(Semantics, Bits);
    Result =
        llvm::ConstantAsMetadata::get(llvm::ConstantFP::get(Context, Value));
    break;
  }
  case semir::MetadataKind::Null:
    Result = llvm::ConstantAsMetadata::get(
        llvm::ConstantPointerNull::get(llvm::PointerType::get(Context, 0)));
    break;
  case semir::MetadataKind::Global:
    if (llvm::GlobalVariable *Global =
            Out->getNamedGlobal(Sem.Names.get(Node.Name)))
      Result = llvm::ValueAsMetadata::get(Global);
    else if (llvm::Function *Function =
                 Out->getFunction(Sem.Names.get(Node.Name)))
      Result = llvm::ValueAsMetadata::get(Function);
    else if (llvm::GlobalAlias *Alias =
                 Out->getNamedAlias(Sem.Names.get(Node.Name)))
      Result = llvm::ValueAsMetadata::get(Alias);
    else if (llvm::GlobalIFunc *IFunc =
                 Out->getNamedIFunc(Sem.Names.get(Node.Name)))
      Result = llvm::ValueAsMetadata::get(IFunc);
    break;
  case semir::MetadataKind::FunctionValue:
    if (llvm::Function *Function = Out->getFunction(Sem.Names.get(Node.Name)))
      Result = llvm::ValueAsMetadata::get(Function);
    break;
  case semir::MetadataKind::Value: {
    llvm::Value *Value = getValue(semir::ValueId(Node.Data0));
    if (Value)
      Result = llvm::ValueAsMetadata::get(Value);
    break;
  }
  case semir::MetadataKind::DIExpression:
    Result = llvm::DIExpression::get(Context, Node.IntOperands);
    break;
  case semir::MetadataKind::Debug:
    Result = getDebugNode(semir::DebugMetadataId(Node.Data0));
    break;
  case semir::MetadataKind::Node:
  case semir::MetadataKind::DistinctNode:
  case semir::MetadataKind::Named: {
    llvm::SmallVector<llvm::Metadata *, 8> Operands;
    for (semir::MetadataId Operand : Node.Operands) {
      if (llvm::Metadata *Value = getMetadata(Operand))
        Operands.push_back(Value);
    }
    Result = Node.Kind == semir::MetadataKind::DistinctNode
                 ? llvm::MDNode::getDistinct(Context, Operands)
                 : llvm::MDNode::get(Context, Operands);
    break;
  }
  }
  MetadataInProgress.erase(Id.getRawEncoding());
  MetadataCache[Id.getRawEncoding()] = Result;
  auto Seeded = MetadataTemporaries.find(Id.getRawEncoding());
  if (Seeded != MetadataTemporaries.end()) {
    if (Result)
      Seeded->second->replaceAllUsesWith(Result);
    llvm::MDNode::deleteTemporary(Seeded->second);
    MetadataTemporaries.erase(Seeded);
  }
  if (auto *Node = llvm::dyn_cast_or_null<llvm::MDNode>(Result))
    if (!Node->isResolved())
      UnresolvedMetadata.push_back(Node);
  if (MetadataInProgress.empty()) {
    for (llvm::MDNode *Node : UnresolvedMetadata)
      if (!Node->isResolved())
        Node->resolveCycles();
    UnresolvedMetadata.clear();
  }
  return Result;
}

llvm::Metadata *Lowering::getDebugNode(semir::DebugMetadataId Id) {
  if (!Id.isValid() || !DebugBuilder)
    return nullptr;
  uint32_t Index = Id.getRawEncoding();
  if (Index >= Sem.DebugMetadata.size()) {
    setPendingError(
        llvm::createStringError(llvm::inconvertibleErrorCode(),
                                "debug metadata id " + llvm::Twine(Index) +
                                    " is outside the debug metadata table"));
    return nullptr;
  }
  if (Index < DebugNodes.size() && DebugNodes[Index])
    return DebugNodes[Index];
  if (DebugNodes.size() <= Index)
    DebugNodes.resize(Index + 1, nullptr);
  const semir::DebugMetadata &Node = Sem.DebugMetadata.get(Id);
  // A composite type can contain a member whose type points back to the
  // composite. Seed the cache with a forward declaration before building the
  // elements so recursive references resolve to it.
  llvm::DICompositeType *Forward = nullptr;
  unsigned CompositeTag = 0;
  if (Node.Kind == semir::DebugMetadataKind::CompositeType) {
    CompositeTag =
        Node.FromSource
            ? Node.Tag
            : (Node.Tag == 1
                   ? static_cast<unsigned>(llvm::dwarf::DW_TAG_union_type)
                   : static_cast<unsigned>(llvm::dwarf::DW_TAG_structure_type));
    Forward = DebugBuilder->createReplaceableCompositeType(
        CompositeTag, Sem.Names.get(Node.Name), getDebugScope(Node.Scope),
        getDebugFile(Node.File), Node.Line, Node.Language, Node.SizeInBits,
        Node.AlignInBits);
    DebugNodes[Index] = Forward;
  }
  auto AppendMetadataElements =
      [&](llvm::SmallVectorImpl<llvm::Metadata *> &Out,
          semir::MetadataId TupleId) {
        if (!TupleId.isValid())
          return;
        const semir::Metadata &Tuple = Sem.Metadata.get(TupleId);
        for (semir::MetadataId Operand : Tuple.Operands) {
          const semir::Metadata &Record = Sem.Metadata.get(Operand);
          Out.push_back(Record.Kind == semir::MetadataKind::Null
                            ? nullptr
                            : getMetadata(Operand));
        }
      };
  llvm::Metadata *Result = nullptr;
  switch (Node.Kind) {
  case semir::DebugMetadataKind::File: {
    std::optional<llvm::DIFile::ChecksumInfo<llvm::StringRef>> Checksum;
    if (Node.Checksum.isValid()) {
      llvm::DIFile::ChecksumKind Kind = llvm::DIFile::CSK_MD5;
      llvm::StringRef KindName = Sem.Names.get(Node.ChecksumKind);
      if (KindName == "CSK_SHA1")
        Kind = llvm::DIFile::CSK_SHA1;
      else if (KindName == "CSK_SHA256")
        Kind = llvm::DIFile::CSK_SHA256;
      Checksum.emplace(Kind, Sem.Names.get(Node.Checksum));
    }
    std::optional<llvm::StringRef> Source;
    if (Node.SourceFile.isValid())
      Source = Sem.Names.get(Node.SourceFile);
    Result = DebugBuilder->createFile(Sem.Names.get(Node.Name),
                                      Sem.Names.get(Node.Directory), Checksum,
                                      Source);
    break;
  }
  case semir::DebugMetadataKind::CompileUnit:
    Result = DebugBuilder->createCompileUnit(
        Node.Language
            ? Node.Language
            : static_cast<unsigned>(llvm::dwarf::DW_LANG_C_plus_plus_14),
        getDebugFile(Node.File), Sem.Names.get(Node.Producer), Node.IsOptimized,
        Sem.Names.get(Node.Flags), Node.RuntimeVersion, {},
        static_cast<llvm::DICompileUnit::DebugEmissionKind>(Node.EmissionKind));
    break;
  case semir::DebugMetadataKind::BasicType:
    Result = DebugBuilder->createBasicType(
        Sem.Names.get(Node.Name), Node.SizeInBits, Node.Encoding,
        static_cast<llvm::DINode::DIFlags>(Node.FlagsBits));
    break;
  case semir::DebugMetadataKind::SubroutineType: {
    llvm::SmallVector<llvm::Metadata *, 8> Types;
    for (semir::DebugMetadataId Element : Node.Elements)
      Types.push_back(getDebugNode(Element));
    for (semir::MetadataId Element : Node.MetadataElements) {
      const semir::Metadata &Record = Sem.Metadata.get(Element);
      Types.push_back(Record.Kind == semir::MetadataKind::Null
                          ? nullptr
                          : getMetadata(Element));
    }
    AppendMetadataElements(Types, Node.ElementsMetadata);
    Result = DebugBuilder->createSubroutineType(
        DebugBuilder->getOrCreateTypeArray(Types),
        static_cast<llvm::DINode::DIFlags>(Node.FlagsBits));
    break;
  }
  case semir::DebugMetadataKind::CompositeType: {
    llvm::SmallVector<llvm::Metadata *, 8> Elements;
    for (semir::DebugMetadataId Element : Node.Elements)
      Elements.push_back(getDebugNode(Element));
    for (semir::MetadataId Element : Node.MetadataElements) {
      const semir::Metadata &Record = Sem.Metadata.get(Element);
      Elements.push_back(Record.Kind == semir::MetadataKind::Null
                             ? nullptr
                             : getMetadata(Element));
    }
    AppendMetadataElements(Elements, Node.ElementsMetadata);
    llvm::DINodeArray ElementArray = DebugBuilder->getOrCreateArray(Elements);
    unsigned Tag = CompositeTag;
    if (Tag == llvm::dwarf::DW_TAG_union_type) {
      Result = DebugBuilder->createUnionType(
          getDebugScope(Node.Scope), Sem.Names.get(Node.Name),
          getDebugFile(Node.File), Node.Line, Node.SizeInBits, Node.AlignInBits,
          static_cast<llvm::DINode::DIFlags>(Node.FlagsBits), ElementArray,
          Node.Language, {}, {});
    } else if (Tag == llvm::dwarf::DW_TAG_class_type) {
      Result = DebugBuilder->createClassType(
          getDebugScope(Node.Scope), Sem.Names.get(Node.Name),
          getDebugFile(Node.File), Node.Line, Node.SizeInBits, Node.AlignInBits,
          Node.OffsetInBits, static_cast<llvm::DINode::DIFlags>(Node.FlagsBits),
          getDebugType(Node.Base), ElementArray, Node.Language, nullptr,
          nullptr, {}, {});
    } else if (Tag == llvm::dwarf::DW_TAG_enumeration_type) {
      Result = DebugBuilder->createEnumerationType(
          getDebugScope(Node.Scope), Sem.Names.get(Node.Name),
          getDebugFile(Node.File), Node.Line, Node.SizeInBits, Node.AlignInBits,
          ElementArray, getDebugType(Node.Base), Node.Language, {}, false);
    } else if (Tag == llvm::dwarf::DW_TAG_array_type) {
      Result = DebugBuilder->createArrayType(
          getDebugScope(Node.Scope), Sem.Names.get(Node.Name),
          getDebugFile(Node.File), Node.Line, Node.SizeInBits, Node.AlignInBits,
          getDebugType(Node.Base), ElementArray);
    } else {
      Result = DebugBuilder->createStructType(
          getDebugScope(Node.Scope), Sem.Names.get(Node.Name),
          getDebugFile(Node.File), Node.Line, Node.SizeInBits, Node.AlignInBits,
          static_cast<llvm::DINode::DIFlags>(Node.FlagsBits),
          getDebugType(Node.Base), ElementArray, Node.Language, nullptr, {});
    }
    break;
  }
  case semir::DebugMetadataKind::MemberType:
    Result = DebugBuilder->createMemberType(
        getDebugScope(Node.Scope), Sem.Names.get(Node.Name),
        getDebugFile(Node.File), Node.Line, Node.SizeInBits, Node.AlignInBits,
        Node.OffsetInBits, static_cast<llvm::DINode::DIFlags>(Node.FlagsBits),
        getDebugType(Node.Type));
    break;
  case semir::DebugMetadataKind::DerivedType: {
    unsigned Tag = Node.FromSource
                       ? Node.Tag
                       : static_cast<unsigned>(llvm::dwarf::DW_TAG_typedef);
    if (Tag == llvm::dwarf::DW_TAG_typedef ||
        (!Node.FromSource && Node.Tag == 1))
      Result = DebugBuilder->createTypedef(
          getDebugType(Node.Base), Sem.Names.get(Node.Name),
          getDebugFile(Node.File), Node.Line, getDebugScope(Node.Scope),
          Node.AlignInBits);
    else if (Tag == llvm::dwarf::DW_TAG_pointer_type)
      Result = DebugBuilder->createPointerType(
          getDebugType(Node.Base), Node.SizeInBits, Node.AlignInBits,
          Node.DwarfAddressSpace
              ? std::optional<unsigned>(Node.DwarfAddressSpace)
              : std::nullopt,
          Sem.Names.get(Node.Name));
    else if (Tag == llvm::dwarf::DW_TAG_reference_type ||
             Tag == llvm::dwarf::DW_TAG_rvalue_reference_type)
      Result = DebugBuilder->createReferenceType(
          Tag, getDebugType(Node.Base), Node.SizeInBits, Node.AlignInBits,
          Node.DwarfAddressSpace
              ? std::optional<unsigned>(Node.DwarfAddressSpace)
              : std::nullopt);
    else if (Tag == llvm::dwarf::DW_TAG_member)
      Result = DebugBuilder->createMemberType(
          getDebugScope(Node.Scope), Sem.Names.get(Node.Name),
          getDebugFile(Node.File), Node.Line, Node.SizeInBits, Node.AlignInBits,
          Node.OffsetInBits, static_cast<llvm::DINode::DIFlags>(Node.FlagsBits),
          getDebugType(Node.Base));
    else
      Result = llvm::DIDerivedType::getDistinct(
          Context, Tag, Sem.Names.get(Node.Name), getDebugFile(Node.File),
          Node.Line, getDebugScope(Node.Scope), getDebugType(Node.Base),
          Node.SizeInBits, Node.AlignInBits, Node.OffsetInBits,
          Node.DwarfAddressSpace
              ? std::optional<unsigned>(Node.DwarfAddressSpace)
              : std::nullopt,
          std::nullopt, static_cast<llvm::DINode::DIFlags>(Node.FlagsBits),
          nullptr, nullptr);
    break;
  }
  case semir::DebugMetadataKind::Subprogram:
    Result = DebugBuilder->createFunction(
        getDebugScope(Node.Scope), Sem.Names.get(Node.Name),
        Sem.Names.get(Node.LinkageName), getDebugFile(Node.File), Node.Line,
        llvm::dyn_cast_or_null<llvm::DISubroutineType>(getDebugNode(Node.Type)),
        Node.ScopeLine ? Node.ScopeLine : Node.Line,
        static_cast<llvm::DINode::DIFlags>(Node.FlagsBits),
        static_cast<llvm::DISubprogram::DISPFlags>(Node.SubprogramFlags));
    DebugBuilder->finalizeSubprogram(llvm::cast<llvm::DISubprogram>(Result));
    break;
  case semir::DebugMetadataKind::Location:
    Result = llvm::DILocation::get(
        Context, Node.Line, Node.Column, getDebugScope(Node.Scope),
        llvm::dyn_cast_or_null<llvm::DILocation>(getDebugNode(Node.InlinedAt)),
        Node.IsImplicitCode);
    break;
  case semir::DebugMetadataKind::LexicalBlock:
    if (Node.Discriminator)
      Result = DebugBuilder->createLexicalBlockFile(getDebugScope(Node.Scope),
                                                    getDebugFile(Node.File),
                                                    Node.Discriminator);
    else
      Result = DebugBuilder->createLexicalBlock(getDebugScope(Node.Scope),
                                                getDebugFile(Node.File),
                                                Node.Line, Node.Column);
    break;
  case semir::DebugMetadataKind::LocalVariable:
    if (Node.ArgNumber != 0)
      Result = DebugBuilder->createParameterVariable(
          getDebugScope(Node.Scope), Sem.Names.get(Node.Name), Node.ArgNumber,
          getDebugFile(Node.File), Node.Line, getDebugType(Node.Type), true,
          static_cast<llvm::DINode::DIFlags>(Node.FlagsBits));
    else
      Result = DebugBuilder->createAutoVariable(
          getDebugScope(Node.Scope), Sem.Names.get(Node.Name),
          getDebugFile(Node.File), Node.Line, getDebugType(Node.Type), true,
          static_cast<llvm::DINode::DIFlags>(Node.FlagsBits));
    break;
  case semir::DebugMetadataKind::Expression:
    Result = llvm::DIExpression::get(Context, {});
    break;
  case semir::DebugMetadataKind::Namespace:
    Result = DebugBuilder->createNameSpace(getDebugScope(Node.Scope),
                                           Sem.Names.get(Node.Name),
                                           (Node.FlagsBits & 1) != 0);
    break;
  case semir::DebugMetadataKind::GlobalVariable:
    Result = llvm::DIGlobalVariable::getDistinct(
        Context, getDebugScope(Node.Scope), Sem.Names.get(Node.Name),
        Sem.Names.get(Node.LinkageName), getDebugFile(Node.File), Node.Line,
        getDebugType(Node.Type), Node.IsLocal, Node.IsDefinition, nullptr,
        nullptr, Node.AlignInBits, nullptr);
    break;
  case semir::DebugMetadataKind::GlobalVariableExpression: {
    auto *Expression = llvm::dyn_cast_or_null<llvm::DIExpression>(
        Node.Expr.isValid() ? getMetadata(Node.Expr) : nullptr);
    Result = llvm::DIGlobalVariableExpression::get(
        Context, getDebugNode(Node.Var), Expression);
    break;
  }
  case semir::DebugMetadataKind::Label:
    Result = llvm::DILabel::get(
        Context,
        llvm::dyn_cast_or_null<llvm::DILocalScope>(getDebugScope(Node.Scope)),
        Sem.Names.get(Node.Name), getDebugFile(Node.File), Node.Line,
        Node.Column, false, std::nullopt);
    break;
  }
  if (Forward && Result) {
    Forward->replaceAllUsesWith(llvm::cast<llvm::DICompositeType>(Result));
    llvm::MDNode::deleteTemporary(Forward);
  }
  DebugNodes[Index] = Result;
  return Result;
}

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
    return Builder.CreateBitExtract(Type, Values[0], Values[1]);
  case semir::Opcode::BitInsert:
    return Builder.CreateBitInsert(Values[0], Values[1], Values[2]);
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
    Load->setElementwise((Inst.Flags & semir::InstFlagElementwise) != 0);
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
    Store->setElementwise((Inst.Flags & semir::InstFlagElementwise) != 0);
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
      DebugBuilder->insertDbgValue(Value, Variable, Expression, Location,
                                   Position);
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
    llvm::IRBuilder<llvm::NoFolder> NoFolderBuilder(Builder.GetInsertPoint());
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
    DebugBuilder->insertDbgValue(Value, Variable, Expression, Location,
                                 Position);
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
    DebugBuilder->insertDbgValue(
        Argument, Variable, DebugBuilder->createExpression(),
        llvm::DILocation::get(Context, Line, 1, Subprogram), Entry.begin());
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
    DebugBuilder->insertDbgValue(Pending.Value, Variable,
                                 DebugBuilder->createExpression(), Location,
                                 Position);
  }
  PendingDebugValues.clear();
}

void Lowering::lowerBlock(semir::Function &Function, semir::BlockId BlockId,
                          llvm::Function *LlvmFn, bool Reachable) {
  if (BlockId.getRawEncoding() >= Sem.Blocks.size()) {
    setPendingError(llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "block id " + llvm::Twine(BlockId.getRawEncoding()) +
            " is outside the block table"));
    return;
  }
  semir::Block &Block = Sem.Blocks.get(BlockId);
  llvm::BasicBlock *LlvmBlock = getBlock(BlockId);
  if (!LlvmBlock)
    return;
  llvm::IRBuilder<> Builder(LlvmBlock);
  // The subprogram of the enclosing function cannot change while its blocks
  // are lowered, so look it up once per block instead of per instruction.
  llvm::DISubprogram *Subprogram =
      DebugBuilder ? Subprograms.lookup(LlvmFn) : nullptr;
  // A debug record may name an instruction that appears later in the block.
  // Lower such a record after the block so the referenced value exists.
  llvm::SmallVector<semir::InstId, 2> DeferredDebugRecords;
  for (semir::InstId InstId : Block.Insts) {
    if (PendingError)
      return;
    if (InstId.getRawEncoding() >= Sem.Insts.size()) {
      setPendingError(llvm::createStringError(
          llvm::inconvertibleErrorCode(),
          "instruction id " + llvm::Twine(InstId.getRawEncoding()) +
              " is outside the instruction table"));
      return;
    }
    const semir::Inst &Inst = Sem.Insts.get(InstId);
    bool IsDebugRecord = Inst.Kind == semir::Opcode::DbgValue ||
                         Inst.Kind == semir::Opcode::DbgDeclare;
    if (IsDebugRecord) {
      llvm::ArrayRef<semir::ValueId> Operands = Sem.Insts.getOperands(InstId);
      if (!Operands.empty() && !getValue(Operands[0])) {
        DeferredDebugRecords.push_back(InstId);
        continue;
      }
    }
    llvm::Value *Value = lowerInstruction(InstId, Builder, Function, Reachable);
    if (Value) {
      if (auto *LoweredInstruction = llvm::dyn_cast<llvm::Instruction>(Value)) {
        LoweredInsts[LoweredInstruction] = InstId;
        if (DebugBuilder) {
          auto LocationIt = InstId.getRawEncoding() < Sem.InstDebugLocs.size()
                                ? Sem.InstDebugLocs[InstId.getRawEncoding()]
                                : semir::DebugLocation();
          if (InstId.getRawEncoding() < Sem.Insts.size()) {
            uint32_t DebugLocation = Sem.Insts.getExtra(InstId).DebugLocation;
            if (DebugLocation != ~0u) {
              if (auto *Location = llvm::dyn_cast_or_null<llvm::DILocation>(
                      getDebugNode(semir::DebugMetadataId(DebugLocation))))
                LoweredInstruction->setDebugLoc(Location);
            } else if (Subprogram) {
              unsigned Line = LocationIt.Line;
              if (Line == 0)
                Line = Subprogram->getLine();
              if (Line == 0)
                Line = 1;
              LoweredInstruction->setDebugLoc(llvm::DILocation::get(
                  Context, Line, LocationIt.Column ? LocationIt.Column : 1,
                  Subprogram));
            }
          }
          if (!Options.DebugLineTablesOnly) {
            llvm::StringRef Name = getInstName(InstId);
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
          if (auto *Metadata = llvm::dyn_cast_or_null<llvm::MDNode>(
                  getMetadata(Attachment.ID)))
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
    llvm::IRBuilder<> TailBuilder(LlvmBlock);
    if (llvm::Instruction *Terminator = LlvmBlock->getTerminator())
      TailBuilder.SetInsertPoint(Terminator);
    for (semir::InstId InstId : DeferredDebugRecords)
      (void)lowerInstruction(InstId, TailBuilder, Function, Reachable);
  }
  flushPendingDebugValues(LlvmBlock);
  (void)Function;
  (void)LlvmFn;
}

void Lowering::orderBlocks(semir::Function &Function,
                           llvm::SmallVectorImpl<semir::BlockId> &Order,
                           llvm::DenseSet<uint32_t> &Unreachable) {
  Order.clear();
  Unreachable.clear();
  if (Function.Blocks.empty())
    return;
  for (semir::BlockId Block : Function.Blocks) {
    if (Block.getRawEncoding() >= Sem.Blocks.size()) {
      setPendingError(llvm::createStringError(
          llvm::inconvertibleErrorCode(),
          "block id " + llvm::Twine(Block.getRawEncoding()) +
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
    llvm::SmallVector<semir::BlockId, 2> Successors;
  };
  auto CollectSuccessors = [&](semir::BlockId Id,
                               llvm::SmallVectorImpl<semir::BlockId> &Out) {
    const semir::Block &Block = Sem.Blocks.get(Id);
    if (Block.Insts.empty())
      return;
    semir::InstId Terminator = Block.Insts.back();
    if (Terminator.getRawEncoding() >= Sem.Insts.size()) {
      setPendingError(llvm::createStringError(
          llvm::inconvertibleErrorCode(),
          "instruction id " + llvm::Twine(Terminator.getRawEncoding()) +
              " is outside the instruction table"));
      return;
    }
    for (semir::ValueId Operand : Sem.Insts.getOperands(Terminator)) {
      if (Operand.getRawEncoding() >= Sem.Values.size()) {
        setPendingError(llvm::createStringError(
            llvm::inconvertibleErrorCode(),
            "value id " + llvm::Twine(Operand.getRawEncoding()) +
                " is outside the value table"));
        return;
      }
      const semir::Value &Value = Sem.Values.get(Operand);
      if (Value.Kind != semir::ValueKind::BasicBlock)
        continue;
      semir::BlockId Successor(Value.Data);
      if (Successor.getRawEncoding() >= Sem.Blocks.size()) {
        setPendingError(llvm::createStringError(
            llvm::inconvertibleErrorCode(),
            "block id " + llvm::Twine(Successor.getRawEncoding()) +
                " is outside the block table"));
        return;
      }
      if (llvm::find(Out, Successor) == Out.end())
        Out.push_back(Successor);
    }
  };

  llvm::SmallVector<semir::BlockId, 0> PostOrder;
  PostOrder.reserve(Function.Blocks.size());
  llvm::DenseSet<uint32_t> Seen;
  Seen.reserve(Function.Blocks.size());
  llvm::SmallVector<Frame, 16> Stack;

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

void Lowering::lowerFunction(semir::FunctionId Id) {
  semir::Function &Function = Sem.Functions[Id.getRawEncoding()];
  llvm::Function *LlvmFn = Functions[Id.getRawEncoding()];
  if (!LlvmFn)
    return;
  LlvmFn->setLinkage(
      static_cast<llvm::GlobalValue::LinkageTypes>(Function.Link));
  LlvmFn->setVisibility(
      static_cast<llvm::GlobalValue::VisibilityTypes>(Function.Vis));
  LlvmFn->setCallingConv(static_cast<llvm::CallingConv::ID>(Function.CC));
  LlvmFn->setDLLStorageClass(
      static_cast<llvm::GlobalValue::DLLStorageClassTypes>(
          Function.DLLStorage));
  LlvmFn->setDSOLocal(Function.DsoLocal ||
                      Function.Link == semir::Linkage::Internal ||
                      Function.Link == semir::Linkage::Private ||
                      Function.Vis != semir::Visibility::Default);
  LlvmFn->setUnnamedAddr(
      Function.UnnamedAddr == 1   ? llvm::GlobalValue::UnnamedAddr::Global
      : Function.UnnamedAddr == 2 ? llvm::GlobalValue::UnnamedAddr::Local
                                  : llvm::GlobalValue::UnnamedAddr::None);
  for (const semir::MetadataAttachment &Attachment :
       Function.MetadataAttachments)
    if (auto *Metadata =
            llvm::dyn_cast_or_null<llvm::MDNode>(getMetadata(Attachment.ID)))
      LlvmFn->setMetadata(Sem.Names.get(Attachment.Kind), Metadata);
  applyAttributes(Function, LlvmFn);
  if (Function.Section.isValid())
    LlvmFn->setSection(Sem.Names.get(Function.Section));
  if (Function.Partition.isValid())
    LlvmFn->setPartition(Sem.Names.get(Function.Partition));
  if (Function.GC.isValid())
    LlvmFn->setGC(Sem.Names.get(Function.GC).str());
  if (Function.PrefixData.isValid())
    LlvmFn->setPrefixData(getConstant(Function.PrefixData));
  if (Function.PrologueData.isValid())
    LlvmFn->setPrologueData(getConstant(Function.PrologueData));
  if (Function.PersonalityIsNull)
    LlvmFn->setPersonalityFn(
        llvm::ConstantPointerNull::get(llvm::PointerType::get(Context, 0)));
  else if (Function.Personality.isValid()) {
    llvm::StringRef Personality = Sem.Names.get(Function.Personality);
    for (size_t Index = 0; Index != Sem.Functions.size(); ++Index)
      if (Sem.Names.get(Sem.Functions[Index].Name) == Personality) {
        LlvmFn->setPersonalityFn(
            getFunction(semir::FunctionId(static_cast<uint32_t>(Index))));
        break;
      }
  }
  if (Function.TargetCpu.isValid() && !LlvmFn->hasFnAttribute("target-cpu"))
    LlvmFn->addFnAttr("target-cpu", Sem.Names.get(Function.TargetCpu));
  if (Function.TargetFeatures.isValid() &&
      !LlvmFn->hasFnAttribute("target-features"))
    LlvmFn->addFnAttr("target-features",
                      Sem.Names.get(Function.TargetFeatures));
  if (Function.TuneCpu.isValid() && !LlvmFn->hasFnAttribute("tune-cpu"))
    LlvmFn->addFnAttr("tune-cpu", Sem.Names.get(Function.TuneCpu));
  if (Function.Comdat.isValid()) {
    auto It = Comdats.find(Sem.Names.get(Function.Comdat));
    if (It != Comdats.end())
      LlvmFn->setComdat(It->second);
  }
  if (Function.IsDeclaration)
    return;

  llvm::DISubprogram *Subprogram = nullptr;
  if (DebugBuilder) {
    for (const semir::MetadataAttachment &Attachment :
         Function.MetadataAttachments) {
      if (Sem.Names.get(Attachment.Kind) != "dbg")
        continue;
      const semir::Metadata &Record = Sem.Metadata.get(Attachment.ID);
      if (Record.Kind != semir::MetadataKind::Debug)
        continue;
      const semir::DebugMetadata &Node =
          Sem.DebugMetadata.get(semir::DebugMetadataId(Record.Data0));
      if (Node.Kind == semir::DebugMetadataKind::Subprogram)
        Subprogram = llvm::dyn_cast_or_null<llvm::DISubprogram>(
            getDebugNode(semir::DebugMetadataId(Record.Data0)));
    }
    if (Function.DebugSubprogram.isValid() && !Subprogram)
      Subprogram = llvm::dyn_cast_or_null<llvm::DISubprogram>(
          getDebugNode(Function.DebugSubprogram));
    bool ExplicitSubprogram = Function.DebugSubprogram.isValid();
    for (const semir::MetadataAttachment &Attachment :
         Function.MetadataAttachments)
      if (Sem.Names.get(Attachment.Kind) == "dbg")
        ExplicitSubprogram = true;
    if (!Subprogram) {
      llvm::DISubroutineType *SubroutineType =
          DebugBuilder->createSubroutineType(
              DebugBuilder->getOrCreateTypeArray({}));
      unsigned Line = Function.DebugLine ? Function.DebugLine : 1;
      Subprogram = DebugBuilder->createFunction(
          DebugFile, Sem.Names.get(Function.Name), Sem.Names.get(Function.Name),
          DebugFile, Line, SubroutineType, Line, llvm::DINode::FlagZero,
          llvm::DISubprogram::SPFlagDefinition);
    }
    LlvmFn->setSubprogram(Subprogram);
    Subprograms[LlvmFn] = Subprogram;
    SuppressAutoDebugInfo = ExplicitSubprogram;
  }

  PendingPhiValues.clear();
  Values.resize(Sem.Values.size(), nullptr);
  for (size_t I = 0; I != Function.Params.size(); ++I) {
    if (I < LlvmFn->arg_size()) {
      uint32_t ParamIndex = Function.Params[I].getRawEncoding();
      if (ParamIndex >= Values.size()) {
        setPendingError(
            llvm::createStringError(llvm::inconvertibleErrorCode(),
                                    "value id " + llvm::Twine(ParamIndex) +
                                        " is outside the value table"));
        return;
      }
      Values[ParamIndex] = LlvmFn->getArg(I);
      if (I < Function.ParamNames.size() && Function.ParamNames[I].isValid())
        LlvmFn->getArg(I)->setName(Sem.Names.get(Function.ParamNames[I]));
    }
  }
  llvm::SmallVector<semir::BlockId, 0> BlockOrder;
  llvm::DenseSet<uint32_t> UnreachableBlocks;
  orderBlocks(Function, BlockOrder, UnreachableBlocks);
  if (PendingError)
    return;
  for (semir::BlockId BlockId : BlockOrder)
    lowerBlock(Function, BlockId, LlvmFn,
               !UnreachableBlocks.contains(BlockId.getRawEncoding()));
  if (PendingError)
    return;
  for (const PendingPhiValue &Pending : PendingPhiValues) {
    llvm::Value *Incoming = getValue(Pending.Value);
    if (!Incoming)
      Incoming = llvm::UndefValue::get(Pending.Phi->getType());
    Pending.Phi->setIncomingValue(Pending.Index, Incoming);
  }
  PendingPhiValues.clear();
  if (DebugBuilder && !SuppressAutoDebugInfo) {
    if (llvm::DISubprogram *Subprogram = Subprograms.lookup(LlvmFn))
      emitParameterDebugInfo(Function, LlvmFn, Subprogram);
  }
  SuppressAutoDebugInfo = false;
  if (llvm::Error Error = verifyLoweredFunction(Function, *LlvmFn)) {
    emitIROnError();
    setPendingError(std::move(Error));
  }
}

void Lowering::emitIROnError() {
  if (Options.EmitIROnError.empty())
    return;
  std::error_code Error;
  llvm::raw_fd_ostream Stream(Options.EmitIROnError, Error,
                              llvm::sys::fs::OF_None);
  if (Error)
    return;
  Out->print(Stream, nullptr);
}

llvm::Error Lowering::verifyLoweredFunction(semir::Function &Function,
                                            llvm::Function &LlvmFn) {
  std::string Text;
  llvm::raw_string_ostream Stream(Text);
  if (!llvm::verifyFunction(LlvmFn, &Stream))
    return llvm::Error::success();
  Stream.flush();

  llvm::StringRef Message = llvm::StringRef(Text).trim();
  SourceLocation Location = Function.DebugSource;
  for (const auto &Entry : LoweredInsts) {
    std::string Printed;
    llvm::raw_string_ostream PrintedStream(Printed);
    Entry.first->print(PrintedStream);
    PrintedStream.flush();
    if (Printed.empty() || !Message.contains(Printed))
      continue;
    semir::InstId Inst = Entry.second;
    if (Inst.getRawEncoding() < Sem.InstDebugLocs.size()) {
      SourceLocation Candidate =
          Sem.InstDebugLocs[Inst.getRawEncoding()].Source;
      if (Candidate.isValid())
        Location = Candidate;
    }
    break;
  }

  llvm::StringRef Name = Sem.Names.get(Function.Name);
  if (Options.Diagnostics && Options.Sources && Location.isValid() &&
      Options.Sources->hasBuffer(Location.getFile())) {
    Options.Diagnostics->report(DiagnosticID::err_verify_function, Location,
                                {Name.str(), Message.str()});
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "verification failed in function '%s': %s",
                                   Name.str().c_str(), Message.str().c_str());
  }
  return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                 "verification failed in function '%s': %s",
                                 Name.str().c_str(), Message.str().c_str());
}

llvm::Expected<std::unique_ptr<llvm::Module>> Lowering::run() {
  if (!Options.TargetTriple.empty())
    Out->setTargetTriple(llvm::Triple(Options.TargetTriple));
  if (!Options.DataLayout.empty())
    Out->setDataLayout(Options.DataLayout);
  if (!Options.ModuleName.empty())
    Out->setModuleIdentifier(Options.ModuleName);
  if (!Options.SourceFilename.empty())
    Out->setSourceFileName(Options.SourceFilename);

  Types.resize(Sem.Types.size(), nullptr);
  Values.resize(Sem.Values.size(), nullptr);
  Constants.resize(Sem.Constants.size(), nullptr);
  FirstResultValue.assign(Sem.Insts.size(), ~0u);
  NextResultValue.assign(Sem.Values.size(), ~0u);
  for (size_t I = 0; I != Sem.Values.size(); ++I) {
    const semir::Value &Value = Sem.Values.get(semir::ValueId(I));
    if (Value.Kind != semir::ValueKind::Instruction ||
        Value.Data >= FirstResultValue.size())
      continue;
    NextResultValue[I] = FirstResultValue[Value.Data];
    FirstResultValue[Value.Data] = static_cast<uint32_t>(I);
  }
  for (size_t I = 0; I != Sem.Types.size(); ++I)
    (void)getType(semir::TypeId(static_cast<uint32_t>(I)));
  if (PendingError) {
    emitIROnError();
    llvm::Error Error = std::move(PendingError);
    return Error;
  }

  if (Options.DebugInfo || Options.DebugLineTablesOnly ||
      !Sem.DebugMetadata.empty()) {
    DebugBuilder = std::make_unique<llvm::DIBuilder>(*Out);
    llvm::StringRef Filename = Sem.SourceFilename;
    if (Filename.empty())
      Filename = "pllvm";
    llvm::StringRef Directory = ".";
    size_t Slash = Filename.rfind('/');
    if (Slash != llvm::StringRef::npos) {
      Directory = Filename.take_front(Slash);
      Filename = Filename.drop_front(Slash + 1);
    }
    if (!Options.DebugCompilationDir.empty())
      Directory = Options.DebugCompilationDir;
    for (size_t I = 0; I != Sem.DebugMetadata.size(); ++I) {
      auto Id = semir::DebugMetadataId(static_cast<uint32_t>(I));
      if (Sem.DebugMetadata.get(Id).Kind !=
          semir::DebugMetadataKind::CompileUnit)
        continue;
      CompileUnit =
          llvm::dyn_cast_or_null<llvm::DICompileUnit>(getDebugNode(Id));
      if (CompileUnit)
        DebugFile = CompileUnit->getFile();
      break;
    }
    if (!DebugFile)
      DebugFile = DebugBuilder->createFile(Filename, Directory);
    if (!CompileUnit)
      CompileUnit = DebugBuilder->createCompileUnit(
          llvm::DISourceLanguageName(llvm::dwarf::DW_LANG_C_plus_plus_14),
          DebugFile, "pllvm", false, "", 0,
          Options.SplitDwarf ? Options.SplitDwarfFile : llvm::StringRef(),
          Options.DebugLineTablesOnly ? llvm::DICompileUnit::LineTablesOnly
                                      : llvm::DICompileUnit::FullDebug,
          0, !Options.SplitDwarf, false,
          Options.DebugPubnames
              ? llvm::DICompileUnit::DebugNameTableKind::GNU
              : llvm::DICompileUnit::DebugNameTableKind::Default);
  }

  // Functions first so calls and function constants resolve.
  Functions.resize(Sem.Functions.size(), nullptr);
  for (size_t I = 0; I != Sem.Functions.size(); ++I) {
    semir::Function &Function = Sem.Functions[I];
    if (Function.IsPlaceholder)
      continue;
    llvm::Type *Type = getType(Function.Type);
    auto *FunctionType = llvm::dyn_cast<llvm::FunctionType>(Type);
    if (!FunctionType)
      return llvm::createStringError(
          llvm::inconvertibleErrorCode(),
          "function '%s' has a non-function type",
          Sem.Names.get(Function.Name).str().c_str());
    llvm::Function *LlvmFn = llvm::Function::Create(
        FunctionType, toLLVMLinkage(Function.Link), Function.AddressSpace,
        Sem.Names.get(Function.Name), Out.get());
    Functions[I] = LlvmFn;
  }

  // Create the blocks of every function before any body is lowered. A
  // `blockaddress` constant can name a block in a function that is lowered
  // later, and `BlockAddress::get` requires the block to exist already.
  Blocks.resize(Sem.Blocks.size(), nullptr);
  for (size_t I = 0; I != Sem.Functions.size(); ++I) {
    semir::Function &Function = Sem.Functions[I];
    if (Function.IsPlaceholder || Function.IsDeclaration)
      continue;
    for (semir::BlockId BlockId : Function.Blocks) {
      semir::Block &Block = Sem.Blocks.get(BlockId);
      Blocks[BlockId.getRawEncoding()] = llvm::BasicBlock::Create(
          Context, Sem.Names.get(Block.Name), Functions[I]);
    }
  }

  // Comdats.
  for (const semir::Comdat &Comdat : Sem.Comdats) {
    llvm::Comdat *LlvmComdat =
        Out->getOrInsertComdat(Sem.Names.get(Comdat.Name));
    llvm::StringRef Kind = Sem.Names.get(Comdat.Kind);
    if (Kind == "exactmatch")
      LlvmComdat->setSelectionKind(llvm::Comdat::ExactMatch);
    else if (Kind == "largest")
      LlvmComdat->setSelectionKind(llvm::Comdat::Largest);
    else if (Kind == "nodeduplicate")
      LlvmComdat->setSelectionKind(llvm::Comdat::NoDeduplicate);
    else if (Kind == "samesize")
      LlvmComdat->setSelectionKind(llvm::Comdat::SameSize);
    Comdats[Sem.Names.get(Comdat.Name)] = LlvmComdat;
  }

  // Globals.
  Globals.resize(Sem.Globals.size(), nullptr);
  for (size_t I = 0; I != Sem.Globals.size(); ++I) {
    semir::Global &Global = Sem.Globals[I];
    llvm::Type *Type = getType(Global.Type);
    auto *Variable = new llvm::GlobalVariable(
        *Out, Type, Global.IsConstant, toLLVMLinkage(Global.Link), nullptr,
        Sem.Names.get(Global.Name), nullptr,
        Global.IsThreadLocal ? toLLVMTLSModel(Global.TLS)
                             : llvm::GlobalVariable::NotThreadLocal,
        Global.AddressSpace);
    Variable->setVisibility(toLLVMVisibility(Global.Vis));
    Variable->setDLLStorageClass(
        static_cast<llvm::GlobalValue::DLLStorageClassTypes>(
            Global.DLLStorage));
    Variable->setDSOLocal(Global.DsoLocal ||
                          Global.Link == semir::Linkage::Internal ||
                          Global.Link == semir::Linkage::Private ||
                          Global.Vis != semir::Visibility::Default);
    Variable->setExternallyInitialized(Global.ExternallyInitialized);
    Variable->setUnnamedAddr(
        Global.UnnamedAddr == 1   ? llvm::GlobalValue::UnnamedAddr::Global
        : Global.UnnamedAddr == 2 ? llvm::GlobalValue::UnnamedAddr::Local
                                  : llvm::GlobalValue::UnnamedAddr::None);
    if (!Global.Attributes.empty()) {
      llvm::AttributeSet Set = getAttributeSet(Global.Attributes);
      Variable->setAttributes(Set);
    }
    if (Global.Alignment)
      Variable->setAlignment(llvm::Align(Global.Alignment));
    if (Global.Section.isValid())
      Variable->setSection(Sem.Names.get(Global.Section));
    if (Global.Partition.isValid())
      Variable->setPartition(Sem.Names.get(Global.Partition));
    if (Global.Comdat.isValid()) {
      auto It = Comdats.find(Sem.Names.get(Global.Comdat));
      if (It != Comdats.end())
        Variable->setComdat(It->second);
    }
    if (Global.SanitizerMetadata) {
      llvm::GlobalValue::SanitizerMetadata Metadata;
      Metadata.NoAddress = (Global.SanitizerMetadata & 1) != 0;
      Metadata.NoHWAddress = (Global.SanitizerMetadata & 2) != 0;
      Metadata.Memtag = (Global.SanitizerMetadata & 4) != 0;
      Metadata.IsDynInit = (Global.SanitizerMetadata & 8) != 0;
      Variable->setSanitizerMetadata(Metadata);
    }
    if (Global.CodeModel >= 0)
      Variable->setCodeModel(
          static_cast<llvm::CodeModel::Model>(Global.CodeModel));
    Globals[I] = Variable;
  }

  // Aliases before function bodies so source-level references resolve.
  Aliases.resize(Sem.Aliases.size(), nullptr);
  for (size_t I = 0; I != Sem.Aliases.size(); ++I) {
    const semir::Alias &Alias = Sem.Aliases[I];
    llvm::Value *Value = getValue(Alias.Aliasee);
    if (Alias.IsIFunc) {
      if (auto *Resolver = llvm::dyn_cast_or_null<llvm::Constant>(Value)) {
        llvm::GlobalIFunc *Created = llvm::GlobalIFunc::create(
            getType(Alias.Type), 0, toLLVMLinkage(Alias.Link),
            Sem.Names.get(Alias.Name), Resolver, Out.get());
        Created->setVisibility(toLLVMVisibility(Alias.Vis));
        Created->setDLLStorageClass(
            static_cast<llvm::GlobalValue::DLLStorageClassTypes>(
                Alias.DLLStorage));
        Created->setDSOLocal(Alias.DsoLocal ||
                             Alias.Link == semir::Linkage::Internal ||
                             Alias.Link == semir::Linkage::Private ||
                             Alias.Vis != semir::Visibility::Default);
        Created->setUnnamedAddr(
            Alias.UnnamedAddr == 1   ? llvm::GlobalValue::UnnamedAddr::Global
            : Alias.UnnamedAddr == 2 ? llvm::GlobalValue::UnnamedAddr::Local
                                     : llvm::GlobalValue::UnnamedAddr::None);
        if (Alias.IsThreadLocal)
          Created->setThreadLocalMode(toLLVMTLSModel(Alias.TLS));
        if (Alias.Partition.isValid())
          Created->setPartition(Sem.Names.get(Alias.Partition));
        Aliases[I] = Created;
      }
      continue;
    }
    if (auto *Constant = llvm::dyn_cast_or_null<llvm::Constant>(Value)) {
      llvm::GlobalAlias *Created = llvm::GlobalAlias::create(
          getType(Alias.Type), 0, toLLVMLinkage(Alias.Link),
          Sem.Names.get(Alias.Name), Constant, Out.get());
      Created->setVisibility(toLLVMVisibility(Alias.Vis));
      Created->setDLLStorageClass(
          static_cast<llvm::GlobalValue::DLLStorageClassTypes>(
              Alias.DLLStorage));
      Created->setDSOLocal(Alias.DsoLocal ||
                           Alias.Link == semir::Linkage::Internal ||
                           Alias.Link == semir::Linkage::Private ||
                           Alias.Vis != semir::Visibility::Default);
      if (Alias.IsThreadLocal)
        Created->setThreadLocalMode(toLLVMTLSModel(Alias.TLS));
      if (Alias.Partition.isValid())
        Created->setPartition(Sem.Names.get(Alias.Partition));
      Created->setUnnamedAddr(
          Alias.UnnamedAddr == 1   ? llvm::GlobalValue::UnnamedAddr::Global
          : Alias.UnnamedAddr == 2 ? llvm::GlobalValue::UnnamedAddr::Local
                                   : llvm::GlobalValue::UnnamedAddr::None);
      Aliases[I] = Created;
    }
  }

  // Attach global-variable metadata only after every global, alias, and ifunc
  // exists. Metadata nodes reference other global values by name, and a node
  // that names a later definition would otherwise be built with the operand
  // dropped, which changes the metadata and can fail verification.
  for (size_t I = 0; I != Sem.Globals.size(); ++I)
    for (const semir::MetadataAttachment &Attachment :
         Sem.Globals[I].MetadataAttachments)
      if (auto *Metadata =
              llvm::dyn_cast_or_null<llvm::MDNode>(getMetadata(Attachment.ID)))
        Globals[I]->setMetadata(Sem.Names.get(Attachment.Kind), Metadata);

  // An ifunc may carry metadata; a plain alias may not. `GlobalAlias` has no
  // public metadata API, so look the attachment owner up as an ifunc.
  for (size_t I = 0; I != Sem.Aliases.size(); ++I) {
    auto *IFunc = llvm::dyn_cast_or_null<llvm::GlobalIFunc>(Aliases[I]);
    if (!IFunc)
      continue;
    for (const semir::MetadataAttachment &Attachment :
         Sem.Aliases[I].MetadataAttachments)
      if (auto *Metadata =
              llvm::dyn_cast_or_null<llvm::MDNode>(getMetadata(Attachment.ID)))
        IFunc->setMetadata(Sem.Names.get(Attachment.Kind), Metadata);
  }

  // Function bodies before global initializers so blockaddress constants can
  // refer to blocks.
  for (size_t I = 0; I != Sem.Functions.size(); ++I) {
    if (PendingError)
      break;
    if (!Sem.Functions[I].IsPlaceholder)
      lowerFunction(semir::FunctionId(I));
  }
  if (PendingError) {
    emitIROnError();
    llvm::Error Error = std::move(PendingError);
    return Error;
  }

  for (size_t I = 0; I != Sem.Globals.size(); ++I) {
    semir::Global &Global = Sem.Globals[I];
    if (Global.IsDeclaration)
      continue;
    Globals[I]->setInitializer(getConstant(Global.Init));
  }
  if (PendingError) {
    emitIROnError();
    llvm::Error Error = std::move(PendingError);
    return Error;
  }

  for (const semir::NameId Assembly : Sem.ModuleAsm)
    Out->appendModuleInlineAsm(Sem.Names.get(Assembly));

  for (size_t I = 0; I != Sem.Metadata.size(); ++I) {
    const semir::Metadata &Node =
        Sem.Metadata.get(semir::MetadataId(static_cast<uint32_t>(I)));
    if (Node.Kind != semir::MetadataKind::Named)
      continue;
    llvm::StringRef Name = Sem.Names.get(Node.Name);
    if (DebugBuilder && Name == "llvm.dbg.cu")
      continue;
    llvm::NamedMDNode *Named = Out->getOrInsertNamedMetadata(Name);
    for (semir::MetadataId Operand : Node.Operands)
      if (llvm::Metadata *Metadata = getMetadata(Operand))
        if (auto *Tuple = llvm::dyn_cast<llvm::MDNode>(Metadata))
          Named->addOperand(Tuple);
  }

  for (const semir::Module::ModuleFlag &Flag : Sem.ModuleFlags) {
    if (llvm::Metadata *Metadata = getMetadata(Flag.Metadata))
      Out->addModuleFlag(
          static_cast<llvm::Module::ModFlagBehavior>(Flag.Behavior),
          Sem.Names.get(Flag.Name), Metadata);
  }

  if (DebugBuilder) {
    if (!hasModuleFlag(*Out, "Dwarf Version"))
      Out->addModuleFlag(llvm::Module::Max, "Dwarf Version",
                         Options.DwarfVersion);
    if (!hasModuleFlag(*Out, "Debug Info Version"))
      Out->addModuleFlag(llvm::Module::Warning, "Debug Info Version",
                         llvm::DEBUG_METADATA_VERSION);
    llvm::Triple Triple(Options.TargetTriple);
    if ((Options.DebugCodeView || Triple.isOSWindows()) &&
        !hasModuleFlag(*Out, "CodeView"))
      Out->addModuleFlag(llvm::Module::Warning, "CodeView", 1);
    DebugBuilder->finalize();
  }

  std::string Error;
  llvm::raw_string_ostream Stream(Error);
  if (PendingError) {
    emitIROnError();
    llvm::Error Error = std::move(PendingError);
    return Error;
  }
  if (llvm::verifyModule(*Out, &Stream)) {
    Stream.flush();
    emitIROnError();
    if (Options.Diagnostics) {
      Options.Diagnostics->report(DiagnosticID::err_verify_failed,
                                  SourceLocation(),
                                  {llvm::StringRef(Error).trim().str()});
    }
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "module verification failed: %s",
                                   Error.c_str());
  }
  std::unique_ptr<llvm::Module> Result = std::move(Out);
  return Result;
}

llvm::Expected<std::unique_ptr<llvm::Module>>
lowerToLLVM(semir::Module &Module, llvm::LLVMContext &Context,
            const LoweringOptions &Options) {
  std::unique_ptr<llvm::Module> Output =
      std::make_unique<llvm::Module>("pllvm", Context);
  Lowering Lowering(Module, Context, Options, std::move(Output));
  return Lowering.run();
}

} // namespace pllvm
