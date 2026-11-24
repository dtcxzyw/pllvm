// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"

#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

using namespace pllvm;

TEST(Diagnostics, FormatsArgumentsAndNotes) {
  SourceManager source;
  FileID file = source.addBuffer("test.pll", "define void @f() {}\n");
  DiagnosticEngine diagnostics(source);

  auto builder =
      diagnostics.report(DiagnosticID::err_expected_token,
                         source.getLocation(file, 0), {"type", "identifier"});
  builder.addNote(source.getLocation(file, 7), "declared here");
  builder.addFixIt(source.getRange(file, 0, 6), "declare");

  ASSERT_EQ(diagnostics.getDiagnostics().size(), 1u);
  const Diagnostic &diagnostic = diagnostics.getDiagnostics()[0];
  EXPECT_EQ(diagnostic.Level, Severity::Error);
  EXPECT_EQ(diagnostic.Message, "expected 'type', found 'identifier'");
  ASSERT_EQ(diagnostic.Notes.size(), 1u);
  EXPECT_EQ(diagnostic.Notes[0].Message, "declared here");
  ASSERT_EQ(diagnostic.FixIts.size(), 1u);
  EXPECT_EQ(diagnostic.FixIts[0].Replacement, "declare");
  EXPECT_TRUE(diagnostics.hasErrors());

  std::string text;
  llvm::raw_string_ostream stream(text);
  diagnostics.print(stream);
  EXPECT_NE(text.find("test.pll:1:1: error: expected 'type'"),
            std::string::npos);
  EXPECT_NE(text.find("note: declared here"), std::string::npos);
  EXPECT_NE(text.find("fix-it:test.pll:1:1: \"declare\""), std::string::npos);
}

TEST(Diagnostics, StableIDsAndSeverities) {
  EXPECT_EQ(getDiagnosticName(DiagnosticID::err_expected_token),
            "err_expected_token");
  EXPECT_EQ(getDiagnosticSeverity(DiagnosticID::warn_unused),
            Severity::Warning);
  EXPECT_EQ(getDiagnosticSeverity(DiagnosticID::note_declared_here),
            Severity::Note);
  EXPECT_FALSE(getDiagnosticMessage(DiagnosticID::err_expected_token).empty());
}

TEST(Diagnostics, ErrorLimitAndDeterministicOrdering) {
  SourceManager source;
  FileID file = source.addBuffer("test.pll", "abcdef\n");
  DiagnosticEngine diagnostics(source);
  diagnostics.setErrorLimit(2);

  diagnostics.report(DiagnosticID::err_invalid_character,
                     source.getLocation(file, 5), {"f"});
  diagnostics.report(DiagnosticID::err_unterminated_string,
                     source.getLocation(file, 0));
  diagnostics.report(DiagnosticID::err_invalid_character,
                     source.getLocation(file, 3), {"d"});
  EXPECT_EQ(diagnostics.getErrorCount(), 2u);
  EXPECT_EQ(diagnostics.getSuppressedCount(), 1u);

  diagnostics.print(llvm::errs());
  const auto &diags = diagnostics.getDiagnostics();
  ASSERT_GE(diags.size(), 2u);
  EXPECT_LE(diags[0].Location.getOffset(), diags[1].Location.getOffset());
}

TEST(Diagnostics, ClearResetsState) {
  SourceManager source;
  FileID file = source.addBuffer("test.pll", "x");
  DiagnosticEngine diagnostics(source);
  diagnostics.report(DiagnosticID::err_invalid_character,
                     source.getLocation(file, 0), {"x"});
  ASSERT_TRUE(diagnostics.hasErrors());
  diagnostics.clear();
  EXPECT_FALSE(diagnostics.hasErrors());
  EXPECT_TRUE(diagnostics.getDiagnostics().empty());
}

#include "pllvm/Support/Demangle.h"

TEST(Demangle, TemplateSymbols) {
  EXPECT_EQ(pllvm::demangle("_pllvm_v3_6module_2id_T_i32_"), "module::id<i32>");
  EXPECT_EQ(pllvm::demangle("_pllvm_v3_6module_2id_T_p0_"), "module::id<ptr>");
  EXPECT_EQ(pllvm::demangle("_pllvm_v3_6module_2id_T_p1_"),
            "module::id<ptr addrspace(1)>");
  EXPECT_EQ(pllvm::demangle("_pllvm_v3_6module_2id_T_a4_i8_"),
            "module::id<[4 x i8]>");
  EXPECT_EQ(
      pllvm::demangle("_pllvm_v3_6module_2id_T_s6_module_4_Pair_S2_i32_i32__"),
      "module::id<module::Pair {i32, i32}>");
  EXPECT_EQ(pllvm::demangle("_pllvm_v3_6module_2id_T_tS2_i32_i8__"),
            "module::id<{i32, i8}>");
  EXPECT_EQ(pllvm::demangle("_pllvm_v3_6module_2id_T_tP2_i32_i8__"),
            "module::id<{i32, i8} packed>");
  EXPECT_EQ(pllvm::demangle("_pllvm_v3_6module_2id_C64_42_"), "module::id<42>");
  EXPECT_EQ(pllvm::demangle("_pllvm_v3_6module_2id_C64_n42_"),
            "module::id<-42>");
  EXPECT_EQ(pllvm::demangle("_pllvm_v3_6module_2id_F64_3ff8000000000000_"),
            "module::id<0x3ff8000000000000>");
  EXPECT_EQ(pllvm::demangle("_pllvm_v3_6module_2id_S3_616263_"),
            "module::id<\"abc\">");
  EXPECT_EQ(pllvm::demangle("plain_name"), "plain_name");
  EXPECT_EQ(pllvm::demangle("_pllvm_v3_bad"), "_pllvm_v3_bad");
}
