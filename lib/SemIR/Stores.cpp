// SPDX-License-Identifier: Apache-2.0
#include "pllvm/SemIR/SemIR.h"

#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/Support/ErrorHandling.h"

namespace pllvm {
namespace semir {

NameId NameStore::add(llvm::StringRef Name) {
  uint32_t Index = static_cast<uint32_t>(Names.size());
  auto [It, Inserted] = Lookup.try_emplace(Name, Index);
  if (!Inserted)
    return NameId(It->second);
  Names.push_back(Name.str());
  return NameId(Index);
}

llvm::StringRef NameStore::get(NameId Id) const {
  if (!Id.isValid() || Id.getRawEncoding() >= Names.size())
    return {};
  return Names[Id.getRawEncoding()];
}

TypeId TypeStore::add(Type Type) {
  uint32_t Index = static_cast<uint32_t>(Types.size());
  Types.push_back(Type);
  return TypeId(Index);
}

TypeId TypeStore::addVoid() {
  Type Type;
  Type.Kind = TypeKind::Void;
  return add(Type);
}

TypeId TypeStore::addX86AMX() {
  Type Type;
  Type.Kind = TypeKind::X86AMX;
  return add(Type);
}

TypeId TypeStore::internScalar(TypeKind Kind, uint32_t Data0, uint32_t Data1) {
  // Scalars are immutable and extremely common, so keep one record per
  // distinct kind, width, and address space.  Leave values that do not fit
  // the packed key uninterned rather than risk a collision.
  if (Data0 >= (1u << 24) || Data1 >= (1u << 24)) {
    Type Type;
    Type.Kind = Kind;
    Type.Data0 = Data0;
    Type.Data1 = Data1;
    return add(Type);
  }
  uint64_t Key = (static_cast<uint64_t>(Kind) << 56) |
                 (static_cast<uint64_t>(Data1) << 24) | Data0;
  auto It = ScalarTypes.find(Key);
  if (It != ScalarTypes.end())
    return It->second;
  Type Type;
  Type.Kind = Kind;
  Type.Data0 = Data0;
  Type.Data1 = Data1;
  TypeId Id = add(Type);
  ScalarTypes.insert({Key, Id});
  return Id;
}

TypeId TypeStore::addInteger(unsigned Bits) {
  return internScalar(TypeKind::Integer, Bits, 0);
}

TypeId TypeStore::addByte(unsigned Bits) {
  return internScalar(TypeKind::Byte, Bits, 0);
}

TypeId TypeStore::addFloat(FloatKind Kind) {
  return internScalar(TypeKind::Float, static_cast<uint32_t>(Kind), 0);
}

TypeId TypeStore::addPointer(unsigned AddressSpace) {
  return internScalar(TypeKind::Pointer, 0, AddressSpace);
}

TypeId TypeStore::addArray(TypeId Element, uint64_t Count) {
  Type Type;
  Type.Kind = TypeKind::Array;
  Type.Data0 = Element.getRawEncoding();
  Type.Data1 = static_cast<uint32_t>(Count);
  return add(Type);
}

TypeId TypeStore::addVector(TypeId Element, uint64_t Count, bool Scalable) {
  Type Type;
  Type.Kind = TypeKind::Vector;
  Type.Data0 = Element.getRawEncoding();
  Type.Data1 = static_cast<uint32_t>(Count);
  Type.Flags = Scalable ? 1 : 0;
  return add(Type);
}

TypeId TypeStore::addStruct(llvm::ArrayRef<TypeId> Fields, bool Packed,
                            NameId Name) {
  uint32_t Start = static_cast<uint32_t>(TypeList.size());
  TypeList.append(Fields.begin(), Fields.end());
  Type Type;
  Type.Kind = TypeKind::Struct;
  Type.Data0 = Start;
  Type.Data1 = static_cast<uint32_t>(Fields.size());
  Type.Data2 = Name.getRawEncoding();
  Type.Data3 = Id<TypeIdTag>::Invalid;
  Type.Flags = Packed ? 1 : 0;
  return add(Type);
}

TypeId TypeStore::addNamedStruct(NameId Name) {
  Type Type;
  Type.Kind = TypeKind::Struct;
  Type.Data2 = Name.getRawEncoding();
  Type.Data3 = Id<TypeIdTag>::Invalid;
  Type.Flags = 2; // opaque
  return add(Type);
}

void TypeStore::setStructBody(TypeId Id, llvm::ArrayRef<TypeId> Fields,
                              bool Packed, llvm::ArrayRef<NameId> FieldNames) {
  Type &Type = get(Id);
  uint32_t Start = static_cast<uint32_t>(TypeList.size());
  TypeList.append(Fields.begin(), Fields.end());
  Type.Kind = TypeKind::Struct;
  Type.Data0 = Start;
  Type.Data1 = static_cast<uint32_t>(Fields.size());
  Type.Flags = Packed ? 1 : 0;
  setStructFieldNames(Id, FieldNames);
  ++ShapeVersion;
}

void TypeStore::setStructFieldNames(TypeId Id, llvm::ArrayRef<NameId> Names) {
  if (llvm::all_of(Names, [](NameId Name) { return !Name.isValid(); })) {
    StructFieldNames.erase(Id.getRawEncoding());
    return;
  }
  StructFieldNames[Id.getRawEncoding()].assign(Names.begin(), Names.end());
}

void TypeStore::copyStructFieldNames(TypeId From, TypeId To) {
  auto It = StructFieldNames.find(From.getRawEncoding());
  if (It == StructFieldNames.end()) {
    StructFieldNames.erase(To.getRawEncoding());
    return;
  }
  StructFieldNames[To.getRawEncoding()] = It->second;
}

llvm::ArrayRef<NameId> TypeStore::getStructFieldNames(TypeId Id) const {
  auto It = StructFieldNames.find(Id.getRawEncoding());
  if (It == StructFieldNames.end())
    return {};
  return It->second;
}

void TypeStore::setStructOpaque(TypeId Id, bool Opaque) {
  Type &Type = get(Id);
  if (Opaque)
    Type.Flags |= 2;
  else
    Type.Flags &= ~2;
}

void TypeStore::setStructModule(TypeId Id, NameId Module) {
  get(Id).Data3 = Module.isValid() ? Module.getRawEncoding() : ~0u;
}

TypeId TypeStore::addTargetExt(NameId Name, llvm::ArrayRef<TypeId> Types,
                               llvm::ArrayRef<uint32_t> NewIntegers) {
  uint32_t TypeStart = static_cast<uint32_t>(TypeList.size());
  TypeList.append(Types.begin(), Types.end());
  uint32_t IntegerStart = static_cast<uint32_t>(TargetExtIntegers.size());
  TargetExtIntegers.append(NewIntegers.begin(), NewIntegers.end());
  Type Type;
  Type.Kind = TypeKind::TargetExt;
  Type.Data0 = Name.getRawEncoding();
  Type.Data1 = TypeStart;
  Type.Data2 = static_cast<uint32_t>(Types.size());
  Type.Data3 = IntegerStart;
  if (NewIntegers.size() > 0xffff)
    llvm_unreachable("target extension integer parameter count overflow");
  Type.Reserved = static_cast<uint16_t>(NewIntegers.size());
  return add(Type);
}

TypeId TypeStore::addFunction(TypeId Result, llvm::ArrayRef<TypeId> Params,
                              bool VarArg) {
  uint32_t Start = static_cast<uint32_t>(TypeList.size());
  TypeList.append(Params.begin(), Params.end());
  Type Type;
  Type.Kind = TypeKind::Function;
  Type.Data0 = Result.getRawEncoding();
  Type.Data1 = Start;
  Type.Data2 = static_cast<uint32_t>(Params.size());
  Type.Flags = VarArg ? 1 : 0;
  return add(Type);
}

ConstantId ConstantStore::addInteger(TypeId Type, const llvm::APInt &Value) {
  uint32_t Index = static_cast<uint32_t>(Integers.size());
  Integers.push_back(Value);
  Constant Constant;
  Constant.Kind = ConstantKind::Integer;
  Constant.Type = Type;
  Constant.Data0 = Index;
  uint32_t Id = static_cast<uint32_t>(Constants.size());
  Constants.push_back(Constant);
  return ConstantId(Id);
}

ConstantId ConstantStore::addFloat(TypeId Type, const llvm::APFloat &Value) {
  uint32_t Index = static_cast<uint32_t>(Floats.size());
  Floats.push_back(Value);
  Constant Constant;
  Constant.Kind = ConstantKind::Float;
  Constant.Type = Type;
  Constant.Data0 = Index;
  uint32_t Id = static_cast<uint32_t>(Constants.size());
  Constants.push_back(Constant);
  return ConstantId(Id);
}

ConstantId ConstantStore::addSimple(ConstantKind Kind, TypeId Type) {
  Constant Constant;
  Constant.Kind = Kind;
  Constant.Type = Type;
  uint32_t Id = static_cast<uint32_t>(Constants.size());
  Constants.push_back(Constant);
  return ConstantId(Id);
}

ConstantId ConstantStore::addString(TypeId Type, llvm::StringRef Value) {
  uint32_t Index = static_cast<uint32_t>(Strings.size());
  Strings.push_back(Value.str());
  Constant Constant;
  Constant.Kind = ConstantKind::String;
  Constant.Type = Type;
  Constant.Data0 = Index;
  uint32_t Id = static_cast<uint32_t>(Constants.size());
  Constants.push_back(Constant);
  return ConstantId(Id);
}

ConstantId ConstantStore::addAggregate(ConstantKind Kind, TypeId Type,
                                       llvm::ArrayRef<ConstantId> NewElements) {
  uint32_t Start = static_cast<uint32_t>(Elements.size());
  Elements.append(NewElements.begin(), NewElements.end());
  Constant Constant;
  Constant.Kind = Kind;
  Constant.Type = Type;
  Constant.Data0 = Start;
  Constant.Data1 = static_cast<uint32_t>(NewElements.size());
  uint32_t Id = static_cast<uint32_t>(Constants.size());
  Constants.push_back(Constant);
  return ConstantId(Id);
}

ConstantId ConstantStore::addGlobal(TypeId Type, GlobalId Global) {
  Constant Constant;
  Constant.Kind = ConstantKind::Global;
  Constant.Type = Type;
  Constant.Data0 = Global.getRawEncoding();
  uint32_t Id = static_cast<uint32_t>(Constants.size());
  Constants.push_back(Constant);
  return ConstantId(Id);
}

ConstantId ConstantStore::addInlineAsm(TypeId Type, llvm::StringRef AsmString,
                                       llvm::StringRef Constraints,
                                       bool SideEffects) {
  uint32_t AsmIndex = static_cast<uint32_t>(Strings.size());
  Strings.push_back(AsmString.str());
  uint32_t ConstraintIndex = static_cast<uint32_t>(Strings.size());
  Strings.push_back(Constraints.str());
  Constant Constant;
  Constant.Kind = ConstantKind::InlineAsm;
  Constant.Type = Type;
  Constant.Data0 = AsmIndex;
  Constant.Data1 = ConstraintIndex;
  Constant.Data2 = SideEffects ? 1 : 0;
  uint32_t Id = static_cast<uint32_t>(Constants.size());
  Constants.push_back(Constant);
  return ConstantId(Id);
}

ConstantId ConstantStore::addFunction(TypeId Type, FunctionId Function) {
  Constant Constant;
  Constant.Kind = ConstantKind::Function;
  Constant.Type = Type;
  Constant.Data0 = Function.getRawEncoding();
  uint32_t Id = static_cast<uint32_t>(Constants.size());
  Constants.push_back(Constant);
  return ConstantId(Id);
}

ConstantId ConstantStore::addExpr(TypeId Type, unsigned Opcode,
                                  llvm::ArrayRef<ConstantId> Operands) {
  uint32_t Start = static_cast<uint32_t>(Elements.size());
  Elements.append(Operands.begin(), Operands.end());
  Constant Constant;
  Constant.Kind = ConstantKind::Expr;
  Constant.Type = Type;
  Constant.Data0 = Opcode;
  Constant.Data1 = Start;
  Constant.Data2 = static_cast<uint32_t>(Operands.size());
  uint32_t Id = static_cast<uint32_t>(Constants.size());
  Constants.push_back(Constant);
  return ConstantId(Id);
}

const llvm::APInt &ConstantStore::getInteger(ConstantId Id) const {
  return Integers[get(Id).Data0];
}

const llvm::APFloat &ConstantStore::getFloat(ConstantId Id) const {
  return Floats[get(Id).Data0];
}

llvm::StringRef ConstantStore::getString(ConstantId Id) const {
  return Strings[get(Id).Data0];
}
llvm::StringRef ConstantStore::getInlineAsmConstraints(ConstantId Id) const {
  return Strings[Constants[Id.getRawEncoding()].Data1];
}

void ConstantStore::remapFunctions(llvm::ArrayRef<uint32_t> Remap) {
  for (Constant &Constant : Constants) {
    if (Constant.Kind != ConstantKind::Function)
      continue;
    if (Constant.Data0 < Remap.size() && Remap[Constant.Data0] != ~0u)
      Constant.Data0 = Remap[Constant.Data0];
  }
}

llvm::ArrayRef<ConstantId> ConstantStore::getElements(ConstantId Id) const {
  const Constant &Constant = get(Id);
  uint32_t Start =
      Constant.Kind == ConstantKind::Expr ? Constant.Data1 : Constant.Data0;
  uint32_t Count =
      Constant.Kind == ConstantKind::Expr ? Constant.Data2 : Constant.Data1;
  if (Start > Elements.size() || Count > Elements.size() - Start)
    return {};
  return llvm::ArrayRef<ConstantId>(Elements).slice(Start, Count);
}

ValueId ValueStore::add(ValueKind Kind, TypeId Type, uint32_t Data) {
  uint32_t Index = static_cast<uint32_t>(Values.size());
  Value Value;
  Value.Kind = Kind;
  Value.Type = Type;
  Value.Data = Data;
  Values.push_back(Value);
  return ValueId(Index);
}

InstId InstStore::add(Opcode Kind, TypeId Type,
                      llvm::ArrayRef<ValueId> NewOperands, NodeId ParseNode,
                      uint16_t Flags) {
  uint32_t InstIndex = static_cast<uint32_t>(Insts.size());
  uint32_t OperandStart = static_cast<uint32_t>(Operands.size());
  Operands.append(NewOperands.begin(), NewOperands.end());
  OperandRange Range;
  Range.Start = OperandStart;
  Range.Count = static_cast<uint32_t>(NewOperands.size());
  OperandRanges.push_back(Range);

  Inst Inst;
  Inst.Kind = Kind;
  Inst.Flags = Flags;
  Inst.Type = Type;
  Inst.Operands = InstIndex;
  Inst.ParseNode = ParseNode;
  Insts.push_back(Inst);
  Extras.emplace_back();
  return InstId(InstIndex);
}

/// Appends \p Element to the range an instruction owns in \p Storage.
///
/// Attachments can be added to existing instructions in any order, for example
/// by a proc macro that interleaves calls for different instructions. The
/// backing storage is append-only, so an earlier slice may no longer end at
/// the end of the storage; move it before appending so every slice stays
/// contiguous.
template <typename T>
static void appendToInstructionRange(llvm::SmallVectorImpl<T> &Storage,
                                     uint32_t &Start, uint32_t &Count,
                                     const T &Element) {
  if (Count == 0) {
    Start = static_cast<uint32_t>(Storage.size());
  } else if (Start + Count != Storage.size()) {
    llvm::SmallVector<T, 4> Existing(Storage.begin() + Start,
                                     Storage.begin() + Start + Count);
    Start = static_cast<uint32_t>(Storage.size());
    Storage.append(Existing.begin(), Existing.end());
  }
  ++Count;
  Storage.push_back(Element);
}

void InstStore::addMetadataAttachment(InstId Id,
                                      MetadataAttachment Attachment) {
  InstExtra &Extra = getExtra(Id);
  appendToInstructionRange(MetadataAttachments, Extra.MetadataStart,
                           Extra.MetadataCount, Attachment);
}

void InstStore::addOperandBundle(InstId Id, NameId Tag,
                                 llvm::ArrayRef<ValueId> NewInputs) {
  InstExtra &Extra = getExtra(Id);
  OperandBundle Bundle;
  Bundle.Tag = Tag;
  Bundle.InputStart = static_cast<uint32_t>(BundleInputs.size());
  Bundle.InputCount = static_cast<uint32_t>(NewInputs.size());
  BundleInputs.append(NewInputs.begin(), NewInputs.end());
  appendToInstructionRange(OperandBundles, Extra.BundleStart, Extra.BundleCount,
                           Bundle);
}

void InstStore::addAttribute(InstId Id, AttributeId Attribute) {
  InstExtra &Extra = getExtra(Id);
  appendToInstructionRange(InstructionAttributes, Extra.AttributeStart,
                           Extra.AttributeCount, Attribute);
}

llvm::ArrayRef<AttributeId> InstStore::getAttributes(InstId Id) const {
  const InstExtra &Extra = getExtra(Id);
  return llvm::ArrayRef<AttributeId>(InstructionAttributes)
      .slice(Extra.AttributeStart, Extra.AttributeCount);
}

void InstStore::setReturnAttributes(InstId Id,
                                    llvm::ArrayRef<AttributeId> Attributes) {
  if (Id.getRawEncoding() >= Insts.size())
    return;
  if (Attributes.empty()) {
    auto It = ReturnAttributes.find(Id.getRawEncoding());
    if (It != ReturnAttributes.end())
      It->second.clear();
    return;
  }
  ReturnAttributes[Id.getRawEncoding()].assign(Attributes.begin(),
                                               Attributes.end());
}

llvm::ArrayRef<AttributeId> InstStore::getReturnAttributes(InstId Id) const {
  if (Id.getRawEncoding() >= Insts.size())
    return {};
  auto It = ReturnAttributes.find(Id.getRawEncoding());
  if (It == ReturnAttributes.end())
    return {};
  return It->second;
}

void InstStore::setArgumentAttributes(InstId Id, size_t Argument,
                                      llvm::ArrayRef<AttributeId> Attributes) {
  if (Id.getRawEncoding() >= Insts.size())
    return;
  auto &Arguments = ArgumentAttributes[Id.getRawEncoding()];
  if (Arguments.size() <= Argument)
    Arguments.resize(Argument + 1);
  Arguments[Argument].assign(Attributes.begin(), Attributes.end());
}

llvm::ArrayRef<AttributeId>
InstStore::getArgumentAttributes(InstId Id, size_t Argument) const {
  if (Id.getRawEncoding() >= Insts.size())
    return {};
  auto It = ArgumentAttributes.find(Id.getRawEncoding());
  if (It == ArgumentAttributes.end() || Argument >= It->second.size())
    return {};
  return It->second[Argument];
}

llvm::ArrayRef<OperandBundle> InstStore::getOperandBundles(InstId Id) const {
  const InstExtra &Extra = getExtra(Id);
  return llvm::ArrayRef<OperandBundle>(OperandBundles)
      .slice(Extra.BundleStart, Extra.BundleCount);
}

void InstStore::setIndices(InstId Id, llvm::ArrayRef<unsigned> NewIndices) {
  InstExtra &Extra = getExtra(Id);
  Extra.IndexStart = static_cast<uint32_t>(Indices.size());
  Extra.IndexCount = static_cast<uint32_t>(NewIndices.size());
  Indices.append(NewIndices.begin(), NewIndices.end());
}

llvm::ArrayRef<unsigned> InstStore::getIndices(InstId Id) const {
  const InstExtra &Extra = getExtra(Id);
  return llvm::ArrayRef<unsigned>(Indices).slice(Extra.IndexStart,
                                                 Extra.IndexCount);
}

void InstStore::setOperands(InstId Id, llvm::ArrayRef<ValueId> NewOperands) {
  OperandRange &Range = OperandRanges[Id.getRawEncoding()];
  Range.Start = static_cast<uint32_t>(Operands.size());
  Range.Count = static_cast<uint32_t>(NewOperands.size());
  Operands.append(NewOperands.begin(), NewOperands.end());
}

llvm::ArrayRef<ValueId> InstStore::getOperands(InstId Id) const {
  const OperandRange &Range = OperandRanges[Id.getRawEncoding()];
  return llvm::ArrayRef<ValueId>(Operands).slice(Range.Start, Range.Count);
}

uint32_t InstStore::getOperandCount(InstId Id) const {
  return OperandRanges[Id.getRawEncoding()].Count;
}

BlockId BlockStore::add(NameId Name, FunctionId Parent) {
  Block Block;
  Block.Name = Name;
  Block.Parent = Parent;
  uint32_t Id = static_cast<uint32_t>(Blocks.size());
  Blocks.push_back(std::move(Block));
  return BlockId(Id);
}

static uint64_t attributeHash(const Attribute &Attribute) {
  uint64_t Key = llvm::hash_combine(
      static_cast<unsigned>(Attribute.Kind), Attribute.Name.getRawEncoding(),
      Attribute.Value, Attribute.Type.getRawEncoding(), Attribute.Data0,
      Attribute.Data1, Attribute.Text.getRawEncoding(), Attribute.Values.size(),
      Attribute.Types.size());
  for (uint64_t Value : Attribute.Values)
    Key = llvm::hash_combine(Key, Value);
  for (TypeId Type : Attribute.Types)
    Key = llvm::hash_combine(Key, Type.getRawEncoding());
  return Key;
}

static bool attributesEqual(const Attribute &Lhs, const Attribute &Rhs) {
  return Lhs.Kind == Rhs.Kind && Lhs.Name == Rhs.Name &&
         Lhs.Value == Rhs.Value && Lhs.Type == Rhs.Type &&
         Lhs.Values == Rhs.Values && Lhs.Types == Rhs.Types &&
         Lhs.Data0 == Rhs.Data0 && Lhs.Data1 == Rhs.Data1 &&
         Lhs.Text == Rhs.Text;
}

AttributeId AttributeStore::add(Attribute Attribute) {
  llvm::SmallVector<AttributeId, 1> &Bucket = Lookup[attributeHash(Attribute)];
  for (AttributeId Existing : Bucket)
    if (attributesEqual(Attributes[Existing.getRawEncoding()], Attribute))
      return Existing;
  uint32_t Id = static_cast<uint32_t>(Attributes.size());
  Attributes.push_back(std::move(Attribute));
  Bucket.push_back(AttributeId(Id));
  return AttributeId(Id);
}

MetadataId MetadataStore::add(Metadata Metadata) {
  uint32_t Id = static_cast<uint32_t>(MetadataNodes.size());
  MetadataNodes.push_back(std::move(Metadata));
  return MetadataId(Id);
}

} // namespace semir
} // namespace pllvm
