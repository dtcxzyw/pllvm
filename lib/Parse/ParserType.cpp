// SPDX-License-Identifier: Apache-2.0
#include "ParserInternal.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSwitch.h"

#include <algorithm>

namespace pllvm::detail {

void ParserImpl::parseInstructionTypes(TokenIndex Start, TokenIndex End) {
  LastTypeRanges.clear();
  ParserTokenCursor Scan(Tokens, Start);
  while (!Scan.isAtEnd() &&
         Scan.getIndex().getRawEncoding() <= End.getRawEncoding()) {
    TokenKind Kind = Scan.peek().Kind;
    bool FollowsType = false;
    for (const auto &Range : LastTypeRanges)
      if (Range.second.getRawEncoding() + 1 ==
          Scan.getIndex().getRawEncoding()) {
        FollowsType = true;
        break;
      }
    if (FollowsType &&
        (Kind == TokenKind::LBrace || Kind == TokenKind::LBracket ||
         Kind == TokenKind::Less)) {
      Scan.advance();
      continue;
    }
    bool KnownNamedType = Kind == TokenKind::LocalName &&
                          TypeNames.contains(Scan.spelling().drop_front());
    if ((Kind == TokenKind::LocalName && !KnownNamedType) ||
        Kind == TokenKind::MetaName || !isTypeKeywordToken(Scan.getIndex()) ||
        Tokens.getSpelling(Scan.getIndex()) == "label") {
      Scan.advance();
      continue;
    }
    TokenIndex TypeStart = Scan.getIndex();
    Cursor.advanceTo(TypeStart);
    parseTypeNode(TokenIndex(End.getRawEncoding() + 1), /*Diagnose=*/false);
    if (Cursor.getIndex().getRawEncoding() <= TypeStart.getRawEncoding()) {
      Scan.advance();
    } else {
      LastTypeRanges.push_back(
          {TypeStart, TokenIndex(Cursor.getIndex().getRawEncoding() - 1)});
      Scan.advanceTo(Cursor.getIndex());
    }
  }
}

void ParserImpl::parseAttributeRange(TokenIndex Start, TokenIndex End,
                                     bool SkipLead) {
  ParserTokenCursor Scan(Tokens, Start);
  bool SawOpcode = false;
  TokenIndex FirstAttribute;
  TokenIndex LastAttribute;
  uint32_t FirstChild = 0;
  auto AddAttribute = [&](TokenIndex Begin, TokenIndex Finish,
                          uint32_t ChildFirst) {
    if (!FirstAttribute.isValid()) {
      FirstAttribute = Begin;
      // Start the attribute list at the first attribute's subtree, which may
      // already contain the type argument of a typed attribute.
      FirstChild = ChildFirst;
    }
    LastAttribute = Finish;
    Tree.addNode(NodeKind::Attribute, Begin, Finish, ChildFirst);
  };
  while (!Scan.isAtEnd() &&
         Scan.getIndex().getRawEncoding() <= End.getRawEncoding()) {
    TokenKind Kind = Scan.peek().Kind;
    if (SkipLead && Kind == TokenKind::LocalName &&
        Scan.getIndex().getRawEncoding() + 1 <= End.getRawEncoding() &&
        Tokens.getToken(TokenIndex(Scan.getIndex().getRawEncoding() + 1))
                .Kind == TokenKind::Equal) {
      Scan.advance(2);
      continue;
    }
    if (SkipLead && !SawOpcode && Kind == TokenKind::Identifier) {
      SawOpcode = true;
      Scan.advance();
      continue;
    }
    if (Kind == TokenKind::AttrGroup) {
      AddAttribute(Scan.getIndex(), Scan.getIndex(),
                   static_cast<uint32_t>(Tree.size()));
      Scan.advance();
      continue;
    }
    if (Kind != TokenKind::Identifier || !isAttributeName(Scan.spelling())) {
      Scan.advance();
      continue;
    }
    TokenIndex AttrStart = Scan.getIndex();
    TokenIndex AttrEnd = AttrStart;
    uint32_t ChildFirst = static_cast<uint32_t>(Tree.size());
    Scan.advance();
    if (!Scan.isAtEnd() &&
        Scan.getIndex().getRawEncoding() <= End.getRawEncoding() &&
        Scan.at(TokenKind::LParen)) {
      TokenIndex Open = Scan.getIndex();
      unsigned Depth = 0;
      if (Scan.getIndex().getRawEncoding() + 1 <= End.getRawEncoding() &&
          isTypeKeywordToken(
              TokenIndex(Scan.getIndex().getRawEncoding() + 1))) {
        // Typed attribute arguments such as `byval(%T)` and
        // `range(i32 0, 10)` parse as part of the attribute, not as a sibling
        // of the item that carries the attribute.
        TokenIndex Close =
            findMatching(TokenKind::LParen, TokenKind::RParen, Open);
        Cursor.setIndex(TokenIndex(Open.getRawEncoding() + 1));
        parseTypeNode(Close);
      }
      while (!Scan.isAtEnd() &&
             Scan.getIndex().getRawEncoding() <= End.getRawEncoding()) {
        if (Scan.at(TokenKind::LParen))
          ++Depth;
        else if (Scan.at(TokenKind::RParen)) {
          if (--Depth == 0) {
            AttrEnd = Scan.getIndex();
            break;
          }
        }
        Scan.advance();
      }
      Scan.advance();
    } else if (!Scan.isAtEnd() &&
               Scan.getIndex().getRawEncoding() <= End.getRawEncoding() &&
               (Scan.at(TokenKind::Equal) || Scan.at(TokenKind::Integer) ||
                Scan.at(TokenKind::Float) || Scan.at(TokenKind::String))) {
      if (Scan.at(TokenKind::Equal))
        Scan.advance();
      if (!Scan.isAtEnd() &&
          Scan.getIndex().getRawEncoding() <= End.getRawEncoding()) {
        AttrEnd = Scan.getIndex();
        Scan.advance();
      }
    }
    AddAttribute(AttrStart, AttrEnd, ChildFirst);
  }
  if (FirstAttribute.isValid())
    Tree.addNode(NodeKind::AttributeList, FirstAttribute, LastAttribute,
                 FirstChild);
}

void ParserImpl::parseInstructionOperands(TokenIndex Start, TokenIndex End) {
  ParserTokenCursor Scan(Tokens, Start);
  bool SawOpcode = false;
  TokenIndex FirstOperand;
  TokenIndex LastOperand;
  uint32_t FirstChild = 0;
  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4> Attachments;
  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4> Bundles;
  llvm::SmallVector<std::pair<TokenIndex, TokenIndex>, 4> BlockLists;
  llvm::StringRef OpcodeName;
  auto AddOperand = [&](TokenIndex Begin, TokenIndex Finish, bool Literal) {
    if (!FirstOperand.isValid()) {
      FirstOperand = Begin;
      FirstChild = static_cast<uint32_t>(Tree.size());
    }
    LastOperand = Finish;
    uint32_t OperandFirst = static_cast<uint32_t>(Tree.size());
    if (Literal)
      Tree.addNode(NodeKind::Constant, Begin, Finish,
                   static_cast<uint32_t>(Tree.size()));
    Tree.addNode(NodeKind::Operand, Begin, Finish, OperandFirst);
  };
  auto AfterType = [&]() {
    for (const auto &Range : LastTypeRanges)
      if (Range.second.getRawEncoding() + 1 == Scan.getIndex().getRawEncoding())
        return true;
    return false;
  };
  auto InTypeRange = [&](TokenIndex Index) {
    for (const auto &Range : LastTypeRanges)
      if (Index.getRawEncoding() >= Range.first.getRawEncoding() &&
          Index.getRawEncoding() <= Range.second.getRawEncoding())
        return true;
    return false;
  };
  while (!Scan.isAtEnd() &&
         Scan.getIndex().getRawEncoding() <= End.getRawEncoding()) {
    TokenKind Kind = Scan.peek().Kind;
    bool FollowsType = AfterType();
    if (Kind == TokenKind::LocalName &&
        Scan.getIndex().getRawEncoding() + 1 <= End.getRawEncoding() &&
        Tokens.getToken(TokenIndex(Scan.getIndex().getRawEncoding() + 1))
                .Kind == TokenKind::Equal) {
      Scan.advance(2);
      continue;
    }
    if (!SawOpcode && Kind == TokenKind::Identifier) {
      SawOpcode = true;
      OpcodeName = Tokens.getSpelling(Scan.getIndex());
      Scan.advance();
      continue;
    }
    if (Kind == TokenKind::Identifier &&
        Tokens.getSpelling(Scan.getIndex()) == "label") {
      Scan.advance();
      if (!Scan.isAtEnd() &&
          Scan.getIndex().getRawEncoding() <= End.getRawEncoding() &&
          Scan.peek().Kind == TokenKind::LocalName) {
        AddOperand(TokenIndex(Scan.getIndex().getRawEncoding() - 1),
                   Scan.getIndex(), false);
        Scan.advance();
        continue;
      }
      continue;
    }
    if (Kind == TokenKind::Comma &&
        Scan.getIndex().getRawEncoding() + 2 <= End.getRawEncoding() &&
        Tokens.getToken(TokenIndex(Scan.getIndex().getRawEncoding() + 1))
                .Kind == TokenKind::MetadataName &&
        Tokens.getToken(TokenIndex(Scan.getIndex().getRawEncoding() + 2))
                .Kind == TokenKind::MetadataName) {
      Attachments.push_back(
          {Scan.getIndex(), TokenIndex(Scan.getIndex().getRawEncoding() + 2)});
      Scan.advance(3);
      continue;
    }
    if (Kind == TokenKind::LBracket &&
        (OpcodeName == "switch" || OpcodeName == "indirectbr")) {
      TokenIndex Open = Scan.getIndex();
      unsigned Depth = 0;
      TokenIndex Close = Open;
      while (!Scan.isAtEnd() &&
             Scan.getIndex().getRawEncoding() <= End.getRawEncoding()) {
        if (Scan.at(TokenKind::LBracket))
          ++Depth;
        else if (Scan.at(TokenKind::RBracket)) {
          if (--Depth == 0) {
            Close = Scan.getIndex();
            break;
          }
        }
        Scan.advance();
      }
      BlockLists.push_back({Open, Close});
      Scan.advance();
      continue;
    }
    if (Kind == TokenKind::LBracket &&
        Scan.getIndex().getRawEncoding() + 1 <= End.getRawEncoding() &&
        Tokens.getToken(TokenIndex(Scan.getIndex().getRawEncoding() + 1))
                .Kind == TokenKind::String) {
      TokenIndex Open = Scan.getIndex();
      unsigned Depth = 0;
      TokenIndex Close = Open;
      while (!Scan.isAtEnd() &&
             Scan.getIndex().getRawEncoding() <= End.getRawEncoding()) {
        if (Scan.at(TokenKind::LBracket))
          ++Depth;
        else if (Scan.at(TokenKind::RBracket)) {
          if (--Depth == 0) {
            Close = Scan.getIndex();
            break;
          }
        }
        Scan.advance();
      }
      Bundles.push_back({Open, Close});
      Scan.advance();
      continue;
    }
    if (FollowsType && OpcodeName != "phi" &&
        (Kind == TokenKind::LBrace || Kind == TokenKind::LBracket ||
         Kind == TokenKind::Less)) {
      TokenIndex Open = Scan.getIndex();
      TokenKind Closer = Kind == TokenKind::LBrace     ? TokenKind::RBrace
                         : Kind == TokenKind::LBracket ? TokenKind::RBracket
                                                       : TokenKind::Greater;
      unsigned Depth = 0;
      TokenIndex Close = Open;
      while (!Scan.isAtEnd() &&
             Scan.getIndex().getRawEncoding() <= End.getRawEncoding()) {
        TokenKind Current = Scan.peek().Kind;
        if (Current == Kind)
          ++Depth;
        else if (Current == Closer) {
          if (--Depth == 0) {
            Close = Scan.getIndex();
            break;
          }
        }
        Scan.advance();
      }
      AddOperand(Open, Close, true);
      Scan.advance();
      continue;
    }
    if (FollowsType && Kind == TokenKind::Identifier) {
      llvm::StringRef Name = Scan.spelling();
      bool ConstantExpression =
          llvm::StringSwitch<bool>(Name)
              .Cases({"getelementptr", "bitcast", "ptrtoint", "inttoptr", "add",
                      "sub", "mul", "icmp", "fcmp", "select", "extractvalue",
                      "insertvalue", "shufflevector", "blockaddress"},
                     true)
              .Default(false);
      bool SimpleConstant = llvm::StringSwitch<bool>(Name)
                                .Cases({"zeroinitializer", "undef", "poison",
                                        "null", "true", "false"},
                                       true)
                                .Default(false);
      if (SimpleConstant) {
        AddOperand(Scan.getIndex(), Scan.getIndex(), true);
        Scan.advance();
        continue;
      }
      if (ConstantExpression &&
          Scan.getIndex().getRawEncoding() + 1 <= End.getRawEncoding() &&
          Tokens.getToken(TokenIndex(Scan.getIndex().getRawEncoding() + 1))
                  .Kind == TokenKind::LParen) {
        TokenIndex Open = Scan.getIndex();
        unsigned Depth = 0;
        TokenIndex Close = Open;
        while (!Scan.isAtEnd() &&
               Scan.getIndex().getRawEncoding() <= End.getRawEncoding()) {
          if (Scan.at(TokenKind::LParen))
            ++Depth;
          else if (Scan.at(TokenKind::RParen)) {
            if (--Depth == 0) {
              Close = Scan.getIndex();
              break;
            }
          }
          Scan.advance();
        }
        AddOperand(Open, Close, true);
        Scan.advance();
        continue;
      }
    }
    if (Kind == TokenKind::LocalName || Kind == TokenKind::GlobalName ||
        Kind == TokenKind::Integer || Kind == TokenKind::Float ||
        Kind == TokenKind::String || Kind == TokenKind::CString) {
      if (InTypeRange(Scan.getIndex())) {
        Scan.advance();
        continue;
      }
      bool Literal = Kind == TokenKind::Integer || Kind == TokenKind::Float ||
                     Kind == TokenKind::String || Kind == TokenKind::CString;
      AddOperand(Scan.getIndex(), Scan.getIndex(), Literal);
      Scan.advance();
      continue;
    }
    Scan.advance();
  }
  if (FirstOperand.isValid())
    Tree.addNode(NodeKind::OperandList, FirstOperand, LastOperand, FirstChild);
  for (const auto &Attachment : Attachments) {
    uint32_t AttachmentFirst = static_cast<uint32_t>(Tree.size());
    TokenIndex FirstMetadata(Attachment.first.getRawEncoding() + 1);
    TokenIndex SecondMetadata(Attachment.first.getRawEncoding() + 2);
    Tree.addNode(NodeKind::Metadata, FirstMetadata, FirstMetadata,
                 static_cast<uint32_t>(Tree.size()));
    Tree.addNode(NodeKind::Metadata, SecondMetadata, SecondMetadata,
                 static_cast<uint32_t>(Tree.size()));
    Tree.addNode(NodeKind::MetadataAttachment, Attachment.first,
                 Attachment.second, AttachmentFirst);
  }
  for (const auto &Bundle : Bundles)
    Tree.addNode(NodeKind::OperandBundle, Bundle.first, Bundle.second,
                 static_cast<uint32_t>(Tree.size()));
  for (const auto &BlockList : BlockLists)
    Tree.addNode(NodeKind::BlockList, BlockList.first, BlockList.second,
                 static_cast<uint32_t>(Tree.size()));
}

NodeId ParserImpl::parseTypeNode(TokenIndex Limit, bool Diagnose) {
  struct ParseTask {
    enum class Action {
      Parse,
      Postfix,
      ArrayEnd,
      ListNext,
      ListEnd,
      VectorEnd,
      FunctionNext,
      FunctionEnd,
    } Action = Action::Parse;
    TokenIndex Start;
    uint32_t FirstChild = 0;
    NodeId Result;
    NodeId Count;
    TokenKind Close = TokenKind::RBrace;
    bool Packed = false;
    /// The task consumes a template argument list that looked like a vector.
    bool TemplateArgs = false;
    size_t ValueBase = 0;
  };
  llvm::SmallVector<ParseTask, 8> Tasks;
  llvm::SmallVector<NodeId, 8> Values;
  auto MarkType = [&](NodeId Id, TypeNodeKind Kind) {
    Tree.getNode(Id).Flags = static_cast<uint16_t>(Kind);
    return Id;
  };
  auto AtLimit = [&] {
    return Cursor.isAtEnd() ||
           Cursor.getIndex().getRawEncoding() >= Limit.getRawEncoding();
  };
  auto PushPostfix = [&](NodeId Type, TokenIndex Start) {
    ParseTask Task;
    Task.Action = ParseTask::Action::Postfix;
    Task.Result = Type;
    Task.Start = Start;
    Tasks.push_back(Task);
  };
  auto PushParse = [&] {
    ParseTask Task;
    Task.Action = ParseTask::Action::Parse;
    Tasks.push_back(Task);
  };
  PushParse();

  while (!Tasks.empty()) {
    ParseTask Task = Tasks.pop_back_val();
    switch (Task.Action) {
    case ParseTask::Action::Parse: {
      if (AtLimit()) {
        TokenIndex Here = Cursor.getIndex();
        NodeId Type = MarkType(Tree.addNode(NodeKind::Type, Here, Here,
                                            static_cast<uint32_t>(Tree.size())),
                               TypeNodeKind::Unknown);
        PushPostfix(Type, Here);
        break;
      }
      TokenIndex Start = Cursor.getIndex();
      if (Cursor.at(TokenKind::LocalName) || Cursor.at(TokenKind::MetaName)) {
        Cursor.advance();
        NodeId Type =
            MarkType(Tree.addNode(NodeKind::Type, Start, Cursor.previousIndex(),
                                  static_cast<uint32_t>(Tree.size())),
                     TypeNodeKind::Named);
        PushPostfix(Type, Start);
        break;
      }
      if (Cursor.at(TokenKind::GlobalName)) {
        Cursor.advance();
        if (Cursor.at(TokenKind::LParen)) {
          unsigned Depth = 0;
          while (!Cursor.isAtEnd()) {
            if (Cursor.at(TokenKind::LParen)) {
              ++Depth;
            } else if (Cursor.at(TokenKind::RParen)) {
              if (--Depth == 0) {
                Cursor.advance();
                break;
              }
            }
            Cursor.advance();
          }
        }
        NodeId Type =
            MarkType(Tree.addNode(NodeKind::Type, Start, Cursor.previousIndex(),
                                  static_cast<uint32_t>(Tree.size())),
                     TypeNodeKind::Unknown);
        PushPostfix(Type, Start);
        break;
      }
      if (Cursor.at(TokenKind::Identifier)) {
        llvm::StringRef Word = Cursor.spelling();
        Cursor.advance();
        if (Word == "ptr" && Cursor.atKeyword("addrspace")) {
          Cursor.advance();
          if (Cursor.consume(TokenKind::LParen)) {
            while (!Cursor.isAtEnd() && !Cursor.at(TokenKind::RParen))
              Cursor.advance();
            Cursor.consume(TokenKind::RParen);
          }
        } else if (Word == "target" && Cursor.at(TokenKind::LParen)) {
          Cursor.advance();
          while (!Cursor.isAtEnd() && !Cursor.at(TokenKind::RParen))
            Cursor.advance();
          Cursor.consume(TokenKind::RParen);
        }
        TypeNodeKind Kind = TypeNodeKind::Named;
        if (Word == "void")
          Kind = TypeNodeKind::Void;
        else if (Word == "ptr")
          Kind = TypeNodeKind::Pointer;
        else if (Word == "target" || Word == "str" || Word == "list")
          Kind = TypeNodeKind::TargetExt;
        else if (Word.starts_with("i") && Word.size() > 1 &&
                 llvm::all_of(Word.drop_front(),
                              [](char C) { return llvm::isDigit(C); }))
          Kind = TypeNodeKind::Integer;
        else if (Word == "half" || Word == "bfloat" || Word == "float" ||
                 Word == "double" || Word == "x86_fp80" || Word == "fp128" ||
                 Word == "ppc_fp128")
          Kind = TypeNodeKind::Float;
        if (Word == "list" && Cursor.at(TokenKind::Less)) {
          unsigned Depth = 0;
          TokenIndex Close = Cursor.getIndex();
          while (!Cursor.isAtEnd()) {
            TokenKind TokenKind = Cursor.peek().Kind;
            if (TokenKind == TokenKind::Less)
              ++Depth;
            else if (TokenKind == TokenKind::Greater) {
              if (--Depth == 0) {
                Close = Cursor.getIndex();
                Cursor.advance();
                break;
              }
            }
            Cursor.advance();
          }
          NodeId Type =
              MarkType(Tree.addNode(NodeKind::Type, Start, Close,
                                    static_cast<uint32_t>(Tree.size())),
                       TypeNodeKind::TargetExt);
          PushPostfix(Type, Start);
          break;
        }
        NodeId Type =
            MarkType(Tree.addNode(NodeKind::Type, Start, Cursor.previousIndex(),
                                  static_cast<uint32_t>(Tree.size())),
                     Kind);
        PushPostfix(Type, Start);
        break;
      }
      if (Cursor.at(TokenKind::LBracket)) {
        Cursor.advance();
        TokenIndex CountStart = Cursor.getIndex();
        NodeId Count;
        if (Cursor.at(TokenKind::Integer) || Cursor.at(TokenKind::MetaName)) {
          Cursor.advance();
          Count = Tree.addNode(NodeKind::Constant, CountStart,
                               Cursor.previousIndex(),
                               static_cast<uint32_t>(Tree.size()));
        } else if (Diagnose) {
          Diagnostics.report(DiagnosticID::err_invalid_type_count,
                             Tokens.getLocation(CountStart),
                             {Cursor.spelling().str()});
        }
        if (!Cursor.consumeKeyword("x") && Diagnose)
          Diagnostics.report(DiagnosticID::err_expected_token,
                             Tokens.getLocation(Cursor.getIndex()),
                             {"x", Cursor.spelling().str()});
        ParseTask End;
        End.Action = ParseTask::Action::ArrayEnd;
        End.Start = Start;
        End.FirstChild = Count.isValid() ? Count.getRawEncoding() : Tree.size();
        End.Count = Count;
        Tasks.push_back(End);
        PushParse();
        break;
      }
      if (Cursor.at(TokenKind::LBrace)) {
        Cursor.advance();
        ParseTask End;
        End.Action = ParseTask::Action::ListEnd;
        End.Start = Start;
        End.FirstChild = static_cast<uint32_t>(Tree.size());
        End.Close = TokenKind::RBrace;
        if (Cursor.at(TokenKind::RBrace)) {
          Tasks.push_back(End);
        } else {
          ParseTask Next;
          Next.Action = ParseTask::Action::ListNext;
          Next.Start = Start;
          Next.FirstChild = End.FirstChild;
          Next.Close = TokenKind::RBrace;
          Tasks.push_back(Next);
          PushParse();
        }
        break;
      }
      if (Cursor.at(TokenKind::Less)) {
        Cursor.advance();
        if (Cursor.at(TokenKind::LBrace)) {
          Cursor.advance();
          ParseTask End;
          End.Action = ParseTask::Action::ListEnd;
          End.Start = Start;
          End.FirstChild = static_cast<uint32_t>(Tree.size());
          End.Close = TokenKind::RBrace;
          End.Packed = true;
          if (Cursor.at(TokenKind::RBrace)) {
            Tasks.push_back(End);
          } else {
            ParseTask Next;
            Next.Action = ParseTask::Action::ListNext;
            Next.Start = Start;
            Next.FirstChild = End.FirstChild;
            Next.Close = TokenKind::RBrace;
            Next.Packed = true;
            Tasks.push_back(Next);
            PushParse();
          }
          break;
        }
        // A '<' directly after a global symbol opens a template argument
        // list, not a vector type. Template parsing owns those tokens, so
        // keep consuming them without vector validation.
        bool TemplateArguments =
            Start.getRawEncoding() > 0 &&
            Tokens.getToken(TokenIndex(Start.getRawEncoding() - 1))
                .is(TokenKind::GlobalName);
        bool Vscale = Cursor.consumeKeyword("vscale");
        if (Vscale && !Cursor.consumeKeyword("x") && !TemplateArguments &&
            Diagnose)
          Diagnostics.report(DiagnosticID::err_expected_token,
                             Tokens.getLocation(Cursor.getIndex()),
                             {"x", Cursor.spelling().str()});
        if (TemplateArguments) {
          while (!Cursor.isAtEnd() && !Cursor.atKeyword("x") &&
                 !Cursor.at(TokenKind::Greater))
            Cursor.advance();
          Cursor.consumeKeyword("x");
        } else {
          if (!Cursor.at(TokenKind::Integer) &&
              !Cursor.at(TokenKind::MetaName)) {
            if (Diagnose)
              Diagnostics.report(DiagnosticID::err_invalid_type_count,
                                 Tokens.getLocation(Cursor.getIndex()),
                                 {Cursor.spelling().str()});
          } else {
            Cursor.advance();
          }
          if (!Cursor.consumeKeyword("x") && Diagnose)
            Diagnostics.report(DiagnosticID::err_expected_token,
                               Tokens.getLocation(Cursor.getIndex()),
                               {"x", Cursor.spelling().str()});
        }
        ParseTask End;
        End.Action = ParseTask::Action::VectorEnd;
        End.Start = Start;
        End.FirstChild = static_cast<uint32_t>(Tree.size());
        End.Packed = Vscale;
        End.TemplateArgs = TemplateArguments;
        Tasks.push_back(End);
        PushParse();
        break;
      }
      Cursor.advance();
      NodeId Type = Tree.addNode(NodeKind::Type, Start, Cursor.previousIndex(),
                                 static_cast<uint32_t>(Tree.size()));
      PushPostfix(Type, Start);
      break;
    }
    case ParseTask::Action::Postfix: {
      if (!AtLimit() && Cursor.at(TokenKind::LParen) &&
          (Cursor.peek(1).Kind == TokenKind::RParen ||
           Cursor.peek(1).Kind == TokenKind::Ellipsis ||
           isTypeStartToken(Cursor.peekIndex(1)))) {
        Cursor.advance();
        ParseTask End;
        End.Action = ParseTask::Action::FunctionEnd;
        End.Start = Task.Start;
        End.Result = Task.Result;
        End.FirstChild = static_cast<uint32_t>(Tree.size());
        End.ValueBase = Values.size();
        Tasks.push_back(End);
        ParseTask Next;
        Next.Action = ParseTask::Action::FunctionNext;
        Next.Start = Task.Start;
        Next.Result = Task.Result;
        Next.FirstChild = End.FirstChild;
        Next.ValueBase = End.ValueBase;
        Tasks.push_back(Next);
        break;
      }
      Values.push_back(Task.Result);
      break;
    }
    case ParseTask::Action::ArrayEnd: {
      if (!Cursor.consume(TokenKind::RBracket) && Diagnose)
        Diagnostics.report(DiagnosticID::err_expected_token,
                           Tokens.getLocation(Cursor.getIndex()),
                           {"]", Cursor.spelling().str()});
      TokenIndex End = Cursor.previousIndex();
      NodeId Type = MarkType(
          Tree.addNode(NodeKind::Type, Task.Start, End, Task.FirstChild),
          TypeNodeKind::Array);
      PushPostfix(Type, Task.Start);
      break;
    }
    case ParseTask::Action::ListNext: {
      // A struct field may carry a source-level name after its type. The name
      // is compile-time only and is not a type child; consuming it here keeps
      // the enclosing Type range covering the whole definition.
      Cursor.consume(TokenKind::Identifier);
      if (Cursor.consume(TokenKind::Comma)) {
        Tasks.push_back(Task);
        PushParse();
      } else {
        ParseTask End;
        End.Action = ParseTask::Action::ListEnd;
        End.Start = Task.Start;
        End.FirstChild = Task.FirstChild;
        End.Close = Task.Close;
        End.Packed = Task.Packed;
        Tasks.push_back(End);
      }
      break;
    }
    case ParseTask::Action::ListEnd: {
      Cursor.consume(Task.Close);
      if (Task.Packed)
        Cursor.consume(TokenKind::Greater);
      (void)Tree.addNode(NodeKind::TypeList, Task.Start, Cursor.previousIndex(),
                         Task.FirstChild);
      NodeId Type =
          MarkType(Tree.addNode(NodeKind::Type, Task.Start,
                                Cursor.previousIndex(), Task.FirstChild),
                   TypeNodeKind::Struct);
      PushPostfix(Type, Task.Start);
      break;
    }
    case ParseTask::Action::VectorEnd: {
      if (!Cursor.consume(TokenKind::Greater) && !Task.TemplateArgs && Diagnose)
        Diagnostics.report(DiagnosticID::err_expected_token,
                           Tokens.getLocation(Cursor.getIndex()),
                           {">", Cursor.spelling().str()});
      NodeId Type =
          MarkType(Tree.addNode(NodeKind::Type, Task.Start,
                                Cursor.previousIndex(), Task.FirstChild),
                   static_cast<TypeNodeKind>(
                       static_cast<uint16_t>(TypeNodeKind::Vector) |
                       (Task.Packed ? 0x100 : 0)));
      PushPostfix(Type, Task.Start);
      break;
    }
    case ParseTask::Action::FunctionNext: {
      auto PushEnd = [&] {
        ParseTask End;
        End.Action = ParseTask::Action::FunctionEnd;
        End.Start = Task.Start;
        End.Result = Task.Result;
        End.FirstChild = Task.FirstChild;
        End.ValueBase = Task.ValueBase;
        Tasks.push_back(End);
      };
      if (Cursor.consume(TokenKind::Ellipsis)) {
        PushEnd();
        break;
      }
      if (Cursor.at(TokenKind::RParen)) {
        PushEnd();
        break;
      }
      if (Cursor.consume(TokenKind::Comma)) {
        if (Cursor.consume(TokenKind::Ellipsis)) {
          PushEnd();
          break;
        }
        Tasks.push_back(Task);
        PushParse();
        break;
      }
      // A token beyond the end of the type range cannot start another
      // parameter; consuming it here would loop on the same token forever.
      if (!AtLimit() && isTypeStartToken(Cursor.getIndex())) {
        Tasks.push_back(Task);
        PushParse();
        break;
      }
      PushEnd();
      break;
    }
    case ParseTask::Action::FunctionEnd: {
      Cursor.consume(TokenKind::RParen);
      while (Values.size() > Task.ValueBase)
        (void)Values.pop_back_val();
      NodeId List = Tree.addNode(NodeKind::TypeList, Task.Start,
                                 Cursor.previousIndex(), Task.FirstChild);
      NodeId Function = MarkType(Tree.addNode(NodeKind::Type, Task.Start,
                                              Cursor.previousIndex(),
                                              Task.Result.getRawEncoding()),
                                 TypeNodeKind::Function);
      (void)List;
      Values.push_back(Function);
      break;
    }
    }
  }
  return Values.empty() ? NodeId() : Values.back();
}

} // namespace pllvm::detail
