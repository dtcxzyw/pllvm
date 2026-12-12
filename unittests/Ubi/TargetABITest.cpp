// SPDX-License-Identifier: Apache-2.0
#include "TargetABI.h"

#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"

#include "gtest/gtest.h"

using namespace pllvm::ubi;
using namespace llvm;

constexpr const char *I386DataLayout =
    "e-m:e-p:32:32-p270:32:32-p271:32:32-p272:64:64-i128:128-f64:32:64-"
    "f80:32-n8:16:32-S128";
constexpr const char *X8664DataLayout =
    "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-"
    "n8:16:32:64-S128";
constexpr const char *PowerPCMuslDataLayout = "E-m:e-p:32:32-Fn32-i64:64-n32";

static std::optional<TargetABI> makeABI(StringRef TripleName,
                                        StringRef DataLayout) {
  LLVMContext Ctx;
  Module M("target-abi-test", Ctx);
  M.setTargetTriple(llvm::Triple(TripleName));
  M.setDataLayout(DataLayout);
  return TargetABI::create(M);
}

TEST(TargetABI, I386GlibcTimespec) {
  std::optional<TargetABI> ABI =
      makeABI("i386-unknown-linux-gnu", I386DataLayout);
  ASSERT_TRUE(ABI);

  const CType Fields[] = {CType::TimeT, CType::Long};
  std::optional<CStructLayout> Layout = ABI->layout(Fields);
  ASSERT_TRUE(Layout);
  EXPECT_EQ(Layout->Size, 8u);
  EXPECT_EQ(Layout->Align, 4u);
  ASSERT_EQ(Layout->Fields.size(), 2u);
  EXPECT_EQ(Layout->Fields[0].Offset, 0u);
  EXPECT_EQ(Layout->Fields[1].Offset, 4u);

  std::optional<CTypeInfo> TimeT = ABI->getCType(CType::TimeT);
  ASSERT_TRUE(TimeT);
  EXPECT_EQ(TimeT->Size, 4u);
  EXPECT_EQ(TimeT->Align, 4u);
}

TEST(TargetABI, I386MuslTimespec) {
  std::optional<TargetABI> ABI =
      makeABI("i386-unknown-linux-musl", I386DataLayout);
  ASSERT_TRUE(ABI);

  const CType Fields[] = {CType::TimeT, CType::Long, CType::Int};
  std::optional<CStructLayout> Layout = ABI->layout(Fields);
  ASSERT_TRUE(Layout);
  EXPECT_EQ(Layout->Size, 16u);
  EXPECT_EQ(Layout->Align, 4u);
  ASSERT_EQ(Layout->Fields.size(), 3u);
  EXPECT_EQ(Layout->Fields[0].Offset, 0u);
  EXPECT_EQ(Layout->Fields[1].Offset, 8u);
  EXPECT_EQ(Layout->Fields[2].Offset, 12u);

  std::optional<CTypeInfo> TimeT = ABI->getCType(CType::TimeT);
  ASSERT_TRUE(TimeT);
  EXPECT_EQ(TimeT->Size, 8u);
  EXPECT_EQ(TimeT->Align, 4u);
}

TEST(TargetABI, PowerPCMuslTimespec) {
  std::optional<TargetABI> ABI =
      makeABI("powerpc-unknown-linux-musl", PowerPCMuslDataLayout);
  ASSERT_TRUE(ABI);
  EXPECT_FALSE(ABI->isLittleEndian());

  const CType Fields[] = {CType::TimeT, CType::Int, CType::Long};
  std::optional<CStructLayout> Layout = ABI->layout(Fields);
  ASSERT_TRUE(Layout);
  EXPECT_EQ(Layout->Size, 16u);
  EXPECT_EQ(Layout->Align, 8u);
  ASSERT_EQ(Layout->Fields.size(), 3u);
  EXPECT_EQ(Layout->Fields[0].Offset, 0u);
  EXPECT_EQ(Layout->Fields[1].Offset, 8u);
  EXPECT_EQ(Layout->Fields[2].Offset, 12u);

  std::optional<CTypeInfo> Long = ABI->getCType(CType::Long);
  ASSERT_TRUE(Long);
  EXPECT_EQ(Long->Size, 4u);
  EXPECT_EQ(Long->Align, 4u);
}

TEST(TargetABI, I386ClockGetTime64Timespec) {
  std::optional<TargetABI> ABI =
      makeABI("i386-unknown-linux-gnu", I386DataLayout);
  ASSERT_TRUE(ABI);

  const CType Fields[] = {CType::LongLong, CType::Long, CType::Int};
  std::optional<CStructLayout> Layout = ABI->layout(Fields);
  ASSERT_TRUE(Layout);
  EXPECT_EQ(Layout->Size, 16u);
  EXPECT_EQ(Layout->Align, 4u);
  ASSERT_EQ(Layout->Fields.size(), 3u);
  EXPECT_EQ(Layout->Fields[0].Offset, 0u);
  EXPECT_EQ(Layout->Fields[1].Offset, 8u);
  EXPECT_EQ(Layout->Fields[2].Offset, 12u);
}

TEST(TargetABI, X86_64Timespec) {
  std::optional<TargetABI> ABI =
      makeABI("x86_64-unknown-linux-gnu", X8664DataLayout);
  ASSERT_TRUE(ABI);

  const CType Fields[] = {CType::TimeT, CType::Long};
  std::optional<CStructLayout> Layout = ABI->layout(Fields);
  ASSERT_TRUE(Layout);
  EXPECT_EQ(Layout->Size, 16u);
  EXPECT_EQ(Layout->Align, 8u);
  ASSERT_EQ(Layout->Fields.size(), 2u);
  EXPECT_EQ(Layout->Fields[0].Offset, 0u);
  EXPECT_EQ(Layout->Fields[1].Offset, 8u);
}

TEST(TargetABI, MatchesCTypes) {
  std::optional<TargetABI> ABI =
      makeABI("i386-unknown-linux-gnu", I386DataLayout);
  ASSERT_TRUE(ABI);

  LLVMContext Ctx;
  EXPECT_TRUE(ABI->matches(CType::Int, Type::getInt32Ty(Ctx)));
  EXPECT_FALSE(ABI->matches(CType::Int, Type::getInt1Ty(Ctx)));
  EXPECT_TRUE(ABI->matches(CType::Ptr, PointerType::get(Ctx, 0)));
  EXPECT_FALSE(ABI->matches(CType::Ptr, PointerType::get(Ctx, 1)));
  EXPECT_TRUE(ABI->matches(CType::SizeT, Type::getInt32Ty(Ctx)));
  EXPECT_FALSE(ABI->matches(CType::SizeT, Type::getInt64Ty(Ctx)));
}

TEST(TargetABI, X86_64SizeT) {
  std::optional<TargetABI> ABI =
      makeABI("x86_64-unknown-linux-gnu", X8664DataLayout);
  ASSERT_TRUE(ABI);

  std::optional<CTypeInfo> SizeT = ABI->getCType(CType::SizeT);
  ASSERT_TRUE(SizeT);
  EXPECT_EQ(SizeT->Size, 8u);
  EXPECT_EQ(SizeT->Align, 8u);

  LLVMContext Ctx;
  EXPECT_TRUE(ABI->matches(CType::SizeT, Type::getInt64Ty(Ctx)));
  EXPECT_FALSE(ABI->matches(CType::SizeT, Type::getInt32Ty(Ctx)));
}
