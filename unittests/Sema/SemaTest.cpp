// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Sema/Sema.h"
#include "pllvm/Meta/JIT.h"
#include "pllvm/Parse/Parser.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"

#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

using namespace pllvm;

namespace {

struct SemaResult {
  SourceManager Source;
  DiagnosticEngine Diagnostics;
  FileID File;
  ParsedFile Parsed;
  std::optional<semir::Module> Module;

  explicit SemaResult(llvm::StringRef Text, SemaOptions Options = SemaOptions())
      : Diagnostics(Source), File(Source.addBuffer("test.pll", Text)),
        Parsed(Parser::parse(Source, File, Diagnostics)) {
    Sema Sema(Source, Parsed, Diagnostics, std::move(Options));
    auto Result = Sema.run();
    if (Result)
      Module = std::move(*Result);
    else
      llvm::consumeError(Result.takeError());
  }
};

} // namespace

TEST(Sema, FunctionsGlobalsAndTypes) {
  SemaResult Result(R"(define i32 @add(i32 %a, i32 %b) {
entry:
  %sum = add i32 %a, %b
  ret i32 %sum
}

@g = global i32 7
%Pair = type { i32, i64 }
)");
  if (!Result.Module)
    Result.Diagnostics.print(llvm::errs());
  ASSERT_TRUE(Result.Module.has_value());
  const semir::Module &Module = *Result.Module;
  ASSERT_EQ(Module.Functions.size(), 1u);
  EXPECT_EQ(Module.Names.get(Module.Functions[0].Name), "add");
  EXPECT_EQ(Module.Functions[0].Params.size(), 2u);
  ASSERT_EQ(Module.Functions[0].Blocks.size(), 1u);
  semir::BlockId Block = Module.Functions[0].Blocks[0];
  EXPECT_EQ(Module.Names.get(Module.Blocks.get(Block).Name), "entry");
  ASSERT_EQ(Module.Blocks.get(Block).Insts.size(), 2u);
  EXPECT_EQ(Module.Insts.get(Module.Blocks.get(Block).Insts[0]).Kind,
            semir::Opcode::Add);
  EXPECT_EQ(Module.Insts.get(Module.Blocks.get(Block).Insts[1]).Kind,
            semir::Opcode::Ret);

  ASSERT_EQ(Module.Globals.size(), 1u);
  EXPECT_EQ(Module.Names.get(Module.Globals[0].Name), "g");
  EXPECT_FALSE(Module.Globals[0].IsConstant);

  auto PairIt = llvm::StringMap<semir::TypeId>();
  bool FoundStruct = false;
  for (size_t I = 0; I != Module.Types.size(); ++I) {
    const semir::Type &Type = Module.Types.get(semir::TypeId(I));
    if (Type.Kind == semir::TypeKind::Struct && Type.Data1 == 2) {
      FoundStruct = true;
      EXPECT_EQ(Type.Data1, 2u);
    }
  }
  EXPECT_TRUE(FoundStruct);
}

TEST(Sema, InstructionsCarryRoleTaggedSyntaxNodes) {
  SemaResult Result(R"(define i32 @add(i32 %a, i32 %b) {
entry:
  %sum = add i32 %a, %b
  call void @use(i32 %sum)
  ret i32 %sum
}
declare void @use(i32)
)");
  if (!Result.Module)
    Result.Diagnostics.print(llvm::errs());
  ASSERT_TRUE(Result.Module.has_value());
  const semir::Module &Module = *Result.Module;
  ASSERT_EQ(Module.Functions.size(), 2u);
  semir::BlockId Block = Module.Functions[0].Blocks[0];
  ASSERT_GE(Module.Blocks.get(Block).Insts.size(), 2u);
  bool SawValueOperand = false;
  bool SawTypeOperand = false;
  for (semir::InstId Inst : Module.Blocks.get(Block).Insts) {
    NodeId Syntax = Module.Insts.getParseNode(Inst);
    ASSERT_TRUE(Syntax.isValid());
    EXPECT_EQ(Result.Parsed.Tree.getNodeKind(Syntax),
              NodeKind::InstructionSyntax);
    EXPECT_EQ(Result.Parsed.Tree.getNode(Syntax).Flags,
              static_cast<uint16_t>(Module.Insts.get(Inst).Kind));
    for (NodeId Child : Result.Parsed.Tree.children(Syntax)) {
      if (Result.Parsed.Tree.getNodeKind(Child) == NodeKind::Type)
        SawTypeOperand = true;
      if (Result.Parsed.Tree.getNodeKind(Child) == NodeKind::Operand &&
          Result.Parsed.Tree.getNode(Child).Flags ==
              static_cast<uint16_t>(OperandRole::Value))
        SawValueOperand = true;
    }
  }
  EXPECT_TRUE(SawValueOperand);
  EXPECT_TRUE(SawTypeOperand);
}

TEST(Sema, DeclarationsAndForwardCalls) {
  SemaResult Result(R"(declare i32 @helper(i32)
define i32 @caller(i32 %x) {
entry:
  %r = call i32 @helper(i32 %x)
  ret i32 %r
}
)");
  if (!Result.Module)
    Result.Diagnostics.print(llvm::errs());
  ASSERT_TRUE(Result.Module.has_value());
  const semir::Module &Module = *Result.Module;
  ASSERT_EQ(Module.Functions.size(), 2u);
  EXPECT_TRUE(Module.Functions[0].IsDeclaration);
  EXPECT_FALSE(Module.Functions[1].IsDeclaration);
  semir::BlockId Block = Module.Functions[1].Blocks[0];
  ASSERT_EQ(Module.Blocks.get(Block).Insts.size(), 2u);
  EXPECT_EQ(Module.Insts.get(Module.Blocks.get(Block).Insts[0]).Kind,
            semir::Opcode::Call);
}

TEST(Sema, RejectsMalformedPrograms) {
  SemaResult Result(R"(define void @f() {
entry:
  %x = add i32 1, 2
}
)");
  EXPECT_FALSE(Result.Module.has_value());
  EXPECT_TRUE(Result.Diagnostics.hasErrors());
}

TEST(Sema, ConstantAggregatesAndNamedTypes) {
  SemaResult Result(R"(%S = type { i32, i8 }
@a = global [2 x i32] [i32 1, i32 2]
@b = global %S { i32 3, i8 4 }
)");
  if (!Result.Module)
    Result.Diagnostics.print(llvm::errs());
  ASSERT_TRUE(Result.Module.has_value());
  EXPECT_EQ(Result.Module->Globals.size(), 2u);
}

TEST(Sema, TemplatesMonomorphize) {
  SemaResult Result(R"(template define T @id<T>(T %x) {
entry:
  ret T %x
}
define i32 @main() {
entry:
  %a = call i32 @id<i32>(i32 1)
  %b = call i64 @id<i64>(i64 2)
  %c = trunc i64 %b to i32
  %d = add i32 %a, %c
  ret i32 %d
}
)",
                    [] {
                      SemaOptions Options;
                      Options.ModulePath = "test";
                      return Options;
                    }());
  if (!Result.Module)
    Result.Diagnostics.print(llvm::errs());
  ASSERT_TRUE(Result.Module.has_value());
  ASSERT_EQ(Result.Module->Functions.size(), 3u);
  unsigned Instantiations = 0;
  for (const semir::Function &Function : Result.Module->Functions) {
    llvm::StringRef Name = Result.Module->Names.get(Function.Name);
    if (Name.starts_with("_pllvm_v3_")) {
      EXPECT_EQ(Function.Link, semir::Linkage::LinkOnceODR);
      EXPECT_EQ(Function.Blocks.size(), 1u);
      ++Instantiations;
    }
  }
  EXPECT_EQ(Instantiations, 2u);
  EXPECT_NE(Result.Module->Names.get(Result.Module->Functions[1].Name),
            Result.Module->Names.get(Result.Module->Functions[2].Name));
}

TEST(Sema, ConstantsAndStaticAssertions) {
  SemaResult Result(R"(const $N = i64 4096
static_assert $N >= 4096, "too small"
@buffer = global [ $N x i8 ] zeroinitializer
)");
  if (!Result.Module)
    Result.Diagnostics.print(llvm::errs());
  ASSERT_TRUE(Result.Module.has_value());
  EXPECT_EQ(Result.Module->Globals.size(), 1u);
}

TEST(Sema, ProcMacroBuildsFunction) {
  SemaResult Result(R"(proc_macro define void @gen_add(type $ty, symbol $name) {
entry:
  $m = call module @pllvm.current_module()
  $ft = call type @pllvm.function_type($ty, [$ty, $ty], i1 0)
  $f = call function @pllvm.function($m, $name, $ft)
  $bb = call block @pllvm.block($f, "entry")
  call void @pllvm.set_insertion_point(@pllvm.insertion_point_at_end($bb))
  $a = call value @pllvm.param($bb, $ty, "a")
  $b = call value @pllvm.param($bb, $ty, "b")
  $sum = call value @pllvm.add($a, $b)
  call void @pllvm.ret($sum)
  ret void
}
@gen_add!(type i32, symbol @add_i32)
define i32 @main() {
entry:
  %r = call i32 @add_i32(i32 20, i32 22)
  ret i32 %r
}
)");
  if (!Result.Module)
    Result.Diagnostics.print(llvm::errs());
  ASSERT_TRUE(Result.Module.has_value());
  ASSERT_EQ(Result.Module->Functions.size(), 2u);
  EXPECT_EQ(Result.Module->Names.get(Result.Module->Functions[0].Name), "main");
  EXPECT_EQ(Result.Module->Names.get(Result.Module->Functions[1].Name),
            "add_i32");
}

TEST(Sema, PureMetaFunctionsAreEvaluated) {
  SemaResult Result(R"(meta define i64 @size() {
entry:
  %a = mul i64 4, 1024
  %b = add i64 %a, 16
  ret i64 %b
}
const $SIZE = i64 @size()
@buffer = global [ $SIZE x i8 ] zeroinitializer
)");
  if (!Result.Module)
    Result.Diagnostics.print(llvm::errs());
  ASSERT_TRUE(Result.Module.has_value());
  const semir::Module &Module = *Result.Module;
  ASSERT_EQ(Module.Globals.size(), 1u);
  const semir::Type &Type = Module.Types.get(Module.Globals[0].Type);
  ASSERT_EQ(Type.Kind, semir::TypeKind::Array);
  EXPECT_EQ(Type.Data1, 4112u);
}
