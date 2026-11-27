// SPDX-License-Identifier: Apache-2.0
#include "pllvm/SemIR/SemIR.h"

#include "llvm/ADT/StringSwitch.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/LLVMContext.h"

#include <algorithm>
#include <atomic>
#include <memory>

namespace pllvm {
namespace semir {

bool isTerminator(Opcode Opcode) {
  switch (Opcode) {
  case Opcode::Ret:
  case Opcode::Br:
  case Opcode::Switch:
  case Opcode::IndirectBr:
  case Opcode::Invoke:
  case Opcode::CallBr:
  case Opcode::Resume:
  case Opcode::Unreachable:
  case Opcode::CleanupRet:
  case Opcode::CatchRet:
  case Opcode::CatchSwitch:
  case Opcode::CatchPad:
  case Opcode::CleanupPad:
    return true;
  default:
    return false;
  }
}

llvm::StringRef getOpcodeName(Opcode Opcode) {
#define PLLVM_OPCODE(NAME)                                                     \
  case Opcode::NAME:                                                           \
    return #NAME;
  switch (Opcode) {
    PLLVM_OPCODE(Ret)
    PLLVM_OPCODE(Br)
    PLLVM_OPCODE(Switch)
    PLLVM_OPCODE(IndirectBr)
    PLLVM_OPCODE(Invoke)
    PLLVM_OPCODE(CallBr)
    PLLVM_OPCODE(Resume)
    PLLVM_OPCODE(Unreachable)
    PLLVM_OPCODE(FNeg)
    PLLVM_OPCODE(Add)
    PLLVM_OPCODE(FAdd)
    PLLVM_OPCODE(Sub)
    PLLVM_OPCODE(FSub)
    PLLVM_OPCODE(Mul)
    PLLVM_OPCODE(FMul)
    PLLVM_OPCODE(UDiv)
    PLLVM_OPCODE(SDiv)
    PLLVM_OPCODE(FDiv)
    PLLVM_OPCODE(URem)
    PLLVM_OPCODE(SRem)
    PLLVM_OPCODE(FRem)
    PLLVM_OPCODE(Shl)
    PLLVM_OPCODE(LShr)
    PLLVM_OPCODE(AShr)
    PLLVM_OPCODE(And)
    PLLVM_OPCODE(Or)
    PLLVM_OPCODE(Xor)
    PLLVM_OPCODE(BitExtract)
    PLLVM_OPCODE(BitInsert)
    PLLVM_OPCODE(ExtractElement)
    PLLVM_OPCODE(InsertElement)
    PLLVM_OPCODE(ShuffleVector)
    PLLVM_OPCODE(ExtractValue)
    PLLVM_OPCODE(InsertValue)
    PLLVM_OPCODE(Alloca)
    PLLVM_OPCODE(Load)
    PLLVM_OPCODE(Store)
    PLLVM_OPCODE(Fence)
    PLLVM_OPCODE(CmpXchg)
    PLLVM_OPCODE(AtomicRMW)
    PLLVM_OPCODE(GetElementPtr)
    PLLVM_OPCODE(Trunc)
    PLLVM_OPCODE(ZExt)
    PLLVM_OPCODE(SExt)
    PLLVM_OPCODE(FPTrunc)
    PLLVM_OPCODE(FPExt)
    PLLVM_OPCODE(FPToUI)
    PLLVM_OPCODE(FPToSI)
    PLLVM_OPCODE(UIToFP)
    PLLVM_OPCODE(SIToFP)
    PLLVM_OPCODE(PtrToInt)
    PLLVM_OPCODE(PtrToAddr)
    PLLVM_OPCODE(IntToPtr)
    PLLVM_OPCODE(BitCast)
    PLLVM_OPCODE(AddrSpaceCast)
    PLLVM_OPCODE(ICmp)
    PLLVM_OPCODE(FCmp)
    PLLVM_OPCODE(Phi)
    PLLVM_OPCODE(Select)
    PLLVM_OPCODE(Call)
    PLLVM_OPCODE(VAArg)
    PLLVM_OPCODE(LandingPad)
    PLLVM_OPCODE(CatchPad)
    PLLVM_OPCODE(CleanupPad)
    PLLVM_OPCODE(CleanupRet)
    PLLVM_OPCODE(CatchRet)
    PLLVM_OPCODE(CatchSwitch)
    PLLVM_OPCODE(Freeze)
    PLLVM_OPCODE(DsoLocalEquivalent)
    PLLVM_OPCODE(NoCFI)
    PLLVM_OPCODE(PtrAuth)
    PLLVM_OPCODE(DbgValue)
    PLLVM_OPCODE(DbgDeclare)
    PLLVM_OPCODE(DbgLabel)
  }
#undef PLLVM_OPCODE
  return "unknown";
}

namespace {

class LayoutTypes {
public:
  LayoutTypes(const Module &Module, unsigned PointerWidthBits)
      : Layout(Module.DataLayout.empty()
                   ? llvm::StringRef(PointerWidthBits == 32
                                         ? "e-p:32:32-i64:64-i128:128-"
                                           "f80:128-n8:16:32:64-S128"
                                         : "e-p:64:64-i64:64-i128:128-"
                                           "f80:128-n8:16:32:64-S128")
                   : llvm::StringRef(Module.DataLayout)),
        ModuleRef(Module) {}

  const llvm::DataLayout &layout() const { return Layout; }

  llvm::Type *get(TypeId TypeIdValue) {
    auto Cached = Cache.find(TypeIdValue.getRawEncoding());
    if (Cached != Cache.end())
      return Cached->second;
    const Type &Record = ModuleRef.Types.get(TypeIdValue);
    llvm::Type *Result = nullptr;
    switch (Record.Kind) {
    case TypeKind::Void:
    case TypeKind::Label:
    case TypeKind::Token:
    case TypeKind::Metadata:
    case TypeKind::Function:
      break;
    case TypeKind::Integer:
    case TypeKind::Byte:
      Result = llvm::IntegerType::get(Context, Record.Data0);
      break;
    case TypeKind::Float:
      switch (static_cast<FloatKind>(Record.Data0)) {
      case FloatKind::Half:
        Result = llvm::Type::getHalfTy(Context);
        break;
      case FloatKind::BFloat:
        Result = llvm::Type::getBFloatTy(Context);
        break;
      case FloatKind::Float:
        Result = llvm::Type::getFloatTy(Context);
        break;
      case FloatKind::Double:
        Result = llvm::Type::getDoubleTy(Context);
        break;
      case FloatKind::X86_FP80:
        Result = llvm::Type::getX86_FP80Ty(Context);
        break;
      case FloatKind::FP128:
        Result = llvm::Type::getFP128Ty(Context);
        break;
      case FloatKind::PPC_FP128:
        Result = llvm::Type::getPPC_FP128Ty(Context);
        break;
      }
      break;
    case TypeKind::Pointer:
      Result = llvm::PointerType::get(Context, Record.Data1);
      break;
    case TypeKind::Array:
      if (llvm::Type *Element = get(TypeId(Record.Data0)))
        Result = llvm::ArrayType::get(Element, Record.Data1);
      break;
    case TypeKind::Vector:
      if (llvm::Type *Element = get(TypeId(Record.Data0)))
        Result = llvm::FixedVectorType::get(Element, Record.Data1);
      break;
    case TypeKind::Struct: {
      auto *Structure = llvm::StructType::create(Context);
      Result = Structure;
      Cache[TypeIdValue.getRawEncoding()] = Result;
      llvm::SmallVector<llvm::Type *, 0> Fields;
      for (TypeId Field :
           ModuleRef.Types.getTypeList(Record.Data0, Record.Data1)) {
        llvm::Type *FieldType = get(Field);
        if (!FieldType) {
          Cache[TypeIdValue.getRawEncoding()] = nullptr;
          return nullptr;
        }
        Fields.push_back(FieldType);
      }
      Structure->setBody(Fields, (Record.Flags & 1) != 0);
      return Result;
    }
    case TypeKind::X86AMX:
      Result = llvm::Type::getX86_AMXTy(Context);
      break;
    case TypeKind::TargetExt:
      break;
    }
    Cache[TypeIdValue.getRawEncoding()] = Result;
    return Result;
  }

private:
  llvm::LLVMContext Context;
  llvm::DataLayout Layout;
  const Module &ModuleRef;
  llvm::DenseMap<uint32_t, llvm::Type *> Cache;
};

struct CachedLayout {
  const Module *Owner = nullptr;
  uint64_t Identity = 0;
  uint64_t ShapeVersion = 0;
  unsigned Width = 0;
  std::unique_ptr<LayoutTypes> Types;
};

} // namespace

static uint64_t nextLayoutIdentity() {
  static std::atomic<uint64_t> Next{1};
  return Next.fetch_add(1, std::memory_order_relaxed);
}

/// Returns a layout query state reused across queries for the same module.
/// Building the LLVM context and data layout is comparatively expensive, and
/// sizeof/alignof/offsetof queries are common in meta code. The identity makes
/// an address reused by a later module rebuild instead of reusing stale types,
/// and ShapeVersion catches struct bodies rewritten after a query.
static LayoutTypes &layoutFor(const Module &M, unsigned PointerWidthBits) {
  static thread_local CachedLayout Cached;
  if (M.LayoutIdentity == 0)
    M.LayoutIdentity = nextLayoutIdentity();
  if (Cached.Owner == &M && Cached.Identity == M.LayoutIdentity &&
      Cached.ShapeVersion == M.Types.shapeVersion() &&
      Cached.Width == PointerWidthBits)
    return *Cached.Types;
  Cached.Owner = &M;
  Cached.Identity = M.LayoutIdentity;
  Cached.ShapeVersion = M.Types.shapeVersion();
  Cached.Width = PointerWidthBits;
  Cached.Types = std::make_unique<LayoutTypes>(M, PointerWidthBits);
  return *Cached.Types;
}

uint64_t getTypeAlign(const Module &Module, TypeId Type,
                      unsigned PointerWidthBits) {
  LayoutTypes &Types = layoutFor(Module, PointerWidthBits);
  llvm::Type *LlvmType = Types.get(Type);
  if (!LlvmType || !LlvmType->isSized())
    return 1;
  return Types.layout().getABITypeAlign(LlvmType).value();
}

uint64_t getTypeSize(const Module &Module, TypeId Type,
                     unsigned PointerWidthBits) {
  LayoutTypes &Types = layoutFor(Module, PointerWidthBits);
  llvm::Type *LlvmType = Types.get(Type);
  if (!LlvmType || !LlvmType->isSized())
    return 0;
  return Types.layout().getTypeAllocSize(LlvmType);
}

std::optional<uint64_t> getStructFieldOffset(const Module &Module,
                                             TypeId TypeIdValue, unsigned Index,
                                             unsigned PointerWidthBits) {
  const Type &Record = Module.Types.get(TypeIdValue);
  if (Record.Kind != TypeKind::Struct || Index >= Record.Data1)
    return std::nullopt;
  LayoutTypes &Types = layoutFor(Module, PointerWidthBits);
  auto *Struct =
      llvm::dyn_cast_or_null<llvm::StructType>(Types.get(TypeIdValue));
  if (!Struct || !Struct->isSized())
    return std::nullopt;
  return Types.layout().getStructLayout(Struct)->getElementOffset(Index);
}

std::optional<unsigned> findStructFieldIndex(const Module &Module,
                                             TypeId TypeIdValue,
                                             llvm::StringRef Name) {
  const Type &Record = Module.Types.get(TypeIdValue);
  if (Record.Kind != TypeKind::Struct)
    return std::nullopt;
  llvm::ArrayRef<NameId> Names = Module.Types.getStructFieldNames(TypeIdValue);
  for (unsigned I = 0; I != Names.size(); ++I) {
    if (Names[I].isValid() && Module.Names.get(Names[I]) == Name)
      return I;
  }
  return std::nullopt;
}

} // namespace semir
} // namespace pllvm
