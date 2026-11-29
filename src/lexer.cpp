#include "lexer.h"

#include <cctype>
#include <cstring>
#include <unordered_map>

namespace dai {

const char* tokenKindName(Tok kind) {
    switch (kind) {
    case Tok::End: return "end of file";
    case Tok::Identifier: return "identifier";
    case Tok::IntLit: return "integer literal";
    case Tok::FloatLit: return "float literal";
    case Tok::StringLit: return "string literal";
    case Tok::Directive: return "directive";
    case Tok::LParen: return "'('";
    case Tok::RParen: return "')'";
    case Tok::LBrace: return "'{'";
    case Tok::RBrace: return "'}'";
    case Tok::LBracket: return "'['";
    case Tok::RBracket: return "']'";
    case Tok::Comma: return "','";
    case Tok::Semicolon: return "';'";
    case Tok::Colon: return "':'";
    case Tok::ColonColon: return "'::'";
    case Tok::ColonEq: return "':='";
    case Tok::Dot: return "'.'";
    case Tok::DotDot: return "'..'";
    case Tok::Arrow: return "'->'";
    case Tok::FatArrow: return "'=>'";
    case Tok::Plus: return "'+'";
    case Tok::Minus: return "'-'";
    case Tok::Star: return "'*'";
    case Tok::Slash: return "'/'";
    case Tok::Percent: return "'%'";
    case Tok::Amp: return "'&'";
    case Tok::Pipe: return "'|'";
    case Tok::Caret: return "'^'";
    case Tok::Tilde: return "'~'";
    case Tok::Bang: return "'!'";
    case Tok::Eq: return "'='";
    case Tok::EqEq: return "'=='";
    case Tok::NotEq: return "'!='";
    case Tok::Lt: return "'<'";
    case Tok::LtEq: return "'<='";
    case Tok::Gt: return "'>'";
    case Tok::GtEq: return "'>='";
    case Tok::Shl: return "'<<'";
    case Tok::Shr: return "'>>'";
    case Tok::Shl3: return "'<<<'";
    case Tok::Shr3: return "'>>>'";
    case Tok::AmpAmp: return "'&&'";
    case Tok::PipePipe: return "'||'";
    case Tok::PlusEq: return "'+='";
    case Tok::MinusEq: return "'-='";
    case Tok::StarEq: return "'*='";
    case Tok::SlashEq: return "'/='";
    case Tok::PercentEq: return "'%='";
    case Tok::AmpEq: return "'&='";
    case Tok::PipeEq: return "'|='";
    case Tok::AmpAmpEq: return "'&&='";
    case Tok::PipePipeEq: return "'||='";
    case Tok::CaretEq: return "'^='";
    case Tok::ShlEq: return "'<<='";
    case Tok::ShrEq: return "'>>='";
    case Tok::Backtick: return "'`'";
    case Tok::Question: return "'?'";
    case Tok::At: return "'@'";
    case Tok::Hash: return "'#'";
    }
    return "token";
}

Lexer::Lexer(std::string source, std::string file)
    : src_(std::move(source)), file_(std::move(file)) {
    // Skip a UTF-8 byte order mark so BOM-prefixed sources still lex.
    if (src_.size() >= 3 && static_cast<unsigned char>(src_[0]) == 0xEF &&
        static_cast<unsigned char>(src_[1]) == 0xBB &&
        static_cast<unsigned char>(src_[2]) == 0xBF) {
        src_.erase(0, 3);
    }
}

char Lexer::peek(int offset) const {
    size_t p = pos_ + static_cast<size_t>(offset);
    if (p >= src_.size()) return '\0';
    return src_[p];
}

char Lexer::advance() {
    char c = src_[pos_++];
    if (c == '\n') {
        ++line_;
        column_ = 1;
    } else {
        ++column_;
    }
    return c;
}

bool Lexer::atEnd() const {
    return pos_ >= src_.size();
}

SourceLoc Lexer::loc() const {
    SourceLoc l;
    l.line = line_;
    l.column = column_;
    return l;
}

void Lexer::skipTrivia() {
    for (;;) {
        char c = peek();
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            advance();
            continue;
        }
        // Treat UTF-8 U+00A0 (no-break space) as whitespace; some editors and
        // pasted sources contain it where a plain space is meant.
        if (static_cast<unsigned char>(c) == 0xC2 &&
            static_cast<unsigned char>(peek(1)) == 0xA0) {
            advance();
            advance();
            continue;
        }
        if (c == '/' && peek(1) == '/') {
            while (!atEnd() && peek() != '\n') advance();
            continue;
        }
        if (c == '/' && peek(1) == '*') {
            advance();
            advance();
            int depth = 1;
            while (!atEnd() && depth > 0) {
                if (peek() == '/' && peek(1) == '*') {
                    advance();
                    advance();
                    ++depth;
                } else if (peek() == '*' && peek(1) == '/') {
                    advance();
                    advance();
                    --depth;
                } else {
                    advance();
                }
            }
            if (depth > 0) throw CompileError(loc(), "unterminated block comment");
            continue;
        }
        break;
    }
}

static std::string tokenLexeme(Tok kind);

Token Lexer::make(Tok kind, SourceLoc l) {
    Token t;
    t.kind = kind;
    t.loc = l;
    t.file = file_;
    t.text = tokenLexeme(kind);
    return t;
}

// Source spelling of punctuation/operator tokens; identifiers and literals
// get their text from the lexer routines.
static std::string tokenLexeme(Tok kind) {
    switch (kind) {
    case Tok::LParen: return "(";
    case Tok::RParen: return ")";
    case Tok::LBrace: return "{";
    case Tok::RBrace: return "}";
    case Tok::LBracket: return "[";
    case Tok::RBracket: return "]";
    case Tok::Comma: return ",";
    case Tok::Semicolon: return ";";
    case Tok::Colon: return ":";
    case Tok::ColonColon: return "::";
    case Tok::ColonEq: return ":=";
    case Tok::Dot: return ".";
    case Tok::DotDot: return "..";
    case Tok::Plus: return "+";
    case Tok::Minus: return "-";
    case Tok::Star: return "*";
    case Tok::Slash: return "/";
    case Tok::Percent: return "%";
    case Tok::Amp: return "&";
    case Tok::Pipe: return "|";
    case Tok::Caret: return "^";
    case Tok::Tilde: return "~";
    case Tok::Bang: return "!";
    case Tok::Eq: return "=";
    case Tok::EqEq: return "==";
    case Tok::NotEq: return "!=";
    case Tok::Lt: return "<";
    case Tok::LtEq: return "<=";
    case Tok::Gt: return ">";
    case Tok::GtEq: return ">=";
    case Tok::Shl: return "<<";
    case Tok::Shr: return ">>";
    case Tok::ShlEq: return "<<=";
    case Tok::ShrEq: return ">>=";
    case Tok::AmpAmp: return "&&";
    case Tok::PipePipe: return "||";
    case Tok::AmpAmpEq: return "&&=";
    case Tok::PipePipeEq: return "||=";
    case Tok::PlusEq: return "+=";
    case Tok::MinusEq: return "-=";
    case Tok::StarEq: return "*=";
    case Tok::SlashEq: return "/=";
    case Tok::PercentEq: return "%=";
    case Tok::AmpEq: return "&=";
    case Tok::PipeEq: return "|=";
    case Tok::CaretEq: return "^=";
    case Tok::Arrow: return "->";
    case Tok::FatArrow: return "=>";
    case Tok::Backtick: return "`";
    case Tok::Question: return "?";
    case Tok::At: return "@";
    case Tok::Hash: return "#";
    default: return "";
    }
}

static bool isIdentStart(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool isIdentChar(char c) {
    return isIdentStart(c) || (c >= '0' && c <= '9');
}

static bool isDigit(char c) {
    return c >= '0' && c <= '9';
}

void Lexer::lexNumber(Token& token) {
    std::string raw;
    bool isFloat = false;

    auto readDigits = [&](auto pred) {
        while (!atEnd() && (pred(peek()) || peek() == '_')) {
            char c = advance();
            if (c != '_') raw.push_back(c);
        }
    };

    if (peek() == '0' && (peek(1) == 'x' || peek(1) == 'X')) {
        advance();
        advance();
        raw = "0x";
        readDigits([](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; });
        token.kind = Tok::IntLit;
        uint64_t bits = std::strtoull(raw.c_str(), nullptr, 16);
        token.intValue = static_cast<int64_t>(bits);
        // A magnitude past INT64_MAX only fits a u64 ("0xffffffffffffffff");
        // keeping it signed would make ">>" arithmetic and the value -1.
        token.intIsUnsigned = bits > static_cast<uint64_t>(INT64_MAX);
        token.text = raw;
        return;
    }
    if (peek() == '0' && (peek(1) == 'h' || peek(1) == 'H')) {
        // "0h3F800000": a float whose bit pattern is spelled in hex. Jai takes
        // the type from the context; with no context the width comes from the
        // pattern, so up to 32 bits is a float32 value and longer is float64.
        advance();
        advance();
        raw = "0h";
        readDigits([](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; });
        std::string digits = raw.substr(2);
        uint64_t bits = std::strtoull(digits.c_str(), nullptr, 16);
        double value = 0.0;
        if (digits.size() <= 8) {
            uint32_t bits32 = static_cast<uint32_t>(bits);
            float value32 = 0.0f;
            std::memcpy(&value32, &bits32, sizeof(value32));
            value = static_cast<double>(value32);
        } else {
            std::memcpy(&value, &bits, sizeof(value));
        }
        token.kind = Tok::FloatLit;
        token.floatValue = value;
        token.text = raw;
        return;
    }
    if (peek() == '0' && (peek(1) == 'b' || peek(1) == 'B')) {
        advance();
        advance();
        raw = "0b";
        readDigits([](char c) { return c == '0' || c == '1'; });
        token.kind = Tok::IntLit;
        {
            uint64_t bits = std::strtoull(raw.c_str() + 2, nullptr, 2);
            token.intValue = static_cast<int64_t>(bits);
            token.intIsUnsigned = bits > static_cast<uint64_t>(INT64_MAX);
        }
        token.text = raw;
        return;
    }
    if (peek() == '0' && (peek(1) == 'o' || peek(1) == 'O')) {
        advance();
        advance();
        raw = "0o";
        readDigits([](char c) { return c >= '0' && c <= '7'; });
        token.kind = Tok::IntLit;
        {
            uint64_t bits = std::strtoull(raw.c_str() + 2, nullptr, 8);
            token.intValue = static_cast<int64_t>(bits);
            token.intIsUnsigned = bits > static_cast<uint64_t>(INT64_MAX);
        }
        token.text = raw;
        return;
    }

    readDigits([](char c) { return isDigit(c); });

    // A dot starts a float only when it is not the '..' range operator.
    if (peek() == '.' && peek(1) != '.') {
        isFloat = true;
        raw.push_back(advance());
        readDigits([](char c) { return isDigit(c); });
    }
    if (peek() == 'e' || peek() == 'E') {
        isFloat = true;
        raw.push_back(advance());
        if (peek() == '+' || peek() == '-') raw.push_back(advance());
        readDigits([](char c) { return isDigit(c); });
    }

    token.text = raw;
    if (isFloat) {
        token.kind = Tok::FloatLit;
        token.floatValue = std::strtod(raw.c_str(), nullptr);
    } else {
        token.kind = Tok::IntLit;
        // Parse the full unsigned range: "9223372036854775808" is a valid u64
        // bit pattern, and strtoll would saturate it.
        uint64_t bits = std::strtoull(raw.c_str(), nullptr, 10);
        token.intValue = static_cast<int64_t>(bits);
        token.intIsUnsigned = bits > static_cast<uint64_t>(INT64_MAX);
    }
}

static void appendUtf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

void Lexer::lexString(Token& token) {
    SourceLoc start = loc();
    advance(); // opening quote
    size_t rawStart = pos_;
    std::string out;
    while (!atEnd()) {
        char c = advance();
        if (c == '"') {
            token.kind = Tok::StringLit;
            token.stringValue = out;
            token.text = out;
            token.rawString = src_.substr(rawStart, pos_ - rawStart - 1);
            return;
        }
        if (c == '\n') {
            throw CompileError(start, "unterminated string literal");
        }
        if (c != '\\') {
            out.push_back(c);
            continue;
        }
        if (atEnd()) break;
        char e = advance();
        switch (e) {
        case 'e': out.push_back('\x1b'); break;
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        case 'v': out.push_back('\v'); break;
        case 'f': out.push_back('\f'); break;
        case '"': out.push_back('"'); break;
        case '\\': out.push_back('\\'); break;
        // The formatting module marks an escaped percent with byte 31 so it
        // still knows the '%' is literal ("\%").
        case '%': out.push_back('\x1f'); break;
        case '0': out.push_back('\0'); break;
        case 'x': {
            std::string hex;
            for (int i = 0; i < 2 && isxdigit(static_cast<unsigned char>(peek())); ++i) {
                hex.push_back(advance());
            }
            if (hex.empty()) {
                out.append("\\x");
                break;
            }
            out.push_back(static_cast<char>(std::strtoul(hex.c_str(), nullptr, 16)));
            break;
        }
        case 'd': {
            std::string dec;
            for (int i = 0; i < 3 && isDigit(peek()); ++i) dec.push_back(advance());
            if (dec.empty()) {
                out.append("\\d");
                break;
            }
            out.push_back(static_cast<char>(std::strtoul(dec.c_str(), nullptr, 10)));
            break;
        }
        case 'u': {
            std::string hex;
            for (int i = 0; i < 4 && isxdigit(static_cast<unsigned char>(peek())); ++i) {
                hex.push_back(advance());
            }
            if (hex.size() != 4) {
                // Not a unicode escape: keep it (Windows path such as "\users").
                out.append("\\u");
                out.append(hex);
                break;
            }
            appendUtf8(out, static_cast<uint32_t>(std::strtoul(hex.c_str(), nullptr, 16)));
            break;
        }
        case 'U': {
            std::string hex;
            for (int i = 0; i < 8 && isxdigit(static_cast<unsigned char>(peek())); ++i) {
                hex.push_back(advance());
            }
            if (hex.size() != 8) {
                out.append("\\U");
                out.append(hex);
                break;
            }
            appendUtf8(out, static_cast<uint32_t>(std::strtoul(hex.c_str(), nullptr, 16)));
            break;
        }
        default:
            // Keep unknown escapes literally so Windows paths work in strings.
            out.push_back('\\');
            out.push_back(e);
            break;
        }
    }
    throw CompileError(start, "unterminated string literal");
}

void Lexer::lexHashString(Token& token, const std::string& delimiter, bool keepCr) {
    // Skip optional trailing spaces, then require a newline.
    while (peek() == ' ' || peek() == '\t' || peek() == '\r') advance();
    if (peek() != '\n') {
        throw CompileError(token.loc, "expected a newline after the #string delimiter");
    }
    advance();

    size_t contentStart = pos_;
    size_t cursor = pos_;
    std::string content;

    while (cursor <= src_.size()) {
        size_t lineStart = cursor;
        size_t lineEnd = src_.find('\n', lineStart);
        bool hasNewline = lineEnd != std::string::npos;
        size_t end = hasNewline ? lineEnd : src_.size();

        std::string lineText = src_.substr(lineStart, end - lineStart);
        if (!lineText.empty() && lineText.back() == '\r') lineText.pop_back();

        size_t b = lineText.find_first_not_of(" \t\r");
        size_t e = lineText.find_last_not_of(" \t\r");
        std::string trimmed = (b == std::string::npos) ? "" : lineText.substr(b, e - b + 1);

        // The closing delimiter ends the literal, and anything after it on the
        // same line belongs to the enclosing expression ("END, base_path)").
        bool isDelimiter = trimmed.compare(0, delimiter.size(), delimiter) == 0 &&
                           (trimmed.size() == delimiter.size() ||
                            !isIdentChar(trimmed[delimiter.size()]));

        if (isDelimiter) {
            content = src_.substr(contentStart, lineStart - contentStart);
            // Normalize CRLF sources so the literal uses plain '\n' newlines,
            // unless the "cr" flag was given.
            if (!keepCr && content.find('\r') != std::string::npos) {
                std::string normalized;
                normalized.reserve(content.size());
                for (char c : content) {
                    if (c != '\r') normalized.push_back(c);
                }
                content.swap(normalized);
            }

            size_t delimiterPos = lineStart + (b == std::string::npos ? 0 : b);
            // Recompute line/column up to the end of the delimiter token.
            size_t target = delimiterPos + delimiter.size();
            size_t scan = contentStart;
            int line = line_;
            int col = column_;
            while (scan < target) {
                if (src_[scan] == '\n') {
                    ++line;
                    col = 1;
                } else {
                    ++col;
                }
                ++scan;
            }
            line_ = line;
            column_ = col;
            pos_ = target;

            token.kind = Tok::StringLit;
            token.stringValue = content;
            token.text = content;
            token.isHashString = true;
            return;
        }

        if (!hasNewline) break;
        cursor = lineEnd + 1;
    }

    throw CompileError(token.loc, "unterminated #string literal");
}

void Lexer::lexDirective(Token& token) {
    advance(); // '#'
    // Jai allows whitespace between '#' and the directive name ("# import").
    while (peek() == ' ' || peek() == '\t') advance();
    if (!isIdentStart(peek())) {
        token.kind = Tok::Hash;
        token.text = "#";
        return;
    }
    std::string name;
    while (isIdentChar(peek())) name.push_back(advance());

    token.kind = Tok::Directive;
    token.text = name;

    if (name == "string") {
        // Between "#string" and the terminator name Jai allows blanks, line
        // ends, nested comments, and comma-separated flags (",cr", ",\%").
        auto skipGap = [&]() {
            for (;;) {
                char c = peek();
                if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                    advance();
                    continue;
                }
                if (c == '/' && peek(1) == '/') {
                    while (!atEnd() && peek() != '\n') advance();
                    continue;
                }
                if (c == '/' && peek(1) == '*') {
                    advance();
                    advance();
                    int depth = 1;
                    while (!atEnd() && depth > 0) {
                        if (peek() == '/' && peek(1) == '*') {
                            advance();
                            advance();
                            ++depth;
                        } else if (peek() == '*' && peek(1) == '/') {
                            advance();
                            advance();
                            --depth;
                        } else {
                            advance();
                        }
                    }
                    continue;
                }
                break;
            }
        };
        bool keepCr = false;
        skipGap();
        while (peek() == ',') {
            advance();
            skipGap();
            if (peek() == '\\') {
                advance();
                if (!atEnd()) advance(); // "\%" escapes the percent sign
            } else {
                std::string flag;
                while (isIdentChar(peek())) flag.push_back(advance());
                if (flag == "cr") keepCr = true;
            }
            skipGap();
        }
        if (!isIdentStart(peek())) {
            throw CompileError(token.loc, "expected an identifier delimiter after #string");
        }
        std::string delimiter;
        while (isIdentChar(peek())) delimiter.push_back(advance());
        lexHashString(token, delimiter, keepCr);
    }
}

std::vector<Token> Lexer::tokenize() {
    std::vector<Token> tokens;

    for (;;) {
        skipTrivia();
        SourceLoc start = loc();
        if (atEnd()) {
            tokens.push_back(make(Tok::End, start));
            break;
        }

        char c = peek();

        if (c == '#') {
            Token t = make(Tok::Hash, start);
            lexDirective(t);
            tokens.push_back(t);
            continue;
        }

        if (c == '"') {
            Token t = make(Tok::StringLit, start);
            lexString(t);
            tokens.push_back(t);
            continue;
        }

        if (isDigit(c)) {
            Token t = make(Tok::IntLit, start);
            lexNumber(t);
            tokens.push_back(t);
            continue;
        }

        if (c == '.' && isDigit(peek(1))) {
            // A leading dot followed by digits is a float literal, e.g. ".35".
            Token t = make(Tok::FloatLit, start);
            std::string raw;
            raw.push_back(advance()); // '.'
            while (!atEnd() && (isDigit(peek()) || peek() == '_')) {
                char d = advance();
                if (d != '_') raw.push_back(d);
            }
            if (peek() == 'e' || peek() == 'E') {
                raw.push_back(advance());
                if (peek() == '+' || peek() == '-') raw.push_back(advance());
                while (!atEnd() && isDigit(peek())) raw.push_back(advance());
            }
            t.text = raw;
            t.floatValue = std::strtod(raw.c_str(), nullptr);
            tokens.push_back(t);
            continue;
        }

        if (c == '\\' && (peek(1) == ' ' || peek(1) == '\t' || peek(1) == '\r' ||
                          peek(1) == '\n')) {
            // A backslash followed by whitespace is a line/word continuation.
            advance();
            continue;
        }

        if (isIdentStart(c) || (c == '$' && (isIdentStart(peek(1)) || peek(1) == '$'))) {
            std::string name;
            while (peek() == '$') name.push_back(advance());
            for (;;) {
                if (isIdentChar(peek())) {
                    name.push_back(advance());
                    continue;
                }
                // "na\\ me" continues the identifier, skipping the whitespace.
                if (peek() == '\\' && (peek(1) == ' ' || peek(1) == '\t' ||
                                       peek(1) == '\r' || peek(1) == '\n')) {
                    advance();
                    while (peek() == ' ' || peek() == '\t' || peek() == '\r' ||
                           peek() == '\n') {
                        advance();
                    }
                    continue;
                }
                break;
            }
            Token t = make(Tok::Identifier, start);
            t.text = name;
            tokens.push_back(t);
            continue;
        }

        // Three-character operators first.
        auto matches = [&](const char* s) {
            size_t n = std::strlen(s);
            if (pos_ + n > src_.size()) return false;
            return src_.compare(pos_, n, s) == 0;
        };

        struct Op3 { const char* text; Tok kind; };
        static const Op3 ops3[] = {
            {"<<<", Tok::Shl3}, {">>>", Tok::Shr3},
            {"<<=", Tok::ShlEq}, {">>=", Tok::ShrEq},
            {"&&=", Tok::AmpAmpEq}, {"||=", Tok::PipePipeEq},
        };
        bool matched = false;
        for (const auto& op : ops3) {
            if (matches(op.text)) {
                for (int i = 0; i < 3; ++i) advance();
                tokens.push_back(make(op.kind, start));
                matched = true;
                break;
            }
        }
        if (matched) continue;

        struct Op2 { const char* text; Tok kind; };
        static const Op2 ops2[] = {
            {"::", Tok::ColonColon}, {":=", Tok::ColonEq}, {"->", Tok::Arrow},
            {"=>", Tok::FatArrow}, {"..", Tok::DotDot}, {"==", Tok::EqEq},
            {"!=", Tok::NotEq}, {"<=", Tok::LtEq}, {">=", Tok::GtEq},
            {"&&", Tok::AmpAmp}, {"||", Tok::PipePipe}, {"<<", Tok::Shl},
            {">>", Tok::Shr}, {"+=", Tok::PlusEq}, {"-=", Tok::MinusEq},
            {"*=", Tok::StarEq}, {"/=", Tok::SlashEq}, {"%=", Tok::PercentEq},
            {"&=", Tok::AmpEq}, {"|=", Tok::PipeEq}, {"^=", Tok::CaretEq},
        };
        for (const auto& op : ops2) {
            if (matches(op.text)) {
                advance();
                advance();
                tokens.push_back(make(op.kind, start));
                matched = true;
                break;
            }
        }
        if (matched) continue;

        Tok kind;
        switch (c) {
        case '(': kind = Tok::LParen; break;
        case ')': kind = Tok::RParen; break;
        case '{': kind = Tok::LBrace; break;
        case '}': kind = Tok::RBrace; break;
        case '[': kind = Tok::LBracket; break;
        case ']': kind = Tok::RBracket; break;
        case ',': kind = Tok::Comma; break;
        case ';': kind = Tok::Semicolon; break;
        case ':': kind = Tok::Colon; break;
        case '.': kind = Tok::Dot; break;
        case '+': kind = Tok::Plus; break;
        case '-': kind = Tok::Minus; break;
        case '*': kind = Tok::Star; break;
        case '/': kind = Tok::Slash; break;
        case '%': kind = Tok::Percent; break;
        case '&': kind = Tok::Amp; break;
        case '|': kind = Tok::Pipe; break;
        case '^': kind = Tok::Caret; break;
        case '~': kind = Tok::Tilde; break;
        case '!': kind = Tok::Bang; break;
        case '=': kind = Tok::Eq; break;
        case '<': kind = Tok::Lt; break;
        case '>': kind = Tok::Gt; break;
        case '`': kind = Tok::Backtick; break;
        case '?': kind = Tok::Question; break;
        case '@': kind = Tok::At; break;
        default:
            throw CompileError(start, std::string("unexpected character '") + c + "'");
        }
        advance();
        tokens.push_back(make(kind, start));
    }

    return tokens;
}

} // namespace dai
