#pragma once

#include "diagnostics.h"

#include <cstdint>
#include <string>
#include <vector>

namespace dai {

enum class Tok {
    End,
    Identifier,
    IntLit,
    FloatLit,
    StringLit,
    Directive,

    LParen,
    RParen,
    LBrace,
    RBrace,
    LBracket,
    RBracket,
    Comma,
    Semicolon,
    Colon,
    ColonColon,
    ColonEq,
    Dot,
    DotDot,
    Arrow,
    FatArrow,

    Plus,
    Minus,
    Star,
    Slash,
    Percent,
    Amp,
    Pipe,
    Caret,
    Tilde,
    Bang,

    Eq,
    EqEq,
    NotEq,
    Lt,
    LtEq,
    Gt,
    GtEq,
    Shl,
    Shr,
    Shl3,
    Shr3,
    AmpAmp,
    PipePipe,

    PlusEq,
    MinusEq,
    StarEq,
    SlashEq,
    PercentEq,
    AmpEq,
    PipeEq,
    AmpAmpEq,
    PipePipeEq,
    CaretEq,
    ShlEq,
    ShrEq,

    Backtick,
    Question,
    At,
    Hash,

    // Operator declarations that are not single tokens: "operator []",
    // "operator []=" and "operator *[]".
    IndexRead,
    IndexWrite,
    IndexPtrOp,
};

struct Token {
    Tok kind = Tok::End;
    SourceLoc loc;
    std::string text;
    std::string stringValue;
    // Undecoded characters between the quotes; "#import" uses this so Windows
    // paths keep their backslashes.
    std::string rawString;
    // File this token came from; "#load" resolves relative to it.
    std::string file;
    int64_t intValue = 0;
    // A decimal literal above INT64_MAX is a u64 bit pattern.
    bool intIsUnsigned = false;
    double floatValue = 0.0;
    // True for a "#string END ... END" literal, which terminates a statement on
    // its own (no trailing semicolon required).
    bool isHashString = false;
};

const char* tokenKindName(Tok kind);

class Lexer {
public:
    Lexer(std::string source, std::string file);

    std::vector<Token> tokenize();

private:
    char peek(int offset = 0) const;
    char advance();
    bool atEnd() const;
    SourceLoc loc() const;
    void skipTrivia();

    Token make(Tok kind, SourceLoc loc);
    void lexNumber(Token& token);
    void lexString(Token& token);
    void lexDirective(Token& token);
    void lexHashString(Token& token, const std::string& delimiter, bool keepCr);

    std::string src_;
    std::string file_;
    size_t pos_ = 0;
    int line_ = 1;
    int column_ = 1;
};

} // namespace dai
