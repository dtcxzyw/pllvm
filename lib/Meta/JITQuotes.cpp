// SPDX-License-Identifier: Apache-2.0
#include "JITExecutorInternal.h"

namespace pllvm::meta {

builder::Handle Compiler::evaluateQuote(TokenCursor &Cursor,
                                        TokenIndex Location,
                                        builder::Handle &ImplicitQuote,
                                        bool &HasImplicitQuote,
                                        bool Accumulate) {
  (void)Location;
  Cursor.consumeKeyword("quote");
  if (!Cursor.consume(TokenKind::LBrace))
    return builder::InvalidHandle;
  uint32_t Open = Cursor.getIndex().getRawEncoding() - 1;
  unsigned Depth = 1;
  uint32_t Close = Open;
  const TokenizedBuffer &Tokens = Cursor.getTokens();
  for (uint32_t I = Open + 1; I < Tokens.size(); ++I) {
    TokenKind Kind = Tokens.getToken(TokenIndex(I)).Kind;
    if (Kind == TokenKind::LBrace)
      ++Depth;
    else if (Kind == TokenKind::RBrace) {
      if (--Depth == 0) {
        Close = I;
        break;
      }
    }
  }
  if (Close == Open)
    return builder::InvalidHandle;
  uint64_t TemplateId = 0;
  if (CurrentDefinition)
    TemplateId = CurrentDefinition->QuoteTemplates.lookup(Open);
  builder::Handle TemplateIdValue = Builder.constantInteger(I64, TemplateId);
  builder::Handle Begin =
      Emitter->declareHost("pllvm.meta.quote_begin", I64, {I64});
  builder::Handle Quote = Builder.call(Current, Begin, {TemplateIdValue});
  for (uint32_t I = Open + 1; I < Close; ++I) {
    TokenIndex Token(I);
    if (Tokens.getToken(Token).Kind == TokenKind::Identifier &&
        Tokens.getSpelling(Token) == "quote" && I + 1 < Close &&
        Tokens.getToken(TokenIndex(I + 1)).Kind == TokenKind::LBrace) {
      CompileError = "quotes do not nest";
      return builder::InvalidHandle;
    }
    if (Tokens.getToken(Token).Kind == TokenKind::MetaName) {
      llvm::StringRef Name = stripSigil(Tokens.getSpelling(Token));
      auto Found = Values.find(Name);
      if (Found == Values.end()) {
        CompileError = ("unknown macro parameter '$" + Name + "'").str();
        return builder::InvalidHandle;
      }
      builder::Handle Line =
          Builder.constantInteger(I64, Tokens.getLine(Token));
      builder::Handle Splice =
          Emitter->emitHostCall(Current, "pllvm.meta.quote_splice", I64,
                                {I64, I64, I64}, {Quote, Found->second, Line});
      (void)Splice;
      continue;
    }
    llvm::StringRef Spelling = Tokens.getSpelling(Token);
    builder::Handle Text = Emitter->makeString(Spelling);
    builder::Handle Kind = Builder.constantInteger(
        I64, static_cast<uint64_t>(Tokens.getToken(Token).Kind));
    builder::Handle Length = Builder.constantInteger(I64, Spelling.size());
    builder::Handle Line = Builder.constantInteger(I64, Tokens.getLine(Token));
    builder::Handle Append = Emitter->emitHostCall(
        Current, "pllvm.meta.quote_append", I64, {I64, I64, Ptr, I64, I64},
        {Quote, Kind, Text, Length, Line});
    (void)Append;
  }
  builder::Handle Finish =
      Emitter->declareHost("pllvm.meta.quote_finish", I64, {I64});
  builder::Handle Result = Builder.call(Current, Finish, {Quote});
  if (Accumulate) {
    if (HasImplicitQuote) {
      builder::Handle Merge = Emitter->declareHost(
          "pllvm.meta.quote_merge_values", I64, {I64, I64});
      ImplicitQuote = Builder.call(Current, Merge, {ImplicitQuote, Result});
    } else {
      ImplicitQuote = Result;
      HasImplicitQuote = true;
    }
  }
  while (!Cursor.atEnd() && Cursor.getIndex().getRawEncoding() <= Close)
    Cursor.advance();
  return Result;
}

} // namespace pllvm::meta
