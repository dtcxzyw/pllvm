// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SEMIR_SEMIR_H
#define PLLVM_SEMIR_SEMIR_H

#include "pllvm/Support/SourceManager.h"
#include "pllvm/Syntax/ParseTree.h"
#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"

#include <cstdint>
#include <string>

namespace pllvm {
namespace semir {

template <typename Tag> class Id {
public:
  static constexpr uint32_t Invalid = ~0u;

  constexpr Id() = default;
  explicit constexpr Id(uint32_t value) : Value(value) {}

  uint32_t getRawEncoding() const { return Value; }
  bool isValid() const { return Value != Invalid; }

  friend bool operator==(Id lhs, Id rhs) { return lhs.Value == rhs.Value; }
  friend bool operator!=(Id lhs, Id rhs) { return !(lhs == rhs); }
  friend bool operator<(Id lhs, Id rhs) { return lhs.Value < rhs.Value; }

private:
  uint32_t Value = Invalid;
};

struct TypeIdTag {};
struct NameIdTag {};
struct ValueIdTag {};
struct InstIdTag {};
struct BlockIdTag {};
struct ConstantIdTag {};
struct AttributeIdTag {};
struct MetadataIdTag {};
struct FunctionIdTag {};
struct GlobalIdTag {};
struct ComdatIdTag {};
struct AliasIdTag {};
struct DebugMetadataIdTag {};

using TypeId = Id<TypeIdTag>;
using NameId = Id<NameIdTag>;
using ValueId = Id<ValueIdTag>;
using InstId = Id<InstIdTag>;
using BlockId = Id<BlockIdTag>;
using ConstantId = Id<ConstantIdTag>;
using AttributeId = Id<AttributeIdTag>;
using MetadataId = Id<MetadataIdTag>;
using FunctionId = Id<FunctionIdTag>;
using GlobalId = Id<GlobalIdTag>;
using ComdatId = Id<ComdatIdTag>;
using AliasId = Id<AliasIdTag>;
using DebugMetadataId = Id<DebugMetadataIdTag>;

enum class TypeKind : uint8_t {
  Void,
  Integer,
  Byte,
  Float,
  Pointer,
  Array,
  Vector,
  Struct,
  Function,
  Label,
  Token,
  Metadata,
  TargetExt,
  X86AMX,
};

enum class FloatKind : uint8_t {
  Half,
  BFloat,
  Float,
  Double,
  X86_FP80,
  FP128,
  PPC_FP128
};

enum class Linkage : uint8_t {
  External,
  AvailableExternally,
  LinkOnceAny,
  LinkOnceODR,
  WeakAny,
  WeakODR,
  Appending,
  Internal,
  Private,
  ExternalWeak,
  Common,
};

enum class Visibility : uint8_t { Default, Hidden, Protected };

enum class DLLStorageClass : uint8_t { Default, Import, Export };

enum class CallingConv : uint16_t {
  C = 0,
  Fast = 8,
  Cold = 9,
  GHC = 10,
  HiPE = 11,
  AnyReg = 13,
  PreserveMost = 14,
  PreserveAll = 15,
  Swift = 16,
  CXX_FAST_TLS = 17,
  Tail = 18,
  CFGuard = 19,
  SwiftTail = 20,
  PreserveNone = 21,
};

enum class Opcode : uint16_t {
  Ret,
  Br,
  Switch,
  IndirectBr,
  Invoke,
  CallBr,
  Resume,
  Unreachable,
  FNeg,
  Add,
  FAdd,
  Sub,
  FSub,
  Mul,
  FMul,
  UDiv,
  SDiv,
  FDiv,
  URem,
  SRem,
  FRem,
  Shl,
  LShr,
  AShr,
  And,
  Or,
  Xor,
  BitExtract,
  BitInsert,
  ExtractElement,
  InsertElement,
  ShuffleVector,
  ExtractValue,
  InsertValue,
  Alloca,
  Load,
  Store,
  Fence,
  CmpXchg,
  AtomicRMW,
  GetElementPtr,
  Trunc,
  ZExt,
  SExt,
  FPTrunc,
  FPExt,
  FPToUI,
  FPToSI,
  UIToFP,
  SIToFP,
  PtrToInt,
  PtrToAddr,
  IntToPtr,
  BitCast,
  AddrSpaceCast,
  ICmp,
  FCmp,
  Phi,
  Select,
  Call,
  VAArg,
  LandingPad,
  CatchPad,
  CleanupPad,
  CleanupRet,
  CatchRet,
  CatchSwitch,
  Freeze,
  DsoLocalEquivalent,
  NoCFI,
  PtrAuth,
};

bool isTerminator(Opcode opcode);
llvm::StringRef getOpcodeName(Opcode opcode);

enum class ValueKind : uint8_t {
  Instruction,
  Argument,
  Constant,
  Global,
  Function,
  BasicBlock,
  BlockAddress,
  Metadata,
};

struct DebugLocation {
  uint32_t Line = 0;
  uint32_t Column = 0;
};

struct Value {
  ValueKind Kind = ValueKind::Instruction;
  TypeId Type;
  uint32_t Data = 0;
};

struct Type {
  TypeKind Kind = TypeKind::Void;
  uint8_t Flags = 0;
  uint16_t Reserved = 0;
  uint32_t Data0 = 0;
  uint32_t Data1 = 0;
  uint32_t Data2 = 0;
  /// Target extension types use this for the integer-parameter list start.
  uint32_t Data3 = 0;
};

/// Fixed-size instruction header. Operands and source information live in side
/// tables; the common header stays at 16 bytes.
struct Inst {
  Opcode Kind = Opcode::Unreachable;
  uint16_t Flags = 0;
  TypeId Type;
  uint32_t Operands = 0;
  NodeId ParseNode;

  bool is(Opcode opcode) const { return Kind == opcode; }
};

static_assert(sizeof(Inst) == 16,
              "SemIR instruction header must stay 16 bytes");

struct OperandRange {
  uint32_t Start = 0;
  uint32_t Count = 0;
};

/// Extra instruction facts that do not fit in the 16-byte common header.
/// A per-instruction entry is allocated lazily.
struct InstExtra {
  uint16_t Predicate = 0;
  uint16_t FastMathFlags = 0;
  uint16_t CallingConv = 0;
  uint8_t TailCallKind = 0;
  uint32_t Alignment = 0;
  uint32_t CallAddressSpace = ~0u;
  uint32_t MetadataStart = 0;
  uint32_t MetadataCount = 0;
  uint32_t AttributeStart = 0;
  uint32_t AttributeCount = 0;
  uint32_t IndexStart = 0;
  uint32_t IndexCount = 0;
  uint32_t Extra0 = 0;
  uint32_t Extra1 = 0;
  uint32_t Extra2 = 0;
  uint32_t BundleStart = 0;
  uint32_t BundleCount = 0;
  uint32_t DebugLocation = ~0u;
};

struct OperandBundle {
  NameId Tag;
  uint32_t InputStart = 0;
  uint32_t InputCount = 0;
};

enum class DebugMetadataKind : uint8_t {
  File,
  CompileUnit,
  BasicType,
  SubroutineType,
  CompositeType,
  MemberType,
  DerivedType,
  Subprogram,
  Location,
  LexicalBlock,
  LocalVariable,
  Expression,
  Namespace,
  GlobalVariable,
  GlobalVariableExpression,
  Label,
};

struct DebugMetadata {
  DebugMetadataKind Kind = DebugMetadataKind::File;
  NameId Name;
  NameId LinkageName;
  NameId Directory;
  NameId Producer;
  NameId Flags;
  NameId Identifier;
  NameId ChecksumKind;
  NameId Checksum;
  NameId SourceFile;
  DebugMetadataId File;
  DebugMetadataId Scope;
  DebugMetadataId Type;
  DebugMetadataId Base;
  DebugMetadataId InlinedAt;
  DebugMetadataId Unit;
  DebugMetadataId Var;
  MetadataId Expr;
  uint32_t Line = 0;
  uint32_t Column = 0;
  uint32_t SizeInBits = 0;
  uint32_t AlignInBits = 0;
  uint32_t OffsetInBits = 0;
  uint32_t FlagsBits = 0;
  uint32_t Encoding = 0;
  uint32_t Language = 0;
  uint32_t RuntimeVersion = 0;
  uint32_t EmissionKind = 1;
  uint32_t ArgNumber = 0;
  uint32_t SubprogramFlags = 0;
  uint32_t Tag = 0;
  uint32_t CallingConv = 0;
  uint32_t Discriminator = 0;
  uint32_t DwarfAddressSpace = 0;
  uint32_t ScopeLine = 0;
  bool IsOptimized = false;
  bool IsLocal = false;
  bool IsDefinition = true;
  bool IsImplicitCode = false;
  bool FromSource = false;
  llvm::SmallVector<DebugMetadataId, 0> Elements;
  llvm::SmallVector<MetadataId, 0> MetadataElements;
  MetadataId ElementsMetadata;
};

struct MetadataAttachment {
  MetadataId ID;
  NameId Kind;
};

struct Block {
  NameId Name;
  FunctionId Parent;
  llvm::SmallVector<InstId, 0> Insts;
};

struct Function {
  NameId Name;
  TypeId Type;
  Linkage Link = Linkage::External;
  Visibility Vis = Visibility::Default;
  DLLStorageClass DLLStorage = DLLStorageClass::Default;
  CallingConv CC = CallingConv::C;
  bool IsDeclaration = false;
  bool IsExternal = false;
  bool IsPlaceholder = false;
  bool IsImported = false;
  bool HasCExport = false;
  NameId CExportName;
  llvm::SmallVector<ValueId, 0> Params;
  llvm::SmallVector<NameId, 0> ParamNames;
  llvm::SmallVector<llvm::SmallVector<AttributeId, 0>, 0> ParamAttributes;
  llvm::SmallVector<BlockId, 0> Blocks;
  llvm::SmallVector<AttributeId, 0> Attributes;
  llvm::SmallVector<AttributeId, 0> ReturnAttributes;
  uint32_t AddressSpace = 0;
  NameId Section;
  NameId Partition;
  NameId Comdat;
  NameId Personality;
  NameId GC;
  ConstantId PrefixData;
  ConstantId PrologueData;
  NameId TargetCpu;
  NameId TargetFeatures;
  NameId TuneCpu;
  DebugMetadataId DebugSubprogram;
  uint32_t DebugLine = 0;
  uint32_t DebugColumn = 0;
  uint16_t FastMathFlags = 0;
  bool HasFastMathDefaults = false;
  bool MayUnwind = false;
  bool NoDefaultAttributes = false;
  std::string Origin;
  uint32_t OriginLine = 0;
  bool DsoLocal = false;
  uint8_t UnnamedAddr = 0; // 0 none, 1 unnamed_addr, 2 local_unnamed_addr
  llvm::SmallVector<MetadataAttachment, 0> MetadataAttachments;
};

enum class TLSModel : uint8_t {
  GeneralDynamic,
  LocalDynamic,
  InitialExec,
  LocalExec,
};

struct Global {
  NameId Name;
  TypeId Type;
  ConstantId Init;
  Linkage Link = Linkage::External;
  Visibility Vis = Visibility::Default;
  DLLStorageClass DLLStorage = DLLStorageClass::Default;
  bool IsConstant = false;
  bool IsDeclaration = false;
  bool IsImported = false;
  bool IsThreadLocal = false;
  TLSModel TLS = TLSModel::GeneralDynamic;
  bool HasCExport = false;
  NameId CExportName;
  uint32_t Alignment = 0;
  uint32_t AddressSpace = 0;
  NameId Section;
  NameId Partition;
  NameId Comdat;
  bool DsoLocal = false;
  bool ExternallyInitialized = false;
  uint8_t UnnamedAddr = 0; // 0 none, 1 unnamed_addr, 2 local_unnamed_addr
  llvm::SmallVector<AttributeId, 0> Attributes;
  llvm::SmallVector<MetadataAttachment, 0> MetadataAttachments;
};

struct Alias {
  NameId Name;
  TypeId Type;
  ValueId Aliasee;
  Linkage Link = Linkage::External;
  Visibility Vis = Visibility::Default;
  DLLStorageClass DLLStorage = DLLStorageClass::Default;
  bool IsIFunc = false;
  bool IsImported = false;
  bool IsThreadLocal = false;
  TLSModel TLS = TLSModel::GeneralDynamic;
  bool DsoLocal = false;
  uint8_t UnnamedAddr = 0;
  NameId Partition;
  llvm::SmallVector<MetadataAttachment, 0> MetadataAttachments;
};

struct Comdat {
  NameId Name;
  NameId Kind;
};

struct ExportedType {
  NameId Name;
  TypeId Type;
};

struct ExportedConstant {
  NameId Name;
  TypeId Type;
  ConstantId Value;
};

enum class MetaItemKind : uint8_t {
  MetaFunction,
  Template,
  ProcMacro,
  Macro,
};

struct MetaItem {
  NameId Name;
  MetaItemKind Kind = MetaItemKind::MetaFunction;
  uint16_t FastMathFlags = 0;
  bool HasFastMathDefaults = false;
  bool MayUnwind = false;
  bool NoDefaultAttributes = false;
  std::string Origin;
  uint32_t OriginLine = 0;
  /// Canonical source text of the definition, used to reconstruct compile-time
  /// definitions when an interface is loaded from cache.
  std::string Text;
};

enum class ConstantKind : uint8_t {
  Integer,
  Float,
  Null,
  Zero,
  Undef,
  Poison,
  String,
  Array,
  Struct,
  Vector,
  Global,
  Function,
  Alias,
  BlockAddress,
  InlineAsm,
  Expr,
  Splat,
  TokenNone,
  List,
};

struct Constant {
  ConstantKind Kind = ConstantKind::Zero;
  TypeId Type;
  uint32_t Data0 = 0;
  uint32_t Data1 = 0;
  uint32_t Data2 = 0;
  /// Extra payload for constant expressions: source element type and encoded
  /// flags/predicate.
  uint32_t Data3 = 0;
  uint32_t Data4 = 0;
  uint64_t RangeStart = 0;
  uint64_t RangeEnd = 0;
  bool HasRange = false;
};

enum class AttributeKind : uint8_t {
  String,
  Integer,
  Type,
  Enum,
  Memory,
  Captures,
  AllocSize,
  Range,
  VScaleRange,
  AllocKind,
  NoFPClass,
  Alignment,
  StackAlignment,
  Dereferenceable,
  DereferenceableOrNull,
  ByVal,
  ByRef,
  StructRet,
  Preallocated,
  InAlloca,
  ElementType,
  Initializes,
  UWTable,
  DenormalFPEnv,
  DeadOnReturn,
};

struct Attribute {
  AttributeKind Kind = AttributeKind::Enum;
  NameId Name;
  uint64_t Value = 0;
  TypeId Type;
  /// Additional integer payload for multi-argument attributes. Value stays the
  /// first argument so simple attributes keep their single-word encoding.
  llvm::SmallVector<uint64_t, 1> Values;
  /// Additional type payload for attributes such as target extension
  /// attributes that take more than one type.
  llvm::SmallVector<TypeId, 1> Types;
  /// Encoded semantic payload, such as memory effect bits or capture
  /// components.
  uint32_t Data0 = 0;
  uint32_t Data1 = 0;
  /// Text payload for attributes whose LLVM API takes a string.
  NameId Text;
};

enum class MetadataKind : uint8_t {
  String,
  Integer,
  Float,
  Null,
  Node,
  DistinctNode,
  Global,
  FunctionValue,
  Value,
  Named,
  DIExpression,
  Debug,
};

struct Metadata {
  MetadataKind Kind = MetadataKind::String;
  NameId Name;
  uint32_t Data0 = 0;
  uint32_t Data1 = 0;
  uint64_t IntValue = 0;
  llvm::SmallVector<MetadataId, 0> Operands;
  llvm::SmallVector<uint64_t, 0> IntOperands;
};

class NameStore {
public:
  NameId add(llvm::StringRef name);
  llvm::StringRef get(NameId id) const;
  bool empty() const { return Names.empty(); }
  size_t size() const { return Names.size(); }

private:
  llvm::SmallVector<std::string, 0> Names;
  llvm::StringMap<uint32_t> Lookup;
};

class TypeStore {
public:
  TypeId add(Type type);
  TypeId addVoid();
  TypeId addX86AMX();
  TypeId addInteger(unsigned bits);
  TypeId addByte(unsigned bits);
  TypeId addFloat(FloatKind kind);
  /// Pointers are opaque: they record only the address space.
  TypeId addPointer(unsigned addressSpace);
  TypeId addArray(TypeId element, uint64_t count);
  TypeId addVector(TypeId element, uint64_t count, bool scalable);
  TypeId addStruct(llvm::ArrayRef<TypeId> fields, bool packed, NameId name);
  TypeId addNamedStruct(NameId name);
  void setStructBody(TypeId id, llvm::ArrayRef<TypeId> fields, bool packed);
  void setStructOpaque(TypeId id, bool opaque);
  void setStructModule(TypeId id, NameId module);
  NameId getStructModule(TypeId id) const { return NameId(get(id).Data3); }
  TypeId addFunction(TypeId result, llvm::ArrayRef<TypeId> params, bool varArg);
  TypeId addTargetExt(NameId name, llvm::ArrayRef<TypeId> types,
                      llvm::ArrayRef<uint32_t> integers);
  llvm::ArrayRef<uint32_t> getTargetExtIntegers(TypeId id) const {
    const Type &type = get(id);
    return llvm::ArrayRef<uint32_t>(TargetExtIntegers)
        .slice(type.Data3, type.Reserved);
  }

  const Type &get(TypeId id) const { return Types[id.getRawEncoding()]; }
  Type &get(TypeId id) { return Types[id.getRawEncoding()]; }
  size_t size() const { return Types.size(); }
  llvm::ArrayRef<TypeId> getTypeList(uint32_t start, uint32_t count) const {
    return llvm::ArrayRef<TypeId>(TypeList).slice(start, count);
  }

private:
  llvm::SmallVector<Type, 0> Types;
  llvm::SmallVector<TypeId, 0> TypeList;
  llvm::SmallVector<uint32_t, 0> TargetExtIntegers;
};

class ConstantStore {
public:
  ConstantId addInteger(TypeId type, const llvm::APInt &value);
  ConstantId addFloat(TypeId type, const llvm::APFloat &value);
  ConstantId addSimple(ConstantKind kind, TypeId type);
  ConstantId addString(TypeId type, llvm::StringRef value);
  ConstantId addAggregate(ConstantKind kind, TypeId type,
                          llvm::ArrayRef<ConstantId> elements);
  ConstantId addGlobal(TypeId type, GlobalId global);
  ConstantId addFunction(TypeId type, FunctionId function);
  ConstantId addInlineAsm(TypeId type, llvm::StringRef asmString,
                          llvm::StringRef constraints, bool sideEffects);
  ConstantId addExpr(TypeId type, unsigned opcode,
                     llvm::ArrayRef<ConstantId> operands);

  const Constant &get(ConstantId id) const {
    return Constants[id.getRawEncoding()];
  }
  Constant &get(ConstantId id) { return Constants[id.getRawEncoding()]; }
  const llvm::APInt &getInteger(ConstantId id) const;
  const llvm::APFloat &getFloat(ConstantId id) const;
  llvm::StringRef getString(ConstantId id) const;
  llvm::StringRef getInlineAsmConstraints(ConstantId id) const;
  llvm::ArrayRef<ConstantId> getElements(ConstantId id) const;
  void remapFunctions(llvm::ArrayRef<uint32_t> remap);
  size_t size() const { return Constants.size(); }

private:
  llvm::SmallVector<Constant, 0> Constants;
  llvm::SmallVector<llvm::APInt, 0> Integers;
  llvm::SmallVector<llvm::APFloat, 0> Floats;
  llvm::SmallVector<std::string, 0> Strings;
  llvm::SmallVector<ConstantId, 0> Elements;
};

class ValueStore {
public:
  ValueId add(ValueKind kind, TypeId type, uint32_t data);
  const Value &get(ValueId id) const { return Values[id.getRawEncoding()]; }
  Value &get(ValueId id) { return Values[id.getRawEncoding()]; }
  size_t size() const { return Values.size(); }

private:
  llvm::SmallVector<Value, 0> Values;
};

class InstStore {
public:
  InstId add(Opcode kind, TypeId type, llvm::ArrayRef<ValueId> operands,
             NodeId parseNode, uint16_t flags = 0);
  const Inst &get(InstId id) const { return Insts[id.getRawEncoding()]; }
  Inst &get(InstId id) { return Insts[id.getRawEncoding()]; }
  llvm::ArrayRef<ValueId> getOperands(InstId id) const;
  void setOperands(InstId id, llvm::ArrayRef<ValueId> operands);
  uint32_t getOperandCount(InstId id) const;
  NodeId getParseNode(InstId id) const { return get(id).ParseNode; }
  InstExtra &getExtra(InstId id) { return Extras[id.getRawEncoding()]; }
  const InstExtra &getExtra(InstId id) const {
    return Extras[id.getRawEncoding()];
  }
  llvm::MutableArrayRef<MetadataAttachment> getMetadataAttachments(InstId id) {
    const InstExtra &extra = getExtra(id);
    return llvm::MutableArrayRef(MetadataAttachments)
        .slice(extra.MetadataStart, extra.MetadataCount);
  }
  llvm::ArrayRef<MetadataAttachment> getMetadataAttachments(InstId id) const {
    const InstExtra &extra = getExtra(id);
    return llvm::ArrayRef(MetadataAttachments)
        .slice(extra.MetadataStart, extra.MetadataCount);
  }
  void addMetadataAttachment(InstId id, MetadataAttachment attachment);
  void addOperandBundle(InstId id, NameId tag, llvm::ArrayRef<ValueId> inputs);
  llvm::ArrayRef<OperandBundle> getOperandBundles(InstId id) const;
  void addAttribute(InstId id, AttributeId attribute);
  llvm::ArrayRef<AttributeId> getAttributes(InstId id) const;
  void setReturnAttributes(InstId id, llvm::ArrayRef<AttributeId> attributes);
  llvm::ArrayRef<AttributeId> getReturnAttributes(InstId id) const;
  void setArgumentAttributes(InstId id, size_t argument,
                             llvm::ArrayRef<AttributeId> attributes);
  llvm::ArrayRef<AttributeId> getArgumentAttributes(InstId id,
                                                    size_t argument) const;
  llvm::ArrayRef<ValueId> getBundleInputs(const OperandBundle &bundle) const {
    return llvm::ArrayRef<ValueId>(BundleInputs)
        .slice(bundle.InputStart, bundle.InputCount);
  }
  void setIndices(InstId id, llvm::ArrayRef<unsigned> indices);
  llvm::ArrayRef<unsigned> getIndices(InstId id) const;
  size_t size() const { return Insts.size(); }

private:
  llvm::SmallVector<Inst, 0> Insts;
  llvm::SmallVector<OperandRange, 0> OperandRanges;
  llvm::SmallVector<ValueId, 0> Operands;
  llvm::SmallVector<InstExtra, 0> Extras;
  llvm::SmallVector<MetadataAttachment, 0> MetadataAttachments;
  llvm::SmallVector<OperandBundle, 0> OperandBundles;
  llvm::SmallVector<ValueId, 0> BundleInputs;
  llvm::SmallVector<AttributeId, 0> InstructionAttributes;
  llvm::SmallVector<AttributeId, 0> ReturnAttributeList;
  llvm::SmallVector<llvm::SmallVector<AttributeId, 0>, 0> ReturnAttributes;
  llvm::SmallVector<AttributeId, 0> ArgumentAttributeList;
  llvm::SmallVector<llvm::SmallVector<llvm::SmallVector<AttributeId, 0>, 0>, 0>
      ArgumentAttributes;
  llvm::SmallVector<unsigned, 0> Indices;
};

class BlockStore {
public:
  BlockId add(NameId name, FunctionId parent);
  Block &get(BlockId id) { return Blocks[id.getRawEncoding()]; }
  const Block &get(BlockId id) const { return Blocks[id.getRawEncoding()]; }
  void addInstruction(BlockId block, InstId inst) {
    Blocks[block.getRawEncoding()].Insts.push_back(inst);
  }
  size_t size() const { return Blocks.size(); }

private:
  llvm::SmallVector<Block, 0> Blocks;
};

class AttributeStore {
public:
  AttributeId add(Attribute attribute);
  const Attribute &get(AttributeId id) const {
    return Attributes[id.getRawEncoding()];
  }
  size_t size() const { return Attributes.size(); }

private:
  llvm::SmallVector<Attribute, 0> Attributes;
};

class MetadataStore {
public:
  MetadataId add(Metadata metadata);
  const Metadata &get(MetadataId id) const {
    return MetadataNodes[id.getRawEncoding()];
  }
  Metadata &get(MetadataId id) { return MetadataNodes[id.getRawEncoding()]; }
  size_t size() const { return MetadataNodes.size(); }

private:
  llvm::SmallVector<Metadata, 0> MetadataNodes;
};

class DebugMetadataStore {
public:
  DebugMetadataId add(DebugMetadata metadata) {
    uint32_t index = static_cast<uint32_t>(Nodes.size());
    Nodes.push_back(std::move(metadata));
    return DebugMetadataId(index);
  }
  const DebugMetadata &get(DebugMetadataId id) const {
    return Nodes[id.getRawEncoding()];
  }
  DebugMetadata &get(DebugMetadataId id) { return Nodes[id.getRawEncoding()]; }
  size_t size() const { return Nodes.size(); }
  bool empty() const { return Nodes.empty(); }

private:
  llvm::SmallVector<DebugMetadata, 0> Nodes;
};

struct Module {
  NameStore Names;
  TypeStore Types;
  ConstantStore Constants;
  ValueStore Values;
  InstStore Insts;
  BlockStore Blocks;
  AttributeStore Attributes;
  MetadataStore Metadata;
  DebugMetadataStore DebugMetadata;
  llvm::SmallVector<Function, 0> Functions;
  llvm::SmallVector<Global, 0> Globals;
  llvm::SmallVector<Alias, 0> Aliases;
  llvm::SmallVector<Comdat, 0> Comdats;
  llvm::SmallVector<ExportedType, 0> ExportedTypes;
  llvm::SmallVector<ExportedConstant, 0> ExportedConstants;
  llvm::SmallVector<MetaItem, 0> MetaItems;
  llvm::SmallVector<NameId, 0> ModuleAsm;
  llvm::SmallVector<std::string, 0> ImportPaths;
  TypeId VoidType;
  TypeId LabelType;
  TypeId TokenType;
  TypeId MetadataType;
  uint32_t SourceFileId = 0;
  std::string SourceFilename;
  std::string ModulePath;
  std::string PackageName;
  std::string PllvmVersion;
  std::string LLVMVersion;
  std::string TargetTriple;
  std::string DataLayout;
  std::string Configuration;
  uint64_t CacheHash = 0;
  std::string CHeaderName;
  bool HasCExports = false;
  llvm::SmallVector<NameId, 0> CIncludes;
  struct ModuleFlag {
    NameId Name;
    uint32_t Behavior = 0;
    MetadataId Metadata;
  };
  llvm::SmallVector<ModuleFlag, 0> ModuleFlags;
  llvm::SmallVector<std::string, 0> CDeclarations;
  llvm::StringMap<std::string> CTypeNames;
  llvm::DenseMap<uint32_t, std::string> CTypeNamesByType;
  llvm::SmallVector<DebugLocation, 0> InstDebugLocs;
  llvm::SmallVector<DebugLocation, 0> BlockDebugLocs;
};

/// Computes the size in bytes of a SemIR type for the given pointer width.
uint64_t getTypeSize(const Module &module, TypeId type,
                     unsigned pointerWidthBits = 64);

/// Computes the ABI alignment in bytes of a SemIR type for the given pointer
/// width.
uint64_t getTypeAlign(const Module &module, TypeId type,
                      unsigned pointerWidthBits = 64);

} // namespace semir
} // namespace pllvm

#endif // PLLVM_SEMIR_SEMIR_H
