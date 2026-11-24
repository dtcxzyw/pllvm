// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Parser.h"
#include "pllvm/Parse/Lexer.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"
#include "pllvm/Syntax/ParseTreeDump.h"

#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

using namespace pllvm;

namespace {

struct ParseResult {
  SourceManager Source;
  DiagnosticEngine Diagnostics;
  FileID File;
  ParsedFile Parsed;

  explicit ParseResult(llvm::StringRef Text)
      : Diagnostics(Source), File(Source.addBuffer("test.pll", Text)),
        Parsed(Parser::parse(Source, File, Diagnostics)) {}
};

} // namespace

TEST(Parser, ModuleItemsAndFunctionBody) {
  ParseResult Result(R"(define i32 @add(i32 %a, i32 %b) {
entry:
  %r = add i32 %a, %b
  ret i32 %r
}

@x = global i32 0
%T = type { i32, i64 }
)");
  if (Result.Diagnostics.hasErrors())
    Result.Diagnostics.print(llvm::errs());
  ASSERT_FALSE(Result.Diagnostics.hasErrors());
  ASSERT_EQ(Result.Parsed.Items.size(), 3u);
  EXPECT_EQ(Result.Parsed.Tree.getNodeKind(Result.Parsed.Items[0]),
            NodeKind::FunctionDefinition);
  EXPECT_EQ(Result.Parsed.Tree.getNodeKind(Result.Parsed.Items[1]),
            NodeKind::Global);
  EXPECT_EQ(Result.Parsed.Tree.getNodeKind(Result.Parsed.Items[2]),
            NodeKind::TypeDefinition);
  EXPECT_EQ(Result.Parsed.Tree.getRoot(),
            NodeId(static_cast<uint32_t>(Result.Parsed.Tree.size() - 1)));

  std::string Dump;
  llvm::raw_string_ostream Stream(Dump);
  dumpParseTree(Result.Parsed.Tokens, Result.Parsed.Tree, Stream);
  EXPECT_NE(Dump.find("FunctionDefinition"), std::string::npos);
  EXPECT_NE(Dump.find("BasicBlock 'entry'"), std::string::npos);
  EXPECT_NE(Dump.find("Instruction '%r'"), std::string::npos);
  EXPECT_NE(Dump.find("Terminator 'ret'"), std::string::npos);
}

TEST(Parser, MetaItems) {
  ParseResult Result(R"(import foo.util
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
  if (Result.Diagnostics.hasErrors())
    Result.Diagnostics.print(llvm::errs());
  ASSERT_FALSE(Result.Diagnostics.hasErrors());
  ASSERT_EQ(Result.Parsed.Items.size(), 8u);
  EXPECT_EQ(Result.Parsed.Tree.getNodeKind(Result.Parsed.Items[0]),
            NodeKind::MetaImport);
  EXPECT_EQ(Result.Parsed.Tree.getNodeKind(Result.Parsed.Items[1]),
            NodeKind::MetaImportC);
  EXPECT_EQ(Result.Parsed.Tree.getNodeKind(Result.Parsed.Items[2]),
            NodeKind::MetaConst);
  EXPECT_EQ(Result.Parsed.Tree.getNodeKind(Result.Parsed.Items[3]),
            NodeKind::MetaStaticAssert);
  EXPECT_EQ(Result.Parsed.Tree.getNodeKind(Result.Parsed.Items[4]),
            NodeKind::MetaTemplate);
  EXPECT_EQ(Result.Parsed.Tree.getNodeKind(Result.Parsed.Items[5]),
            NodeKind::MetaMacro);
  EXPECT_EQ(Result.Parsed.Tree.getNodeKind(Result.Parsed.Items[6]),
            NodeKind::MetaProcMacro);
  EXPECT_EQ(Result.Parsed.Tree.getNodeKind(Result.Parsed.Items[7]),
            NodeKind::FunctionDefinition);
}

TEST(Parser, RejectsCompilerOwnedDirectives) {
  ParseResult Result(R"(target triple = "x86_64-unknown-linux-gnu"
target datalayout = "e-m:e-i64:64"
source_filename = "x.pll"
uselistorder i32 0, 1
uselistorder_bb @f, %entry, { 0, 1 }
)");
  ASSERT_TRUE(Result.Diagnostics.hasErrors());
  EXPECT_EQ(Result.Diagnostics.getErrorCount(), 5u);
  for (const Diagnostic &Diagnostic : Result.Diagnostics.getDiagnostics())
    EXPECT_EQ(Diagnostic.ID, DiagnosticID::err_rejected_directive);
}

TEST(Parser, DeepNestingDoesNotOverflow) {
  std::string Text = "@g = global ";
  constexpr unsigned Depth = 20000;
  Text.append(Depth, '(');
  Text += "i32 0";
  Text.append(Depth, ')');
  Text += "\n";
  ParseResult Result(Text);
  EXPECT_FALSE(Result.Diagnostics.hasErrors());
  ASSERT_EQ(Result.Parsed.Items.size(), 1u);
}

TEST(Parser, ErrorRecoveryKeepsStructurallyValidTree) {
  ParseResult Result(R"(define void @f() {
entry:
  call void @g(
}

define void @ok() {
entry:
  ret void
}
)");
  EXPECT_TRUE(Result.Diagnostics.hasErrors());
  ASSERT_FALSE(Result.Parsed.Tree.empty());
  EXPECT_EQ(Result.Parsed.Tree.getRoot(),
            NodeId(static_cast<uint32_t>(Result.Parsed.Tree.size() - 1)));
  EXPECT_GE(Result.Parsed.Items.size(), 1u);
}

TEST(Parser, ParsesUnExpandedMacroSyntax) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  FileID File =
      Source.addBuffer("macro.pll", "macro @twice($body: code) -> code {\n"
                                    "  quote { $body $body }\n"
                                    "}\n"
                                    "define void @f() {\n"
                                    "entry:\n"
                                    "  @twice!({ call void @g() })\n"
                                    "  ret void\n"
                                    "}\n");
  ParsedFile Parsed = Parser::parse(Source, File, Diagnostics);
  EXPECT_FALSE(Diagnostics.hasErrors());
  EXPECT_FALSE(Parsed.Items.empty());
}

TEST(Parser, SplicesModuleFragmentTree) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  FileID File =
      Source.addBuffer("macro.pll", "macro @decl($name: symbol) -> code {\n"
                                    "  quote { $name = global i32 0 }\n"
                                    "}\n"
                                    "@decl!(symbol @g)\n");
  TokenizedBuffer Tokens = Lexer::tokenize(Source, File, Diagnostics);
  ExpandedTokens Expanded = expandHygienicMacros(Tokens, Diagnostics);
  ASSERT_FALSE(Diagnostics.hasErrors());
  ASSERT_EQ(Expanded.Insertions.size(), 1u);
  MacroInsertion &Insertion = Expanded.Insertions[0];
  ASSERT_FALSE(Insertion.FunctionBody);
  ASSERT_TRUE(Insertion.Parsed);
  ASSERT_EQ(Insertion.Parsed->Items.size(), 1u);
  Insertion.Parsed->Tree.getNode(Insertion.Parsed->Items[0]).Flags = 77;

  ParsedFile Parsed = Parser::parseTokens(Source, std::move(Expanded.Tokens),
                                          Diagnostics, Expanded.Insertions);
  ASSERT_FALSE(Diagnostics.hasErrors());
  ASSERT_EQ(Parsed.Items.size(), 1u);
  EXPECT_EQ(Parsed.Tree.getNode(Parsed.Items[0]).Flags, 77u);
}

TEST(Parser, SplicesFunctionBodyFragmentTree) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  FileID File = Source.addBuffer(
      "macro.pll", "macro @emit($body: code) -> code { quote { $body } }\n"
                   "define void @f() {\n"
                   "entry:\n"
                   "  @emit!({ %x = add i32 1, 2 })\n"
                   "  ret void\n"
                   "}\n");
  TokenizedBuffer Tokens = Lexer::tokenize(Source, File, Diagnostics);
  ExpandedTokens Expanded = expandHygienicMacros(Tokens, Diagnostics);
  ASSERT_FALSE(Diagnostics.hasErrors());
  ASSERT_EQ(Expanded.Insertions.size(), 1u);
  MacroInsertion &Insertion = Expanded.Insertions[0];
  ASSERT_TRUE(Insertion.FunctionBody);
  ASSERT_TRUE(Insertion.Parsed);
  bool Marked = false;
  for (NodeId Item : Insertion.Parsed->Items) {
    if (Insertion.Parsed->Tree.getNodeKind(Item) !=
        NodeKind::FunctionDefinition)
      continue;
    for (NodeId Block : Insertion.Parsed->Tree.children(Item)) {
      for (NodeId Instruction : Insertion.Parsed->Tree.children(Block)) {
        Insertion.Parsed->Tree.getNode(Instruction).Flags = 55;
        Marked = true;
      }
    }
  }
  ASSERT_TRUE(Marked);

  ParsedFile Parsed = Parser::parseTokens(Source, std::move(Expanded.Tokens),
                                          Diagnostics, Expanded.Insertions);
  ASSERT_FALSE(Diagnostics.hasErrors());
  ASSERT_EQ(Parsed.Items.size(), 1u);
  NodeId Function = Parsed.Items[0];
  ASSERT_EQ(Parsed.Tree.getNodeKind(Function), NodeKind::FunctionDefinition);
  bool Found = false;
  for (NodeId Block : Parsed.Tree.children(Function)) {
    for (NodeId Instruction : Parsed.Tree.children(Block)) {
      if (Parsed.Tree.getNodeKind(Instruction) == NodeKind::Instruction)
        Found |= Parsed.Tree.getNode(Instruction).Flags == 55;
    }
  }
  EXPECT_TRUE(Found);
}

TEST(Parser, SplicesMultiBlockFunctionBodyFragmentTree) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  FileID File = Source.addBuffer(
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
  TokenizedBuffer Tokens = Lexer::tokenize(Source, File, Diagnostics);
  ExpandedTokens Expanded = expandHygienicMacros(Tokens, Diagnostics);
  ASSERT_FALSE(Diagnostics.hasErrors());
  ASSERT_EQ(Expanded.Insertions.size(), 1u);
  MacroInsertion &Insertion = Expanded.Insertions[0];
  ASSERT_TRUE(Insertion.FunctionBody);
  ASSERT_TRUE(Insertion.Parsed);
  unsigned BlockCount = 0;
  bool Marked = false;
  for (NodeId Item : Insertion.Parsed->Items) {
    if (Insertion.Parsed->Tree.getNodeKind(Item) !=
        NodeKind::FunctionDefinition)
      continue;
    for (NodeId Block : Insertion.Parsed->Tree.children(Item)) {
      if (Insertion.Parsed->Tree.getNodeKind(Block) != NodeKind::BasicBlock)
        continue;
      ++BlockCount;
      for (NodeId Instruction : Insertion.Parsed->Tree.children(Block)) {
        Insertion.Parsed->Tree.getNode(Instruction).Flags = 60;
        Marked = true;
      }
    }
  }
  ASSERT_TRUE(Marked);
  ASSERT_EQ(BlockCount, 4u);

  ParsedFile Parsed = Parser::parseTokens(Source, std::move(Expanded.Tokens),
                                          Diagnostics, Expanded.Insertions);
  ASSERT_FALSE(Diagnostics.hasErrors());
  ASSERT_EQ(Parsed.Items.size(), 1u);
  NodeId Function = Parsed.Items[0];
  ASSERT_EQ(Parsed.Tree.getNodeKind(Function), NodeKind::FunctionDefinition);
  unsigned SplicedInstructions = 0;
  unsigned ParsedBlocks = 0;
  for (NodeId Block : Parsed.Tree.children(Function)) {
    if (Parsed.Tree.getNodeKind(Block) != NodeKind::BasicBlock)
      continue;
    ++ParsedBlocks;
    for (NodeId Instruction : Parsed.Tree.children(Block))
      if (Parsed.Tree.getNode(Instruction).Flags == 60)
        ++SplicedInstructions;
  }
  EXPECT_EQ(ParsedBlocks, 5u);
  EXPECT_EQ(SplicedInstructions, 5u);
}
