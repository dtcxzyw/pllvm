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
  SourceManager source;
  DiagnosticEngine diagnostics;
  FileID file;
  ParsedFile parsed;
  std::optional<semir::Module> module;

  explicit SemaResult(llvm::StringRef text, SemaOptions options = SemaOptions())
      : diagnostics(source), file(source.addBuffer("test.pll", text)),
        parsed(Parser::parse(source, file, diagnostics)) {
    Sema sema(source, parsed, diagnostics, std::move(options));
    auto result = sema.run();
    if (result)
      module = std::move(*result);
    else
      llvm::consumeError(result.takeError());
  }
};

} // namespace

TEST(Sema, FunctionsGlobalsAndTypes) {
  SemaResult result(R"(define i32 @add(i32 %a, i32 %b) {
entry:
  %sum = add i32 %a, %b
  ret i32 %sum
}

@g = global i32 7
%Pair = type { i32, i64 }
)");
  if (!result.module)
    result.diagnostics.print(llvm::errs());
  ASSERT_TRUE(result.module.has_value());
  const semir::Module &module = *result.module;
  ASSERT_EQ(module.Functions.size(), 1u);
  EXPECT_EQ(module.Names.get(module.Functions[0].Name), "add");
  EXPECT_EQ(module.Functions[0].Params.size(), 2u);
  ASSERT_EQ(module.Functions[0].Blocks.size(), 1u);
  semir::BlockId block = module.Functions[0].Blocks[0];
  EXPECT_EQ(module.Names.get(module.Blocks.get(block).Name), "entry");
  ASSERT_EQ(module.Blocks.get(block).Insts.size(), 2u);
  EXPECT_EQ(module.Insts.get(module.Blocks.get(block).Insts[0]).Kind,
            semir::Opcode::Add);
  EXPECT_EQ(module.Insts.get(module.Blocks.get(block).Insts[1]).Kind,
            semir::Opcode::Ret);

  ASSERT_EQ(module.Globals.size(), 1u);
  EXPECT_EQ(module.Names.get(module.Globals[0].Name), "g");
  EXPECT_FALSE(module.Globals[0].IsConstant);

  auto pairIt = llvm::StringMap<semir::TypeId>();
  bool foundStruct = false;
  for (size_t i = 0; i != module.Types.size(); ++i) {
    const semir::Type &type = module.Types.get(semir::TypeId(i));
    if (type.Kind == semir::TypeKind::Struct && type.Data1 == 2) {
      foundStruct = true;
      EXPECT_EQ(type.Data1, 2u);
    }
  }
  EXPECT_TRUE(foundStruct);
}

TEST(Sema, InstructionsCarryRoleTaggedSyntaxNodes) {
  SemaResult result(R"(define i32 @add(i32 %a, i32 %b) {
entry:
  %sum = add i32 %a, %b
  call void @use(i32 %sum)
  ret i32 %sum
}
declare void @use(i32)
)");
  if (!result.module)
    result.diagnostics.print(llvm::errs());
  ASSERT_TRUE(result.module.has_value());
  const semir::Module &module = *result.module;
  ASSERT_EQ(module.Functions.size(), 2u);
  semir::BlockId block = module.Functions[0].Blocks[0];
  ASSERT_GE(module.Blocks.get(block).Insts.size(), 2u);
  bool sawValueOperand = false;
  bool sawTypeOperand = false;
  for (semir::InstId inst : module.Blocks.get(block).Insts) {
    NodeId syntax = module.Insts.getParseNode(inst);
    ASSERT_TRUE(syntax.isValid());
    EXPECT_EQ(result.parsed.Tree.getNodeKind(syntax),
              NodeKind::InstructionSyntax);
    EXPECT_EQ(result.parsed.Tree.getNode(syntax).Flags,
              static_cast<uint16_t>(module.Insts.get(inst).Kind));
    for (NodeId child : result.parsed.Tree.children(syntax)) {
      if (result.parsed.Tree.getNodeKind(child) == NodeKind::Type)
        sawTypeOperand = true;
      if (result.parsed.Tree.getNodeKind(child) == NodeKind::Operand &&
          result.parsed.Tree.getNode(child).Flags ==
              static_cast<uint16_t>(OperandRole::Value))
        sawValueOperand = true;
    }
  }
  EXPECT_TRUE(sawValueOperand);
  EXPECT_TRUE(sawTypeOperand);
}

TEST(Sema, DeclarationsAndForwardCalls) {
  SemaResult result(R"(declare i32 @helper(i32)
define i32 @caller(i32 %x) {
entry:
  %r = call i32 @helper(i32 %x)
  ret i32 %r
}
)");
  if (!result.module)
    result.diagnostics.print(llvm::errs());
  ASSERT_TRUE(result.module.has_value());
  const semir::Module &module = *result.module;
  ASSERT_EQ(module.Functions.size(), 2u);
  EXPECT_TRUE(module.Functions[0].IsDeclaration);
  EXPECT_FALSE(module.Functions[1].IsDeclaration);
  semir::BlockId block = module.Functions[1].Blocks[0];
  ASSERT_EQ(module.Blocks.get(block).Insts.size(), 2u);
  EXPECT_EQ(module.Insts.get(module.Blocks.get(block).Insts[0]).Kind,
            semir::Opcode::Call);
}

TEST(Sema, RejectsMalformedPrograms) {
  SemaResult result(R"(define void @f() {
entry:
  %x = add i32 1, 2
}
)");
  EXPECT_FALSE(result.module.has_value());
  EXPECT_TRUE(result.diagnostics.hasErrors());
}

TEST(Sema, ConstantAggregatesAndNamedTypes) {
  SemaResult result(R"(%S = type { i32, i8 }
@a = global [2 x i32] [i32 1, i32 2]
@b = global %S { i32 3, i8 4 }
)");
  if (!result.module)
    result.diagnostics.print(llvm::errs());
  ASSERT_TRUE(result.module.has_value());
  EXPECT_EQ(result.module->Globals.size(), 2u);
}

TEST(Sema, TemplatesMonomorphize) {
  SemaResult result(R"(template define T @id<T>(T %x) {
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
                      SemaOptions options;
                      options.ModulePath = "test";
                      return options;
                    }());
  if (!result.module)
    result.diagnostics.print(llvm::errs());
  ASSERT_TRUE(result.module.has_value());
  ASSERT_EQ(result.module->Functions.size(), 3u);
  unsigned instantiations = 0;
  for (const semir::Function &function : result.module->Functions) {
    llvm::StringRef name = result.module->Names.get(function.Name);
    if (name.starts_with("_pllvm_v1_")) {
      EXPECT_EQ(function.Link, semir::Linkage::LinkOnceODR);
      EXPECT_EQ(function.Blocks.size(), 1u);
      ++instantiations;
    }
  }
  EXPECT_EQ(instantiations, 2u);
  EXPECT_NE(result.module->Names.get(result.module->Functions[1].Name),
            result.module->Names.get(result.module->Functions[2].Name));
}

TEST(Sema, ConstantsAndStaticAssertions) {
  SemaResult result(R"(const $N = i64 4096
static_assert $N >= 4096, "too small"
@buffer = global [ $N x i8 ] zeroinitializer
)");
  if (!result.module)
    result.diagnostics.print(llvm::errs());
  ASSERT_TRUE(result.module.has_value());
  EXPECT_EQ(result.module->Globals.size(), 1u);
}

TEST(Sema, ProcMacroBuildsFunction) {
  SemaResult result(R"(proc_macro define void @gen_add(type $ty, symbol $name) {
entry:
  $m = call module @pllvm.current_module()
  $ft = call type @pllvm.function_type($ty, [$ty, $ty], i1 0)
  $f = call function @pllvm.function($m, $name, $ft)
  $bb = call block @pllvm.block($f, "entry")
  $a = call value @pllvm.param($bb, $ty, "a")
  $b = call value @pllvm.param($bb, $ty, "b")
  $sum = call value @pllvm.add($bb, $a, $b, "sum")
  call void @pllvm.ret($bb, $sum)
  ret void
}
@gen_add!(type i32, symbol @add_i32)
define i32 @main() {
entry:
  %r = call i32 @add_i32(i32 20, i32 22)
  ret i32 %r
}
)");
  if (!result.module)
    result.diagnostics.print(llvm::errs());
  ASSERT_TRUE(result.module.has_value());
  ASSERT_EQ(result.module->Functions.size(), 2u);
  EXPECT_EQ(result.module->Names.get(result.module->Functions[0].Name), "main");
  EXPECT_EQ(result.module->Names.get(result.module->Functions[1].Name),
            "add_i32");
}

TEST(Sema, PureMetaFunctionsAreEvaluated) {
  SemaResult result(R"(meta define i64 @size() {
entry:
  %a = mul i64 4, 1024
  %b = add i64 %a, 16
  ret i64 %b
}
const $SIZE = i64 @size()
@buffer = global [ $SIZE x i8 ] zeroinitializer
)");
  if (!result.module)
    result.diagnostics.print(llvm::errs());
  ASSERT_TRUE(result.module.has_value());
  const semir::Module &module = *result.module;
  ASSERT_EQ(module.Globals.size(), 1u);
  const semir::Type &type = module.Types.get(module.Globals[0].Type);
  ASSERT_EQ(type.Kind, semir::TypeKind::Array);
  EXPECT_EQ(type.Data1, 4112u);
}
