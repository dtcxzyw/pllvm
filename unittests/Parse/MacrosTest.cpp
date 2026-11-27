// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Macros.h"
#include "pllvm/Parse/Lexer.h"
#include "pllvm/Parse/Parser.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"

#include "gtest/gtest.h"

using namespace pllvm;

TEST(Macros, ExpandsAndRenamesLocalBindings) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  FileID File = Source.addBuffer(
      "test.pll",
      "macro @twice($body: code) -> code { quote { $body $body } }\n"
      "define void @f() {\n"
      "entry:\n"
      "  @twice!({ %x = add i32 1, 2\n"
      "            call void @g(i32 %x) })\n"
      "  ret void\n"
      "}\n");
  TokenizedBuffer Lexed = Lexer::tokenize(Source, File, Diagnostics);
  resetMacroJITCallCount();
  ExpandedTokens Expanded = expandHygienicMacros(Lexed, Diagnostics);
  EXPECT_FALSE(Diagnostics.hasErrors());
  EXPECT_FALSE(Expanded.Insertions.empty());
  unsigned AddCount = 0;
  for (TokenIndex I(0); I.getRawEncoding() < Expanded.Tokens.size();
       I = TokenIndex(I.getRawEncoding() + 1)) {
    if (Expanded.Tokens.getSpelling(I) == "add")
      ++AddCount;
  }
  EXPECT_EQ(AddCount, 2u);
  EXPECT_GT(macroJITCallCount(), 0u);
}

TEST(Macros, UsesModuleLevelParseTreeFragments) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  FileID File = Source.addBuffer(
      "test.pll", "macro @declare($ty: type, $name: symbol) -> code {\n"
                  "  quote { $name = global $ty 0 }\n"
                  "}\n"
                  "@declare!(type i32, symbol @g)\n");
  TokenizedBuffer Lexed = Lexer::tokenize(Source, File, Diagnostics);
  ExpandedTokens Expanded = expandHygienicMacros(Lexed, Diagnostics);
  ASSERT_FALSE(Diagnostics.hasErrors());
  ASSERT_EQ(Expanded.Insertions.size(), 1u);
  const MacroInsertion &Insertion = Expanded.Insertions[0];
  EXPECT_FALSE(Insertion.FunctionBody);
  ASSERT_TRUE(Insertion.Parsed);
  ASSERT_EQ(Insertion.Parsed->Items.size(), 1u);
  NodeId Item = Insertion.Parsed->Items[0];
  EXPECT_EQ(Insertion.Parsed->Tree.getNodeKind(Item), NodeKind::Global);
}

TEST(Macros, UsesFunctionBodyParseTreeFragmentsWithMultipleBlocks) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  FileID File = Source.addBuffer(
      "test.pll", "macro @splice($body: code) -> code { quote { $body } }\n"
                  "define void @f() {\n"
                  "entry:\n"
                  "  @splice!({\n"
                  "    %c = icmp eq i32 0, 0\n"
                  "    br i1 %c, label %zero, label %nonzero\n"
                  "  zero:\n"
                  "    br label %end\n"
                  "  nonzero:\n"
                  "    br label %end\n"
                  "  end:\n"
                  "    %v = add i32 1, 1\n"
                  "  })\n"
                  "  ret void\n"
                  "}\n");
  TokenizedBuffer Lexed = Lexer::tokenize(Source, File, Diagnostics);
  ExpandedTokens Expanded = expandHygienicMacros(Lexed, Diagnostics);
  ASSERT_FALSE(Diagnostics.hasErrors());
  ASSERT_EQ(Expanded.Insertions.size(), 1u);
  const MacroInsertion &Insertion = Expanded.Insertions[0];
  EXPECT_TRUE(Insertion.FunctionBody);
  ASSERT_TRUE(Insertion.Parsed);
  ASSERT_EQ(Insertion.Parsed->Items.size(), 1u);
  NodeId Function = Insertion.Parsed->Items[0];
  EXPECT_EQ(Insertion.Parsed->Tree.getNodeKind(Function),
            NodeKind::FunctionDefinition);
  ChildRange Blocks = Insertion.Parsed->Tree.children(Function);
  llvm::SmallVector<NodeId, 0> BodyBlocks;
  for (NodeId Block : Blocks)
    if (Insertion.Parsed->Tree.getNodeKind(Block) == NodeKind::BasicBlock)
      BodyBlocks.push_back(Block);
  ASSERT_GE(BodyBlocks.size(), 3u);
  EXPECT_GT(Insertion.Parsed->Tree.children(BodyBlocks[1]).size(), 0u);
}

static bool hasParsedInstruction(const ParsedFile &Parsed,
                                 llvm::StringRef Spelling) {
  for (NodeId Item : Parsed.Items) {
    if (Parsed.Tree.getNodeKind(Item) != NodeKind::FunctionDefinition)
      continue;
    for (NodeId Block : Parsed.Tree.children(Item)) {
      for (NodeId Instruction : Parsed.Tree.children(Block)) {
        NodeKind Kind = Parsed.Tree.getNodeKind(Instruction);
        if (Kind != NodeKind::Instruction && Kind != NodeKind::Terminator)
          continue;
        if (Parsed.Tokens.getSpelling(Parsed.Tree.getTokenIndex(Instruction)) ==
            Spelling)
          return true;
      }
    }
  }
  return false;
}

TEST(Macros, InstantiatesPreParsedValueSpliceTemplate) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  FileID File =
      Source.addBuffer("test.pll", "@g = global i32 0\n"
                                   "macro @use_value($v: value) -> code {\n"
                                   "  quote { store i32 $v, ptr @g }\n"
                                   "}\n"
                                   "define i32 @main() {\n"
                                   "entry:\n"
                                   "  @use_value!(value 42)\n"
                                   "  ret i32 0\n"
                                   "}\n");
  TokenizedBuffer Lexed = Lexer::tokenize(Source, File, Diagnostics);
  ExpandedTokens Expanded = expandHygienicMacros(Lexed, Diagnostics);
  ASSERT_FALSE(Diagnostics.hasErrors());
  ASSERT_EQ(Expanded.Insertions.size(), 1u);
  const MacroInsertion &Insertion = Expanded.Insertions[0];
  EXPECT_TRUE(Insertion.FunctionBody);
  ASSERT_TRUE(Insertion.Parsed);
  EXPECT_TRUE(hasParsedInstruction(*Insertion.Parsed, "store"));
}

TEST(Macros, InstantiatesPreParsedTemplateForLocalCodeValue) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  FileID File =
      Source.addBuffer("test.pll", "meta define code @helper() {\n"
                                   "entry:\n"
                                   "  ret code quote { store i32 5, ptr @g }\n"
                                   "}\n"
                                   "@g = global i32 0\n"
                                   "macro @use_helper() -> code {\n"
                                   "  $frag = call code @helper()\n"
                                   "  quote { $frag }\n"
                                   "}\n"
                                   "define i32 @main() {\n"
                                   "entry:\n"
                                   "  @use_helper!()\n"
                                   "  ret i32 0\n"
                                   "}\n");
  TokenizedBuffer Lexed = Lexer::tokenize(Source, File, Diagnostics);
  ExpandedTokens Expanded = expandHygienicMacros(Lexed, Diagnostics);
  ASSERT_FALSE(Diagnostics.hasErrors());
  ASSERT_EQ(Expanded.Insertions.size(), 1u);
  const MacroInsertion &Insertion = Expanded.Insertions[0];
  EXPECT_TRUE(Insertion.FunctionBody);
  ASSERT_TRUE(Insertion.Parsed);
  EXPECT_TRUE(hasParsedInstruction(*Insertion.Parsed, "store"));
}

TEST(Macros, InstantiatesMetaFunctionQuoteTemplate) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  FileID File =
      Source.addBuffer("test.pll", "meta define code @helper() {\n"
                                   "entry:\n"
                                   "  ret code quote { store i32 5, ptr @g }\n"
                                   "}\n"
                                   "@g = global i32 0\n"
                                   "macro @use_helper() -> code {\n"
                                   "  %frag = call code @helper()\n"
                                   "  ret code %frag\n"
                                   "}\n"
                                   "define i32 @main() {\n"
                                   "entry:\n"
                                   "  @use_helper!()\n"
                                   "  ret i32 0\n"
                                   "}\n");
  TokenizedBuffer Lexed = Lexer::tokenize(Source, File, Diagnostics);
  ExpandedTokens Expanded = expandHygienicMacros(Lexed, Diagnostics);
  ASSERT_FALSE(Diagnostics.hasErrors());
  ASSERT_EQ(Expanded.Insertions.size(), 1u);
  const MacroInsertion &Insertion = Expanded.Insertions[0];
  EXPECT_TRUE(Insertion.FunctionBody);
  ASSERT_TRUE(Insertion.Parsed);
  EXPECT_TRUE(hasParsedInstruction(*Insertion.Parsed, "store"));
}

TEST(Macros, ConcatenatesMultipleQuoteTemplates) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  FileID File = Source.addBuffer("test.pll", "@g = global i32 0\n"
                                             "macro @two_quotes() -> code {\n"
                                             "  quote { store i32 1, ptr @g }\n"
                                             "  quote { store i32 2, ptr @g }\n"
                                             "}\n"
                                             "define i32 @main() {\n"
                                             "entry:\n"
                                             "  @two_quotes!()\n"
                                             "  ret i32 0\n"
                                             "}\n");
  TokenizedBuffer Lexed = Lexer::tokenize(Source, File, Diagnostics);
  ExpandedTokens Expanded = expandHygienicMacros(Lexed, Diagnostics);
  ASSERT_FALSE(Diagnostics.hasErrors());
  ASSERT_EQ(Expanded.Insertions.size(), 2u);
  for (const MacroInsertion &Insertion : Expanded.Insertions) {
    EXPECT_TRUE(Insertion.FunctionBody);
    ASSERT_TRUE(Insertion.Parsed);
    EXPECT_TRUE(hasParsedInstruction(*Insertion.Parsed, "store"));
  }
}

static unsigned countParsedInstructions(const ParsedFile &Parsed,
                                        llvm::StringRef Spelling) {
  unsigned Count = 0;
  for (NodeId Item : Parsed.Items) {
    if (Parsed.Tree.getNodeKind(Item) != NodeKind::FunctionDefinition)
      continue;
    for (NodeId Block : Parsed.Tree.children(Item)) {
      for (NodeId Instruction : Parsed.Tree.children(Block)) {
        NodeKind Kind = Parsed.Tree.getNodeKind(Instruction);
        if (Kind != NodeKind::Instruction && Kind != NodeKind::Terminator)
          continue;
        if (Parsed.Tokens.getSpelling(Parsed.Tree.getTokenIndex(Instruction)) ==
            Spelling)
          ++Count;
      }
    }
  }
  return Count;
}

TEST(Macros, InstantiatesMixedTemplateCodeArgument) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  FileID File = Source.addBuffer("test.pll", "meta define code @helper() {\n"
                                             "entry:\n"
                                             "  quote { store i32 1, ptr @g }\n"
                                             "  quote { store i32 2, ptr @g }\n"
                                             "}\n"
                                             "@g = global i32 0\n"
                                             "macro @outer() -> code {\n"
                                             "  $frag = call code @helper()\n"
                                             "  quote { $frag }\n"
                                             "}\n"
                                             "define i32 @main() {\n"
                                             "entry:\n"
                                             "  @outer!()\n"
                                             "  ret i32 0\n"
                                             "}\n");
  TokenizedBuffer Lexed = Lexer::tokenize(Source, File, Diagnostics);
  ExpandedTokens Expanded = expandHygienicMacros(Lexed, Diagnostics);
  ASSERT_FALSE(Diagnostics.hasErrors());
  ASSERT_EQ(Expanded.Insertions.size(), 1u);
  const MacroInsertion &Insertion = Expanded.Insertions[0];
  EXPECT_TRUE(Insertion.FunctionBody);
  ASSERT_TRUE(Insertion.Parsed);
  EXPECT_EQ(countParsedInstructions(*Insertion.Parsed, "store"), 2u);
}

TEST(Macros, InstantiatesModuleFunctionBodyCodeSplice) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  FileID File = Source.addBuffer(
      "test.pll", "macro @gen($name: symbol, $body: code) -> code {\n"
                  "  quote {\n"
                  "    define i32 $name() {\n"
                  "    entry:\n"
                  "      $body\n"
                  "    }\n"
                  "  }\n"
                  "}\n"
                  "@gen!(symbol @f, { ret i32 7 })\n"
                  "define i32 @main() {\n"
                  "entry:\n"
                  "  %r = call i32 @f()\n"
                  "  ret i32 %r\n"
                  "}\n");
  TokenizedBuffer Lexed = Lexer::tokenize(Source, File, Diagnostics);
  ExpandedTokens Expanded = expandHygienicMacros(Lexed, Diagnostics);
  if (Diagnostics.hasErrors())
    Diagnostics.print(llvm::errs());
  ASSERT_FALSE(Diagnostics.hasErrors());
  ASSERT_EQ(Expanded.Insertions.size(), 1u);
  const MacroInsertion &Insertion = Expanded.Insertions[0];
  EXPECT_FALSE(Insertion.FunctionBody);
  ASSERT_TRUE(Insertion.Parsed);
  EXPECT_TRUE(hasParsedInstruction(*Insertion.Parsed, "ret"));
}

TEST(Macros, InstantiatesSymbolBlockLabelSplice) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  FileID File = Source.addBuffer("test.pll",
                                 "macro @branch_to($target: symbol) -> code {\n"
                                 "  quote {\n"
                                 "    br label $target\n"
                                 "  $target:\n"
                                 "    ret i32 7\n"
                                 "  }\n"
                                 "}\n"
                                 "define i32 @f() {\n"
                                 "entry:\n"
                                 "  @branch_to!(symbol %done)\n"
                                 "}\n");
  TokenizedBuffer Lexed = Lexer::tokenize(Source, File, Diagnostics);
  ExpandedTokens Expanded = expandHygienicMacros(Lexed, Diagnostics);
  if (Diagnostics.hasErrors())
    Diagnostics.print(llvm::errs());
  ASSERT_FALSE(Diagnostics.hasErrors());
  ASSERT_EQ(Expanded.Insertions.size(), 1u);
  const MacroInsertion &Insertion = Expanded.Insertions[0];
  EXPECT_TRUE(Insertion.FunctionBody);
  ASSERT_TRUE(Insertion.Parsed);
  EXPECT_TRUE(hasParsedInstruction(*Insertion.Parsed, "br"));
}

TEST(Macros, InstantiatesMultiTokenTypeSplice) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  FileID File = Source.addBuffer(
      "test.pll", "macro @declare($ty: type, $name: symbol) -> code {\n"
                  "  quote { $name = global $ty zeroinitializer }\n"
                  "}\n"
                  "@declare!(type { i32, i64 }, symbol @g)\n");
  TokenizedBuffer Lexed = Lexer::tokenize(Source, File, Diagnostics);
  ExpandedTokens Expanded = expandHygienicMacros(Lexed, Diagnostics);
  if (Diagnostics.hasErrors())
    Diagnostics.print(llvm::errs());
  ASSERT_FALSE(Diagnostics.hasErrors());
  ASSERT_EQ(Expanded.Insertions.size(), 1u);
  const MacroInsertion &Insertion = Expanded.Insertions[0];
  EXPECT_FALSE(Insertion.FunctionBody);
  ASSERT_TRUE(Insertion.Parsed);
  ASSERT_EQ(Insertion.Parsed->Items.size(), 1u);
  EXPECT_EQ(Insertion.Parsed->Tree.getNodeKind(Insertion.Parsed->Items[0]),
            NodeKind::Global);
}

TEST(Macros, ParsesDirectSourceCodeArgumentAsFragment) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  FileID File =
      Source.addBuffer("test.pll", "@g = global i32 0\n"
                                   "macro @identity($body: code) -> code {\n"
                                   "entry:\n"
                                   "  ret code $body\n"
                                   "}\n"
                                   "define i32 @main() {\n"
                                   "entry:\n"
                                   "  @identity!({ store i32 7, ptr @g })\n"
                                   "  ret i32 0\n"
                                   "}\n");
  TokenizedBuffer Lexed = Lexer::tokenize(Source, File, Diagnostics);
  ExpandedTokens Expanded = expandHygienicMacros(Lexed, Diagnostics);
  if (Diagnostics.hasErrors())
    Diagnostics.print(llvm::errs());
  ASSERT_FALSE(Diagnostics.hasErrors());
  ASSERT_EQ(Expanded.Insertions.size(), 1u);
  const MacroInsertion &Insertion = Expanded.Insertions[0];
  EXPECT_TRUE(Insertion.FunctionBody);
  ASSERT_TRUE(Insertion.Parsed);
  EXPECT_TRUE(hasParsedInstruction(*Insertion.Parsed, "store"));
}

TEST(Macros, PreservesOuterInsertionAcrossNestedExpansion) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  FileID File =
      Source.addBuffer("test.pll", "@g = global i32 0\n"
                                   "macro @inner() -> code {\n"
                                   "  quote { store i32 7, ptr @g }\n"
                                   "}\n"
                                   "macro @outer($body: code) -> code {\n"
                                   "  quote { @inner!() $body }\n"
                                   "}\n"
                                   "define i32 @main() {\n"
                                   "entry:\n"
                                   "  @outer!({ store i32 9, ptr @g })\n"
                                   "  ret i32 0\n"
                                   "}\n");
  TokenizedBuffer Lexed = Lexer::tokenize(Source, File, Diagnostics);
  ExpandedTokens Expanded = expandHygienicMacros(Lexed, Diagnostics);
  if (Diagnostics.hasErrors())
    Diagnostics.print(llvm::errs());
  ASSERT_FALSE(Diagnostics.hasErrors());
  ASSERT_EQ(Expanded.Insertions.size(), 2u);
  const MacroInsertion *Outer = nullptr;
  const MacroInsertion *Inner = nullptr;
  for (const MacroInsertion &Insertion : Expanded.Insertions) {
    if (!Outer || Insertion.TokenEnd - Insertion.TokenStart >
                      Outer->TokenEnd - Outer->TokenStart)
      Outer = &Insertion;
    if (!Inner || Insertion.TokenStart < Inner->TokenStart)
      Inner = &Insertion;
  }
  ASSERT_NE(Outer, nullptr);
  ASSERT_NE(Inner, nullptr);
  EXPECT_NE(Outer, Inner);
  EXPECT_LE(Outer->TokenStart, Inner->TokenStart);
  EXPECT_GE(Outer->TokenEnd, Inner->TokenEnd);
  EXPECT_TRUE(Outer->FunctionBody);
  EXPECT_TRUE(Inner->FunctionBody);
}

TEST(Macros, ExpandsNestedInvocationInsideModuleFunction) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  FileID File = Source.addBuffer(
      "test.pll", "@g = global i32 0\n"
                  "macro @inner() -> code {\n"
                  "  quote { store i32 7, ptr @g }\n"
                  "}\n"
                  "macro @gen($name: symbol, $body: code) -> code {\n"
                  "  quote {\n"
                  "    define i32 $name() {\n"
                  "    entry:\n"
                  "      @inner!()\n"
                  "      $body\n"
                  "    }\n"
                  "  }\n"
                  "}\n"
                  "@gen!(symbol @f, { ret i32 9 })\n");
  TokenizedBuffer Lexed = Lexer::tokenize(Source, File, Diagnostics);
  ExpandedTokens Expanded = expandHygienicMacros(Lexed, Diagnostics);
  if (Diagnostics.hasErrors())
    Diagnostics.print(llvm::errs());
  ASSERT_FALSE(Diagnostics.hasErrors());
  ASSERT_EQ(Expanded.Insertions.size(), 2u);
  bool SawModuleFunction = false;
  for (const MacroInsertion &Insertion : Expanded.Insertions)
    if (!Insertion.FunctionBody && Insertion.Parsed)
      for (NodeId Item : Insertion.Parsed->Items)
        if (Insertion.Parsed->Tree.getNodeKind(Item) ==
            NodeKind::FunctionDefinition)
          SawModuleFunction = true;
  EXPECT_TRUE(SawModuleFunction);
}

TEST(Macros, ReportsUnchangedTokenStream) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  FileID File = Source.addBuffer("test.pll", "define void @f() {\n"
                                             "entry:\n"
                                             "  ret void\n"
                                             "}\n");
  TokenizedBuffer Lexed = Lexer::tokenize(Source, File, Diagnostics);
  ExpandedTokens Expanded = expandHygienicMacros(Lexed, Diagnostics);
  ASSERT_FALSE(Diagnostics.hasErrors());
  EXPECT_TRUE(Expanded.Unchanged);
  EXPECT_TRUE(Expanded.Insertions.empty());
}

TEST(Macros, RemovingDefinitionsIsNotAnUnchangedStream) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  FileID File =
      Source.addBuffer("test.pll", "macro @unused() -> code { quote { } }\n"
                                   "define void @f() {\n"
                                   "entry:\n"
                                   "  ret void\n"
                                   "}\n");
  TokenizedBuffer Lexed = Lexer::tokenize(Source, File, Diagnostics);
  ExpandedTokens Expanded = expandHygienicMacros(std::move(Lexed), Diagnostics);
  ASSERT_FALSE(Diagnostics.hasErrors());
  EXPECT_FALSE(Expanded.Unchanged);
}
