// SPDX-License-Identifier: Apache-2.0
#include "LoweringInternal.h"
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

namespace pllvm::lowering {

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

} // namespace pllvm::lowering
