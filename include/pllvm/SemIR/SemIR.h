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
#include <optional>
#include <string>

namespace pllvm {
namespace semir {

/// Prefix of the ABI wrappers the C importer creates for declarations whose
/// native ABI differs from their logical signature. Wrappers are internal to
/// the importing module; unused ones are removed before lowering completes.
inline constexpr llvm::StringLiteral CAbiWrapperPrefix = "__pllvm_c_abi_";

template <typename Tag> class Id {
public:
  static constexpr uint32_t Invalid = ~0u;

  constexpr Id() = default;
  explicit constexpr Id(uint32_t Value) : Value(Value) {}

  uint32_t getRawEncoding() const { return Value; }
  bool isValid() const { return Value != Invalid; }

  friend bool operator==(Id Lhs, Id Rhs) { return Lhs.Value == Rhs.Value; }
  friend bool operator!=(Id Lhs, Id Rhs) { return !(Lhs == Rhs); }
  friend bool operator<(Id Lhs, Id Rhs) { return Lhs.Value < Rhs.Value; }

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
  DbgValue,
  DbgDeclare,
  DbgLabel,
};

bool isTerminator(Opcode Opcode);
llvm::StringRef getOpcodeName(Opcode Opcode);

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
  /// Exact source location for diagnostics that point at an instruction.
  SourceLocation Source;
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

/// Instruction flag bits stored in Inst::Flags.  Bits without a name here are
/// still local to the parser's encoding.
constexpr uint16_t InstFlagElementwise = 1u << 13;

/// Fixed-size instruction header. Operands and source information live in side
/// tables; the common header stays at 16 bytes.
struct Inst {
  Opcode Kind = Opcode::Unreachable;
  uint16_t Flags = 0;
  TypeId Type;
  uint32_t Operands = 0;
  NodeId ParseNode;

  bool is(Opcode Opcode) const { return Kind == Opcode; }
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
  /// Function carries the source-level `#[test]` attribute.
  bool IsTest = false;
  /// Function carries `#[ignore]` in addition to `#[test]`.
  bool IsTestIgnored = false;
  /// A `pub declare` is re-exported by this module's interface.
  bool IsExported = false;
  bool HasCExport = false;
  NameId CExportName;
  llvm::SmallVector<ValueId, 0> Params;
  llvm::SmallVector<NameId, 0> ParamNames;
  llvm::SmallVector<llvm::SmallVector<AttributeId, 0>, 0> ParamAttributes;
  llvm::SmallVector<BlockId, 0> Blocks;
  llvm::SmallVector<AttributeId, 0> Attributes;
  llvm::SmallVector<AttributeId, 0> ReturnAttributes;
  uint32_t AddressSpace = 0;
  /// Explicit minimum function alignment in bytes, zero when unspecified.
  uint64_t Alignment = 0;
  /// Explicit preferred function alignment in bytes, zero when unspecified.
  uint64_t PreferredAlignment = 0;
  NameId Section;
  NameId Partition;
  NameId Comdat;
  NameId Personality;
  /// Set when the personality operand is `ptr null`, which is distinct from an
  /// absent personality only at the source level.
  bool PersonalityIsNull = false;
  NameId GC;
  ConstantId PrefixData;
  ConstantId PrologueData;
  NameId TargetCpu;
  NameId TargetFeatures;
  NameId TuneCpu;
  DebugMetadataId DebugSubprogram;
  uint32_t DebugLine = 0;
  uint32_t DebugColumn = 0;
  /// Exact source location of the function definition.
  SourceLocation DebugSource;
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
  /// A `pub importC` binding is re-exported by this module's interface.
  bool IsExported = false;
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
  /// Sanitizer metadata bits: 1 no_sanitize_address, 2 no_sanitize_hwaddress,
  /// 4 sanitize_memtag, 8 sanitize_address_dyninit.
  uint8_t SanitizerMetadata = 0;
  /// llvm::CodeModel::Model, or -1 when the global does not set one.
  int8_t CodeModel = -1;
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
  /// Exact value of an integer metadata constant, or the exact bit pattern of
  /// a floating-point metadata constant. The width may exceed 64 bits.
  llvm::APInt IntValue;
  llvm::SmallVector<MetadataId, 0> Operands;
  llvm::SmallVector<uint64_t, 0> IntOperands;
};

class NameStore {
public:
  NameId add(llvm::StringRef Name);
  llvm::StringRef get(NameId Id) const;
  bool empty() const { return Names.empty(); }
  size_t size() const { return Names.size(); }

private:
  llvm::SmallVector<std::string, 0> Names;
  llvm::StringMap<uint32_t> Lookup;
};

class TypeStore {
public:
  TypeId add(Type Type);
  TypeId addVoid();
  TypeId addX86AMX();
  TypeId addInteger(unsigned Bits);
  TypeId addByte(unsigned Bits);
  TypeId addFloat(FloatKind Kind);
  /// Pointers are opaque: they record only the address space.
  TypeId addPointer(unsigned AddressSpace);
  TypeId addArray(TypeId Element, uint64_t Count);
  TypeId addVector(TypeId Element, uint64_t Count, bool Scalable);
  TypeId addStruct(llvm::ArrayRef<TypeId> Fields, bool Packed, NameId Name);
  TypeId addNamedStruct(NameId Name);
  void setStructBody(TypeId Id, llvm::ArrayRef<TypeId> Fields, bool Packed,
                     llvm::ArrayRef<NameId> FieldNames = {});
  void setStructFieldNames(TypeId Id, llvm::ArrayRef<NameId> Names);
  void copyStructFieldNames(TypeId From, TypeId To);
  llvm::ArrayRef<NameId> getStructFieldNames(TypeId Id) const;
  void setStructOpaque(TypeId Id, bool Opaque);
  void setStructModule(TypeId Id, NameId Module);
  NameId getStructModule(TypeId Id) const { return NameId(get(Id).Data3); }
  TypeId addFunction(TypeId Result, llvm::ArrayRef<TypeId> Params, bool VarArg);
  TypeId addTargetExt(NameId Name, llvm::ArrayRef<TypeId> Types,
                      llvm::ArrayRef<uint32_t> Integers);
  llvm::ArrayRef<uint32_t> getTargetExtIntegers(TypeId Id) const {
    const Type &Type = get(Id);
    return llvm::ArrayRef<uint32_t>(TargetExtIntegers)
        .slice(Type.Data3, Type.Reserved);
  }

  const Type &get(TypeId Id) const { return Types[Id.getRawEncoding()]; }
  Type &get(TypeId Id) { return Types[Id.getRawEncoding()]; }
  size_t size() const { return Types.size(); }
  size_t typeListSize() const { return TypeList.size(); }
  size_t targetExtIntegerCount() const { return TargetExtIntegers.size(); }
  llvm::ArrayRef<TypeId> getTypeList(uint32_t Start, uint32_t Count) const {
    return llvm::ArrayRef<TypeId>(TypeList).slice(Start, Count);
  }

  /// Changes whenever an existing type record is rewritten in a way that
  /// changes its layout. Appending new types does not bump it.
  uint64_t shapeVersion() const { return ShapeVersion; }

private:
  TypeId internScalar(TypeKind Kind, uint32_t Data0, uint32_t Data1);

  llvm::SmallVector<Type, 0> Types;
  llvm::SmallVector<TypeId, 0> TypeList;
  llvm::SmallVector<uint32_t, 0> TargetExtIntegers;
  llvm::DenseMap<uint64_t, TypeId> ScalarTypes;
  llvm::DenseMap<uint32_t, llvm::SmallVector<NameId, 0>> StructFieldNames;
  uint64_t ShapeVersion = 0;
};

class ConstantStore {
public:
  ConstantId addInteger(TypeId Type, const llvm::APInt &Value);
  ConstantId addFloat(TypeId Type, const llvm::APFloat &Value);
  ConstantId addSimple(ConstantKind Kind, TypeId Type);
  ConstantId addString(TypeId Type, llvm::StringRef Value);
  ConstantId addAggregate(ConstantKind Kind, TypeId Type,
                          llvm::ArrayRef<ConstantId> Elements);
  ConstantId addGlobal(TypeId Type, GlobalId Global);
  ConstantId addFunction(TypeId Type, FunctionId Function);
  /// `Flags` uses bit 0 for side effects, bit 1 for alignstack, bit 2 for the
  /// Intel dialect, and bit 3 for can-throw.
  ConstantId addInlineAsm(TypeId Type, llvm::StringRef AsmString,
                          llvm::StringRef Constraints, unsigned Flags);
  ConstantId addExpr(TypeId Type, unsigned Opcode,
                     llvm::ArrayRef<ConstantId> Operands);

  const Constant &get(ConstantId Id) const {
    return Constants[Id.getRawEncoding()];
  }
  Constant &get(ConstantId Id) { return Constants[Id.getRawEncoding()]; }
  const llvm::APInt &getInteger(ConstantId Id) const;
  const llvm::APFloat &getFloat(ConstantId Id) const;
  llvm::StringRef getString(ConstantId Id) const;
  llvm::StringRef getInlineAsmConstraints(ConstantId Id) const;
  llvm::ArrayRef<ConstantId> getElements(ConstantId Id) const;
  void remapFunctions(llvm::ArrayRef<uint32_t> Remap);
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
  ValueId add(ValueKind Kind, TypeId Type, uint32_t Data);
  const Value &get(ValueId Id) const { return Values[Id.getRawEncoding()]; }
  Value &get(ValueId Id) { return Values[Id.getRawEncoding()]; }
  size_t size() const { return Values.size(); }

private:
  llvm::SmallVector<Value, 0> Values;
};

class InstStore {
public:
  InstId add(Opcode Kind, TypeId Type, llvm::ArrayRef<ValueId> Operands,
             NodeId ParseNode, uint16_t Flags = 0);
  const Inst &get(InstId Id) const { return Insts[Id.getRawEncoding()]; }
  Inst &get(InstId Id) { return Insts[Id.getRawEncoding()]; }
  llvm::ArrayRef<ValueId> getOperands(InstId Id) const;
  void setOperands(InstId Id, llvm::ArrayRef<ValueId> Operands);
  uint32_t getOperandCount(InstId Id) const;
  NodeId getParseNode(InstId Id) const { return get(Id).ParseNode; }
  InstExtra &getExtra(InstId Id) { return Extras[Id.getRawEncoding()]; }
  const InstExtra &getExtra(InstId Id) const {
    return Extras[Id.getRawEncoding()];
  }
  llvm::MutableArrayRef<MetadataAttachment> getMetadataAttachments(InstId Id) {
    const InstExtra &Extra = getExtra(Id);
    return llvm::MutableArrayRef(MetadataAttachments)
        .slice(Extra.MetadataStart, Extra.MetadataCount);
  }
  llvm::ArrayRef<MetadataAttachment> getMetadataAttachments(InstId Id) const {
    const InstExtra &Extra = getExtra(Id);
    return llvm::ArrayRef(MetadataAttachments)
        .slice(Extra.MetadataStart, Extra.MetadataCount);
  }
  void addMetadataAttachment(InstId Id, MetadataAttachment Attachment);
  void addOperandBundle(InstId Id, NameId Tag, llvm::ArrayRef<ValueId> Inputs);
  llvm::ArrayRef<OperandBundle> getOperandBundles(InstId Id) const;
  void addAttribute(InstId Id, AttributeId Attribute);
  llvm::ArrayRef<AttributeId> getAttributes(InstId Id) const;
  void setReturnAttributes(InstId Id, llvm::ArrayRef<AttributeId> Attributes);
  llvm::ArrayRef<AttributeId> getReturnAttributes(InstId Id) const;
  void setArgumentAttributes(InstId Id, size_t Argument,
                             llvm::ArrayRef<AttributeId> Attributes);
  llvm::ArrayRef<AttributeId> getArgumentAttributes(InstId Id,
                                                    size_t Argument) const;
  llvm::ArrayRef<ValueId> getBundleInputs(const OperandBundle &Bundle) const {
    return llvm::ArrayRef<ValueId>(BundleInputs)
        .slice(Bundle.InputStart, Bundle.InputCount);
  }
  void setIndices(InstId Id, llvm::ArrayRef<unsigned> Indices);
  llvm::ArrayRef<unsigned> getIndices(InstId Id) const;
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
  /// Return and argument attribute lists only exist for call sites that carry
  /// them, so keep them in side tables instead of reserving an empty list for
  /// every instruction.
  llvm::DenseMap<uint32_t, llvm::SmallVector<AttributeId, 0>> ReturnAttributes;
  llvm::DenseMap<uint32_t,
                 llvm::SmallVector<llvm::SmallVector<AttributeId, 0>, 0>>
      ArgumentAttributes;
  llvm::SmallVector<unsigned, 0> Indices;
};

class BlockStore {
public:
  BlockId add(NameId Name, FunctionId Parent);
  Block &get(BlockId Id) { return Blocks[Id.getRawEncoding()]; }
  const Block &get(BlockId Id) const { return Blocks[Id.getRawEncoding()]; }
  void addInstruction(BlockId Block, InstId Inst) {
    Blocks[Block.getRawEncoding()].Insts.push_back(Inst);
  }
  void insertInstruction(BlockId Block, size_t Index, InstId Inst) {
    auto &Insts = Blocks[Block.getRawEncoding()].Insts;
    Insts.insert(Insts.begin() + Index, Inst);
  }
  size_t size() const { return Blocks.size(); }

private:
  llvm::SmallVector<Block, 0> Blocks;
};

class AttributeStore {
public:
  /// Attributes are immutable once stored, so identical records share one id.
  AttributeId add(Attribute Attribute);
  const Attribute &get(AttributeId Id) const {
    return Attributes[Id.getRawEncoding()];
  }
  size_t size() const { return Attributes.size(); }

private:
  llvm::SmallVector<Attribute, 0> Attributes;
  /// Hash to the first id holding a structurally equal attribute.
  llvm::DenseMap<uint64_t, llvm::SmallVector<AttributeId, 1>> Lookup;
};

class MetadataStore {
public:
  MetadataId add(Metadata Metadata);
  const Metadata &get(MetadataId Id) const {
    return MetadataNodes[Id.getRawEncoding()];
  }
  Metadata &get(MetadataId Id) { return MetadataNodes[Id.getRawEncoding()]; }
  size_t size() const { return MetadataNodes.size(); }

private:
  llvm::SmallVector<Metadata, 0> MetadataNodes;
};

class DebugMetadataStore {
public:
  DebugMetadataId add(DebugMetadata Metadata) {
    uint32_t Index = static_cast<uint32_t>(Nodes.size());
    Nodes.push_back(std::move(Metadata));
    return DebugMetadataId(Index);
  }
  const DebugMetadata &get(DebugMetadataId Id) const {
    return Nodes[Id.getRawEncoding()];
  }
  DebugMetadata &get(DebugMetadataId Id) { return Nodes[Id.getRawEncoding()]; }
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
  /// Source text of `alwaysinline` definitions, so importing modules can emit
  /// and inline a local copy.
  struct InlineFunction {
    NameId Name;
    std::string Text;
  };
  llvm::SmallVector<InlineFunction, 0> InlineFunctions;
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
  llvm::SmallVector<NameId, 0> InstNames;
  llvm::SmallVector<DebugLocation, 0> BlockDebugLocs;
  /// Identity used to validate the cached layout query state. Assigned on the
  /// first getTypeSize/getTypeAlign call; not part of the module contents.
  mutable uint64_t LayoutIdentity = 0;
};

/// Computes the size in bytes of a SemIR type for the given pointer width.
uint64_t getTypeSize(const Module &Module, TypeId Type,
                     unsigned PointerWidthBits = 64);

/// Returns the byte offset of a struct field, or nothing when the type is not
/// a sized struct or the index is out of range.
std::optional<uint64_t> getStructFieldOffset(const Module &Module, TypeId Type,
                                             unsigned Index,
                                             unsigned PointerWidthBits = 64);

/// Looks up a named struct field. Field names are compile-time only and are
/// erased before code generation.
std::optional<unsigned> findStructFieldIndex(const Module &Module, TypeId Type,
                                             llvm::StringRef Name);

/// Computes the ABI alignment in bytes of a SemIR type for the given pointer
/// width.
uint64_t getTypeAlign(const Module &Module, TypeId Type,
                      unsigned PointerWidthBits = 64);

} // namespace semir
} // namespace pllvm

#endif // PLLVM_SEMIR_SEMIR_H
