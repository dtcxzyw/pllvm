// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Parser.h"
#include "pllvm/Parse/Lexer.h"
#include "pllvm/Parse/Macros.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"
#include "pllvm/Syntax/ParseTreeDump.h"

#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

using namespace pllvm;

namespace {

struct ParseResult {
  SourceManager source;
  DiagnosticEngine diagnostics;
  FileID file;
  ParsedFile parsed;

  explicit ParseResult(llvm::StringRef text)
      : diagnostics(source), file(source.addBuffer("test.pll", text)),
        parsed(Parser::parse(source, file, diagnostics)) {}
};

} // namespace

TEST(Parser, ModuleItemsAndFunctionBody) {
  ParseResult result(R"(define i32 @add(i32 %a, i32 %b) {
entry:
  %r = add i32 %a, %b
  ret i32 %r
}

@x = global i32 0
%T = type { i32, i64 }
)");
  if (result.diagnostics.hasErrors())
    result.diagnostics.print(llvm::errs());
  ASSERT_FALSE(result.diagnostics.hasErrors());
  ASSERT_EQ(result.parsed.Items.size(), 3u);
  EXPECT_EQ(result.parsed.Tree.getNodeKind(result.parsed.Items[0]),
            NodeKind::FunctionDefinition);
  EXPECT_EQ(result.parsed.Tree.getNodeKind(result.parsed.Items[1]),
            NodeKind::Global);
  EXPECT_EQ(result.parsed.Tree.getNodeKind(result.parsed.Items[2]),
            NodeKind::TypeDefinition);
  EXPECT_EQ(result.parsed.Tree.getRoot(),
            NodeId(static_cast<uint32_t>(result.parsed.Tree.size() - 1)));

  std::string dump;
  llvm::raw_string_ostream stream(dump);
  dumpParseTree(result.parsed.Tokens, result.parsed.Tree, stream);
  EXPECT_NE(dump.find("FunctionDefinition"), std::string::npos);
  EXPECT_NE(dump.find("BasicBlock 'entry'"), std::string::npos);
  EXPECT_NE(dump.find("Instruction '%r'"), std::string::npos);
  EXPECT_NE(dump.find("Terminator 'ret'"), std::string::npos);
}

TEST(Parser, MetaItems) {
  ParseResult result(R"(import foo.util
importC "stdio.h" as stdio
const $N = i64 42
static_assert cfg(test), "test"
template define T @id<T>(T %x) {
entry:
  ret T %x
}
macro @twice($body: code) -> code {
  quote {
    $body
  }
}
proc_macro define void @gen() {
entry:
  ret void
}
#[cfg(test)]
define void @f() {
entry:
  ret void
}
)");
  if (result.diagnostics.hasErrors())
    result.diagnostics.print(llvm::errs());
  ASSERT_FALSE(result.diagnostics.hasErrors());
  ASSERT_EQ(result.parsed.Items.size(), 8u);
  EXPECT_EQ(result.parsed.Tree.getNodeKind(result.parsed.Items[0]),
            NodeKind::MetaImport);
  EXPECT_EQ(result.parsed.Tree.getNodeKind(result.parsed.Items[1]),
            NodeKind::MetaImportC);
  EXPECT_EQ(result.parsed.Tree.getNodeKind(result.parsed.Items[2]),
            NodeKind::MetaConst);
  EXPECT_EQ(result.parsed.Tree.getNodeKind(result.parsed.Items[3]),
            NodeKind::MetaStaticAssert);
  EXPECT_EQ(result.parsed.Tree.getNodeKind(result.parsed.Items[4]),
            NodeKind::MetaTemplate);
  EXPECT_EQ(result.parsed.Tree.getNodeKind(result.parsed.Items[5]),
            NodeKind::MetaMacro);
  EXPECT_EQ(result.parsed.Tree.getNodeKind(result.parsed.Items[6]),
            NodeKind::MetaProcMacro);
  EXPECT_EQ(result.parsed.Tree.getNodeKind(result.parsed.Items[7]),
            NodeKind::FunctionDefinition);
}

TEST(Parser, RejectsCompilerOwnedDirectives) {
  ParseResult result(R"(target triple = "x86_64-unknown-linux-gnu"
target datalayout = "e-m:e-i64:64"
source_filename = "x.pll"
uselistorder i32 0, 1
uselistorder_bb @f, %entry, { 0, 1 }
)");
  ASSERT_TRUE(result.diagnostics.hasErrors());
  EXPECT_EQ(result.diagnostics.getErrorCount(), 5u);
  for (const Diagnostic &diagnostic : result.diagnostics.getDiagnostics())
    EXPECT_EQ(diagnostic.ID, DiagnosticID::err_rejected_directive);
}

TEST(Parser, DeepNestingDoesNotOverflow) {
  std::string text = "@g = global ";
  constexpr unsigned depth = 20000;
  text.append(depth, '(');
  text += "i32 0";
  text.append(depth, ')');
  text += "\n";
  ParseResult result(text);
  EXPECT_FALSE(result.diagnostics.hasErrors());
  ASSERT_EQ(result.parsed.Items.size(), 1u);
}

TEST(Parser, ErrorRecoveryKeepsStructurallyValidTree) {
  ParseResult result(R"(define void @f() {
entry:
  call void @g(
}

define void @ok() {
entry:
  ret void
}
)");
  EXPECT_TRUE(result.diagnostics.hasErrors());
  ASSERT_FALSE(result.parsed.Tree.empty());
  EXPECT_EQ(result.parsed.Tree.getRoot(),
            NodeId(static_cast<uint32_t>(result.parsed.Tree.size() - 1)));
  EXPECT_GE(result.parsed.Items.size(), 1u);
}

TEST(Parser, ParsesUnExpandedMacroSyntax) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  FileID file =
      source.addBuffer("macro.pll", "macro @twice($body: code) -> code {\n"
                                    "  quote { $body $body }\n"
                                    "}\n"
                                    "define void @f() {\n"
                                    "entry:\n"
                                    "  @twice!({ call void @g() })\n"
                                    "  ret void\n"
                                    "}\n");
  ParsedFile parsed = Parser::parse(source, file, diagnostics);
  EXPECT_FALSE(diagnostics.hasErrors());
  EXPECT_FALSE(parsed.Items.empty());
}

TEST(Parser, ParsesExpandedModuleFragment) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  FileID file =
      source.addBuffer("macro.pll", "macro @decl($name: symbol) -> code {\n"
                                    "  quote { $name = global i32 0 }\n"
                                    "}\n"
                                    "@decl!(symbol @g)\n");
  TokenizedBuffer tokens = Lexer::tokenize(source, file, diagnostics);
  TokenizedBuffer expanded = expandHygienicMacros(tokens, diagnostics);
  ASSERT_FALSE(diagnostics.hasErrors());
  ParsedFile parsed =
      Parser::parseTokens(source, std::move(expanded), diagnostics);
  ASSERT_FALSE(diagnostics.hasErrors());
  ASSERT_EQ(parsed.Items.size(), 1u);
  EXPECT_EQ(parsed.Tree.getNodeKind(parsed.Items[0]), NodeKind::Global);
}

TEST(Parser, ParsesExpandedFunctionBodyFragment) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  FileID file = source.addBuffer(
      "macro.pll", "macro @emit($body: code) -> code { quote { $body } }\n"
                   "define void @f() {\n"
                   "entry:\n"
                   "  @emit!({ %x = add i32 1, 2 })\n"
                   "  ret void\n"
                   "}\n");
  TokenizedBuffer tokens = Lexer::tokenize(source, file, diagnostics);
  TokenizedBuffer expanded = expandHygienicMacros(tokens, diagnostics);
  ASSERT_FALSE(diagnostics.hasErrors());
  ParsedFile parsed =
      Parser::parseTokens(source, std::move(expanded), diagnostics);
  ASSERT_FALSE(diagnostics.hasErrors());
  ASSERT_EQ(parsed.Items.size(), 1u);
  NodeId function = parsed.Items[0];
  ASSERT_EQ(parsed.Tree.getNodeKind(function), NodeKind::FunctionDefinition);
  bool foundInstruction = false;
  for (NodeId block : parsed.Tree.children(function))
    for (NodeId instruction : parsed.Tree.children(block))
      foundInstruction |=
          parsed.Tree.getNodeKind(instruction) == NodeKind::Instruction;
  EXPECT_TRUE(foundInstruction);
}

TEST(Parser, ParsesExpandedMultiBlockFunctionBodyFragment) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  FileID file = source.addBuffer(
      "macro.pll", "macro @splice($body: code) -> code { quote { $body } }\n"
                   "define void @f() {\n"
                   "entry:\n"
                   "  br label %work\n"
                   "work:\n"
                   "  @splice!({\n"
                   "    %cond = icmp eq i32 0, 0\n"
                   "    br i1 %cond, label %zero, label %nonzero\n"
                   "  zero:\n"
                   "    br label %end\n"
                   "  nonzero:\n"
                   "    br label %end\n"
                   "  end:\n"
                   "    %v = add i32 1, 1\n"
                   "  })\n"
                   "  %y = add i32 2, 2\n"
                   "  ret void\n"
                   "}\n");
  TokenizedBuffer tokens = Lexer::tokenize(source, file, diagnostics);
  TokenizedBuffer expanded = expandHygienicMacros(tokens, diagnostics);
  ASSERT_FALSE(diagnostics.hasErrors());
  ParsedFile parsed =
      Parser::parseTokens(source, std::move(expanded), diagnostics);
  ASSERT_FALSE(diagnostics.hasErrors());
  ASSERT_EQ(parsed.Items.size(), 1u);
  NodeId function = parsed.Items[0];
  ASSERT_EQ(parsed.Tree.getNodeKind(function), NodeKind::FunctionDefinition);
  unsigned parsedBlocks = 0;
  unsigned parsedInstructions = 0;
  for (NodeId block : parsed.Tree.children(function)) {
    if (parsed.Tree.getNodeKind(block) != NodeKind::BasicBlock)
      continue;
    ++parsedBlocks;
    for (NodeId instruction : parsed.Tree.children(block)) {
      NodeKind kind = parsed.Tree.getNodeKind(instruction);
      if (kind == NodeKind::Instruction || kind == NodeKind::Terminator)
        ++parsedInstructions;
    }
  }
  EXPECT_EQ(parsedBlocks, 5u);
  EXPECT_EQ(parsedInstructions, 8u);
}
