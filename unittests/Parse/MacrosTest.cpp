// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Macros.h"
#include "pllvm/Parse/Lexer.h"
#include "pllvm/Parse/Parser.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"

#include "gtest/gtest.h"

using namespace pllvm;

TEST(Macros, ExpandsAndRenamesLocalBindings) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  FileID file = source.addBuffer(
      "test.pll",
      "macro @twice($body: code) -> code { quote { $body $body } }\n"
      "define void @f() {\n"
      "entry:\n"
      "  @twice!({ %x = add i32 1, 2\n"
      "            call void @g(i32 %x) })\n"
      "  ret void\n"
      "}\n");
  TokenizedBuffer lexed = Lexer::tokenize(source, file, diagnostics);
  resetMacroJITCallCount();
  ExpandedTokens expanded = expandHygienicMacros(lexed, diagnostics);
  EXPECT_FALSE(diagnostics.hasErrors());
  EXPECT_FALSE(expanded.Insertions.empty());
  unsigned addCount = 0;
  for (TokenIndex i(0); i.getRawEncoding() < expanded.Tokens.size();
       i = TokenIndex(i.getRawEncoding() + 1)) {
    if (expanded.Tokens.getSpelling(i) == "add")
      ++addCount;
  }
  EXPECT_EQ(addCount, 2u);
  EXPECT_GT(macroJITCallCount(), 0u);
}

TEST(Macros, UsesModuleLevelParseTreeFragments) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  FileID file = source.addBuffer(
      "test.pll", "macro @declare($ty: type, $name: symbol) -> code {\n"
                  "  quote { $name = global $ty 0 }\n"
                  "}\n"
                  "@declare!(type i32, symbol @g)\n");
  TokenizedBuffer lexed = Lexer::tokenize(source, file, diagnostics);
  ExpandedTokens expanded = expandHygienicMacros(lexed, diagnostics);
  ASSERT_FALSE(diagnostics.hasErrors());
  ASSERT_EQ(expanded.Insertions.size(), 1u);
  const MacroInsertion &insertion = expanded.Insertions[0];
  EXPECT_FALSE(insertion.FunctionBody);
  ASSERT_TRUE(insertion.Parsed);
  ASSERT_EQ(insertion.Parsed->Items.size(), 1u);
  NodeId item = insertion.Parsed->Items[0];
  EXPECT_EQ(insertion.Parsed->Tree.getNodeKind(item), NodeKind::Global);
}

TEST(Macros, UsesFunctionBodyParseTreeFragmentsWithMultipleBlocks) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  FileID file = source.addBuffer(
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
  TokenizedBuffer lexed = Lexer::tokenize(source, file, diagnostics);
  ExpandedTokens expanded = expandHygienicMacros(lexed, diagnostics);
  ASSERT_FALSE(diagnostics.hasErrors());
  ASSERT_EQ(expanded.Insertions.size(), 1u);
  const MacroInsertion &insertion = expanded.Insertions[0];
  EXPECT_TRUE(insertion.FunctionBody);
  ASSERT_TRUE(insertion.Parsed);
  ASSERT_EQ(insertion.Parsed->Items.size(), 1u);
  NodeId function = insertion.Parsed->Items[0];
  EXPECT_EQ(insertion.Parsed->Tree.getNodeKind(function),
            NodeKind::FunctionDefinition);
  ChildRange blocks = insertion.Parsed->Tree.children(function);
  llvm::SmallVector<NodeId, 0> bodyBlocks;
  for (NodeId block : blocks)
    if (insertion.Parsed->Tree.getNodeKind(block) == NodeKind::BasicBlock)
      bodyBlocks.push_back(block);
  ASSERT_GE(bodyBlocks.size(), 3u);
  EXPECT_GT(insertion.Parsed->Tree.children(bodyBlocks[1]).size(), 0u);
}

namespace {

bool hasParsedInstruction(const ParsedFile &parsed, llvm::StringRef spelling) {
  for (NodeId item : parsed.Items) {
    if (parsed.Tree.getNodeKind(item) != NodeKind::FunctionDefinition)
      continue;
    for (NodeId block : parsed.Tree.children(item)) {
      for (NodeId instruction : parsed.Tree.children(block)) {
        NodeKind kind = parsed.Tree.getNodeKind(instruction);
        if (kind != NodeKind::Instruction && kind != NodeKind::Terminator)
          continue;
        if (parsed.Tokens.getSpelling(parsed.Tree.getTokenIndex(instruction)) ==
            spelling)
          return true;
      }
    }
  }
  return false;
}

} // namespace

TEST(Macros, InstantiatesPreParsedValueSpliceTemplate) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  FileID file =
      source.addBuffer("test.pll", "@g = global i32 0\n"
                                   "macro @use_value($v: value) -> code {\n"
                                   "  quote { store i32 $v, ptr @g }\n"
                                   "}\n"
                                   "define i32 @main() {\n"
                                   "entry:\n"
                                   "  @use_value!(value 42)\n"
                                   "  ret i32 0\n"
                                   "}\n");
  TokenizedBuffer lexed = Lexer::tokenize(source, file, diagnostics);
  ExpandedTokens expanded = expandHygienicMacros(lexed, diagnostics);
  ASSERT_FALSE(diagnostics.hasErrors());
  ASSERT_EQ(expanded.Insertions.size(), 1u);
  const MacroInsertion &insertion = expanded.Insertions[0];
  EXPECT_TRUE(insertion.FunctionBody);
  ASSERT_TRUE(insertion.Parsed);
  EXPECT_TRUE(hasParsedInstruction(*insertion.Parsed, "store"));
}

TEST(Macros, InstantiatesPreParsedTemplateForLocalCodeValue) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  FileID file =
      source.addBuffer("test.pll", "meta define code @helper() {\n"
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
  TokenizedBuffer lexed = Lexer::tokenize(source, file, diagnostics);
  ExpandedTokens expanded = expandHygienicMacros(lexed, diagnostics);
  ASSERT_FALSE(diagnostics.hasErrors());
  ASSERT_EQ(expanded.Insertions.size(), 1u);
  const MacroInsertion &insertion = expanded.Insertions[0];
  EXPECT_TRUE(insertion.FunctionBody);
  ASSERT_TRUE(insertion.Parsed);
  EXPECT_TRUE(hasParsedInstruction(*insertion.Parsed, "store"));
}

TEST(Macros, InstantiatesMetaFunctionQuoteTemplate) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  FileID file =
      source.addBuffer("test.pll", "meta define code @helper() {\n"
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
  TokenizedBuffer lexed = Lexer::tokenize(source, file, diagnostics);
  ExpandedTokens expanded = expandHygienicMacros(lexed, diagnostics);
  ASSERT_FALSE(diagnostics.hasErrors());
  ASSERT_EQ(expanded.Insertions.size(), 1u);
  const MacroInsertion &insertion = expanded.Insertions[0];
  EXPECT_TRUE(insertion.FunctionBody);
  ASSERT_TRUE(insertion.Parsed);
  EXPECT_TRUE(hasParsedInstruction(*insertion.Parsed, "store"));
}

TEST(Macros, ConcatenatesMultipleQuoteTemplates) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  FileID file = source.addBuffer("test.pll", "@g = global i32 0\n"
                                             "macro @two_quotes() -> code {\n"
                                             "  quote { store i32 1, ptr @g }\n"
                                             "  quote { store i32 2, ptr @g }\n"
                                             "}\n"
                                             "define i32 @main() {\n"
                                             "entry:\n"
                                             "  @two_quotes!()\n"
                                             "  ret i32 0\n"
                                             "}\n");
  TokenizedBuffer lexed = Lexer::tokenize(source, file, diagnostics);
  ExpandedTokens expanded = expandHygienicMacros(lexed, diagnostics);
  ASSERT_FALSE(diagnostics.hasErrors());
  ASSERT_EQ(expanded.Insertions.size(), 2u);
  for (const MacroInsertion &insertion : expanded.Insertions) {
    EXPECT_TRUE(insertion.FunctionBody);
    ASSERT_TRUE(insertion.Parsed);
    EXPECT_TRUE(hasParsedInstruction(*insertion.Parsed, "store"));
  }
}

namespace {

unsigned countParsedInstructions(const ParsedFile &parsed,
                                 llvm::StringRef spelling) {
  unsigned count = 0;
  for (NodeId item : parsed.Items) {
    if (parsed.Tree.getNodeKind(item) != NodeKind::FunctionDefinition)
      continue;
    for (NodeId block : parsed.Tree.children(item)) {
      for (NodeId instruction : parsed.Tree.children(block)) {
        NodeKind kind = parsed.Tree.getNodeKind(instruction);
        if (kind != NodeKind::Instruction && kind != NodeKind::Terminator)
          continue;
        if (parsed.Tokens.getSpelling(parsed.Tree.getTokenIndex(instruction)) ==
            spelling)
          ++count;
      }
    }
  }
  return count;
}

} // namespace

TEST(Macros, InstantiatesMixedTemplateCodeArgument) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  FileID file = source.addBuffer("test.pll", "meta define code @helper() {\n"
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
  TokenizedBuffer lexed = Lexer::tokenize(source, file, diagnostics);
  ExpandedTokens expanded = expandHygienicMacros(lexed, diagnostics);
  ASSERT_FALSE(diagnostics.hasErrors());
  ASSERT_EQ(expanded.Insertions.size(), 1u);
  const MacroInsertion &insertion = expanded.Insertions[0];
  EXPECT_TRUE(insertion.FunctionBody);
  ASSERT_TRUE(insertion.Parsed);
  EXPECT_EQ(countParsedInstructions(*insertion.Parsed, "store"), 2u);
}

TEST(Macros, InstantiatesModuleFunctionBodyCodeSplice) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  FileID file = source.addBuffer(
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
  TokenizedBuffer lexed = Lexer::tokenize(source, file, diagnostics);
  ExpandedTokens expanded = expandHygienicMacros(lexed, diagnostics);
  if (diagnostics.hasErrors())
    diagnostics.print(llvm::errs());
  ASSERT_FALSE(diagnostics.hasErrors());
  ASSERT_EQ(expanded.Insertions.size(), 1u);
  const MacroInsertion &insertion = expanded.Insertions[0];
  EXPECT_FALSE(insertion.FunctionBody);
  ASSERT_TRUE(insertion.Parsed);
  EXPECT_TRUE(hasParsedInstruction(*insertion.Parsed, "ret"));
}

TEST(Macros, InstantiatesSymbolBlockLabelSplice) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  FileID file = source.addBuffer("test.pll",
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
  TokenizedBuffer lexed = Lexer::tokenize(source, file, diagnostics);
  ExpandedTokens expanded = expandHygienicMacros(lexed, diagnostics);
  if (diagnostics.hasErrors())
    diagnostics.print(llvm::errs());
  ASSERT_FALSE(diagnostics.hasErrors());
  ASSERT_EQ(expanded.Insertions.size(), 1u);
  const MacroInsertion &insertion = expanded.Insertions[0];
  EXPECT_TRUE(insertion.FunctionBody);
  ASSERT_TRUE(insertion.Parsed);
  EXPECT_TRUE(hasParsedInstruction(*insertion.Parsed, "br"));
}

TEST(Macros, InstantiatesMultiTokenTypeSplice) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  FileID file = source.addBuffer(
      "test.pll", "macro @declare($ty: type, $name: symbol) -> code {\n"
                  "  quote { $name = global $ty zeroinitializer }\n"
                  "}\n"
                  "@declare!(type { i32, i64 }, symbol @g)\n");
  TokenizedBuffer lexed = Lexer::tokenize(source, file, diagnostics);
  ExpandedTokens expanded = expandHygienicMacros(lexed, diagnostics);
  if (diagnostics.hasErrors())
    diagnostics.print(llvm::errs());
  ASSERT_FALSE(diagnostics.hasErrors());
  ASSERT_EQ(expanded.Insertions.size(), 1u);
  const MacroInsertion &insertion = expanded.Insertions[0];
  EXPECT_FALSE(insertion.FunctionBody);
  ASSERT_TRUE(insertion.Parsed);
  ASSERT_EQ(insertion.Parsed->Items.size(), 1u);
  EXPECT_EQ(insertion.Parsed->Tree.getNodeKind(insertion.Parsed->Items[0]),
            NodeKind::Global);
}

TEST(Macros, ParsesDirectSourceCodeArgumentAsFragment) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  FileID file =
      source.addBuffer("test.pll", "@g = global i32 0\n"
                                   "macro @identity($body: code) -> code {\n"
                                   "entry:\n"
                                   "  ret code $body\n"
                                   "}\n"
                                   "define i32 @main() {\n"
                                   "entry:\n"
                                   "  @identity!({ store i32 7, ptr @g })\n"
                                   "  ret i32 0\n"
                                   "}\n");
  TokenizedBuffer lexed = Lexer::tokenize(source, file, diagnostics);
  ExpandedTokens expanded = expandHygienicMacros(lexed, diagnostics);
  if (diagnostics.hasErrors())
    diagnostics.print(llvm::errs());
  ASSERT_FALSE(diagnostics.hasErrors());
  ASSERT_EQ(expanded.Insertions.size(), 1u);
  const MacroInsertion &insertion = expanded.Insertions[0];
  EXPECT_TRUE(insertion.FunctionBody);
  ASSERT_TRUE(insertion.Parsed);
  EXPECT_TRUE(hasParsedInstruction(*insertion.Parsed, "store"));
}

TEST(Macros, PreservesOuterInsertionAcrossNestedExpansion) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  FileID file =
      source.addBuffer("test.pll", "@g = global i32 0\n"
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
  TokenizedBuffer lexed = Lexer::tokenize(source, file, diagnostics);
  ExpandedTokens expanded = expandHygienicMacros(lexed, diagnostics);
  if (diagnostics.hasErrors())
    diagnostics.print(llvm::errs());
  ASSERT_FALSE(diagnostics.hasErrors());
  ASSERT_EQ(expanded.Insertions.size(), 2u);
  const MacroInsertion *outer = nullptr;
  const MacroInsertion *inner = nullptr;
  for (const MacroInsertion &insertion : expanded.Insertions) {
    if (!outer || insertion.TokenEnd - insertion.TokenStart >
                      outer->TokenEnd - outer->TokenStart)
      outer = &insertion;
    if (!inner || insertion.TokenStart < inner->TokenStart)
      inner = &insertion;
  }
  ASSERT_NE(outer, nullptr);
  ASSERT_NE(inner, nullptr);
  EXPECT_NE(outer, inner);
  EXPECT_LE(outer->TokenStart, inner->TokenStart);
  EXPECT_GE(outer->TokenEnd, inner->TokenEnd);
  EXPECT_TRUE(outer->FunctionBody);
  EXPECT_TRUE(inner->FunctionBody);
}

TEST(Macros, ExpandsNestedInvocationInsideModuleFunction) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  FileID file = source.addBuffer(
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
  TokenizedBuffer lexed = Lexer::tokenize(source, file, diagnostics);
  ExpandedTokens expanded = expandHygienicMacros(lexed, diagnostics);
  if (diagnostics.hasErrors())
    diagnostics.print(llvm::errs());
  ASSERT_FALSE(diagnostics.hasErrors());
  ASSERT_EQ(expanded.Insertions.size(), 2u);
  bool sawModuleFunction = false;
  for (const MacroInsertion &insertion : expanded.Insertions)
    if (!insertion.FunctionBody && insertion.Parsed)
      for (NodeId item : insertion.Parsed->Items)
        if (insertion.Parsed->Tree.getNodeKind(item) ==
            NodeKind::FunctionDefinition)
          sawModuleFunction = true;
  EXPECT_TRUE(sawModuleFunction);
}
