// SPDX-License-Identifier: Apache-2.0
#include "VaList.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

namespace {

using ByteBuffer = std::vector<Byte>;

enum class X86ChunkClass { Integer, Sse, SseUp };

struct X86Class {
  bool Memory = false;
  bool SingleFpSlot = false;
  SmallVector<X86ChunkClass, 2> Chunks;

  unsigned gpSlots() const {
    return static_cast<unsigned>(llvm::count(Chunks, X86ChunkClass::Integer));
  }

  unsigned fpSlots() const {
    if (SingleFpSlot)
      return 1;
    return static_cast<unsigned>(llvm::count(Chunks, X86ChunkClass::Sse));
  }
};

struct X86Leaf {
  Type *Ty;
  uint64_t Offset;
};

struct AArch64Class {
  unsigned GpSlots = 0;
  unsigned FpSlots = 0;
  bool ByRef = false;
  bool HFA = false;
  SmallVector<uint64_t, 4> HfaOffsets;
  Type *HfaElemTy = nullptr;
};

} // namespace

static AnyValue addPtr(const AnyValue &Ptr, uint64_t Offset) {
  const APInt &Address = Ptr.asPointer().address();
  return AnyValue(Ptr.asPointer().getWithNewAddr(
      Address + APInt(Address.getBitWidth(), Offset)));
}

static AnyValue addPtrSigned(const AnyValue &Ptr, int64_t Offset) {
  const APInt &Address = Ptr.asPointer().address();
  if (Offset == 0)
    return Ptr;
  uint64_t Magnitude = Offset < 0 ? uint64_t(-Offset) : uint64_t(Offset);
  APInt Delta(Address.getBitWidth(), Magnitude);
  APInt NewAddress = Offset < 0 ? Address - Delta : Address + Delta;
  return AnyValue(Ptr.asPointer().getWithNewAddr(NewAddress));
}

static uint64_t pointerAddressLow64(const AnyValue &Ptr) {
  const APInt &Address = Ptr.asPointer().address();
  if (Address.getBitWidth() <= 64)
    return Address.getZExtValue();
  return Address.trunc(64).getZExtValue();
}

static uint64_t alignPtrOffset(const AnyValue &Ptr, uint64_t Alignment) {
  if (Alignment <= 1)
    return 0;
  uint64_t Low = pointerAddressLow64(Ptr) & (Alignment - 1);
  return Low == 0 ? 0 : Alignment - Low;
}

static AnyValue alignPtr(const AnyValue &Ptr, uint64_t Alignment) {
  return addPtr(Ptr, alignPtrOffset(Ptr, Alignment));
}

static AnyValue makeI32(int64_t Value) {
  return AnyValue(
      APInt(32, static_cast<uint64_t>(static_cast<uint32_t>(Value))));
}

static Type *getInt32Ty(Context &Ctx) {
  return Type::getInt32Ty(Ctx.getContext());
}

static Type *getPtrTy(Context &Ctx) {
  return PointerType::get(Ctx.getContext(), 0);
}

static bool validateVaListPointer(ExecutorBase &Exec, const AnyValue &Ptr,
                                  uint64_t Size, uint64_t Alignment,
                                  bool IsStore, StringRef Name) {
  if (Ptr.isPoison()) {
    Exec.reportImmediateUB() << Name << ": poison va_list pointer.";
    return false;
  }
  if (!Ptr.isPointer()) {
    Exec.reportError() << Name << ": va_list argument is not a pointer.";
    return false;
  }
  if (!Exec.verifyMemAccess(Ptr.asPointer(), Size, Align(Alignment), IsStore)
           .first)
    return false;
  return true;
}

static ByteBuffer serializeValue(Context &Ctx, const AnyValue &Val, Type *Ty) {
  uint64_t Size = Ctx.getEffectiveTypeStoreSize(Ty);
  ByteBuffer Bytes(Size, Byte::concrete(0));
  if (Size != 0)
    Ctx.toBytes(Val, Ty, MutableArrayRef<Byte>(Bytes.data(), Bytes.size()));
  return Bytes;
}

static void writeToMemory(MemoryObject &Obj, uint64_t Offset,
                          ArrayRef<Byte> Bytes) {
  if (Bytes.empty())
    return;
  assert(Offset <= Obj.getSize() && Bytes.size() <= Obj.getSize() - Offset &&
         "va_list backing object overflow");
  llvm::copy(Bytes, Obj.getBytes().begin() + Offset);
}

static bool readBytes(ExecutorBase &Exec, const AnyValue &Ptr, uint64_t Size,
                      uint64_t Alignment, ByteBuffer &Out) {
  if (Size == 0) {
    Out.clear();
    return true;
  }
  if (Ptr.isPoison()) {
    Exec.reportImmediateUB() << "Invalid memory access with a poison pointer.";
    return false;
  }
  if (!Ptr.isPointer()) {
    Exec.reportError() << "va_list: invalid pointer value.";
    return false;
  }
  auto [Obj, Offset] = Exec.verifyMemAccess(
      Ptr.asPointer(), Size, Align(Alignment), /*IsStore=*/false);
  if (!Obj)
    return false;
  Out.assign(Obj->getBytes().begin() + Offset,
             Obj->getBytes().begin() + Offset + Size);
  return true;
}

static std::optional<AnyValue> valueFromBytes(Context &Ctx, ExecutorBase &Exec,
                                              const ByteBuffer &Bytes, Type *Ty,
                                              bool NoUndef) {
  bool ContainsUndefinedBits = false;
  AnyValue Result = Ctx.fromBytes(Bytes, Ty, &ContainsUndefinedBits);
  if (NoUndef && ContainsUndefinedBits) {
    Exec.reportImmediateUB() << "The value loaded contains undefined bits.";
    return std::nullopt;
  }
  return Result;
}

static std::optional<AnyValue> loadObject(ExecutorBase &Exec,
                                          const AnyValue &Ptr, Type *Ty,
                                          uint64_t Alignment, bool NoUndef) {
  Context &Ctx = Exec.getContext();
  if (!Ty->isSized()) {
    Exec.reportError() << "va_list: unsupported unsized argument type.";
    return std::nullopt;
  }
  if (Ptr.isPoison()) {
    Exec.reportImmediateUB() << "Invalid memory access with a poison pointer.";
    return std::nullopt;
  }
  if (!Ptr.isPointer()) {
    Exec.reportError() << "va_list: invalid pointer value.";
    return std::nullopt;
  }
  uint64_t Size = Ctx.getEffectiveTypeStoreSize(Ty);
  ByteBuffer Bytes;
  if (!readBytes(Exec, Ptr, Size, Alignment, Bytes))
    return std::nullopt;
  return valueFromBytes(Ctx, Exec, Bytes, Ty, NoUndef);
}

static void storeVaField32(ExecutorBase &Exec, const AnyValue &VAPtr,
                           uint64_t Offset, int64_t Value,
                           uint64_t Alignment = 4) {
  Context &Ctx = Exec.getContext();
  Exec.store(addPtr(VAPtr, Offset), Align(Alignment), makeI32(Value),
             getInt32Ty(Ctx));
}

static void storeVaFieldPtr(ExecutorBase &Exec, const AnyValue &VAPtr,
                            uint64_t Offset, const AnyValue &Ptr) {
  Context &Ctx = Exec.getContext();
  uint64_t PtrAlign = Ctx.getDataLayout().getPointerABIAlignment(0).value();
  Exec.store(addPtr(VAPtr, Offset), Align(PtrAlign), Ptr, getPtrTy(Ctx));
}

static IntrusiveRefCntPtr<MemoryObject>
allocateVaBacking(ExecutorBase &Exec, Frame &F, uint64_t Size,
                  uint64_t Alignment, StringRef Name) {
  Context &Ctx = Exec.getContext();
  if (Alignment == 0 || !isPowerOf2_64(Alignment)) {
    Exec.reportError() << "va_list: invalid backing alignment.";
    return nullptr;
  }
  if (Ctx.exceedsMaxObjectSize(Size, 0)) {
    Exec.reportError() << "va_list: backing object is too large.";
    return nullptr;
  }
  auto Obj = Ctx.allocate(Size, Alignment, Name, /*AS=*/0, MemInitKind::Zeroed,
                          MemAllocKind::Stack);
  if (!Obj) {
    Exec.reportError() << "Insufficient stack space for va_list.";
    return nullptr;
  }
  F.Allocas.push_back(Obj);
  return Obj;
}

static AnyValue pointerToObject(Context &Ctx,
                                IntrusiveRefCntPtr<MemoryObject> Obj,
                                uint64_t Offset = 0) {
  AnyValue Base = Ctx.deriveFromMemoryObject(std::move(Obj));
  return addPtr(Base, Offset);
}

static bool ensureSized(ExecutorBase &Exec, Type *Ty, StringRef Name) {
  if (Ty && Ty->isSized())
    return true;
  Exec.reportError() << Name << ": unsupported variadic argument type.";
  return false;
}

//===----------------------------------------------------------------------===//
// x86_64 System V
//===----------------------------------------------------------------------===//

static bool collectX86Leaves(Context &Ctx, Type *Ty, uint64_t Base,
                             SmallVectorImpl<X86Leaf> &Leaves) {
  const DataLayout &DL = Ctx.getDataLayout();
  if (auto *ST = dyn_cast<StructType>(Ty)) {
    if (!ST->isSized())
      return false;
    const StructLayout *Layout = DL.getStructLayout(ST);
    for (unsigned I = 0; I != ST->getNumElements(); ++I)
      if (!collectX86Leaves(Ctx, ST->getElementType(I),
                            Base + Layout->getElementOffset(I), Leaves))
        return false;
    return true;
  }
  if (auto *AT = dyn_cast<ArrayType>(Ty)) {
    if (!AT->isSized())
      return false;
    Type *Elem = AT->getElementType();
    uint64_t Stride = Ctx.getEffectiveTypeAllocSize(Elem);
    for (uint64_t I = 0; I != AT->getNumElements(); ++I)
      if (!collectX86Leaves(Ctx, Elem, Base + I * Stride, Leaves))
        return false;
    return true;
  }
  Leaves.push_back({Ty, Base});
  return true;
}

static std::optional<X86Class> classifyX86(Context &Ctx, Type *Ty) {
  if (!Ty->isSized())
    return std::nullopt;
  const DataLayout &DL = Ctx.getDataLayout();
  uint64_t StoreSize = Ctx.getEffectiveTypeStoreSize(Ty);
  uint64_t AllocSize = Ctx.getEffectiveTypeAllocSize(Ty);
  X86Class C;

  if (Ty->isIntegerTy() || Ty->isPointerTy()) {
    if (AllocSize > 16) {
      C.Memory = true;
      return C;
    }
    unsigned NumChunks =
        static_cast<unsigned>(std::max<uint64_t>(1, (StoreSize + 7) / 8));
    C.Chunks.assign(NumChunks, X86ChunkClass::Integer);
    return C;
  }
  if (Ty->isHalfTy() || Ty->isBFloatTy() || Ty->isFloatTy() ||
      Ty->isDoubleTy()) {
    C.Chunks.push_back(X86ChunkClass::Sse);
    return C;
  }
  if (Ty->isX86_FP80Ty() || Ty->isPPC_FP128Ty()) {
    C.Memory = true;
    return C;
  }
  if (Ty->isFP128Ty()) {
    C.Chunks = {X86ChunkClass::Sse, X86ChunkClass::SseUp};
    C.SingleFpSlot = true;
    return C;
  }
  if (auto *VT = dyn_cast<FixedVectorType>(Ty)) {
    uint64_t Bits = VT->getPrimitiveSizeInBits().getFixedValue();
    if (Bits <= 64) {
      C.Chunks.push_back(X86ChunkClass::Sse);
      return C;
    }
    if (Bits == 128) {
      C.Chunks = {X86ChunkClass::Sse, X86ChunkClass::SseUp};
      C.SingleFpSlot = true;
      return C;
    }
    C.Memory = true;
    return C;
  }
  if (Ty->isVectorTy()) {
    C.Memory = true;
    return C;
  }
  if (!isa<StructType>(Ty) && !isa<ArrayType>(Ty)) {
    C.Memory = true;
    return C;
  }
  if (StoreSize > 16) {
    C.Memory = true;
    return C;
  }
  if (StoreSize == 0)
    return C;

  SmallVector<X86Leaf, 8> Leaves;
  if (!collectX86Leaves(Ctx, Ty, 0, Leaves))
    return std::nullopt;

  unsigned NumChunks = static_cast<unsigned>((StoreSize + 7) / 8);
  SmallVector<bool, 2> HasInteger(NumChunks, false);
  SmallVector<bool, 2> HasSse(NumChunks, false);
  SmallVector<bool, 2> HasSseUp(NumChunks, false);

  auto MarkLeaf = [&](const X86Leaf &Leaf, X86ChunkClass LeafClass) {
    uint64_t LeafSize = Ctx.getEffectiveTypeStoreSize(Leaf.Ty);
    if (LeafSize == 0)
      return;
    uint64_t End = Leaf.Offset + LeafSize;
    for (unsigned I = 0; I != NumChunks; ++I) {
      uint64_t ChunkStart = uint64_t(I) * 8;
      uint64_t ChunkEnd = ChunkStart + 8;
      if (End <= ChunkStart || Leaf.Offset >= ChunkEnd)
        continue;
      switch (LeafClass) {
      case X86ChunkClass::Integer:
        HasInteger[I] = true;
        break;
      case X86ChunkClass::Sse: {
        uint64_t HalfIndex = (Leaf.Offset + LeafSize > ChunkStart + 8) &&
                                     Leaf.Offset < ChunkStart
                                 ? 1
                                 : 0;
        if (HalfIndex == 0)
          HasSse[I] = true;
        else
          HasSseUp[I] = true;
        break;
      }
      case X86ChunkClass::SseUp:
        HasSseUp[I] = true;
        break;
      }
    }
  };

  for (const X86Leaf &Leaf : Leaves) {
    Type *LT = Leaf.Ty;
    uint64_t LeafAlign = DL.getABITypeAlign(LT).value();
    if (LeafAlign == 0)
      LeafAlign = 1;
    if (Leaf.Offset % LeafAlign != 0) {
      C.Memory = true;
      return C;
    }
    if (LT->isIntegerTy() || LT->isPointerTy()) {
      MarkLeaf(Leaf, X86ChunkClass::Integer);
    } else if (LT->isHalfTy() || LT->isBFloatTy() || LT->isFloatTy() ||
               LT->isDoubleTy()) {
      MarkLeaf(Leaf, X86ChunkClass::Sse);
    } else if (LT->isFP128Ty()) {
      MarkLeaf(Leaf, X86ChunkClass::Sse);
      if (Ctx.getEffectiveTypeStoreSize(LT) > 8)
        MarkLeaf(Leaf, X86ChunkClass::SseUp);
    } else if (auto *VT = dyn_cast<FixedVectorType>(LT)) {
      uint64_t Bits = VT->getPrimitiveSizeInBits().getFixedValue();
      if (Bits > 128) {
        C.Memory = true;
        return C;
      }
      MarkLeaf(Leaf, X86ChunkClass::Sse);
      if (Bits > 64)
        MarkLeaf(Leaf, X86ChunkClass::SseUp);
    } else {
      C.Memory = true;
      return C;
    }
  }

  for (unsigned I = 0; I != NumChunks; ++I) {
    if (HasInteger[I]) {
      C.Chunks.push_back(X86ChunkClass::Integer);
    } else if (HasSse[I]) {
      C.Chunks.push_back(X86ChunkClass::Sse);
    } else if (HasSseUp[I]) {
      C.Chunks.push_back(X86ChunkClass::SseUp);
    } else {
      C.Chunks.push_back(X86ChunkClass::Integer);
    }
  }
  for (unsigned I = 0; I != NumChunks; ++I) {
    if (C.Chunks[I] == X86ChunkClass::SseUp &&
        (I == 0 || C.Chunks[I - 1] != X86ChunkClass::Sse))
      C.Chunks[I] = X86ChunkClass::Sse;
  }
  if (NumChunks == 2 && C.Chunks[0] == X86ChunkClass::Sse &&
      C.Chunks[1] == X86ChunkClass::SseUp)
    C.SingleFpSlot = true;
  return C;
}

static Type *getFrameArgumentType(Frame &F, unsigned Index) {
  if (Index < F.Func.arg_size())
    return F.Func.getArg(Index)->getType();
  if (F.CallSite && Index < F.CallSite->arg_size())
    return F.CallSite->getArgOperand(Index)->getType();
  if (Index < F.Args.size()) {
    const AnyValue &Val = F.Args[Index];
    if (Val.isPointer())
      return PointerType::get(F.Func.getContext(), 0);
    if (Val.isInteger())
      return IntegerType::get(F.Func.getContext(),
                              Val.asInteger().getBitWidth());
  }
  return nullptr;
}

static bool initializeX8664(ExecutorBase &Exec, Frame &F,
                            const AnyValue &VAPtr) {
  Context &Ctx = Exec.getContext();
  const DataLayout &DL = Ctx.getDataLayout();
  if (!validateVaListPointer(Exec, VAPtr, 24, 8, /*IsStore=*/true, "va_start"))
    return false;

  unsigned FixedArgs = F.Func.arg_size();
  unsigned TotalArgs = F.Args.size();
  if (TotalArgs < FixedArgs)
    return false;

  unsigned GpUsed = 0;
  unsigned FpUsed = 0;
  for (unsigned I = 0; I != FixedArgs; ++I) {
    Type *Ty = F.Func.getArg(I)->getType();
    auto Cls = classifyX86(Ctx, Ty);
    if (!Cls) {
      Exec.reportError() << "va_start: unsupported fixed argument type.";
      return false;
    }
    if (Cls->Memory)
      continue;
    unsigned GpNeed = Cls->gpSlots();
    unsigned FpNeed = Cls->fpSlots();
    if (GpUsed + GpNeed <= 6 && FpUsed + FpNeed <= 8) {
      GpUsed += GpNeed;
      FpUsed += FpNeed;
    }
  }

  struct Action {
    Type *Ty = nullptr;
    AnyValue Value;
    X86Class Cls;
    bool InRegs = false;
    unsigned GpIndex = 0;
    unsigned FpIndex = 0;
    uint64_t MemoryOffset = 0;
  };

  SmallVector<Action, 8> Actions;
  unsigned GpCursor = GpUsed;
  unsigned FpCursor = FpUsed;
  uint64_t MemoryOffset = 0;
  uint64_t MaxMemoryAlign = 16;

  for (unsigned I = FixedArgs; I != TotalArgs; ++I) {
    Type *Ty = getFrameArgumentType(F, I);
    if (!Ty) {
      Exec.reportError() << "va_start: cannot determine variadic argument "
                            "type.";
      return false;
    }
    if (!ensureSized(Exec, Ty, "va_start"))
      return false;
    auto Cls = classifyX86(Ctx, Ty);
    if (!Cls) {
      Exec.reportError() << "va_start: unsupported variadic argument type.";
      return false;
    }
    Action A;
    A.Ty = Ty;
    A.Value = F.Args[I];
    A.Cls = *Cls;
    unsigned GpNeed = Cls->gpSlots();
    unsigned FpNeed = Cls->fpSlots();
    if (!Cls->Memory && GpCursor + GpNeed <= 6 && FpCursor + FpNeed <= 8) {
      A.InRegs = true;
      A.GpIndex = GpCursor;
      A.FpIndex = FpCursor;
      GpCursor += GpNeed;
      FpCursor += FpNeed;
    } else {
      uint64_t Align = std::max<uint64_t>(8, DL.getABITypeAlign(Ty).value());
      uint64_t Alloc = Ctx.getEffectiveTypeAllocSize(Ty);
      uint64_t AlignedOffset = alignTo(MemoryOffset, Align);
      uint64_t Step = alignTo(Alloc, 8);
      if (AlignedOffset > std::numeric_limits<uint64_t>::max() - Step) {
        Exec.reportError() << "va_list: variadic argument area is too large.";
        return false;
      }
      A.MemoryOffset = AlignedOffset;
      MemoryOffset = AlignedOffset + Step;
      MaxMemoryAlign = std::max(MaxMemoryAlign, Align);
    }
    Actions.push_back(std::move(A));
  }

  auto RegObj = allocateVaBacking(Exec, F, 176, 16, "va_list_reg_save");
  if (!RegObj)
    return false;
  uint64_t OverflowSize = std::max<uint64_t>(MemoryOffset, 16);
  auto OverflowObj = allocateVaBacking(Exec, F, OverflowSize, MaxMemoryAlign,
                                       "va_list_overflow");
  if (!OverflowObj)
    return false;

  for (const Action &A : Actions) {
    ByteBuffer Bytes = serializeValue(Ctx, A.Value, A.Ty);
    uint64_t StoreSize = Bytes.size();
    if (!A.InRegs) {
      writeToMemory(*OverflowObj, A.MemoryOffset, Bytes);
      continue;
    }
    if (A.Cls.SingleFpSlot) {
      writeToMemory(*RegObj, 48 + uint64_t(A.FpIndex) * 16, Bytes);
      continue;
    }
    unsigned GpSlot = A.GpIndex;
    unsigned FpSlot = A.FpIndex;
    for (unsigned C = 0; C != A.Cls.Chunks.size(); ++C) {
      uint64_t ChunkOffset = uint64_t(C) * 8;
      uint64_t Len = ChunkOffset >= StoreSize
                         ? 0
                         : std::min<uint64_t>(8, StoreSize - ChunkOffset);
      ArrayRef<Byte> Slice =
          Len == 0 ? ArrayRef<Byte>()
                   : ArrayRef<Byte>(Bytes.data() + ChunkOffset, Len);
      if (A.Cls.Chunks[C] == X86ChunkClass::Integer) {
        if (Len != 0)
          writeToMemory(*RegObj, uint64_t(GpSlot) * 8, Slice);
        ++GpSlot;
      } else {
        if (Len != 0)
          writeToMemory(*RegObj, 48 + uint64_t(FpSlot) * 16, Slice);
        ++FpSlot;
      }
    }
  }

  AnyValue RegPtr = pointerToObject(Ctx, RegObj);
  AnyValue OverflowPtr = pointerToObject(Ctx, OverflowObj);
  storeVaField32(Exec, VAPtr, 0, int64_t(GpUsed) * 8, 4);
  storeVaField32(Exec, VAPtr, 4, 48 + int64_t(FpUsed) * 16, 4);
  storeVaFieldPtr(Exec, VAPtr, 8, OverflowPtr);
  storeVaFieldPtr(Exec, VAPtr, 16, RegPtr);
  return !Exec.hasProgramExited();
}

//===----------------------------------------------------------------------===//
// AArch64 AAPCS64
//===----------------------------------------------------------------------===//

static bool collectHFA(Context &Ctx, Type *Ty, uint64_t Base, Type *&ElemTy,
                       SmallVectorImpl<uint64_t> &Offsets) {
  if (Ty->isFloatTy() || Ty->isDoubleTy()) {
    if (!ElemTy)
      ElemTy = Ty;
    else if (ElemTy != Ty)
      return false;
    if (Offsets.size() >= 4)
      return false;
    Offsets.push_back(Base);
    return true;
  }
  if (auto *AT = dyn_cast<ArrayType>(Ty)) {
    if (!AT->isSized())
      return false;
    Type *Elem = AT->getElementType();
    uint64_t Stride = Ctx.getEffectiveTypeAllocSize(Elem);
    for (uint64_t I = 0; I != AT->getNumElements(); ++I)
      if (!collectHFA(Ctx, Elem, Base + I * Stride, ElemTy, Offsets))
        return false;
    return true;
  }
  if (auto *ST = dyn_cast<StructType>(Ty)) {
    if (!ST->isSized())
      return false;
    const StructLayout *Layout = Ctx.getDataLayout().getStructLayout(ST);
    for (unsigned I = 0; I != ST->getNumElements(); ++I)
      if (!collectHFA(Ctx, ST->getElementType(I),
                      Base + Layout->getElementOffset(I), ElemTy, Offsets))
        return false;
    return true;
  }
  return false;
}

static std::optional<AArch64Class> classifyAArch64(Context &Ctx, Type *Ty) {
  if (!Ty->isSized())
    return std::nullopt;
  AArch64Class C;
  uint64_t Alloc = Ctx.getEffectiveTypeAllocSize(Ty);
  uint64_t Store = Ctx.getEffectiveTypeStoreSize(Ty);

  if (Ty->isIntegerTy() || Ty->isPointerTy()) {
    if (Alloc <= 8) {
      C.GpSlots = 1;
    } else if (Alloc <= 16) {
      C.GpSlots = 2;
    } else {
      C.ByRef = true;
      C.GpSlots = 1;
    }
    return C;
  }
  if (Ty->isHalfTy() || Ty->isBFloatTy() || Ty->isFloatTy() ||
      Ty->isDoubleTy() || Ty->isFP128Ty()) {
    C.FpSlots = 1;
    return C;
  }
  if (auto *VT = dyn_cast<FixedVectorType>(Ty)) {
    uint64_t Bits = VT->getPrimitiveSizeInBits().getFixedValue();
    if (Bits <= 128) {
      C.FpSlots = 1;
      return C;
    }
    return std::nullopt;
  }
  if (Ty->isVectorTy())
    return std::nullopt;
  if (!isa<StructType>(Ty) && !isa<ArrayType>(Ty)) {
    if (Alloc > 16) {
      C.ByRef = true;
      C.GpSlots = 1;
      return C;
    }
    return std::nullopt;
  }

  SmallVector<uint64_t, 4> Offsets;
  Type *ElemTy = nullptr;
  if (collectHFA(Ctx, Ty, 0, ElemTy, Offsets)) {
    C.HFA = true;
    C.HfaElemTy = ElemTy;
    C.HfaOffsets = std::move(Offsets);
    C.FpSlots = static_cast<unsigned>(C.HfaOffsets.size());
    return C;
  }
  if (Alloc > 16) {
    C.ByRef = true;
    C.GpSlots = 1;
    return C;
  }
  C.GpSlots = static_cast<unsigned>((Store + 7) / 8);
  return C;
}

static bool initializeAArch64(ExecutorBase &Exec, Frame &F,
                              const AnyValue &VAPtr) {
  Context &Ctx = Exec.getContext();
  const DataLayout &DL = Ctx.getDataLayout();
  if (!validateVaListPointer(Exec, VAPtr, 32, 8, /*IsStore=*/true, "va_start"))
    return false;

  unsigned FixedArgs = F.Func.arg_size();
  unsigned TotalArgs = F.Args.size();
  if (TotalArgs < FixedArgs)
    return false;

  unsigned GpFixed = 0;
  unsigned FpFixed = 0;
  for (unsigned I = 0; I != FixedArgs; ++I) {
    Type *Ty = F.Func.getArg(I)->getType();
    auto Cls = classifyAArch64(Ctx, Ty);
    if (!Cls) {
      Exec.reportError() << "va_start: unsupported fixed argument type.";
      return false;
    }
    if (Cls->FpSlots != 0) {
      if (FpFixed + Cls->FpSlots <= 8)
        FpFixed += Cls->FpSlots;
    } else if (Cls->GpSlots != 0) {
      if (GpFixed + Cls->GpSlots <= 8)
        GpFixed += Cls->GpSlots;
    }
  }

  struct Action {
    Type *Ty = nullptr;
    AnyValue Value;
    AArch64Class Cls;
    bool InRegs = false;
    unsigned RegIndex = 0;
    uint64_t MemoryOffset = 0;
  };

  SmallVector<Action, 8> Actions;
  unsigned GpCursor = GpFixed;
  unsigned FpCursor = FpFixed;
  uint64_t MemoryOffset = 0;
  uint64_t MaxMemoryAlign = 16;
  Type *PtrTy = getPtrTy(Ctx);

  for (unsigned I = FixedArgs; I != TotalArgs; ++I) {
    Type *Ty = getFrameArgumentType(F, I);
    if (!Ty) {
      Exec.reportError() << "va_start: cannot determine variadic argument "
                            "type.";
      return false;
    }
    if (!ensureSized(Exec, Ty, "va_start"))
      return false;
    auto Cls = classifyAArch64(Ctx, Ty);
    if (!Cls) {
      Exec.reportError() << "va_start: unsupported variadic argument type.";
      return false;
    }
    Action A;
    A.Ty = Ty;
    A.Value = F.Args[I];
    A.Cls = *Cls;
    if (Cls->ByRef) {
      uint64_t Align = std::max<uint64_t>(1, DL.getABITypeAlign(Ty).value());
      uint64_t Alloc = Ctx.getEffectiveTypeAllocSize(Ty);
      auto Copy = allocateVaBacking(Exec, F, std::max<uint64_t>(Alloc, 1),
                                    Align, "va_arg_byref");
      if (!Copy)
        return false;
      ByteBuffer Bytes = serializeValue(Ctx, F.Args[I], Ty);
      writeToMemory(*Copy, 0, Bytes);
      A.Ty = PtrTy;
      A.Value = pointerToObject(Ctx, Copy);
      A.Cls = AArch64Class{};
      A.Cls.GpSlots = 1;
    }
    auto &ECls = A.Cls;
    if (ECls.FpSlots != 0 && FpCursor + ECls.FpSlots <= 8) {
      A.InRegs = true;
      A.RegIndex = FpCursor;
      FpCursor += ECls.FpSlots;
    } else if (ECls.GpSlots != 0 && GpCursor + ECls.GpSlots <= 8) {
      A.InRegs = true;
      A.RegIndex = GpCursor;
      GpCursor += ECls.GpSlots;
    } else {
      uint64_t Align = std::max<uint64_t>(8, DL.getABITypeAlign(A.Ty).value());
      uint64_t Alloc = Ctx.getEffectiveTypeAllocSize(A.Ty);
      uint64_t AlignedOffset = alignTo(MemoryOffset, Align);
      uint64_t Step = alignTo(Alloc, 8);
      if (AlignedOffset > std::numeric_limits<uint64_t>::max() - Step) {
        Exec.reportError() << "va_list: variadic argument area is too large.";
        return false;
      }
      A.MemoryOffset = AlignedOffset;
      MemoryOffset = AlignedOffset + Step;
      MaxMemoryAlign = std::max(MaxMemoryAlign, Align);
    }
    Actions.push_back(std::move(A));
  }

  auto GpObj = allocateVaBacking(Exec, F, 64, 16, "va_list_gp_save");
  if (!GpObj)
    return false;
  auto FpObj = allocateVaBacking(Exec, F, 128, 16, "va_list_fp_save");
  if (!FpObj)
    return false;
  uint64_t OverflowSize = std::max<uint64_t>(MemoryOffset, 16);
  auto OverflowObj = allocateVaBacking(Exec, F, OverflowSize, MaxMemoryAlign,
                                       "va_list_overflow");
  if (!OverflowObj)
    return false;

  for (const Action &A : Actions) {
    ByteBuffer Bytes = serializeValue(Ctx, A.Value, A.Ty);
    if (!A.InRegs) {
      writeToMemory(*OverflowObj, A.MemoryOffset, Bytes);
      continue;
    }
    if (A.Cls.FpSlots != 0) {
      if (A.Cls.HFA) {
        uint64_t ElemSize = Ctx.getEffectiveTypeStoreSize(A.Cls.HfaElemTy);
        for (unsigned I = 0; I != A.Cls.HfaOffsets.size(); ++I) {
          uint64_t Offset = A.Cls.HfaOffsets[I];
          ArrayRef<Byte> Slice(Bytes.data() + Offset, ElemSize);
          writeToMemory(*FpObj, uint64_t(A.RegIndex + I) * 16, Slice);
        }
      } else {
        writeToMemory(*FpObj, uint64_t(A.RegIndex) * 16, Bytes);
      }
    } else {
      writeToMemory(*GpObj, uint64_t(A.RegIndex) * 8, Bytes);
    }
  }

  AnyValue GpBase = pointerToObject(Ctx, GpObj);
  AnyValue FpBase = pointerToObject(Ctx, FpObj);
  AnyValue OverflowPtr = pointerToObject(Ctx, OverflowObj);
  AnyValue GpTop = addPtr(GpBase, 64);
  AnyValue FpTop = addPtr(FpBase, 128);
  storeVaFieldPtr(Exec, VAPtr, 0, OverflowPtr);
  storeVaFieldPtr(Exec, VAPtr, 8, GpTop);
  storeVaFieldPtr(Exec, VAPtr, 16, FpTop);
  storeVaField32(Exec, VAPtr, 24, -int64_t(8 - GpFixed) * 8, 4);
  storeVaField32(Exec, VAPtr, 28, -int64_t(8 - FpFixed) * 16, 4);
  return !Exec.hasProgramExited();
}

//===----------------------------------------------------------------------===//
// Stack-based ABIs (i386, ARM32, RISC-V)
//===----------------------------------------------------------------------===//

static uint64_t getI386Align(Context &Ctx, Type *Ty) {
  if (Ty->isFP128Ty() || Ty->isIntegerTy(128))
    return 16;
  if (auto *VT = dyn_cast<FixedVectorType>(Ty)) {
    uint64_t Align = Ctx.getDataLayout().getABITypeAlign(VT).value();
    return std::max<uint64_t>(4, Align);
  }
  return 4;
}

static uint64_t getStackArgAlign(Context &Ctx, VaListABI ABI, Type *Ty) {
  const DataLayout &DL = Ctx.getDataLayout();
  switch (ABI) {
  case VaListABI::X86_64SysV:
  case VaListABI::AArch64AAPCS64:
    llvm_unreachable("register-based va_list ABI");
  case VaListABI::I386SysV:
    return getI386Align(Ctx, Ty);
  case VaListABI::ARM32AAPCS:
    return std::max<uint64_t>(4, DL.getABITypeAlign(Ty).value());
  case VaListABI::RISCV: {
    uint64_t Word = DL.getPointerSize(0);
    return std::max<uint64_t>(Word, DL.getABITypeAlign(Ty).value());
  }
  }
  llvm_unreachable("unknown va_list ABI");
}

static uint64_t getStackArgStep(Context &Ctx, VaListABI ABI, Type *Ty) {
  const DataLayout &DL = Ctx.getDataLayout();
  uint64_t Alloc = Ctx.getEffectiveTypeAllocSize(Ty);
  switch (ABI) {
  case VaListABI::X86_64SysV:
  case VaListABI::AArch64AAPCS64:
    llvm_unreachable("register-based va_list ABI");
  case VaListABI::I386SysV:
  case VaListABI::ARM32AAPCS:
    return alignTo(Alloc, 4);
  case VaListABI::RISCV:
    return alignTo(Alloc, DL.getPointerSize(0));
  }
  llvm_unreachable("unknown va_list ABI");
}

static bool isRISCVByRef(Context &Ctx, Type *Ty) {
  uint64_t Word = Ctx.getDataLayout().getPointerSize(0);
  uint64_t Alloc = Ctx.getEffectiveTypeAllocSize(Ty);
  return Alloc > 2 * Word;
}

static bool initializeStackBased(ExecutorBase &Exec, Frame &F,
                                 const AnyValue &VAPtr, VaListABI ABI) {
  Context &Ctx = Exec.getContext();
  const DataLayout &DL = Ctx.getDataLayout();
  uint64_t Word = DL.getPointerSize(0);
  uint64_t PtrAlign = DL.getPointerABIAlignment(0).value();
  if (!validateVaListPointer(Exec, VAPtr, Word, PtrAlign,
                             /*IsStore=*/true, "va_start"))
    return false;

  unsigned FixedArgs = F.Func.arg_size();
  unsigned TotalArgs = F.Args.size();
  if (TotalArgs < FixedArgs)
    return false;

  struct Action {
    Type *Ty = nullptr;
    AnyValue Value;
    uint64_t MemoryOffset = 0;
  };
  SmallVector<Action, 8> Actions;
  Type *PtrTy = getPtrTy(Ctx);
  uint64_t Offset = 0;
  uint64_t MaxAlign = 16;

  for (unsigned I = FixedArgs; I != TotalArgs; ++I) {
    Type *Ty = getFrameArgumentType(F, I);
    if (!ensureSized(Exec, Ty, "va_start"))
      return false;
    if (!Ty) {
      Exec.reportError() << "va_start: cannot determine variadic argument "
                            "type.";
      return false;
    }
    Action A;
    A.Ty = Ty;
    A.Value = F.Args[I];
    if (ABI == VaListABI::RISCV && isRISCVByRef(Ctx, Ty)) {
      uint64_t Align = std::max<uint64_t>(Word, DL.getABITypeAlign(Ty).value());
      uint64_t Alloc = Ctx.getEffectiveTypeAllocSize(Ty);
      auto Copy = allocateVaBacking(Exec, F, std::max<uint64_t>(Alloc, 1),
                                    Align, "va_arg_byref");
      if (!Copy)
        return false;
      ByteBuffer Bytes = serializeValue(Ctx, F.Args[I], Ty);
      writeToMemory(*Copy, 0, Bytes);
      A.Ty = PtrTy;
      A.Value = pointerToObject(Ctx, Copy);
    }
    uint64_t Align = getStackArgAlign(Ctx, ABI, A.Ty);
    uint64_t Step = getStackArgStep(Ctx, ABI, A.Ty);
    uint64_t AlignedOffset = alignTo(Offset, Align);
    if (AlignedOffset > std::numeric_limits<uint64_t>::max() - Step) {
      Exec.reportError() << "va_list: variadic argument area is too large.";
      return false;
    }
    A.MemoryOffset = AlignedOffset;
    Offset = AlignedOffset + Step;
    MaxAlign = std::max(MaxAlign, Align);
    Actions.push_back(std::move(A));
  }

  uint64_t AreaSize = std::max<uint64_t>(Offset, 16);
  auto Area =
      allocateVaBacking(Exec, F, AreaSize, MaxAlign, "va_list_stack_args");
  if (!Area)
    return false;
  for (const Action &A : Actions) {
    ByteBuffer Bytes = serializeValue(Ctx, A.Value, A.Ty);
    writeToMemory(*Area, A.MemoryOffset, Bytes);
  }
  AnyValue Base = pointerToObject(Ctx, Area);
  if (ABI == VaListABI::ARM32AAPCS) {
    const Pointer &BasePtr = Base.asPointer();
    Ctx.exposeProvenance(BasePtr.provenance());
  }
  storeVaFieldPtr(Exec, VAPtr, 0, Base);
  return !Exec.hasProgramExited();
}

//===----------------------------------------------------------------------===//
// VaListReader::Impl
//===----------------------------------------------------------------------===//

struct VaListReader::Impl {
  ExecutorBase &Exec;
  Context &Ctx;
  const DataLayout &DL;
  VaListABI ABI;
  StringRef Name;
  bool Valid = true;
  bool DirectValue = false;
  AnyValue VAPtr;

  // x86_64 state.
  AnyValue Overflow;
  AnyValue RegSave;
  uint64_t GpOffset = 0;
  uint64_t FpOffset = 0;

  // AArch64 state.
  AnyValue StackArea;
  AnyValue GrTop;
  AnyValue VrTop;
  int64_t GrOffs = 0;
  int64_t VrOffs = 0;

  // Stack-based ABIs: pointer to the next argument.
  AnyValue Cursor;

  Impl(ExecutorBase &E, StringRef N, VaListABI A, const AnyValue &AP,
       bool DirectValue)
      : Exec(E), Ctx(E.getContext()), DL(Ctx.getDataLayout()), ABI(A), Name(N),
        DirectValue(DirectValue), VAPtr(AP) {
    if (VAPtr.isPoison()) {
      Exec.reportImmediateUB() << Name << ": poison va_list pointer.";
      Valid = false;
      return;
    }
    if (!VAPtr.isPointer()) {
      Exec.reportError() << Name << ": va_list argument is not a pointer.";
      Valid = false;
      return;
    }
    switch (ABI) {
    case VaListABI::X86_64SysV:
      initX86();
      break;
    case VaListABI::I386SysV:
    case VaListABI::ARM32AAPCS:
    case VaListABI::RISCV:
      initStackBased();
      break;
    case VaListABI::AArch64AAPCS64:
      initAArch64();
      break;
    }
  }

  Type *i32Ty() { return getInt32Ty(Ctx); }
  Type *ptrTy() { return getPtrTy(Ctx); }

  std::optional<uint64_t> loadU32(uint64_t Offset, uint64_t Alignment) {
    AnyValue V = Exec.load(addPtr(VAPtr, Offset), Align(Alignment), i32Ty(),
                           /*NoUndef=*/true);
    if (Exec.hasProgramExited() || !V.isInteger())
      return std::nullopt;
    return V.asInteger().getZExtValue();
  }

  std::optional<int64_t> loadS32(uint64_t Offset, uint64_t Alignment) {
    AnyValue V = Exec.load(addPtr(VAPtr, Offset), Align(Alignment), i32Ty(),
                           /*NoUndef=*/true);
    if (Exec.hasProgramExited() || !V.isInteger())
      return std::nullopt;
    return V.asInteger().getSExtValue();
  }

  std::optional<AnyValue> loadPtrField(uint64_t Offset) {
    uint64_t PtrAlign = DL.getPointerABIAlignment(0).value();
    AnyValue V = Exec.load(addPtr(VAPtr, Offset), Align(PtrAlign), ptrTy(),
                           /*NoUndef=*/true);
    if (Exec.hasProgramExited() || !V.isPointer())
      return std::nullopt;
    return V;
  }

  void initX86() {
    auto Gp = loadU32(0, 4);
    auto Fp = loadU32(4, 4);
    auto Ov = loadPtrField(8);
    auto Rs = loadPtrField(16);
    if (!Gp || !Fp || !Ov || !Rs) {
      Valid = false;
      return;
    }
    GpOffset = *Gp;
    FpOffset = *Fp;
    Overflow = *Ov;
    RegSave = *Rs;
    if (GpOffset > 48 || GpOffset % 8 != 0 || FpOffset < 48 || FpOffset > 176 ||
        (FpOffset - 48) % 16 != 0) {
      Exec.reportImmediateUB() << Name << ": malformed va_list.";
      Valid = false;
    }
  }

  void initAArch64() {
    auto Stack = loadPtrField(0);
    auto Gr = loadPtrField(8);
    auto Vr = loadPtrField(16);
    auto GrO = loadS32(24, 4);
    auto VrO = loadS32(28, 4);
    if (!Stack || !Gr || !Vr || !GrO || !VrO) {
      Valid = false;
      return;
    }
    StackArea = *Stack;
    GrTop = *Gr;
    VrTop = *Vr;
    GrOffs = *GrO;
    VrOffs = *VrO;
    if (GrOffs > 0 || GrOffs < -64 || GrOffs % 8 != 0 || VrOffs > 0 ||
        VrOffs < -128 || VrOffs % 16 != 0) {
      Exec.reportImmediateUB() << Name << ": malformed va_list.";
      Valid = false;
    }
  }

  void initStackBased() {
    if (DirectValue) {
      Cursor = VAPtr;
      return;
    }
    auto Ptr = loadPtrField(0);
    if (!Ptr) {
      Valid = false;
      return;
    }
    Cursor = *Ptr;
  }

  void updateCursor(const AnyValue &NewCursor) {
    Cursor = NewCursor;
    if (!DirectValue)
      storeVaFieldPtr(Exec, VAPtr, 0, Cursor);
  }

  uint64_t getStackAlign(Type *Ty) { return getStackArgAlign(Ctx, ABI, Ty); }

  uint64_t getStackStep(Type *Ty) { return getStackArgStep(Ctx, ABI, Ty); }

  std::optional<AnyValue> consumeStack(Type *Ty, bool NoUndef) {
    uint64_t Align = getStackAlign(Ty);
    AnyValue Aligned = addPtr(Cursor, alignPtrOffset(Cursor, Align));
    auto Result = loadObject(Exec, Aligned, Ty, Align, NoUndef);
    if (!Result)
      return std::nullopt;
    updateCursor(addPtr(Aligned, getStackStep(Ty)));
    if (Exec.hasProgramExited())
      return std::nullopt;
    return Result;
  }

  std::optional<AnyValue> consumeRISCVByRef(Type *Ty, bool NoUndef) {
    uint64_t Word = DL.getPointerSize(0);
    AnyValue Aligned = addPtr(Cursor, alignPtrOffset(Cursor, Word));
    auto Ptr = loadObject(Exec, Aligned, ptrTy(), Word, /*NoUndef=*/false);
    if (!Ptr)
      return std::nullopt;
    updateCursor(addPtr(Aligned, Word));
    if (Exec.hasProgramExited())
      return std::nullopt;
    uint64_t Align = std::max<uint64_t>(1, DL.getABITypeAlign(Ty).value());
    return loadObject(Exec, *Ptr, Ty, Align, NoUndef);
  }

  std::optional<AnyValue> consumeX86Memory(Type *Ty, bool NoUndef) {
    uint64_t Align = std::max<uint64_t>(8, DL.getABITypeAlign(Ty).value());
    AnyValue Aligned = addPtr(Overflow, alignPtrOffset(Overflow, Align));
    auto Result = loadObject(Exec, Aligned, Ty, Align, NoUndef);
    if (!Result)
      return std::nullopt;
    uint64_t Step = alignTo(Ctx.getEffectiveTypeAllocSize(Ty), 8);
    Overflow = addPtr(Aligned, Step);
    storeVaFieldPtr(Exec, VAPtr, 8, Overflow);
    if (Exec.hasProgramExited())
      return std::nullopt;
    return Result;
  }

  std::optional<AnyValue> consumeX86(Type *Ty, bool NoUndef) {
    auto Cls = classifyX86(Ctx, Ty);
    if (!Cls) {
      Exec.reportError() << Name << ": unsupported argument type.";
      return std::nullopt;
    }
    if (Cls->Memory)
      return consumeX86Memory(Ty, NoUndef);

    uint64_t StoreSize = Ctx.getEffectiveTypeStoreSize(Ty);
    if (Cls->SingleFpSlot) {
      if (FpOffset + 16 > 176)
        return consumeX86Memory(Ty, NoUndef);
      ByteBuffer Bytes(StoreSize, Byte::concrete(0));
      if (!readBytes(Exec, addPtr(RegSave, FpOffset), StoreSize, 16, Bytes))
        return std::nullopt;
      FpOffset += 16;
      storeVaField32(Exec, VAPtr, 4, static_cast<int64_t>(FpOffset), 4);
      if (Exec.hasProgramExited())
        return std::nullopt;
      return valueFromBytes(Ctx, Exec, Bytes, Ty, NoUndef);
    }

    unsigned GpNeed = Cls->gpSlots();
    unsigned FpNeed = Cls->fpSlots();
    if (GpOffset + uint64_t(GpNeed) * 8 > 48 ||
        FpOffset + uint64_t(FpNeed) * 16 > 176)
      return consumeX86Memory(Ty, NoUndef);

    uint64_t GpSlot = GpOffset;
    uint64_t FpSlot = FpOffset;
    ByteBuffer Bytes(StoreSize, Byte::concrete(0));
    for (unsigned I = 0; I != Cls->Chunks.size(); ++I) {
      uint64_t ChunkOffset = uint64_t(I) * 8;
      uint64_t Len = ChunkOffset >= StoreSize
                         ? 0
                         : std::min<uint64_t>(8, StoreSize - ChunkOffset);
      if (Cls->Chunks[I] == X86ChunkClass::Integer) {
        if (Len != 0) {
          ByteBuffer Chunk;
          if (!readBytes(Exec, addPtr(RegSave, GpSlot), Len, 8, Chunk))
            return std::nullopt;
          llvm::copy(Chunk, Bytes.begin() + ChunkOffset);
        }
        GpSlot += 8;
      } else {
        if (Len != 0) {
          ByteBuffer Chunk;
          if (!readBytes(Exec, addPtr(RegSave, FpSlot), Len, 8, Chunk))
            return std::nullopt;
          llvm::copy(Chunk, Bytes.begin() + ChunkOffset);
        }
        FpSlot += 16;
      }
    }
    GpOffset = GpSlot;
    FpOffset = FpSlot;
    storeVaField32(Exec, VAPtr, 0, static_cast<int64_t>(GpOffset), 4);
    storeVaField32(Exec, VAPtr, 4, static_cast<int64_t>(FpOffset), 4);
    if (Exec.hasProgramExited())
      return std::nullopt;
    return valueFromBytes(Ctx, Exec, Bytes, Ty, NoUndef);
  }

  std::optional<AnyValue> consumeAArch64Stack(Type *Ty, bool NoUndef) {
    uint64_t Align = std::max<uint64_t>(8, DL.getABITypeAlign(Ty).value());
    AnyValue Aligned = alignPtr(StackArea, Align);
    auto Result = loadObject(Exec, Aligned, Ty, Align, NoUndef);
    if (!Result)
      return std::nullopt;
    uint64_t Step = alignTo(Ctx.getEffectiveTypeAllocSize(Ty), 8);
    StackArea = addPtr(Aligned, Step);
    storeVaFieldPtr(Exec, VAPtr, 0, StackArea);
    if (Exec.hasProgramExited())
      return std::nullopt;
    return Result;
  }

  std::optional<AnyValue> consumeAArch64GP(Type *Ty, unsigned Slots,
                                           bool NoUndef) {
    if (GrOffs >= 0)
      return consumeAArch64Stack(Ty, NoUndef);
    int64_t Old = GrOffs;
    int64_t New = Old + int64_t(Slots) * 8;
    GrOffs = New;
    storeVaField32(Exec, VAPtr, 24, New, 4);
    if (Exec.hasProgramExited())
      return std::nullopt;
    if (Old > -int64_t(Slots) * 8)
      return consumeAArch64Stack(Ty, NoUndef);
    uint64_t StoreSize = Ctx.getEffectiveTypeStoreSize(Ty);
    ByteBuffer Bytes(StoreSize, Byte::concrete(0));
    if (!readBytes(Exec, addPtrSigned(GrTop, Old), StoreSize, 8, Bytes))
      return std::nullopt;
    return valueFromBytes(Ctx, Exec, Bytes, Ty, NoUndef);
  }

  std::optional<AnyValue> consumeAArch64HFA(Type *Ty, const AArch64Class &Cls,
                                            bool NoUndef) {
    unsigned Count = static_cast<unsigned>(Cls.HfaOffsets.size());
    if (VrOffs >= 0)
      return consumeAArch64Stack(Ty, NoUndef);
    int64_t Old = VrOffs;
    int64_t New = Old + int64_t(Count) * 16;
    VrOffs = New;
    storeVaField32(Exec, VAPtr, 28, New, 4);
    if (Exec.hasProgramExited())
      return std::nullopt;
    if (Old > -int64_t(Count) * 16)
      return consumeAArch64Stack(Ty, NoUndef);
    uint64_t StoreSize = Ctx.getEffectiveTypeStoreSize(Ty);
    ByteBuffer Bytes(StoreSize, Byte::concrete(0));
    uint64_t ElemSize = Ctx.getEffectiveTypeStoreSize(Cls.HfaElemTy);
    for (unsigned I = 0; I != Count; ++I) {
      ByteBuffer Elem;
      if (!readBytes(Exec, addPtrSigned(VrTop, Old + int64_t(I) * 16), ElemSize,
                     8, Elem))
        return std::nullopt;
      uint64_t Offset = Cls.HfaOffsets[I];
      assert(Offset + ElemSize <= Bytes.size());
      llvm::copy(Elem, Bytes.begin() + Offset);
    }
    return valueFromBytes(Ctx, Exec, Bytes, Ty, NoUndef);
  }

  std::optional<AnyValue> consumeAArch64FP(Type *Ty, bool NoUndef) {
    if (VrOffs >= 0)
      return consumeAArch64Stack(Ty, NoUndef);
    int64_t Old = VrOffs;
    int64_t New = Old + 16;
    VrOffs = New;
    storeVaField32(Exec, VAPtr, 28, New, 4);
    if (Exec.hasProgramExited())
      return std::nullopt;
    if (Old > -16)
      return consumeAArch64Stack(Ty, NoUndef);
    uint64_t StoreSize = Ctx.getEffectiveTypeStoreSize(Ty);
    uint64_t LoadAlign = StoreSize > 8 ? 16 : 8;
    ByteBuffer Bytes(StoreSize, Byte::concrete(0));
    if (!readBytes(Exec, addPtrSigned(VrTop, Old), StoreSize, LoadAlign, Bytes))
      return std::nullopt;
    return valueFromBytes(Ctx, Exec, Bytes, Ty, NoUndef);
  }

  std::optional<AnyValue> consumeAArch64(Type *Ty, bool NoUndef) {
    auto Cls = classifyAArch64(Ctx, Ty);
    if (!Cls) {
      Exec.reportError() << Name << ": unsupported argument type.";
      return std::nullopt;
    }
    if (Cls->ByRef) {
      auto *PtrTy = ptrTy();
      auto Ptr = consumeAArch64GP(PtrTy, 1, /*NoUndef=*/false);
      if (!Ptr)
        return std::nullopt;
      uint64_t Align = std::max<uint64_t>(1, DL.getABITypeAlign(Ty).value());
      return loadObject(Exec, *Ptr, Ty, Align, NoUndef);
    }
    if (Cls->HFA)
      return consumeAArch64HFA(Ty, *Cls, NoUndef);
    if (Cls->FpSlots != 0)
      return consumeAArch64FP(Ty, NoUndef);
    if (Cls->GpSlots == 0) {
      uint64_t StoreSize = Ctx.getEffectiveTypeStoreSize(Ty);
      ByteBuffer Bytes(StoreSize, Byte::concrete(0));
      return valueFromBytes(Ctx, Exec, Bytes, Ty, NoUndef);
    }
    return consumeAArch64GP(Ty, Cls->GpSlots, NoUndef);
  }

  std::optional<AnyValue> consume(Type *Ty, bool NoUndef) {
    if (!Ty->isSized()) {
      Exec.reportError() << Name << ": unsupported unsized argument type.";
      return std::nullopt;
    }
    switch (ABI) {
    case VaListABI::X86_64SysV:
      return consumeX86(Ty, NoUndef);
    case VaListABI::AArch64AAPCS64:
      return consumeAArch64(Ty, NoUndef);
    case VaListABI::I386SysV:
    case VaListABI::ARM32AAPCS:
      return consumeStack(Ty, NoUndef);
    case VaListABI::RISCV:
      if (isRISCVByRef(Ctx, Ty))
        return consumeRISCVByRef(Ty, NoUndef);
      return consumeStack(Ty, NoUndef);
    }
    llvm_unreachable("unknown va_list ABI");
  }
};

std::optional<VaListABI> getVaListABI(const Context &Ctx) {
  Triple T(Ctx.getTargetTriple());
  if (T.getArch() == Triple::UnknownArch)
    T = Triple(sys::getDefaultTargetTriple());
  if (T.isOSWindows())
    return std::nullopt;
  const DataLayout &DL = Ctx.getDataLayout();
  unsigned PtrBits = DL.getPointerSizeInBits(0);
  switch (T.getArch()) {
  case Triple::x86_64:
    if (PtrBits != 64 || !DL.isLittleEndian())
      return std::nullopt;
    return VaListABI::X86_64SysV;
  case Triple::x86:
    if (PtrBits != 32 || !DL.isLittleEndian())
      return std::nullopt;
    return VaListABI::I386SysV;
  case Triple::aarch64:
    if (PtrBits != 64)
      return std::nullopt;
    return VaListABI::AArch64AAPCS64;
  case Triple::arm:
  case Triple::thumb:
    if (PtrBits != 32)
      return std::nullopt;
    return VaListABI::ARM32AAPCS;
  case Triple::riscv32:
  case Triple::riscv64:
    if (PtrBits != 32 && PtrBits != 64)
      return std::nullopt;
    return VaListABI::RISCV;
  default:
    return std::nullopt;
  }
}

VaListReader::VaListReader(ExecutorBase &Exec, StringRef Name, VaListABI ABI,
                           const AnyValue &VAPtr, bool DirectValue)
    : P(std::make_unique<Impl>(Exec, Name, ABI, VAPtr, DirectValue)) {}

VaListReader::~VaListReader() = default;

bool VaListReader::isValid() const { return P->Valid; }

std::optional<AnyValue> VaListReader::consume(Type *Ty, bool NoUndef) {
  if (!P->Valid)
    return std::nullopt;
  return P->consume(Ty, NoUndef);
}

bool initializeVaList(ExecutorBase &Exec, const AnyValue &VAPtr) {
  Context &Ctx = Exec.getContext();
  Frame *F = Exec.getCurrentFrame();
  if (!F) {
    Exec.reportError() << "va_start: no active function frame.";
    return false;
  }
  if (!F->Func.isVarArg()) {
    Exec.reportImmediateUB()
        << "llvm.va_start used in a non-variadic function.";
    return false;
  }
  if (VAPtr.isPoison()) {
    Exec.reportImmediateUB() << "va_start: poison va_list pointer.";
    return false;
  }
  if (!VAPtr.isPointer()) {
    Exec.reportError() << "va_start: va_list argument is not a pointer.";
    return false;
  }
  auto ABI = getVaListABI(Ctx);
  if (!ABI) {
    Exec.reportError() << "va_start: unsupported target ABI for va_list.";
    return false;
  }
  switch (*ABI) {
  case VaListABI::X86_64SysV:
    return initializeX8664(Exec, *F, VAPtr);
  case VaListABI::AArch64AAPCS64:
    return initializeAArch64(Exec, *F, VAPtr);
  case VaListABI::I386SysV:
  case VaListABI::ARM32AAPCS:
  case VaListABI::RISCV:
    return initializeStackBased(Exec, *F, VAPtr, *ABI);
  }
  llvm_unreachable("unknown va_list ABI");
}

bool endVaList(ExecutorBase &Exec, const AnyValue &VAPtr) {
  Context &Ctx = Exec.getContext();
  auto ABI = getVaListABI(Ctx);
  if (!ABI) {
    Exec.reportError() << "va_end: unsupported target ABI for va_list.";
    return false;
  }
  const DataLayout &DL = Ctx.getDataLayout();
  uint64_t Word = DL.getPointerSize(0);
  uint64_t PtrAlign = DL.getPointerABIAlignment(0).value();
  uint64_t Size = Word;
  uint64_t Align = PtrAlign;
  switch (*ABI) {
  case VaListABI::X86_64SysV:
    Size = 24;
    Align = 8;
    break;
  case VaListABI::AArch64AAPCS64:
    Size = 32;
    Align = 8;
    break;
  case VaListABI::I386SysV:
  case VaListABI::ARM32AAPCS:
  case VaListABI::RISCV:
    break;
  }
  return validateVaListPointer(Exec, VAPtr, Size, Align,
                               /*IsStore=*/false, "va_end");
}

bool copyVaList(ExecutorBase &Exec, const AnyValue &Dest, const AnyValue &Src) {
  Context &Ctx = Exec.getContext();
  auto ABI = getVaListABI(Ctx);
  if (!ABI) {
    Exec.reportError() << "va_copy: unsupported target ABI for va_list.";
    return false;
  }
  const DataLayout &DL = Ctx.getDataLayout();
  uint64_t Word = DL.getPointerSize(0);
  uint64_t PtrAlign = DL.getPointerABIAlignment(0).value();
  uint64_t Size = Word;
  uint64_t Align = PtrAlign;
  switch (*ABI) {
  case VaListABI::X86_64SysV:
    Size = 24;
    Align = 8;
    break;
  case VaListABI::AArch64AAPCS64:
    Size = 32;
    Align = 8;
    break;
  case VaListABI::I386SysV:
  case VaListABI::ARM32AAPCS:
  case VaListABI::RISCV:
    break;
  }
  if (!validateVaListPointer(Exec, Dest, Size, Align, /*IsStore=*/true,
                             "va_copy"))
    return false;
  if (!validateVaListPointer(Exec, Src, Size, Align, /*IsStore=*/false,
                             "va_copy"))
    return false;
  AnyValue Length(APInt(Exec.getIntSize(), Size));
  Exec.executeMemTransfer(Dest, Src, Length, Intrinsic::memcpy,
                          /*IsLibCall=*/false);
  return !Exec.hasProgramExited();
}

std::optional<AnyValue> readVaArg(VAArgInst &I, const AnyValue &VAPtr,
                                  ExecutorBase &Exec) {
  Context &Ctx = Exec.getContext();
  auto ABI = getVaListABI(Ctx);
  if (!ABI) {
    Exec.reportError() << "va_arg: unsupported target ABI for va_list.";
    return AnyValue::getPoisonValue(Ctx, I.getType());
  }
  VaListReader Reader(Exec, "va_arg", *ABI, VAPtr);
  if (!Reader.isValid())
    return AnyValue::getPoisonValue(Ctx, I.getType());
  auto Result = Reader.consume(I.getType(), /*NoUndef=*/false);
  if (!Result)
    return AnyValue::getPoisonValue(Ctx, I.getType());
  return Result;
}

} // namespace pllvm::ubi
