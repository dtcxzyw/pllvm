// SPDX-License-Identifier: Apache-2.0
#include "LoweringInternal.h"
#include "PredicateEncoding.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/ADT/Twine.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/FMF.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/ModRef.h"

using namespace llvm;

namespace pllvm::lowering {

Lowering::AttributeInfo &Lowering::computeAttributeInfo(semir::AttributeId Id) {
  if (AttributeCache.empty())
    AttributeCache.resize(Sem.Attributes.size());
  AttributeInfo &Info = AttributeCache[Id.getRawEncoding()];
  StringRef Name = Sem.Names.get(Sem.Attributes.get(Id).Name);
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
  StringRef Name = Sem.Names.get(Attr.Name);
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
    StringRef ActualName = Name;
    StringRef Value;
    size_t Equals = Name.find('=');
    if (Equals != StringRef::npos) {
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
        Context, MemoryEffects::createFromIntValue(Attr.Data0));
  case semir::AttributeKind::Captures:
    return llvm::Attribute::getWithCaptureInfo(
        Context, CaptureInfo::createFromIntValue(Attr.Data0));
  case semir::AttributeKind::AllocSize: {
    std::optional<unsigned> NumElems;
    if (!Attr.Values.empty())
      NumElems = static_cast<unsigned>(Attr.Values[0]);
    return llvm::Attribute::getWithAllocSizeArgs(
        Context, static_cast<unsigned>(Attr.Value), NumElems);
  }
  case semir::AttributeKind::Range: {
    llvm::Type *RangeType = getType(Attr.Type);
    auto *IntegerType = dyn_cast<llvm::IntegerType>(RangeType);
    if (!IntegerType)
      return llvm::Attribute();
    StringRef Payload = Sem.Names.get(Attr.Text);
    SmallVector<StringRef, 2> Parts;
    Payload.split(Parts, ' ', /*MaxSplit=*/-1, /*KeepEmpty=*/false);
    if (Parts.size() != 2)
      return llvm::Attribute();
    unsigned Width = IntegerType->getBitWidth();
    APInt Low(Width, Parts[0], 10);
    APInt High(Width, Parts[1], 10);
    ConstantRange Range(Low, High);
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
    StringRef Payload = Sem.Names.get(Attr.Text);
    SmallVector<StringRef, 4> Parts;
    Payload.split(Parts, ',', /*MaxSplit=*/-1, /*KeepEmpty=*/false);
    for (StringRef Part : Parts) {
      Part = Part.trim();
      Kind |= StringSwitch<uint64_t>(Part)
                  .Case("alloc", static_cast<uint64_t>(AllocFnKind::Alloc))
                  .Case("realloc", static_cast<uint64_t>(AllocFnKind::Realloc))
                  .Case("free", static_cast<uint64_t>(AllocFnKind::Free))
                  .Case("uninitialized",
                        static_cast<uint64_t>(AllocFnKind::Uninitialized))
                  .Case("zeroed", static_cast<uint64_t>(AllocFnKind::Zeroed))
                  .Case("aligned", static_cast<uint64_t>(AllocFnKind::Aligned))
                  .Default(0);
    }
    return llvm::Attribute::getWithAllocKind(Context,
                                             static_cast<AllocFnKind>(Kind));
  }
  case semir::AttributeKind::NoFPClass:
    return llvm::Attribute::getWithNoFPClass(
        Context, static_cast<FPClassTest>(Attr.Data0));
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
    StringRef Payload = Sem.Names.get(Attr.Text);
    SmallVector<ConstantRange, 2> Ranges;
    while (!Payload.empty()) {
      Payload = Payload.drop_front(Payload.find_first_not_of(",()"));
      if (Payload.empty())
        break;
      size_t Close = Payload.find(')');
      StringRef RangeText = Payload.take_front(Close);
      StringRef LowText;
      StringRef HighText;
      std::tie(LowText, HighText) = RangeText.split(',');
      LowText = LowText.trim();
      HighText = HighText.trim();
      uint64_t Low = 0;
      uint64_t High = 0;
      if (LowText.getAsInteger(10, Low) || HighText.getAsInteger(10, High))
        break;
      Ranges.emplace_back(APInt(64, Low), APInt(64, High));
      Payload = Close == StringRef::npos ? StringRef()
                                         : Payload.drop_front(Close + 1);
    }
    if (Ranges.empty())
      return llvm::Attribute();
    return llvm::Attribute::get(Context, llvm::Attribute::Initializes,
                                ArrayRef<ConstantRange>(Ranges));
  }
  case semir::AttributeKind::UWTable:
    return llvm::Attribute::getWithUWTableKind(
        Context, static_cast<UWTableKind>(Attr.Value));
  case semir::AttributeKind::DenormalFPEnv: {
    StringRef Payload = Sem.Names.get(Attr.Text);
    auto ParseMode = [](StringRef Text) {
      DenormalMode::DenormalModeKind Output =
          StringSwitch<DenormalMode::DenormalModeKind>(Text)
              .Case("ieee", DenormalMode::IEEE)
              .Case("preservesign", DenormalMode::PreserveSign)
              .Case("positivezero", DenormalMode::PositiveZero)
              .Case("dynamic", DenormalMode::Dynamic)
              .Default(DenormalMode::Invalid);
      return Output;
    };
    auto ParseEntry = [&](StringRef Text) {
      StringRef OutputText;
      StringRef InputText;
      std::tie(OutputText, InputText) = Text.split('|');
      auto Output = ParseMode(OutputText.trim());
      auto Input = InputText.empty() ? Output : ParseMode(InputText.trim());
      return DenormalMode(Output, Input);
    };
    SmallVector<StringRef, 2> Entries;
    Payload.split(Entries, ',', /*MaxSplit=*/-1, /*KeepEmpty=*/false);
    DenormalMode DefaultMode = DenormalMode::getIEEE();
    DenormalMode FloatMode = DenormalMode::getInvalid();
    for (StringRef Entry : Entries) {
      Entry = Entry.trim();
      StringRef TypeText;
      StringRef ModeText;
      std::tie(TypeText, ModeText) = Entry.split(':');
      if (!ModeText.empty())
        FloatMode = ParseEntry(ModeText);
      else
        DefaultMode = ParseEntry(TypeText);
    }
    return llvm::Attribute::get(
        Context, llvm::Attribute::DenormalFPEnv,
        static_cast<uint64_t>(
            DenormalFPEnv(DefaultMode, FloatMode).toIntValue()));
  }
  case semir::AttributeKind::DeadOnReturn:
    return llvm::Attribute::getWithDeadOnReturnInfo(
        Context, Attr.Values.empty() ? DeadOnReturnInfo()
                                     : DeadOnReturnInfo(Attr.Value));
  }
  return llvm::Attribute();
}

AttributeSet
Lowering::getAttributeSet(ArrayRef<semir::AttributeId> Attributes) {
  AttrBuilder Builder(Context);
  for (semir::AttributeId Id : Attributes) {
    llvm::Attribute Attribute = getAttribute(Id);
    if (Attribute.isValid())
      Builder.addAttribute(Attribute);
  }
  return AttributeSet::get(Context, Builder);
}

AttributeList Lowering::getAttributeList(const semir::Function &Function) {
  SmallVector<AttributeSet, 4> Sets;
  Sets.resize(
      std::max(Function.Params.size(), Function.ParamAttributes.size()) + 1);
  AttrBuilder ReturnBuilder(Context);
  for (semir::AttributeId Id : Function.ReturnAttributes)
    if (llvm::Attribute Attr = getAttribute(Id); Attr.isValid())
      ReturnBuilder.addAttribute(Attr);
  Sets[0] = AttributeSet::get(Context, ReturnBuilder);
  for (size_t I = 0; I != Function.ParamAttributes.size(); ++I) {
    AttrBuilder Builder(Context);
    bool Any = false;
    for (semir::AttributeId Id : Function.ParamAttributes[I]) {
      llvm::Attribute Attr = getAttribute(Id);
      if (!Attr.isValid())
        continue;
      Builder.addAttribute(Attr);
      Any = true;
    }
    if (Any)
      Sets[I + 1] = AttributeSet::get(Context, Builder);
  }
  AttrBuilder FunctionBuilder(Context);
  for (semir::AttributeId Id : Function.Attributes) {
    llvm::Attribute Attr = getAttribute(Id);
    if (Attr.isValid())
      FunctionBuilder.addAttribute(Attr);
  }
  AttributeSet FunctionSet = AttributeSet::get(Context, FunctionBuilder);
  return AttributeList::get(Context, FunctionSet, Sets[0],
                            ArrayRef<AttributeSet>(Sets).drop_front());
}

void Lowering::applyAttributes(const semir::Function &Function,
                               llvm::Function *LlvmFn) {
  LlvmFn->setAttributes(getAttributeList(Function));
  if (Function.Alignment)
    LlvmFn->setAlignment(llvm::Align(Function.Alignment));
  if (Function.PreferredAlignment)
    LlvmFn->setPreferredAlignment(MaybeAlign(Function.PreferredAlignment));
  // Sections are attached in lowerFunction because they are not attributes.
}

FastMathFlags Lowering::getFastMath(semir::InstId Id,
                                    const semir::Function &Function,
                                    bool AllowDefaults) const {
  FastMathFlags Flags;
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
  if (Opcode == semir::Opcode::FCmp)
    return decodeFCmpPredicate(Predicate);
  return decodeICmpPredicate(Predicate);
}

AtomicOrdering Lowering::getAtomicOrdering(uint16_t Encoded) const {
  switch (Encoded) {
  case 1:
    return AtomicOrdering::Unordered;
  case 2:
    return AtomicOrdering::Monotonic;
  case 4:
    return AtomicOrdering::Acquire;
  case 5:
    return AtomicOrdering::Release;
  case 6:
    return AtomicOrdering::AcquireRelease;
  default:
    return AtomicOrdering::SequentiallyConsistent;
  }
}

SyncScope::ID Lowering::getSyncScope(uint32_t Encoded) const {
  if (Encoded == semir::NameId::Invalid)
    return SyncScope::System;
  return Context.getOrInsertSyncScopeID(Sem.Names.get(semir::NameId(Encoded)));
}

} // namespace pllvm::lowering
