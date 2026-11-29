#include "parser.h"

#include "ast_clone.h"
#include "lexer.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <unordered_set>

namespace dai {

namespace {

// Synthesized names (anonymous structs, lambdas) live in the same global type
// namespace as every named declaration, so they must be unique across all
// files of a compilation, not just within one parsed file.
std::string uniqueSyntheticName(const char* prefix) {
    static int counter = 0;
    return std::string(prefix) + std::to_string(counter++);
}

bool isBuiltinTypeName(const std::string& name) {
    static const std::unordered_set<std::string> names = {
        "void", "bool", "s8", "s16", "s32", "s64", "s128",
        "u8", "u16", "u32", "u64", "u128",
        "float32", "float64", "float", "int", "string", "Any", "Type", "Code",
        // Newer Jai builds expose the code type as "Code_Struct".
        "Code_Struct",
    };
    return names.count(name) != 0;
}

// True when a struct-body "#if" condition names one of the template's
// parameters, which makes the guarded member depend on the instantiation.
bool exprMentionsParam(const Expr* e, const std::vector<Param>& params) {
    if (!e || params.empty()) return false;
    auto matches = [&](const std::string& name) {
        for (auto& param : params) {
            std::string plain = param.name;
            if (!plain.empty() && plain[0] == '$') plain.erase(0, 1);
            if (plain == name) return true;
        }
        return false;
    };
    if (auto* ident = dynamic_cast<const IdentExpr*>(e)) return matches(ident->name);
    if (auto* member = dynamic_cast<const MemberExpr*>(e)) {
        return exprMentionsParam(member->base.get(), params);
    }
    if (auto* unary = dynamic_cast<const UnaryExpr*>(e)) {
        return exprMentionsParam(unary->operand.get(), params);
    }
    if (auto* binary = dynamic_cast<const BinaryExpr*>(e)) {
        return exprMentionsParam(binary->lhs.get(), params) ||
               exprMentionsParam(binary->rhs.get(), params);
    }
    if (auto* call = dynamic_cast<const CallExpr*>(e)) {
        if (exprMentionsParam(call->callee.get(), params)) return true;
        for (auto& arg : call->args) {
            if (exprMentionsParam(arg.get(), params)) return true;
        }
        return false;
    }
    if (auto* index = dynamic_cast<const IndexExpr*>(e)) {
        return exprMentionsParam(index->base.get(), params) ||
               exprMentionsParam(index->index.get(), params);
    }
    if (auto* castExpr = dynamic_cast<const CastExpr*>(e)) {
        return exprMentionsParam(castExpr->value.get(), params);
    }
    if (auto* ifx = dynamic_cast<const IfxExpr*>(e)) {
        return exprMentionsParam(ifx->cond.get(), params) ||
               exprMentionsParam(ifx->thenExpr.get(), params) ||
               exprMentionsParam(ifx->elseExpr.get(), params);
    }
    return false;
}

bool isOverloadableOperator(Tok kind) {
    switch (kind) {
    case Tok::Plus:
    case Tok::Minus:
    case Tok::Star:
    case Tok::Slash:
    case Tok::Percent:
    case Tok::Amp:
    case Tok::Pipe:
    case Tok::Caret:
    case Tok::Shl:
    case Tok::Shr:
    case Tok::EqEq:
    case Tok::NotEq:
    case Tok::Lt:
    case Tok::LtEq:
    case Tok::Gt:
    case Tok::GtEq:
    case Tok::Bang:
    case Tok::Tilde:
    case Tok::PlusEq:
    case Tok::MinusEq:
    case Tok::StarEq:
    case Tok::SlashEq:
    case Tok::PercentEq:
    case Tok::AmpEq:
    case Tok::PipeEq:
    case Tok::CaretEq:
    case Tok::ShlEq:
    case Tok::ShrEq:
        return true;
    default:
        return false;
    }
}

std::string operatorSymbol(Tok kind) {
    switch (kind) {
    case Tok::Plus: return "+";
    case Tok::Minus: return "-";
    case Tok::Star: return "*";
    case Tok::Slash: return "/";
    case Tok::Percent: return "%";
    case Tok::Amp: return "&";
    case Tok::Pipe: return "|";
    case Tok::Caret: return "^";
    case Tok::Shl: return "<<";
    case Tok::Shr: return ">>";
    case Tok::EqEq: return "==";
    case Tok::NotEq: return "!=";
    case Tok::Lt: return "<";
    case Tok::LtEq: return "<=";
    case Tok::Gt: return ">";
    case Tok::GtEq: return ">=";
    case Tok::Bang: return "!";
    case Tok::Tilde: return "~";
    case Tok::PlusEq: return "+=";
    case Tok::MinusEq: return "-=";
    case Tok::StarEq: return "*=";
    case Tok::SlashEq: return "/=";
    case Tok::PercentEq: return "%=";
    case Tok::AmpEq: return "&=";
    case Tok::PipeEq: return "|=";
    case Tok::CaretEq: return "^=";
    case Tok::ShlEq: return "<<=";
    case Tok::ShrEq: return ">>=";
    case Tok::IndexRead: return "[]";
    case Tok::IndexWrite: return "[]=";
    case Tok::IndexPtrOp: return "*[]";
    default: return "?";
    }
}

bool isAssignmentOp(Tok kind) {
    switch (kind) {
    case Tok::Eq:
    case Tok::PlusEq:
    case Tok::MinusEq:
    case Tok::StarEq:
    case Tok::SlashEq:
    case Tok::PercentEq:
    case Tok::AmpEq:
    case Tok::PipeEq:
    case Tok::AmpAmpEq:
    case Tok::PipePipeEq:
    case Tok::CaretEq:
    case Tok::ShlEq:
    case Tok::ShrEq:
        return true;
    default:
        return false;
    }
}

TypeExprPtr cloneTypeExpr(const TypeExpr* t) {
    if (!t) return nullptr;
    auto r = std::make_unique<TypeExpr>();
    r->kind = t->kind;
    r->loc = t->loc;
    r->name = t->name;
    r->isThisType = t->isThisType;
    r->isContextType = t->isContextType;
    r->arraySize = t->arraySize;
    r->arraySizeName = t->arraySizeName;
    r->arraySizeExpr = t->arraySizeExpr;
    r->runExpr = t->runExpr;
    r->elem = cloneTypeExpr(t->elem.get());
    for (auto& p : t->procParams) r->procParams.push_back(cloneTypeExpr(p.get()));
    r->procParamDefaults = t->procParamDefaults;
    for (auto& p : t->procReturns) r->procReturns.push_back(cloneTypeExpr(p.get()));
    r->args = t->args;
    r->explicitArgs = t->explicitArgs;
    r->memberName = t->memberName;
    return r;
}

} // namespace

Parser::Parser(std::vector<Token> tokens, std::string file)
    : tokens_(std::move(tokens)), file_(std::move(file)) {
    // One module can be imported through paths that differ only in the drive
    // letter's case or in slash direction; a single spelling keeps duplicate
    // declarations comparable.
    for (char& c : file_) {
        if (c == '/') c = '\\';
    }
    if (file_.size() >= 2 && file_[1] == ':') {
        file_[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(file_[0])));
    }
    // The platform tags are compile-time constants, so a "#if OS == .WINDOWS"
    // inside a struct body selects the same branch the top-level ones do.
#ifdef _WIN32
    simpleConsts_["OS"] = 2;
    simpleConsts_["BUILD_OS"] = 2;
#elif defined(__APPLE__)
    simpleConsts_["OS"] = 6;
    simpleConsts_["BUILD_OS"] = 6;
#else
    simpleConsts_["OS"] = 3;
    simpleConsts_["BUILD_OS"] = 3;
#endif
#if defined(_M_ARM64) || defined(__aarch64__)
    simpleConsts_["CPU"] = 4;
    simpleConsts_["BUILD_CPU"] = 4;
#else
    simpleConsts_["CPU"] = 3;
    simpleConsts_["BUILD_CPU"] = 3;
#endif
}

std::shared_ptr<CodeFragment> Parser::makeCodeFragment() {
    auto fragment = std::make_shared<CodeFragment>();
    fragment->file = file_;
    return fragment;
}

const Token& Parser::peek(int offset) const {
    size_t p = pos_ + static_cast<size_t>(offset);
    if (p >= tokens_.size()) return tokens_.back();
    return tokens_[p];
}

const Token& Parser::previous() const {
    return tokens_[pos_ == 0 ? 0 : pos_ - 1];
}

bool Parser::check(Tok kind) const {
    return peek().kind == kind;
}

bool Parser::checkIdent(const char* text) const {
    return peek().kind == Tok::Identifier && peek().text == text;
}

bool Parser::match(Tok kind) {
    if (!check(kind)) return false;
    ++pos_;
    return true;
}

bool Parser::matchIdent(const char* text) {
    if (!checkIdent(text)) return false;
    ++pos_;
    return true;
}

const Token& Parser::advance() {
    const Token& t = peek();
    if (pos_ + 1 < tokens_.size()) ++pos_;
    return t;
}

const Token& Parser::expect(Tok kind, const char* what) {
    if (!check(kind)) {
        error(peek(), std::string("expected ") + what + ", got " + tokenKindName(peek().kind));
    }
    return advance();
}

const Token& Parser::expectIdent(const char* what) {
    if (!check(Tok::Identifier)) {
        error(peek(), std::string("expected ") + what + ", got " + tokenKindName(peek().kind));
    }
    return advance();
}

void Parser::error(const Token& at, const std::string& message) {
    // Include the file being parsed: imported modules and "#load"ed files are
    // parsed with their own Parser, so the caller's file name is not enough.
    throw CompileError(file_, at.loc, message);
}

bool Parser::atEnd() const {
    return check(Tok::End);
}

int Parser::findMatching(int index, Tok open, Tok close) const {
    if (index < 0 || static_cast<size_t>(index) >= tokens_.size()) return -1;
    if (tokens_[index].kind != open) return -1;
    int depth = 1;
    for (size_t i = static_cast<size_t>(index) + 1; i < tokens_.size(); ++i) {
        if (tokens_[i].kind == open) ++depth;
        else if (tokens_[i].kind == close) {
            --depth;
            if (depth == 0) return static_cast<int>(i);
        }
    }
    return -1;
}

bool Parser::looksLikeProcDecl() const {
    int i = static_cast<int>(pos_);
    if (tokens_[i].kind == Tok::Identifier &&
        (tokens_[i].text == "inline" || tokens_[i].text == "no_inline")) {
        ++i;
    }
    if (tokens_[i].kind != Tok::LParen) return false;
    int close = findMatching(i, Tok::LParen, Tok::RParen);
    if (close < 0) return false;
    int after = close + 1;
    if (static_cast<size_t>(after) >= tokens_.size()) return false;
    Tok k = tokens_[after].kind;
    if (k != Tok::Arrow && k != Tok::FatArrow && k != Tok::LBrace && k != Tok::Directive) {
        return false;
    }
    // Reject grouped expressions like "if <<(p + i) { ... }": every segment
    // inside the parentheses must look like "name", "name: Type" or
    // "name := default".
    int cursor = i + 1;
    while (cursor < close) {
        // Parameter modifiers: "#discard", "#c_varargs", "using" and "..".
        while (cursor < close) {
            Tok m = tokens_[cursor].kind;
            if (m == Tok::Directive) {
                ++cursor;
                // "#code,null": a modifier with an argument.
                if (cursor < close && tokens_[cursor].kind == Tok::Comma &&
                    cursor + 1 < close && tokens_[cursor + 1].kind == Tok::Identifier) {
                    cursor += 2;
                }
                continue;
            }
            if (m == Tok::DotDot) {
                ++cursor;
                continue;
            }
            if (m == Tok::Identifier && tokens_[cursor].text == "using" &&
                cursor + 1 < close && tokens_[cursor + 1].kind == Tok::Identifier) {
                ++cursor; // "using name: T": the name follows as usual
                continue;
            }
            if (m == Tok::Identifier && tokens_[cursor].text == "using" &&
                cursor + 2 < close && tokens_[cursor + 1].kind == Tok::Comma) {
                // "using,only(...) name: T": skip the field filter.
                cursor += 3; // using , only|except
                if (cursor < close && tokens_[cursor].kind == Tok::LParen) {
                    int depth = 0;
                    while (cursor < close) {
                        Tok t = tokens_[cursor].kind;
                        if (t == Tok::LParen) {
                            ++depth;
                        } else if (t == Tok::RParen) {
                            --depth;
                            if (depth == 0) {
                                ++cursor;
                                break;
                            }
                        }
                        ++cursor;
                    }
                }
                continue;
            }
            break;
        }
        if (cursor >= close) break;
        if (tokens_[cursor].kind != Tok::Identifier) return false;
        ++cursor;
        if (cursor < close) {
            Tok second = tokens_[cursor].kind;
            if (second == Tok::Colon || second == Tok::ColonEq ||
                second == Tok::Eq) {
                ++cursor;
                int depth = 0;
                while (cursor < close) {
                    Tok t = tokens_[cursor].kind;
                    if (t == Tok::LParen || t == Tok::LBracket || t == Tok::LBrace) {
                        ++depth;
                    } else if (t == Tok::RParen || t == Tok::RBracket ||
                               t == Tok::RBrace) {
                        if (depth == 0) break;
                        --depth;
                    } else if (depth == 0 && t == Tok::Comma) {
                        break;
                    }
                    ++cursor;
                }
            } else if (second == Tok::Comma) {
                // untyped parameter
            } else {
                return false;
            }
        }
        if (cursor < close) {
            if (tokens_[cursor].kind != Tok::Comma) return false;
            ++cursor;
        }
    }
    return true;
}

bool Parser::looksLikeDeclStart() const {
    if (!check(Tok::Identifier)) return false;
    int i = static_cast<int>(pos_) + 1;
    while (tokens_[i].kind == Tok::Comma &&
           (tokens_[i + 1].kind == Tok::Identifier ||
            (tokens_[i + 1].kind == Tok::Backtick &&
             tokens_[i + 2].kind == Tok::Identifier))) {
        i += tokens_[i + 1].kind == Tok::Backtick ? 3 : 2;
    }
    Tok k = tokens_[i].kind;
    return k == Tok::Colon || k == Tok::ColonEq;
}

// "if expr == { case ... }" has a brace-block after "==" instead of a value.
bool Parser::ifCaseAhead() const {
    int depth = 0;
    for (size_t i = pos_; i < tokens_.size(); ++i) {
        Tok k = tokens_[i].kind;
        if (depth == 0 && k == Tok::EqEq && i + 1 < tokens_.size() &&
            tokens_[i + 1].kind == Tok::LBrace) {
            return true;
        }
        if (k == Tok::LParen || k == Tok::LBracket) ++depth;
        else if (k == Tok::RParen || k == Tok::RBracket) --depth;
        else if (depth == 0 && (k == Tok::Semicolon || k == Tok::LBrace ||
                                k == Tok::RBrace || k == Tok::End)) {
            return false;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Types
// ---------------------------------------------------------------------------

TypeExprPtr Parser::parseType() {
    SourceLoc loc = peek().loc;

    if (match(Tok::DotDot)) {
        auto t = std::make_unique<TypeExpr>();
        t->kind = TypeExpr::Kind::Variadic;
        t->loc = loc;
        t->elem = parseType();
        return t;
    }

    if (match(Tok::Star)) {
        auto t = std::make_unique<TypeExpr>();
        t->kind = TypeExpr::Kind::Pointer;
        t->loc = loc;
        t->elem = parseType();
        return t;
    }

    if (match(Tok::LBracket)) {
        if (match(Tok::RBracket)) {
            auto t = std::make_unique<TypeExpr>();
            t->kind = TypeExpr::Kind::Slice;
            t->loc = loc;
            t->elem = parseType();
            return t;
        }
        if (match(Tok::DotDot)) {
            expect(Tok::RBracket, "']'");
            auto t = std::make_unique<TypeExpr>();
            t->kind = TypeExpr::Kind::DynArray;
            t->loc = loc;
            t->elem = parseType();
            return t;
        }
        auto t = std::make_unique<TypeExpr>();
        t->kind = TypeExpr::Kind::Array;
        t->loc = loc;
        if (check(Tok::IntLit) && peek(1).kind == Tok::RBracket) {
            t->arraySize = advance().intValue;
        } else if (check(Tok::Identifier) && peek(1).kind == Tok::RBracket) {
            t->arraySizeName = advance().text;
        } else if (check(Tok::IntLit) || check(Tok::Identifier) || check(Tok::LParen) ||
                   check(Tok::Directive)) {
            // A compile-time expression, e.g. "[N * N]", "[size_of(T)]",
            // "[152 - size_of(NSObject)]" or "[#run enum_highest_value(E) + 1]".
            t->arraySizeExpr = parseExpr();
        } else {
            error(peek(), "expected an array size");
        }
        expect(Tok::RBracket, "']'");
        t->elem = parseType();
        return t;
    }

    if (match(Tok::LParen)) {
        auto t = std::make_unique<TypeExpr>();
        t->kind = TypeExpr::Kind::Proc;
        t->loc = loc;
        while (!check(Tok::RParen)) {
            // A procedure type may name its parameters: "(x: int) -> int".
            bool inferredFromDefault = false;
            std::shared_ptr<Expr> defaultValue;
            if (check(Tok::Identifier) &&
                (peek(1).kind == Tok::Colon || peek(1).kind == Tok::ColonEq)) {
                advance(); // name
                bool inferred = check(Tok::ColonEq);
                advance(); // ':' or ':='
                if (inferred) {
                    // "(enable_blend := false)": the type comes from the default.
                    ExprPtr def = parseExpr();
                    auto te = std::make_unique<TypeExpr>();
                    te->kind = TypeExpr::Kind::Named;
                    te->loc = loc;
                    if (dynamic_cast<BoolLitExpr*>(def.get())) te->name = "bool";
                    else if (dynamic_cast<FloatLitExpr*>(def.get())) te->name = "float64";
                    else if (dynamic_cast<StringLitExpr*>(def.get())) te->name = "string";
                    else if (dynamic_cast<IntLitExpr*>(def.get())) te->name = "s64";
                    else if (auto* lit = dynamic_cast<StructLitExpr*>(def.get());
                             lit && !lit->typeName.empty())
                        te->name = lit->typeName;
                    else te->name = "Any";
                    t->procParams.push_back(std::move(te));
                    defaultValue = std::shared_ptr<Expr>(def.release());
                    inferredFromDefault = true;
                }
            }
            if (!inferredFromDefault) {
                t->procParams.push_back(parseType());
                // A procedure type may carry parameter defaults: "(flags: T = .NONE)".
                if (match(Tok::Eq)) defaultValue = std::shared_ptr<Expr>(parseExpr().release());
            }
            // Keep the defaults aligned with the parameter list so that calls
            // through a procedure value can supply the omitted trailing ones.
            t->procParamDefaults.resize(t->procParams.size());
            t->procParamDefaults.back() = std::move(defaultValue);
            if (!match(Tok::Comma)) break;
        }
        expect(Tok::RParen, "')'");
        if (match(Tok::Arrow)) {
            // Fallible named returns ("-> (results: [] string, count: int)").
            auto parseReturnType = [&]() -> bool {
                bool named = false;
                if (check(Tok::Identifier) &&
                    (peek(1).kind == Tok::Colon || peek(1).kind == Tok::ColonEq)) {
                    named = true;
                    advance(); // name
                    bool hasDefault = check(Tok::ColonEq);
                    advance(); // ':' or ':='
                    if (hasDefault) {
                        parseExpr();
                        return named;
                    }
                }
                t->procReturns.push_back(parseType());
                return named;
            };
            if (match(Tok::LParen)) {
                while (!check(Tok::RParen)) {
                    parseReturnType();
                    if (!match(Tok::Comma)) break;
                }
                expect(Tok::RParen, "')'");
            } else {
                bool named = parseReturnType();
                // "(...) -> A, B" lists several return types. A following
                // struct field (", name: type") is not one of them, unless the
                // list itself is written with names ("-> x: int, y: int").
                while (check(Tok::Comma) &&
                       (named || !(peek(1).kind == Tok::Identifier &&
                                   (peek(2).kind == Tok::Colon ||
                                    peek(2).kind == Tok::ColonEq)))) {
                    advance(); // ','
                    parseReturnType();
                }
            }
        }
        // Call-convention notes such as "(s32, *u8) #c_call" attach to the
        // procedure type: a value of the type is a C function pointer, so
        // calls through it follow the C ABI.
        while (check(Tok::Directive) &&
               (peek().text == "c_call" || peek().text == "cdecl" || peek().text == "stdcall")) {
            if (peek().text == "c_call") t->procCCall = true;
            advance();
        }
        return t;
    }

    return parseTypePrimary();
}

TypeExprPtr Parser::parseTypePrimary() {
    if (check(Tok::Directive) && peek().text == "Context") {
        // "#Context" is the type of the current context struct.
        SourceLoc loc = advance().loc;
        auto t = std::make_unique<TypeExpr>();
        t->kind = TypeExpr::Kind::Named;
        t->loc = loc;
        t->name = "Context";
        t->isContextType = true;
        return t;
    }
    if (check(Tok::Identifier) && peek().text == "type_of" && peek(1).kind == Tok::LParen) {
        // "type_of(expr)" used in type position: "y: type_of(x);"
        SourceLoc loc = advance().loc;
        expect(Tok::LParen, "'('");
        auto t = std::make_unique<TypeExpr>();
        t->kind = TypeExpr::Kind::Named;
        t->loc = loc;
        t->name = "__type_of";
        t->args.push_back(std::shared_ptr<Expr>(parseExpr().release()));
        expect(Tok::RParen, "')'");
        // "type_of(value).Which" names a type member of the reflected struct.
        if (check(Tok::Dot) && peek(1).kind == Tok::Identifier) {
            advance();
            t->memberName = expectIdent("a type member").text;
        }
        return t;
    }
    if (check(Tok::Identifier) && (peek().text == "struct" || peek().text == "union") &&
        currentProgram_) {
        // An anonymous struct/union used directly as a type:
        // "state : struct { a, b: int; };" or "x: struct #no_padding { ... };".
        int look = 1;
        while (peek(look).kind == Tok::Directive) ++look;
        if (peek(look).kind == Tok::LBrace) {
            bool isUnion = peek().text == "union";
            SourceLoc loc = peek().loc;
            Token fake;
            fake.kind = Tok::Identifier;
            fake.loc = loc;
            fake.text = uniqueSyntheticName("__anonymous_");
            parseStruct(*currentProgram_, fake, isUnion);
            auto t = std::make_unique<TypeExpr>();
            t->kind = TypeExpr::Kind::Named;
            t->loc = loc;
            t->name = fake.text;
            return t;
        }
    }
    if (check(Tok::Identifier) && (peek().text == "enum" || peek().text == "enum_flags") &&
        currentProgram_) {
        // "enum { A; B; }" or "enum s32 { A; B; }" used directly as a type.
        size_t scan = pos_ + 1;
        while (scan < tokens_.size() &&
               (tokens_[scan].kind == Tok::Identifier || tokens_[scan].kind == Tok::Dot)) {
            ++scan;
        }
        if (scan < tokens_.size() && tokens_[scan].kind == Tok::LBrace) {
            SourceLoc loc = peek().loc;
            Token fake;
            fake.kind = Tok::Identifier;
            fake.loc = loc;
            fake.text = uniqueSyntheticName("__anonymous_");
            parseEnum(*currentProgram_, fake);
            auto t = std::make_unique<TypeExpr>();
            t->kind = TypeExpr::Kind::Named;
            t->loc = loc;
            t->name = fake.text;
            return t;
        }
    }
    if (check(Tok::Directive)) {
        const Token& d = advance();
        if (d.text == "this") {
            auto t = std::make_unique<TypeExpr>();
            t->kind = TypeExpr::Kind::Named;
            t->loc = d.loc;
            t->name = structName_.empty() ? "void" : structName_;
            t->isThisType = true;
            return t;
        }
        // "#type T" in type position is just T (e.g. "size_of(#type [M][M] s8)").
        // "#type,distinct u32" and friends only affect assignability.
        if (d.text == "type") {
            if (match(Tok::Comma)) {
                while (check(Tok::Identifier)) {
                    advance();
                    if (!match(Tok::Comma)) break;
                }
            }
            return parseType();
        }
        // "#run proc(...)" in type position computes the type at compile time
        // ("lanes: [N] #run lane_bits(T)").
        if (d.text == "run") {
            auto t = std::make_unique<TypeExpr>();
            t->kind = TypeExpr::Kind::Run;
            t->loc = d.loc;
            t->runExpr = parseExpr();
            return t;
        }
        error(d, "unsupported type directive '#" + d.text + "'");
    }
    const Token& name = expectIdent("a type name");
    auto t = std::make_unique<TypeExpr>();
    t->kind = TypeExpr::Kind::Named;
    t->loc = name.loc;
    t->name = name.text;
    // "EnumType.loose" (and other members of a type, including a member of a
    // nested type such as "Outer.Inner.loose") in type position.
    while (check(Tok::Dot) && peek(1).kind == Tok::Identifier) {
        advance(); // '.'
        const Token& member = expectIdent("a type member");
        t->name = t->name + "." + member.text;
    }
    if (match(Tok::LParen)) {
        // Polymorphic type use, e.g. "Vec(float, 3)" or "Node(int)".
        t->explicitArgs = true;
        while (!check(Tok::RParen) && !atEnd()) {
            t->args.push_back(std::shared_ptr<Expr>(parseTypeArg().release()));
            if (!match(Tok::Comma)) break;
        }
        expect(Tok::RParen, "')'");
    }
    // "Variant(s64, string).Which": a type nested in one instantiation.
    if (check(Tok::Dot) && peek(1).kind == Tok::Identifier) {
        advance(); // '.'
        t->memberName = expectIdent("a type member").text;
    }
    // "$T/interface Matchable", "$T/Sparse_Array" and "$T/.[A, B]": the trailing
    // constraint restricts which types may be substituted.
    if (match(Tok::Slash)) {
        if (checkIdent("interface")) advance();
        if (check(Tok::Dot) && peek(1).kind == Tok::LBracket) {
            // An explicit list of allowed types.
            advance(); // '.'
            advance(); // '['
            while (!check(Tok::RBracket) && !atEnd()) {
                std::string allowed;
                if (check(Tok::Identifier)) {
                    allowed = advance().text;
                    while (check(Tok::Dot) && peek(1).kind == Tok::Identifier) {
                        advance();
                        allowed += "." + expectIdent("a type name").text;
                    }
                }
                if (!allowed.empty()) t->allowedTypeNames.push_back(allowed);
                if (!match(Tok::Comma)) break;
            }
            expect(Tok::RBracket, "']'");
        } else if (check(Tok::Identifier)) {
            t->interfaceName = advance().text;
        }
    }
    return t;
}

// One argument of a polymorphic type use. Type-looking arguments become a
// TypeOfExpr wrapping the parsed type; everything else is a value expression
// (integer sizes and so on).
ExprPtr Parser::parseTypeArg() {
    bool typeLike = false;
    if (check(Tok::Star) || check(Tok::LBracket)) {
        typeLike = true;
    } else if (check(Tok::Directive) && peek().text == "this") {
        // "SomeTrait(#this, ...)": the enclosing struct's own type.
        typeLike = true;
    } else if (check(Tok::Identifier)) {
        if ((peek().text == "struct" || peek().text == "union" || peek().text == "enum") &&
            peek(1).kind == Tok::LBrace) {
            typeLike = true;
        } else {
            Tok next = peek(1).kind;
            typeLike = next == Tok::Comma || next == Tok::RParen || next == Tok::LParen ||
                       next == Tok::Dot;
        }
    }
    if (typeLike) {
        auto toe = std::make_unique<TypeOfExpr>();
        toe->loc = peek().loc;
        toe->typeTarget = parseType();
        return toe;
    }
    return parseExpr();
}

// ---------------------------------------------------------------------------
// Declarations
// ---------------------------------------------------------------------------

// "#import" paths may be relative ("./x.jai", "../x.jai") or absolute, and on
// Windows may use backslashes. The raw token text is used so path separators
// survive string-escape processing; doubled backslashes and \" are unescaped.
static std::string importPathText(const Token& token) {
    if (token.rawString.empty()) return token.stringValue;
    std::string out;
    for (size_t i = 0; i < token.rawString.size(); ++i) {
        char c = token.rawString[i];
        if (c == '\\' && i + 1 < token.rawString.size()) {
            char next = token.rawString[i + 1];
            if (next == '\\' || next == '"') {
                out.push_back(next);
                ++i;
                continue;
            }
            out.push_back('\\');
            continue;
        }
        out.push_back(c);
    }
    return out;
}

void Parser::parseImport(Program& program) {
    advance(); // 'import'
    // Flags such as "#import,dir "path"" select how the module is found.
    bool fromString = false;
    bool importDir = false;
    if (match(Tok::Comma)) {
        while (check(Tok::Identifier) || check(Tok::Comma)) {
            if (peek().text == "string") fromString = true;
            if (peek().text == "dir") importDir = true;
            advance();
        }
    }
    const Token& path = expect(Tok::StringLit, "a module path string");
    if (fromString) {
        // "#import, string "code"": the string carries source code instead of a
        // module name, and its declarations join this program.
        parseCodeTopLevel(program, path.stringValue,
                          file_ + ":" + std::to_string(path.loc.line));
        match(Tok::Semicolon);
        return;
    }
    std::string pathText = importPathText(path);
    program.imports.push_back(pathText);
    if (importDir) program.dirImports.push_back(pathText);

    // Optional module parameters: ()(NAME = value) repeated groups.
    bool firstGroup = true;
    while (check(Tok::LParen)) {
        advance();
        while (!check(Tok::RParen) && !atEnd()) {
            const Token& paramName = expectIdent("a module parameter name");
            if (!match(Tok::ColonEq) && !match(Tok::Eq)) {
                error(peek(), "expected ':=' or '=' after a module parameter name");
            }
            Program::ImportParam param;
            param.module = pathText;
            param.name = paramName.text;
            param.file = file_;
            param.loc = paramName.loc;
            // The second and later groups are program parameters: one
            // program-wide module instance takes them, shared by every import.
            param.programWide = !firstGroup;
            param.value = parseExpr();
            program.importParams.push_back(std::move(param));
            if (!match(Tok::Comma)) break;
        }
        expect(Tok::RParen, "')'");
        firstGroup = false;
    }
    match(Tok::Semicolon);
}

void Parser::parseStruct(Program& program, const Token& name, bool isUnion) {
    advance(); // struct / union
    bool isSoa = false;
    if (!isUnion && matchIdent("SOA")) isSoa = true;

    auto decl = std::make_unique<StructDecl>();
    decl->name = name.text;
    decl->isExported = exportScope_;
    decl->isFileScoped = fileScope_;
    decl->isModuleScoped = moduleScope_;
    decl->loc = name.loc;
    decl->file = file_;
    decl->isLocal = procBodyDepth_ > 0;
    if (decl->isLocal) decl->localOwner = currentProcDecl_;
    decl->isUnion = isUnion;
    decl->isSoa = isSoa;
    // A type declared in another struct's body is scoped to that struct.
    if (!structStack_.empty()) {
        decl->isNested = true;
        decl->nestedParent = structStack_.back();
    }
    structStack_.push_back(decl.get());

    while (match(Tok::At)) {
        decl->notes.push_back(parseNoteText());
    }

    if (match(Tok::LParen)) {
        // Polymorphic struct parameters: "struct($T: Type, $N: s64)".
        while (!check(Tok::RParen) && !atEnd()) {
            Param p;
            p.name = expectIdent("a parameter name").text;
            if (match(Tok::Colon)) {
                p.typeExpr = parseType();
                // "struct(value_types: ..Type)": the tail parameter takes every
                // remaining argument as one compile-time array.
                if (p.typeExpr && p.typeExpr->kind == TypeExpr::Kind::Variadic) {
                    p.isVariadic = true;
                }
                if (match(Tok::Eq)) {
                    decl->paramDefaults.push_back(
                        std::shared_ptr<Expr>(parseExpr().release()));
                    p.defaultValue = decl->paramDefaults.back().get();
                }
            } else if (match(Tok::ColonEq)) {
                decl->paramDefaults.push_back(
                    std::shared_ptr<Expr>(parseExpr().release()));
                p.defaultValue = decl->paramDefaults.back().get();
            } else {
                error(peek(), "expected ':' or ':=' after a parameter name");
            }
            decl->params.push_back(std::move(p));
            if (!match(Tok::Comma)) break;
        }
        expect(Tok::RParen, "')'");
    }
    decl->isPolyTemplate = !decl->params.empty();

    // A struct body's "#if PARAM" tests a template parameter; its declared
    // default decides which branch is parsed ("#if given_hash_function" is
    // false for the default "null"). The entries are restored after the body.
    std::vector<std::pair<std::string, bool>> savedParamConsts;
    for (auto& param : decl->params) {
        int64_t value = 0;
        if (!param.defaultValue || !evalSimpleConst(param.defaultValue, value)) continue;
        auto it = simpleConsts_.find(param.name);
        savedParamConsts.push_back({param.name, it != simpleConsts_.end()});
        simpleConsts_[param.name] = value;
    }

    while (match(Tok::At)) {
        decl->notes.push_back(parseNoteText());
    }

    // "#type_info_none" / "#type_info_no_size_complaint" / "#no_padding" and
    // other struct-level directives sit between the keyword and the body.
    while (check(Tok::Directive) && peek().text != "modify") {
        const Token& d = advance();
        if (d.text == "no_padding") decl->noPadding = true;
        // "#align 16" carries the alignment as an argument.
        if (d.text == "align" && check(Tok::IntLit)) advance();
    }

    // "struct (...) #modify { ... }": compile-time parameter adjustment and
    // validation, applied to every instantiation.
    if (check(Tok::Directive) && peek().text == "modify") {
        advance();
        if (check(Tok::LBrace)) {
            decl->modifyBody = std::shared_ptr<Stmt>(parseBlock().release());
        } else {
            decl->modifyExpr = std::shared_ptr<Expr>(parseExpr().release());
            match(Tok::Semicolon);
        }
    }

    expect(Tok::LBrace, "'{'");

    std::string savedStructName = structName_;
    structName_ = name.text;

    int extraBraces = 0;
    // Tracks "#if" branches in the member list so "else" continues the chain.
    // A taken braced branch records the enclosing state keyed by its own depth.
    struct IfSave {
        int depth;
        bool outer;
        // Deferred (template-dependent) branches restore the guard that was
        // active outside the branch and the guard for a following "else".
        bool deferred = false;
        std::shared_ptr<Expr> restoreCond;
        std::shared_ptr<Expr> restoreGuard;
    };
    std::vector<IfSave> ifSaved;
    bool afterDeclIf = false;
    bool lastIfTaken = false;
    // A struct body's "#if" that names a template parameter cannot pick a
    // branch at parse time: every branch is parsed and its guard is recorded
    // on the members it declares, then evaluated per instantiation.
    const bool deferBodyConditions = decl->isPolyTemplate;
    std::shared_ptr<Expr> memberCondition;
    std::shared_ptr<Expr> chainGuard;
    bool oneShotCondition = false;
    std::shared_ptr<Expr> savedMemberCondition;
    auto toShared = [](ExprPtr owned) { return std::shared_ptr<Expr>(owned.release()); };
    // Guards are combined into new trees; the leaves are deep-copied because an
    // expression node owns its children through unique_ptr.
    auto cloneGuard = [](const std::shared_ptr<Expr>& guard) {
        AstCloner cloner;
        return cloner.expr(guard.get());
    };
    auto andCond = [&](std::shared_ptr<Expr> left, std::shared_ptr<Expr> right) {
        if (!left) return right;
        if (!right) return left;
        auto joined = std::make_unique<BinaryExpr>();
        joined->loc = left->loc;
        joined->op = Tok::AmpAmp;
        joined->lhs = cloneGuard(left);
        joined->rhs = cloneGuard(right);
        return std::shared_ptr<Expr>(joined.release());
    };
    auto notCond = [&](std::shared_ptr<Expr> value) {
        auto negated = std::make_unique<UnaryExpr>();
        negated->loc = value->loc;
        negated->op = Tok::Bang;
        negated->operand = cloneGuard(value);
        return std::shared_ptr<Expr>(negated.release());
    };
    while ((!check(Tok::RBrace) || extraBraces > 0) && !atEnd()) {
        if (oneShotCondition) {
            memberCondition = savedMemberCondition;
            oneShotCondition = false;
        }
        if (check(Tok::RBrace)) {
            advance();
            --extraBraces;
            if (!ifSaved.empty() && ifSaved.back().depth == extraBraces) {
                // A nested branch ended: the enclosing chain state resumes.
                if (extraBraces > 0) lastIfTaken = ifSaved.back().outer;
                if (ifSaved.back().deferred) {
                    memberCondition = ifSaved.back().restoreCond;
                    chainGuard = ifSaved.back().restoreGuard;
                }
                ifSaved.pop_back();
            }
            continue;
        }
        // "else" continues the "#if" member chain just parsed.
        if (afterDeclIf && checkIdent("else")) {
            advance(); // 'else'
            afterDeclIf = false;
            if (deferBodyConditions) {
                if (check(Tok::Directive) && peek().text == "if") {
                    advance(); // '#if'
                    std::shared_ptr<Expr> cond = toShared(parseExpr());
                    std::shared_ptr<Expr> branch = andCond(chainGuard, cond);
                    std::shared_ptr<Expr> next = andCond(chainGuard, notCond(cond));
                    if (check(Tok::LBrace)) {
                        advance(); // '{'
                        ifSaved.push_back(IfSave{extraBraces, lastIfTaken, true, memberCondition, next});
                        ++extraBraces;
                        memberCondition = branch;
                        chainGuard = next;
                        afterDeclIf = true;
                        continue;
                    }
                    // Unbraced "else #if" guards the following member only.
                    savedMemberCondition = memberCondition;
                    memberCondition = branch;
                    chainGuard = next;
                    oneShotCondition = true;
                } else if (check(Tok::LBrace)) {
                    advance(); // '{'
                    ifSaved.push_back(IfSave{extraBraces, lastIfTaken, true, memberCondition, nullptr});
                    ++extraBraces;
                    memberCondition = chainGuard;
                    chainGuard = nullptr;
                    continue;
                } else {
                    // Unbraced "else" guards the following member only.
                    savedMemberCondition = memberCondition;
                    memberCondition = chainGuard;
                    chainGuard = nullptr;
                    oneShotCondition = true;
                }
                // Fall through and parse the guarded member below.
            } else {
                bool take = !lastIfTaken;
                if (check(Tok::Directive) && peek().text == "if") {
                    int r = parseDeclIf(!take);
                    if (r == 2) {
                        ifSaved.push_back(IfSave{extraBraces, lastIfTaken, false, nullptr, nullptr});
                        ++extraBraces;
                        lastIfTaken = take;
                    } else {
                        lastIfTaken = take && r != 0;
                    }
                    afterDeclIf = true;
                    continue;
                }
                if (check(Tok::LBrace)) {
                    int close = findMatching(static_cast<int>(pos_), Tok::LBrace, Tok::RBrace);
                    if (close < 0) error(peek(), "unterminated 'else' block");
                    if (take) {
                        advance(); // '{'
                        ifSaved.push_back(IfSave{extraBraces, lastIfTaken, false, nullptr, nullptr});
                        ++extraBraces;
                        lastIfTaken = true;
                    } else {
                        pos_ = static_cast<size_t>(close) + 1;
                        lastIfTaken = false;
                    }
                    continue;
                }
                if (!take) {
                    // Skip one unbraced member declaration.
                    int depth = 0;
                    while (!atEnd()) {
                        Tok k = peek().kind;
                        if (k == Tok::LParen || k == Tok::LBracket || k == Tok::LBrace) {
                            ++depth;
                        } else if (k == Tok::RParen || k == Tok::RBracket ||
                                   k == Tok::RBrace) {
                            if (depth == 0) break;
                            --depth;
                        } else if (k == Tok::Semicolon && depth == 0) {
                            advance();
                            break;
                        }
                        advance();
                    }
                    lastIfTaken = false;
                    continue;
                }
                lastIfTaken = false;
                // The single member after "else" is parsed normally below.
            }
        }
        int align = 0;
        // "#align payload_align": a constant expression folded during layout.
        std::shared_ptr<Expr> alignExpr;
        bool fieldIsUsing = false;
        bool fieldIsAsUsing = false;
        std::string placeTarget;
        // Set when a "#if" member guard consumed its whole branch (skipped or
        // opened); the rest of the member must then be parsed next iteration so
        // an "else" chain is handled at the top of the loop.
        bool declIfCeased = false;
        while (check(Tok::Directive)) {
            const Token& d = advance();
            if (d.text == "if") {
                --pos_; // parseDeclIf expects "#if" at the cursor
                // A guard on a template parameter depends on the instantiation:
                // keep the branch and record the condition instead of deciding.
                bool deferred = false;
                if (deferBodyConditions) {
                    size_t lookahead = pos_;
                    advance(); // '#if'
                    ExprPtr probe = parseExpr();
                    deferred = exprMentionsParam(probe.get(), decl->params);
                    pos_ = lookahead;
                }
                if (deferred) {
                    advance(); // '#if'
                    std::shared_ptr<Expr> cond = toShared(parseExpr());
                    std::shared_ptr<Expr> branch = andCond(memberCondition, cond);
                    std::shared_ptr<Expr> next = andCond(memberCondition, notCond(cond));
                    if (check(Tok::LBrace)) {
                        advance(); // '{'
                        ifSaved.push_back(IfSave{extraBraces, lastIfTaken, true, memberCondition, next});
                        ++extraBraces;
                        memberCondition = branch;
                        chainGuard = next;
                        lastIfTaken = true;
                        afterDeclIf = true;
                        declIfCeased = true;
                        continue;
                    }
                    // Unbraced "#if": guards the member parsed right below, and
                    // the guard is restored at the top of the next iteration.
                    savedMemberCondition = memberCondition;
                    memberCondition = branch;
                    chainGuard = next;
                    oneShotCondition = true;
                    afterDeclIf = true;
                    break;
                }
                int r = parseDeclIf();
                if (r == 2) {
                    ifSaved.push_back(IfSave{extraBraces, lastIfTaken, false, nullptr, nullptr});
                    ++extraBraces;
                    lastIfTaken = true;
                } else {
                    lastIfTaken = r != 0;
                }
                afterDeclIf = true;
                if (r != 1) declIfCeased = true;
            } else if (d.text == "align") {
                if (check(Tok::IntLit)) align = static_cast<int>(advance().intValue);
            } else if (d.text == "as") {
                fieldIsUsing = true;
                fieldIsAsUsing = true;
            } else if (d.text == "assert") {
                // "#assert cond;" in a struct body checks the member constants at
                // compile time and declares nothing.
                if (match(Tok::LParen)) {
                    if (!check(Tok::RParen)) parseExpr();
                    while (match(Tok::Comma)) parseExpr();
                    expect(Tok::RParen, "')'");
                } else if (!check(Tok::Semicolon)) {
                    parseExpr();
                    if (match(Tok::Comma) || check(Tok::StringLit)) parseExpr();
                }
                match(Tok::Semicolon);
            } else if (d.text == "place" || d.text == "overlay") {
                // "#place other;" / "#overlay (other) field: T;": the following
                // field shares the memory of the field 'other'.
                if (match(Tok::LParen)) {
                    placeTarget = expectIdent("a field name").text;
                    expect(Tok::RParen, "')'");
                } else {
                    placeTarget = expectIdent("a field name").text;
                    expect(Tok::Semicolon, "';'");
                }
            } else if (d.text == "insert") {
                // "#insert -> string { ... }": compile-time text expansion into
                // additional struct members, handled per instantiation.
                if (match(Tok::Arrow)) {
                    if (!check(Tok::LBrace)) parseType();
                    if (check(Tok::LBrace)) {
                        decl->insertBody =
                            std::shared_ptr<Stmt>(parseBlock().release());
                    }
                } else {
                    // "#insert #run,stallable proc(N);": a compile-time call that
                    // yields default-value assignments such as "items[0] = 1;".
                    if (check(Tok::Directive) && peek().text == "run") {
                        advance();
                        if (match(Tok::Comma)) matchIdent("stallable");
                    }
                    decl->insertExpr = std::shared_ptr<Expr>(parseExpr().release());
                    match(Tok::Semicolon);
                }
            }
        }
        if (declIfCeased) continue;
        if (check(Tok::RBrace)) {
            if (extraBraces == 0) break;
            // The closing brace belongs to a "#if" branch opened in this
            // iteration (an empty guarded group).
            advance();
            --extraBraces;
            if (!ifSaved.empty() && ifSaved.back().depth == extraBraces) {
                if (extraBraces > 0) lastIfTaken = ifSaved.back().outer;
                if (ifSaved.back().deferred) {
                    memberCondition = ifSaved.back().restoreCond;
                    chainGuard = ifSaved.back().restoreGuard;
                }
                ifSaved.pop_back();
            }
            continue;
        }

        // An extra ";" after a field ("pad1: u32;;") is harmless.
        if (match(Tok::Semicolon)) continue;

        // A member procedure: "set_x :: (obj: *Obj, x: int) { ... }" or, with an
        // inline modifier, "Release :: inline (this: *IUnknown) -> u32 { ... }".
        if (check(Tok::Identifier) && peek(1).kind == Tok::ColonColon) {
            size_t k = 2;
            if (peek(k).kind == Tok::Identifier &&
                (peek(k).text == "inline" || peek(k).text == "no_inline")) {
                ++k;
            }
            if (peek(k).kind == Tok::LParen &&
                (peek(k + 1).kind == Tok::RParen || peek(k + 1).kind == Tok::Identifier)) {
                Token memberName = advance();
                advance(); // '::'
                ProcDecl* proc = parseProc(program, memberName);
                proc->ownerStruct = decl.get();
                proc->bodyCondition = memberCondition;
                continue;
            }
        }

        // An anonymous struct/union nested in a struct body.
        if ((checkIdent("struct") || checkIdent("union")) &&
            peek(1).kind == Tok::LBrace) {
            bool nestedUnion = peek().text == "union";
            Token fake;
            fake.kind = Tok::Identifier;
            fake.loc = peek().loc;
            fake.text = uniqueSyntheticName("__nested_");
            size_t structsBefore = program.structs.size();
            parseStruct(program, fake, nestedUnion);
            if (program.structs.size() > structsBefore) {
                program.structs[structsBefore]->isAnonymousNested = true;
            }
            StructFieldDecl nested;
            nested.name = fake.text;
            nested.typeExpr = std::make_unique<TypeExpr>();
            nested.typeExpr->kind = TypeExpr::Kind::Named;
            nested.typeExpr->loc = fake.loc;
            nested.typeExpr->name = fake.text;
            if (!placeTarget.empty()) nested.placeTarget = placeTarget;
            // An anonymous struct/union inlines its members into the parent.
            nested.isUsing = true;
            decl->fields.push_back(std::move(nested));
            decl->fieldConditions.push_back(memberCondition);
            match(Tok::Semicolon);
            continue;
        }

        // A named struct/union declared in a struct body:
        // "Subscription :: struct { ... }". It becomes a file-scope type.
        if (check(Tok::Identifier) && peek(1).kind == Tok::ColonColon &&
            peek(2).kind == Tok::Identifier &&
            (peek(2).text == "struct" || peek(2).text == "union") &&
            peek(3).kind == Tok::LBrace) {
            Token nestedName = advance();
            advance(); // '::'
            parseStruct(program, nestedName, peek().text == "union");
            if (!program.structs.empty()) {
                program.structs.back()->bodyCondition = memberCondition;
            }
            match(Tok::Semicolon);
            continue;
        }

        // A named enum declared in a struct body:
        // "Kind :: enum { ... }". It is scoped to the struct, so it is
        // registered under its qualified name ("Prog.Anchor"); Sema also makes
        // it reachable unqualified when that name is still free.
        if (check(Tok::Identifier) && peek(1).kind == Tok::ColonColon &&
            peek(2).kind == Tok::Identifier &&
            (peek(2).text == "enum" || peek(2).text == "enum_flags")) {
            Token nestedName = advance();
            advance(); // '::'
            parseEnum(program, nestedName);
            if (!program.enums.empty()) {
                program.enums.back()->name = decl->name + "." + nestedName.text;
                program.enums.back()->bodyCondition = memberCondition;
            }
            match(Tok::Semicolon);
            continue;
        }

        // A default-value assignment written in a struct body, for example
        // "base.type = Executable_File;". It sets the field whenever the struct
        // is default-initialized.
        if (check(Tok::Identifier) &&
            (peek(1).kind == Tok::Dot || peek(1).kind == Tok::Eq)) {
            size_t save = pos_;
            std::vector<std::string> chain;
            chain.push_back(advance().text);
            while (match(Tok::Dot)) {
                if (!check(Tok::Identifier)) {
                    chain.clear();
                    break;
                }
                chain.push_back(advance().text);
            }
            if (!chain.empty() && check(Tok::Eq)) {
                advance();
                StructFieldAssignment assign;
                assign.field = chain[0];
                if (chain.size() > 1) {
                    assign.pathNames.assign(chain.begin() + 1, chain.end());
                }
                assign.value = std::shared_ptr<Expr>(parseExpr().release());
                decl->insertAssignments.push_back(std::move(assign));
                match(Tok::Semicolon);
                continue;
            }
            pos_ = save;
        }

        // A baked member procedure:
        // "proc :: #bake_constants printer(T = #this);".
        if (check(Tok::Identifier) && peek(1).kind == Tok::ColonColon &&
            peek(2).kind == Tok::Directive &&
            (peek(2).text == "bake_constants" || peek(2).text == "bake_arguments")) {
            Token memberName = advance();
            advance(); // '::'
            advance(); // '#bake_constants'
            BakedMemberProc baked;
            baked.name = memberName.text;
            baked.loc = memberName.loc;
            baked.target = expectIdent("a procedure name").text;
            match(Tok::Comma);
            if (match(Tok::LParen)) {
                while (!check(Tok::RParen)) {
                    const Token& param = expectIdent("a compile-time parameter");
                    std::string paramName = param.text;
                    if (!paramName.empty() && paramName[0] == '$') paramName.erase(0, 1);
                    BakedMemberProc::Spec spec;
                    spec.param = paramName;
                    expect(Tok::Eq, "'='");
                    if (check(Tok::Directive) && peek().text == "this") {
                        advance();
                        spec.isThis = true;
                    } else if (check(Tok::Minus) && peek(1).kind == Tok::IntLit) {
                        advance();
                        spec.isInt = true;
                        spec.intValue = -advance().intValue;
                    } else if (check(Tok::IntLit)) {
                        spec.isInt = true;
                        spec.intValue = advance().intValue;
                    } else if (checkIdent("true") || checkIdent("false")) {
                        spec.isBool = true;
                        spec.boolValue = advance().text == "true";
                    } else {
                        spec.typeExpr = parseType();
                    }
                    baked.specs.push_back(std::move(spec));
                    if (!match(Tok::Comma)) break;
                }
                expect(Tok::RParen, "')'");
            }
            expect(Tok::Semicolon, "';'");
            decl->bakedProcs.push_back(std::move(baked));
            continue;
        }

        // A type member: "unsigned_int :: #type u32;". It is registered as a
        // type named "Struct.member", the same way nested enums are, so that
        // "Struct.member" resolves wherever a type is expected.
        if (check(Tok::Identifier) && peek(1).kind == Tok::ColonColon &&
            peek(2).kind == Tok::Directive && peek(2).text == "type") {
            Token typeName = advance();
            advance(); // '::'
            advance(); // '#type'
            // "#type,distinct u32" and friends declare a distinct type.
            int variantFlags = 0;
            if (match(Tok::Comma)) {
                while (check(Tok::Identifier) && peek(1).kind != Tok::LBrace) {
                    if (peek().text == "distinct") variantFlags |= 1;
                    if (peek().text == "isa") variantFlags |= 2;
                    advance();
                    if (!match(Tok::Comma)) break;
                }
            }
            TypeAliasDecl alias;
            alias.name = decl->name + "." + typeName.text;
            alias.variantFlags = variantFlags;
            alias.loc = typeName.loc;
            alias.file = typeName.file;
            alias.expr = parseType();
            program.aliases.push_back(std::move(alias));
            match(Tok::Semicolon);
            continue;
        }

        // A constant declared in a struct body: "MAX_SUBS :: 0xFFFF;". It is
        // not a field; it is reachable as "Struct.MAX_SUBS".
        if (check(Tok::Identifier) && peek(1).kind == Tok::ColonColon) {
            Token constName = advance();
            advance(); // '::'
            decl->constants.emplace_back(
                constName.text, std::shared_ptr<Expr>(parseExpr().release()));
            decl->constantConditions.push_back(memberCondition);
            match(Tok::Semicolon);
            continue;
        }

        bool isUsing = fieldIsUsing;
        bool isAsUsing = fieldIsAsUsing;
        if (matchIdent("using")) {
            isUsing = true;
            if (check(Tok::Directive) && peek().text == "as") {
                advance();
                isAsUsing = true;
            }
        }
        // "#as using, except(...) base : IUnknown;" lists modifiers after the
        // keyword; they only refine which members the field re-exports.
        if (isAsUsing || check(Tok::Comma)) {
            while (match(Tok::Comma)) {
                if (check(Tok::Identifier)) advance();
                if (match(Tok::LParen)) {
                    int depth = 1;
                    while (!atEnd() && depth > 0) {
                        Tok k = peek().kind;
                        if (k == Tok::LParen) ++depth;
                        else if (k == Tok::RParen) --depth;
                        advance();
                    }
                }
            }
        }

        std::vector<std::string> names;
        names.push_back(expectIdent("a field name").text);
        while (match(Tok::Comma)) {
            names.push_back(expectIdent("a field name").text);
        }

        // "using Some_Type;" embeds a struct anonymously under its own name.
        if (isUsing && check(Tok::Semicolon)) {
            StructFieldDecl field;
            field.name = names.front();
            field.isUsing = true;
            field.isAsUsing = isAsUsing;
            auto embedded = std::make_unique<TypeExpr>();
            embedded->kind = TypeExpr::Kind::Named;
            embedded->loc = decl->loc;
            embedded->name = names.front();
            field.typeExpr = std::move(embedded);
            decl->fields.push_back(std::move(field));
            decl->fieldConditions.push_back(memberCondition);
            match(Tok::Semicolon);
            continue;
        }

        TypeExprPtr type;
        ExprPtr defaultValue;
        bool memberConstant = false;
        if (match(Tok::ColonEq)) {
            // "name := value;" infers the type from the default value.
            defaultValue = parseExpr();
        } else {
            expect(Tok::Colon, "':'");
            // "state_flags: enum u32 { ... }" declares the field's type inline;
            // it becomes a nested type named "Struct.field".
            if (checkIdent("enum") || checkIdent("enum_flags") || checkIdent("struct") ||
                checkIdent("union")) {
                Token inlineName = peek();
                inlineName.text = names.front();
                Token named = inlineName;
                named.text = decl->name + "." + names.front();
                if (checkIdent("struct") || checkIdent("union")) {
                    parseStruct(program, named, checkIdent("union"));
                } else {
                    parseEnum(program, named);
                }
                TypeExprPtr inlineType = std::make_unique<TypeExpr>();
                inlineType->kind = TypeExpr::Kind::Named;
                inlineType->loc = inlineName.loc;
                inlineType->name = decl->name + "." + names.front();
                type = std::move(inlineType);
            } else {
                type = parseType();
            }
            if (match(Tok::Eq)) defaultValue = parseExpr();
            else if (match(Tok::Colon)) {
                // "name: Type : value;" declares a member constant that is also
                // readable in compile-time conditions ("Struct.name"); it is not
                // part of the struct's storage. The declared type wraps the value
                // so literals (".[string, float32]") can be checked against it.
                ExprPtr value = parseExpr();
                if (type) {
                    auto typed = std::make_unique<CastExpr>();
                    typed->loc = value->loc;
                    typed->isAutoCast = true;
                    typed->targetExpr = std::move(type);
                    typed->value = std::move(value);
                    value = std::move(typed);
                }
                decl->constants.emplace_back(names.front(),
                                             std::shared_ptr<Expr>(value.release()));
                decl->constantConditions.push_back(memberCondition);
                memberConstant = true;
            }
        }

        // Trailing field directives such as "#align 64".
        while (check(Tok::Directive)) {
            const Token& d = advance();
            if (d.text == "align") {
                if (check(Tok::IntLit)) {
                    align = static_cast<int>(advance().intValue);
                } else if (!check(Tok::Semicolon) && !check(Tok::Directive) &&
                           !check(Tok::RBrace)) {
                    alignExpr = std::shared_ptr<Expr>(parseExpr().release());
                }
            }
        }

        for (size_t i = 0; i < names.size() && !memberConstant; ++i) {
            StructFieldDecl field;
            field.name = names[i];
            field.explicitAlign = align;
            field.alignExpr = alignExpr;
            field.isUsing = isUsing;
            field.isAsUsing = isAsUsing;
            if (i == 0) field.placeTarget = placeTarget;
            if (i + 1 == names.size()) field.typeExpr = std::move(type);
            else if (type) field.typeExpr = cloneTypeExpr(type.get());
            if (i + 1 == names.size() && defaultValue) {
                field.defaultValue = std::shared_ptr<Expr>(std::move(defaultValue));
            } else if (defaultValue) {
                // "width, height: s32 = 1;" gives every name the default.
                AstCloner cloner;
                field.defaultValue = std::shared_ptr<Expr>(cloner.expr(defaultValue.get()).release());
            }
            decl->fields.push_back(std::move(field));
            decl->fieldConditions.push_back(memberCondition);
        }

        while (match(Tok::At)) {
            std::string note = parseNoteText();
            if (!decl->fields.empty()) decl->fields.back().notes.push_back(note);
        }
        match(Tok::Semicolon);
        while (match(Tok::At)) {
            std::string note = parseNoteText();
            if (!decl->fields.empty()) decl->fields.back().notes.push_back(note);
        }
    }
    expect(Tok::RBrace, "'}'");
    // Struct-level directives such as "#no_padding"; other directives start
    // the next top-level item.
    while (check(Tok::Directive) && (peek().text == "no_padding" ||
                                     peek().text == "no_align" ||
                                     peek().text == "type_info_none")) {
        if (peek().text == "no_padding") decl->noPadding = true;
        advance();
    }
    // Notes placed after the body annotate the struct itself:
    // "Foo :: struct { ... } @ObjCProtocol".
    while (match(Tok::At)) {
        decl->notes.push_back(parseNoteText());
    }

    structName_ = savedStructName;
    structStack_.pop_back();
    for (auto& saved : savedParamConsts) {
        if (saved.second) continue;
        simpleConsts_.erase(saved.first);
    }
    program.structs.push_back(std::move(decl));
}

bool Parser::evalSimpleConst(const Expr* expr, int64_t& out) const {
    if (!expr) return false;
    if (auto* b = dynamic_cast<const BoolLitExpr*>(expr)) {
        out = b->value ? 1 : 0;
        return true;
    }
    if (auto* i = dynamic_cast<const IntLitExpr*>(expr)) {
        out = i->value;
        return true;
    }
    // "null" is the zero/false value of a compile-time parameter. This lets a
    // struct body's "#if given_proc" pick the default branch.
    if (dynamic_cast<const NullLitExpr*>(expr)) {
        out = 0;
        return true;
    }
    // ".WINDOWS" / "Operating_System_Tag.WINDOWS" in a platform "#if".
    if (auto* ev = dynamic_cast<const EnumValueExpr*>(expr)) {
        if (!ev->enumName.empty()) {
            auto named = enumMemberValues_.find(ev->enumName + "." + ev->member);
            if (named != enumMemberValues_.end()) {
                out = named->second;
                return true;
            }
        }
        auto plain = enumMemberValues_.find(ev->member);
        if (plain != enumMemberValues_.end()) {
            out = plain->second;
            return true;
        }
        static const std::pair<const char*, int64_t> tags[] = {
            {"NONE", 0}, {"KRAMPOS", 1}, {"WINDOWS", 2}, {"LINUX", 3},
            {"ANDROID", 4}, {"IOS", 5}, {"MACOS", 6}, {"NN_SWITCH", 7},
            {"PS4", 8}, {"PS5", 9}, {"XBOX", 10}, {"WASM", 11},
            {"NN_SWITCH2", 12}, {"UNINITIALIZED", 0}, {"KRAMPU", 1},
            {"CUSTOM", 2}, {"X64", 3}, {"ARM64", 4},
        };
        for (auto& tag : tags) {
            if (ev->member == tag.first) {
                out = tag.second;
                return true;
            }
        }
        return false;
    }
    if (auto* id = dynamic_cast<const IdentExpr*>(expr)) {
        if (id->name == "true") { out = 1; return true; }
        if (id->name == "false") { out = 0; return true; }
        auto it = simpleConsts_.find(id->name);
        if (it != simpleConsts_.end()) { out = it->second; return true; }
        // An importer's module-parameter override ("render_api = .NONE") folds
        // once the module's own enums are declared.
        auto over = moduleParamOverrides_.find(id->name);
        if (over != moduleParamOverrides_.end() && over->second) {
            if (auto* inner = dynamic_cast<const IdentExpr*>(over->second);
                inner && inner->name == id->name) {
                return false;
            }
            return evalSimpleConst(over->second, out);
        }
        return false;
    }
    // "Render_API.OPENGL": a member of a declared enum.
    if (auto* member = dynamic_cast<const MemberExpr*>(expr)) {
        if (auto* base = dynamic_cast<const IdentExpr*>(member->base.get())) {
            auto it = enumMemberValues_.find(base->name + "." + member->name);
            if (it != enumMemberValues_.end()) {
                out = it->second;
                return true;
            }
        }
        return false;
    }
    if (auto* u = dynamic_cast<const UnaryExpr*>(expr)) {
        int64_t v = 0;
        if (!evalSimpleConst(u->operand.get(), v)) return false;
        if (u->op == Tok::Bang) { out = v ? 0 : 1; return true; }
        if (u->op == Tok::Minus) { out = -v; return true; }
        return false;
    }
    if (auto* b = dynamic_cast<const BinaryExpr*>(expr)) {
        int64_t l = 0;
        int64_t r = 0;
        if (!evalSimpleConst(b->lhs.get(), l) || !evalSimpleConst(b->rhs.get(), r)) {
            return false;
        }
        switch (b->op) {
        case Tok::EqEq: out = l == r; return true;
        case Tok::NotEq: out = l != r; return true;
        case Tok::Lt: out = l < r; return true;
        case Tok::LtEq: out = l <= r; return true;
        case Tok::Gt: out = l > r; return true;
        case Tok::GtEq: out = l >= r; return true;
        case Tok::AmpAmp: out = (l && r) ? 1 : 0; return true;
        case Tok::PipePipe: out = (l || r) ? 1 : 0; return true;
        case Tok::Plus: out = l + r; return true;
        case Tok::Minus: out = l - r; return true;
        case Tok::Star: out = l * r; return true;
        case Tok::Slash:
            if (r == 0) return false;
            out = l / r;
            return true;
        default:
            return false;
        }
    }
    return false;
}

int Parser::parseDeclIf(bool forceSkip) {
    advance(); // '#if'
    ExprPtr cond = parseExpr();
    int64_t value = 1;
    // Unknown conditions keep the guarded declaration.
    if (!evalSimpleConst(cond.get(), value)) value = 1;
    if (forceSkip) value = 0;
    if (!value) {
        if (check(Tok::LBrace)) {
            int close = findMatching(static_cast<int>(pos_), Tok::LBrace, Tok::RBrace);
            if (close < 0) error(peek(), "unterminated '#if' block");
            pos_ = static_cast<size_t>(close) + 1;
        } else {
            // An unbraced "#if" guards one declaration. A declaration with a
            // block body ("#if X f :: () { ... }") ends at the "}" closing it;
            // leaving that "}" behind would close the enclosing scope instead.
            int depth = 0;
            bool openedBlock = false;
            while (!atEnd()) {
                Tok k = peek().kind;
                if (k == Tok::LParen || k == Tok::LBracket || k == Tok::LBrace) {
                    if (k == Tok::LBrace) openedBlock = true;
                    ++depth;
                    advance();
                    continue;
                }
                if (k == Tok::RParen || k == Tok::RBracket || k == Tok::RBrace) {
                    if (depth == 0) break;
                    --depth;
                    advance();
                    if (k == Tok::RBrace && depth == 0 && openedBlock) break;
                    continue;
                }
                if (k == Tok::Semicolon && depth == 0) {
                    advance();
                    break;
                }
                advance();
            }
        }
        return 0;
    }
    if (check(Tok::LBrace)) {
        advance();
        return 2;
    }
    return 1;
}

// Reads one note after '@'. Parenthesized arguments are kept verbatim so that
// code can inspect the note text, e.g. "JsonName(context)".
std::string Parser::parseNoteText() {
    // "@\"documentation\"" attaches a text note instead of a named one.
    if (check(Tok::StringLit)) return advance().text;
    std::string text = expectIdent("a note name").text;
    // "@short=c", "@value=FILE": the value is part of the note text.
    if (match(Tok::Eq)) {
        text += "=";
        text += advance().text;
        while (check(Tok::Minus) && peek(1).kind == Tok::Identifier) {
            advance();
            text += "-";
            text += advance().text;
        }
        return text;
    }
    if (!check(Tok::LParen)) return text;
    advance(); // '('
    text += "(";
    int depth = 0;
    while (!atEnd()) {
        if (check(Tok::RParen)) {
            advance();
            if (depth == 0) break;
            --depth;
            text += ")";
            continue;
        }
        if (check(Tok::LParen)) {
            ++depth;
            text += "(";
            advance();
            continue;
        }
        // String literals keep their quotes; the token text is the decoded
        // contents only ("@toml(message=\"...\")").
        if (check(Tok::StringLit)) {
            text += "\"";
            text += peek().rawString;
            text += "\"";
            advance();
            continue;
        }
        // Directives keep their '#' ("#char").
        if (check(Tok::Directive) || check(Tok::Hash)) {
            if (peek().text.empty() || peek().text[0] != '#') text += "#";
            text += peek().text;
            advance();
            continue;
        }
        text += peek().text;
        advance();
    }
    text += ")";
    return text;
}

void Parser::parseEnum(Program& program, const Token& name) {
    bool isFlags = peek().text == "enum_flags";
    advance(); // enum / enum_flags
    auto decl = std::make_unique<EnumDecl>();
    decl->name = name.text;
    decl->isExported = exportScope_;
    decl->isFileScoped = fileScope_;
    decl->isModuleScoped = moduleScope_;
    decl->loc = name.loc;
    decl->file = name.file;
    decl->isFlags = isFlags;
    decl->isUsing = usingMemberDecl_;
    usingMemberDecl_ = false;

    // An underlying type ("enum NSUInteger { ... }") precedes the body; it may
    // be a builtin or any named type.
    if (check(Tok::Identifier)) {
        decl->underlyingExpr = parseType();
    }
    // Enum flags such as "#specified" / "#flags_are_values" follow the type.
    while (check(Tok::Directive)) {
        if (peek().text == "specified") decl->isSpecified = true;
        advance();
    }
    expect(Tok::LBrace, "'{'");

    int64_t nextValue = 0;
    int extraBraces = 0;
    while ((!check(Tok::RBrace) || extraBraces > 0) && !atEnd()) {
        if (check(Tok::RBrace)) {
            advance();
            --extraBraces;
            continue;
        }
        // A stray semicolon ("MEMBER;;") is an empty entry.
        if (match(Tok::Semicolon)) continue;
        // "#insert #run names();" adds members from text the compiler builds.
        if (check(Tok::Directive) && peek().text == "insert") {
            advance();
            skipInsertScope();
            decl->inserts.emplace_back(decl->members.size(),
                                       std::shared_ptr<Expr>(parseExpr().release()));
            match(Tok::Semicolon);
            continue;
        }
        bool sawIf = false;
        while (check(Tok::Directive)) {
            if (peek().text == "if") {
                if (parseDeclIf() == 2) ++extraBraces;
                sawIf = true;
                continue;
            }
            advance();
        }
        if (sawIf && check(Tok::RBrace)) continue;
        const Token& member = expectIdent("an enum member");
        EnumMember m;
        m.name = member.text;
        if (match(Tok::ColonColon) || match(Tok::Eq)) {
            // A lone integer (optionally negated) is folded here; an operator
            // following it ("1<<0", "(1<<14)-1") makes it an expression.
            bool simple = false;
            if (check(Tok::Minus) || check(Tok::IntLit)) {
                size_t litIndex = pos_ + (check(Tok::Minus) ? 1 : 0);
                Tok after = litIndex + 1 < tokens_.size() ? tokens_[litIndex + 1].kind
                                                          : Tok::End;
                simple = after == Tok::Semicolon || after == Tok::RBrace ||
                         after == Tok::End;
            }
            if (simple) {
                bool negative = match(Tok::Minus);
                const Token& lit = advance();
                m.value = lit.intValue;
                if (negative) m.value = -m.value;
            } else {
                // A constant expression: an earlier member name, a global
                // constant, or "Enum.MEMBER".
                m.valueExpr = std::shared_ptr<Expr>(parseExpr().release());
            }
            m.hasValue = true;
        }
        if (!m.hasValue) m.value = nextValue;
        nextValue = m.value + 1;
        // Enum members are compile-time constants too: "#if render_api ==
        // .OPENGL" folds once the module's enum is declared.
        enumMemberValues_[decl->name + "." + m.name] = m.value;
        enumMemberValues_[m.name] = m.value;
        decl->members.push_back(m);
        if (!match(Tok::Semicolon)) break;
        // "MEMBER :: 0; @deprecated" annotates the member that precedes it.
        while (match(Tok::At)) {
            parseNoteText();
        }
    }
    expect(Tok::RBrace, "'}'");

    program.enums.push_back(std::move(decl));
}

ProcDecl* Parser::parseProc(Program& program, const Token& name, bool lambda) {
    auto proc = std::make_unique<ProcDecl>();
    proc->name = name.text;
    proc->isExported = exportScope_;
    proc->isFileScoped = fileScope_;
    proc->isModuleScoped = moduleScope_;
    proc->loc = name.loc;
    // Local procedures created from generated code belong to the file that
    // contains the generating "#insert" block, so their names resolve there.
    proc->file = file_.empty() ? program.file : file_;

    if (checkIdent("inline")) {
        advance();
        proc->isInline = true;
    } else if (checkIdent("no_inline")) {
        advance();
        proc->noInline = true;
    }

    expect(Tok::LParen, "'('");
    while (!check(Tok::RParen) && !atEnd()) {
        Param p;
        if (checkIdent("using") &&
            (peek(1).kind == Tok::Identifier || peek(1).kind == Tok::Comma)) {
            advance();
            p.isUsing = true;
            // "using,only(...) x: T" narrows which fields are brought into
            // scope; the statement still uses the whole value, so the filter is
            // kept only for reflection (Code_Using.filter_type).
            if (check(Tok::Comma)) {
                advance();
                if (!checkIdent("only") && !checkIdent("except")) {
                    error(peek(), "expected 'only' or 'except' after 'using,'");
                }
                p.usingFilterType = advance().text == "only" ? 1 : 2;
                if (match(Tok::LParen)) {
                    if (!check(Tok::RParen)) {
                        p.usingFilterExpr = std::shared_ptr<Expr>(parseExpr().release());
                    }
                    expect(Tok::RParen, "')'");
                }
            }
        }
        // "#discard arg: T" marks a parameter the body ignores; it is still
        // part of the signature and of every call.
        if (check(Tok::Directive) && peek().text == "discard") {
            advance();
            p.isDiscard = true;
        }
        if (checkIdent("no_alias") && peek(1).kind == Tok::Identifier) advance();
        if (check(Tok::Directive) && peek().text == "c_varargs") {
            advance();
            proc->isCVarargs = true;
            if (!match(Tok::Comma)) break;
            continue;
        }
        if (check(Tok::DotDot)) {
            advance();
            proc->isCVarargs = true;
            if (!match(Tok::Comma)) break;
            continue;
        }
        p.name = expectIdent("a parameter name").text;
        if (match(Tok::Colon)) {
            p.typeExpr = parseType();
            if (p.typeExpr && p.typeExpr->kind == TypeExpr::Kind::Variadic) {
                p.isVariadic = true;
            }
            // "$x: T" declares a compile-time value parameter; "$T: Type" is a
            // polymorphic type parameter and keeps its '$' marker.
            if (!p.name.empty() && p.name[0] == '$') {
                bool isTypeParam =
                    p.typeExpr && p.typeExpr->kind == TypeExpr::Kind::Named &&
                    (p.typeExpr->name == "Type" || p.typeExpr->name == "$Type");
                if (!isTypeParam) {
                    // "$$x" marks an optionally-baked parameter; both forms use
                    // the plain name inside the body. Two dollar signs also mean
                    // the argument is taken by reference.
                    size_t dollars = 0;
                    while (dollars < p.name.size() && p.name[dollars] == '$') ++dollars;
                    if (dollars >= 2) p.isModify = true;
                    while (!p.name.empty() && p.name[0] == '$') p.name.erase(0, 1);
                    p.isCompileTime = true;
                }
            }
            if (match(Tok::Eq)) {
                proc->defaultExprs.push_back(parseExpr());
                p.defaultValue = proc->defaultExprs.back().get();
            }
        } else if (match(Tok::ColonEq)) {
            // "$x := value" declares a compile-time value parameter with an
            // inferred type. Like "$x: T", the body refers to it by plain name.
            if (!p.name.empty() && p.name[0] == '$') {
                while (!p.name.empty() && p.name[0] == '$') p.name.erase(0, 1);
                p.isCompileTime = true;
            }
            proc->defaultExprs.push_back(parseExpr());
            p.defaultValue = proc->defaultExprs.back().get();
        } else if (check(Tok::Comma) || check(Tok::RParen)) {
            // Untyped lambda parameter, e.g. "(x) => x + 100".
        } else {
            error(peek(), "expected ':' or ':=' after a parameter name");
        }
        proc->params.push_back(std::move(p));
        if (!match(Tok::Comma)) break;
    }
    expect(Tok::RParen, "')'");

    if (match(Tok::Arrow)) {
        auto parseReturn = [&]() {
            Param r;
            bool named = check(Tok::Identifier) &&
                         (peek(1).kind == Tok::Colon || peek(1).kind == Tok::ColonEq);
            if (named) r.name = advance().text;
            // "-> name := value" declares a named return with a default value.
            if (named && match(Tok::ColonEq)) {
                proc->defaultExprs.push_back(parseExpr());
                r.defaultValue = proc->defaultExprs.back().get();
                proc->returns.push_back(std::move(r));
                return;
            }
            if (named) advance(); // ':'
            // An unnamed return may itself be a procedure type, as in
            // "-> ((a0: *Display) -> s32 #c_call)".
            r.typeExpr = parseType();
            if (match(Tok::Eq)) {
                proc->defaultExprs.push_back(parseExpr());
                r.defaultValue = proc->defaultExprs.back().get();
            }
            proc->returns.push_back(std::move(r));
        };

        if (match(Tok::LParen)) {
            while (!check(Tok::RParen) && !atEnd()) {
                parseReturn();
                if (!match(Tok::Comma)) break;
            }
            expect(Tok::RParen, "')'");
        } else {
            parseReturn();
            while (match(Tok::Comma)) parseReturn();
        }
    }

    // "$T := float64" is a polymorphic *type* parameter with a default when "T"
    // is used as a type in the signature ("value: T", "-> T"). The '$' marker is
    // what makes the procedure instantiate per call site, so restore it.
    {
        std::unordered_set<std::string> typeNames;
        auto collect = [&](const TypeExpr* t, auto&& self) -> void {
            if (!t) return;
            if (t->kind == TypeExpr::Kind::Named && !t->name.empty()) {
                typeNames.insert(t->name);
            }
            self(t->elem.get(), self);
            for (auto& p : t->procParams) self(p.get(), self);
            for (auto& r : t->procReturns) self(r.get(), self);
            for (auto& a : t->args) {
                if (auto* toe = dynamic_cast<TypeOfExpr*>(a.get())) {
                    self(toe->typeTarget.get(), self);
                }
            }
        };
        for (auto& p : proc->params) collect(p.typeExpr.get(), collect);
        for (auto& r : proc->returns) collect(r.typeExpr.get(), collect);
        for (auto& p : proc->params) {
            if (!p.isCompileTime || p.name.empty()) continue;
            // Only an untyped "$T := some_type" parameter is a type parameter.
            // A declared value parameter ("$prefix: string") stays a value even
            // when the signature passes it to a struct ("Group(prefix)").
            if (p.typeExpr) continue;
            if (typeNames.count(p.name)) {
                p.name = "$" + p.name;
                p.isCompileTime = false;
            }
        }
    }

    while (check(Tok::Directive)) {
        const Token& d = advance();
        if (d.text == "expand") proc->isMacro = true;
        else if (d.text == "must") proc->isMust = true;
        else if (d.text == "deprecated") {
            // "#deprecated "message"" may carry a string note.
            if (check(Tok::StringLit)) advance();
        } else if (d.text == "dump" || d.text == "c_call" || d.text == "no_side_effects" ||
                   d.text == "no_inline" || d.text == "inline" || d.text == "cpp_method" ||
                   d.text == "intrinsic" || d.text == "no_context" ||
                   d.text == "compiler" || d.text == "symmetric" ||
                   d.text == "no_abc" || d.text == "no_aoc" || d.text == "no_alias" ||
                   d.text == "no_call" || d.text == "no_debug" ||
                   d.text == "entry_point" ||
                   d.text == "target_features" ||
                   d.text == "cpp_return_type_is_non_pod" ||
                   d.text == "cpp_return_type_is_pod") {
            // Accepted for compatibility; they do not change code generation.
            // "#intrinsic" declares a procedure whose body is supplied by the
            // compiler or a builtin module, so it has no body of its own.
            if (d.text == "intrinsic") {
                proc->isIntrinsic = true;
                // "#intrinsic "llvm.trap"" names the compiler-side intrinsic.
                if (check(Tok::StringLit)) advance();
            }
            if (d.text == "symmetric") proc->isSymmetric = true;
            if (d.text == "no_debug") proc->isNoDebug = true;
            if (d.text == "c_call") proc->isCCall = true;
            if (d.text == "entry_point") proc->isEntryPointDecl = true;
            // "#target_features "avx2"" records a codegen hint; the string is
            // only informative for this backend.
            if (d.text == "target_features" && check(Tok::StringLit)) advance();
            // "#compiler" procedures are supplied by the compiler too, so they
            // are not procedure type aliases. An optional string names the
            // compiler-side implementation.
            if (d.text == "compiler") {
                proc->isIntrinsic = true;
                if (check(Tok::StringLit)) proc->foreignName = advance().stringValue;
            }
        } else if (d.text == "compile_time") {
            proc->isCompileTime = true;
        } else if (d.text == "elsewhere") {
            // "#elsewhere lib;" marks a procedure defined in another library.
            proc->isIntrinsic = true;
            if (check(Tok::Identifier)) advance();
            else if (check(Tok::StringLit)) advance();
        } else if (d.text == "foreign") {
            proc->isForeign = true;
            if (check(Tok::StringLit)) {
                proc->foreignLibrary = advance().stringValue;
            } else if (check(Tok::Identifier)) {
                const std::string name = advance().text;
                if (check(Tok::StringLit) || check(Tok::Eq)) {
                    // "#foreign cpp_library "symbol"": the identifier is the
                    // library name itself.
                    proc->foreignLibrary = name;
                } else {
                    // "#foreign raylib;" names a constant holding the DLL name.
                    proc->foreignLibrary = "@" + name;
                }
            }
            // "#foreign lib "symbol"" names both the library and the C symbol.
            if (check(Tok::StringLit)) proc->foreignName = advance().stringValue;
            if (match(Tok::Eq)) {
                const Token& symbol = expect(Tok::StringLit, "a C symbol name string");
                proc->foreignName = symbol.stringValue;
            }
        } else if (d.text == "modify") {
            if (check(Tok::LParen)) {
                advance();
                proc->constraint = parseExpr();
                expect(Tok::RParen, "')'");
            } else if (check(Tok::LBrace)) {
                proc->modifyBody = parseBlock();
            } else {
                // "#modify Some_Macro(T, .ENUM)": a compile-time predicate call.
                proc->constraint = parseExpr();
            }
        } else error(d, "unsupported procedure directive '#" + d.text + "'");
    }

    std::string previousProcName = currentProcName_;
    currentProcName_ = name.text;
    // "#expand" procedures without a declared return type are expanded inline
    // at the call site instead of running as compile-time code.
    if (proc->isMacro && proc->returns.empty()) proc->isInlineMacro = true;
    bool previousMacroBody = inExpandMacroBody_;
    inExpandMacroBody_ = proc->isMacro;
    ProcDecl* previousProcDecl = currentProcDecl_;
    currentProcDecl_ = proc.get();
    if (check(Tok::LBrace)) {
        ++procBodyDepth_;
        proc->body = parseBlock();
        --procBodyDepth_;
        proc->hasBody = true;
    } else if (match(Tok::FatArrow)) {
        proc->exprBody = parseExpr();
        proc->hasBody = true;
        // A lambda body ends with the surrounding expression, not a ';'.
        if (!lambda) expect(Tok::Semicolon, "';'");
    } else {
        expect(Tok::Semicolon, "';'");
    }
    // Notes may also trail a procedure body: "} @selector(name:)".
    while (!lambda && check(Tok::At)) {
        advance(); // '@'
        std::string note = check(Tok::StringLit) ? advance().text
                                                 : expectIdent("a note name").text;
        if (match(Tok::LParen)) {
            int depth = 1;
            while (depth > 0 && !atEnd()) {
                if (check(Tok::LParen)) ++depth;
                else if (check(Tok::RParen)) --depth;
                advance();
            }
        }
        proc->notes.push_back(note);
    }
    currentProcDecl_ = previousProcDecl;
    inExpandMacroBody_ = previousMacroBody;
    currentProcName_ = previousProcName;
    // "Name :: (args) -> Ret;" with no body declares a procedure type, except
    // for "#entry_point": the compiler supplies that procedure's body.
    if (!proc->hasBody && !proc->isForeign && !proc->isIntrinsic && !proc->isMacro &&
        !proc->isEntryPointDecl && !lambda) {
        proc->isProcTypeAlias = true;
    }

    ProcDecl* result = proc.get();
    program.procs.push_back(std::move(proc));
    return result;
}

std::unique_ptr<Program> Parser::parseTopLevelBody() {
    auto body = std::make_unique<Program>();
    body->file = file_;
    expect(Tok::LBrace, "'{'");
    while (!check(Tok::RBrace) && !atEnd()) parseTopLevelItem(*body);
    expect(Tok::RBrace, "'}'");
    return body;
}

void Parser::parseTopLevelConditional(Program& program) {
    const Token& directive = advance(); // '#if'
    auto decl = std::make_unique<ConditionalDecl>();
    decl->loc = directive.loc;
    decl->condition = parseExpr();
    decl->thenBody = std::make_unique<Program>();
    // Imports declared inside the branch belong to it: a "Module :: #import"
    // in a procedure body registers with the program being parsed, and only the
    // selected branch's imports may be loaded.
    Program* savedProgram = currentProgram_;
    currentProgram_ = decl->thenBody.get();
    parseTopLevelBodyOrItem(*decl->thenBody);
    if (matchIdent("else")) {
        if (check(Tok::Directive) && peek().text == "if") {
            decl->elseBody = std::make_unique<Program>();
            currentProgram_ = decl->elseBody.get();
            parseTopLevelConditional(*decl->elseBody);
        } else {
            decl->elseBody = std::make_unique<Program>();
            currentProgram_ = decl->elseBody.get();
            parseTopLevelBodyOrItem(*decl->elseBody);
        }
    }
    currentProgram_ = savedProgram;
    program.conditionals.push_back(std::move(decl));
}

// A top-level conditional branch may be a braced group or a single item.
void Parser::parseTopLevelBodyOrItem(Program& body) {
    body.file = file_;
    if (!check(Tok::LBrace)) {
        parseTopLevelItem(body);
        return;
    }
    advance();
    while (!check(Tok::RBrace) && !atEnd()) parseTopLevelItem(body);
    expect(Tok::RBrace, "'}'");
}

void Parser::parseTopLevelConstants(Program& program, std::vector<Token>& names) {
    ExprPtr init = parseExpr();
    bool blockRun = false;
    if (auto* run = dynamic_cast<RunExpr*>(init.get())) blockRun = run->isBlock;
    if (!match(Tok::Semicolon) && !dynamic_cast<StringLitExpr*>(init.get()) &&
        !dynamic_cast<CodeExpr*>(init.get()) && !blockRun) {
        error(peek(), std::string("expected ';', got ") + tokenKindName(peek().kind));
    }
    for (size_t i = 0; i < names.size(); ++i) {
        auto var = std::make_unique<VarDecl>();
        var->name = names[i].text;
        var->loc = names[i].loc;
        var->file = names[i].file;
        var->isConst = true;
        var->isGlobal = true;
        var->isExported = exportScope_;
        var->isFileScoped = fileScope_;
        var->isModuleScoped = moduleScope_;
        var->typeIsExplicit = false;
        var->tupleIndex = static_cast<int>(i);
        if (i == 0) {
            var->init = std::move(init);
        } else {
            // Clone from the declaration that now owns the initializer.
            AstCloner cloner;
            var->init = cloner.expr(program.constants.back()->init.get());
        }
        program.constants.push_back(std::move(var));
    }
}

void Parser::parseTopLevel(Program& program, const Token& name) {
    expect(Tok::ColonColon, "'::'");

    if (check(Tok::Directive) && peek().text == "import") {
        advance();
        // Flags such as "#import,dir "path"" select how the module is found.
        if (match(Tok::Comma)) {
            while (check(Tok::Identifier) || check(Tok::Comma)) advance();
        }
        const Token& path = expect(Tok::StringLit, "a module path string");
        std::string pathText = importPathText(path);
        program.moduleAliases.push_back(name.text);
        program.moduleAliasPaths[name.text] = pathText;
        program.imports.push_back(pathText);
        bool firstGroup = true;
        while (check(Tok::LParen)) {
            advance();
            while (!check(Tok::RParen) && !atEnd()) {
                const Token& paramName = expectIdent("a module parameter name");
                if (!match(Tok::ColonEq) && !match(Tok::Eq)) {
                    error(peek(), "expected ':=' or '=' after a module parameter name");
                }
                Program::ImportParam param;
                param.module = pathText;
                param.alias = name.text;
                param.name = paramName.text;
                param.file = file_;
                param.loc = paramName.loc;
                // The second and later groups are program parameters: one
                // program-wide module instance takes them, shared by every
                // import.
                param.programWide = !firstGroup;
                param.value = parseExpr();
                program.importParams.push_back(std::move(param));
                if (!match(Tok::Comma)) break;
            }
            expect(Tok::RParen, "')'");
            firstGroup = false;
        }
        match(Tok::Semicolon);
        return;
    }

    if (check(Tok::Directive) && peek().text == "type") {
        const Token& directive = advance();
        // "#type,distinct u32" / "#type,isa Some_Struct": a distinct type. The
        // distinction is kept for the "type_info" descriptor's name.
        int variantFlags = 0;
        if (match(Tok::Comma)) {
            while (check(Tok::Identifier) && peek(1).kind != Tok::LBrace) {
                if (peek().text == "distinct") variantFlags |= 1;
                if (peek().text == "isa") variantFlags |= 2;
                advance();
                if (!match(Tok::Comma)) break;
            }
        }
        TypeAliasDecl alias;
        alias.name = name.text;
        alias.isExported = exportScope_;
        alias.isFileScoped = fileScope_;
        alias.isModuleScoped = moduleScope_;
        alias.variantFlags = variantFlags;
        alias.loc = directive.loc;
        alias.file = name.file;
        alias.expr = parseType();
        program.aliases.push_back(std::move(alias));
        match(Tok::Semicolon);
        return;
    }

    if (check(Tok::Directive) &&
        (peek().text == "bake_arguments" || peek().text == "bake_constants")) {
        parseBakeArguments(program, name);
        return;
    }

    if (check(Tok::Directive) && peek().text == "jaic_type") {
        // "Name :: #jaic_type long_double;" names a C extended-precision float.
        // Dai represents every such type as its widest float.
        advance();
        expectIdent("a C type name");
        TypeAliasDecl alias;
        alias.name = name.text;
        alias.isExported = exportScope_;
        alias.isFileScoped = fileScope_;
        alias.isModuleScoped = moduleScope_;
        alias.loc = name.loc;
        alias.file = name.file;
        alias.expr = std::make_unique<TypeExpr>();
        alias.expr->kind = TypeExpr::Kind::Named;
        alias.expr->loc = name.loc;
        alias.expr->name = "float64";
        program.aliases.push_back(std::move(alias));
        match(Tok::Semicolon);
        return;
    }

    if (checkIdent("struct")) {
        // "NAME :: struct { ... } .[ ... ];" is an array constant whose element
        // type is the anonymous struct, not a type declaration: the struct gets
        // a synthetic name and NAME holds the array.
        int look = 1;
        while (peek(look).kind == Tok::Directive) ++look;
        int close = peek(look).kind == Tok::LBrace
                        ? findMatching(static_cast<int>(pos_) + look, Tok::LBrace, Tok::RBrace)
                        : -1;
        bool arrayLiteral =
            close > 0 && static_cast<size_t>(close + 2) < tokens_.size() &&
            tokens_[close + 1].kind == Tok::Dot && tokens_[close + 2].kind == Tok::LBracket;
        if (arrayLiteral) {
            Token anon;
            anon.kind = Tok::Identifier;
            anon.loc = name.loc;
            anon.text = uniqueSyntheticName("__anonymous_");
            parseStruct(program, anon, false);
            expect(Tok::Dot, "'.'");
            ExprPtr lit = parseArrayLiteralBody("");
            if (auto* arr = dynamic_cast<ArrayLitExpr*>(lit.get())) {
                auto elem = std::make_unique<TypeExpr>();
                elem->kind = TypeExpr::Kind::Named;
                elem->loc = name.loc;
                elem->name = anon.text;
                arr->elemTypeExpr = std::move(elem);
            }
            auto var = std::make_unique<VarDecl>();
            var->name = name.text;
            var->loc = name.loc;
            var->file = name.file;
            var->isConst = true;
            var->isGlobal = true;
            var->isExported = exportScope_;
            var->isFileScoped = fileScope_;
        var->isModuleScoped = moduleScope_;
            var->init = std::move(lit);
            match(Tok::Semicolon);
            program.constants.push_back(std::move(var));
            return;
        }
        parseStruct(program, name, false);
        return;
    }
    if (checkIdent("union")) {
        parseStruct(program, name, true);
        return;
    }
    if (checkIdent("enum") || checkIdent("enum_flags")) {
        parseEnum(program, name);
        return;
    }
    if (looksLikeProcDecl()) {
        parseProc(program, name);
        // "#elsewhere" declarations may be followed by notes on the proc.
        while (match(Tok::At)) expectIdent("a note name");
        return;
    }

    // "Vt_Callback :: (data: *void, action: Vt_Action);" aliases a procedure
    // type; it is the bare form of "#type (data: *void, ...)".
    if (check(Tok::LParen)) {
        bool procTypeAlias = peek(1).kind == Tok::RParen;
        if (!procTypeAlias && peek(1).kind == Tok::Identifier &&
            (peek(2).kind == Tok::Colon || peek(2).kind == Tok::ColonEq)) {
            procTypeAlias = true;
        }
        if (!procTypeAlias && peek(1).kind == Tok::Identifier &&
            isBuiltinTypeName(peek(1).text) && peek(2).kind == Tok::RParen) {
            procTypeAlias = true;
        }
        if (procTypeAlias) {
            TypeAliasDecl alias;
            alias.name = name.text;
            alias.isExported = exportScope_;
        alias.isFileScoped = fileScope_;
        alias.isModuleScoped = moduleScope_;
            alias.loc = name.loc;
            alias.file = name.file;
            alias.expr = parseType();
            match(Tok::Semicolon);
            program.aliases.push_back(std::move(alias));
            return;
        }
    }

    // Type alias such as "MyInt :: s64;" or "Vec :: [3] float;".
    // "A :: float.[...]" is a typed array literal, not a type alias, so a
    // builtin type name followed by '.' starts a value expression instead.
    bool typeAlias = check(Tok::Star) || check(Tok::LBracket) ||
                     (check(Tok::Identifier) && isBuiltinTypeName(peek().text) &&
                      peek(1).kind != Tok::Dot);
    if (typeAlias) {
        size_t aliasStart = pos_;
        TypeAliasDecl alias;
        alias.name = name.text;
        alias.isExported = exportScope_;
        alias.isFileScoped = fileScope_;
        alias.isModuleScoped = moduleScope_;
        alias.loc = name.loc;
        alias.file = name.file;
        alias.expr = parseType();
        // "[2] string.[...]" is a typed array literal whose element type is
        // itself an array type, not an alias declaration.
        if (check(Tok::Dot)) {
            pos_ = aliasStart;
        } else {
            expect(Tok::Semicolon, "';'");
            program.aliases.push_back(std::move(alias));
            return;
        }
    }

    auto var = std::make_unique<VarDecl>();
    var->name = name.text;
    var->loc = name.loc;
    var->file = name.file;
    var->isConst = true;
    var->isGlobal = true;
    var->isExported = exportScope_;
    var->isFileScoped = fileScope_;
    var->isModuleScoped = moduleScope_;
    var->init = parseExpr();
    var->typeIsExplicit = false;
    bool blockRun = false;
    if (auto* run = dynamic_cast<RunExpr*>(var->init.get())) blockRun = run->isBlock;
    // A "#string TERM ... TERM" literal or a block-form "#run" needs no ';'.
    if (!match(Tok::Semicolon) && !dynamic_cast<StringLitExpr*>(var->init.get()) &&
        !dynamic_cast<CodeExpr*>(var->init.get()) && !blockRun) {
        error(peek(), std::string("expected ';', got ") + tokenKindName(peek().kind));
    }
    int64_t simpleValue = 0;
    if (evalSimpleConst(var->init.get(), simpleValue)) simpleConsts_[var->name] = simpleValue;
    if (auto* codeExpr = dynamic_cast<CodeExpr*>(var->init.get())) {
        codeLocations_[var->name] = codeExpr->loc;
    }
    program.constants.push_back(std::move(var));
}

void Parser::parseBakeArguments(Program& program, const Token& name) {
    const std::string& directiveText = advance().text; // '#bake_arguments' / '#bake_constants'
    BakedArgsDecl decl;
    decl.name = name.text;
    decl.loc = name.loc;
    decl.file = file_;

    if (directiveText == "bake_constants" || directiveText == "bake_arguments") {
        // Both "#bake_arguments(proc, ...)" and "#bake_arguments proc(...)".
        bool parenthesized = match(Tok::LParen);
        decl.target = expectIdent("a procedure name").text;
        if (!parenthesized) expect(Tok::LParen, "'('");
        // "#bake_arguments(add, $T = int)": the target is followed by a comma.
        match(Tok::Comma);
    }
    while (!check(Tok::RParen)) {
        decl.specs.push_back(parseBakedArgSpec());
        if (!match(Tok::Comma)) break;
    }
    expect(Tok::RParen, "')'");
    expect(Tok::Semicolon, "';'");

    program.bakedArgs.push_back(std::move(decl));
}

BakedArgSpec Parser::parseBakedArgSpec() {
    const Token& param = expectIdent("a compile-time parameter");
    std::string paramName = param.text;
    if (!paramName.empty() && paramName[0] == '$') paramName.erase(0, 1);
    if (paramName.empty()) error(param, "expected a '$' compile-time parameter");

    expect(Tok::Eq, "'='");
    BakedArgSpec spec;
    spec.param = paramName;
    if (check(Tok::Minus) && peek(1).kind == Tok::IntLit) {
        advance();
        spec.isInt = true;
        spec.intValue = -advance().intValue;
    } else if (check(Tok::IntLit)) {
        spec.isInt = true;
        spec.intValue = advance().intValue;
    } else if (checkIdent("true") || checkIdent("false")) {
        spec.isBool = true;
        spec.boolValue = advance().text == "true";
    } else if (check(Tok::Dot)) {
        // "#bake_arguments build_cpp(type = .STATIC_LIBRARY)": an enum value.
        advance();
        spec.enumName = expectIdent("an enum member").text;
    } else if (check(Tok::Identifier) && peek(1).kind == Tok::Dot) {
        std::string enumType = advance().text;
        advance(); // '.'
        spec.enumName = enumType + "." + expectIdent("an enum member").text;
    } else {
        spec.typeExpr = parseType();
    }
    return spec;
}

void Parser::skipInsertScope() {
    if (!match(Tok::Comma)) return;
    if (!matchIdent("scope")) {
        error(peek(), "expected 'scope' after '#insert,'");
    }
    if (match(Tok::LParen)) {
        // "#insert,scope(call)": the call whose scope the code is inserted in.
        int depth = 1;
        while (!atEnd() && depth > 0) {
            if (check(Tok::LParen)) ++depth;
            else if (check(Tok::RParen)) --depth;
            advance();
        }
    }
}

void Parser::parseTopLevelItem(Program& program) {
    usingMemberDecl_ = false;
    // "@Note" / "@Note(args)" before a declaration annotates it; a note may
    // also trail the previous declaration, so it reaches here as its own item.
    while (check(Tok::At)) {
        advance();
        if (check(Tok::Identifier)) advance();
        if (check(Tok::LParen)) {
            int depth = 1;
            advance();
            while (!atEnd() && depth > 0) {
                Tok k = peek().kind;
                if (k == Tok::LParen) ++depth;
                else if (k == Tok::RParen) --depth;
                advance();
            }
        }
    }
    // A note may trail the last declaration of a file or conditional branch
    // ("...; @native(external)").
    if (atEnd() || check(Tok::RBrace)) return;
    if (check(Tok::Directive)) {
        if (peek().text == "import") {
            parseImport(program);
            return;
        }
        if (peek().text == "run") {
            const Token& directive = advance();
            // "#run,stallable" and "#run,host" select where the block runs;
            // Dai executes every top-level "#run" during compilation.
            while (match(Tok::Comma)) {
                if (check(Tok::Identifier)) {
                    advance();
                } else {
                    error(peek(), "expected a '#run' modifier");
                }
            }
            auto proc = std::make_unique<ProcDecl>();
            proc->name = "__run_" + std::to_string(program.procs.size());
            proc->loc = directive.loc;
            proc->isGlobal = true;
            proc->hasBody = true;
            proc->isCompileTime = true;
            bool previousCompileTimeBlock = inCompileTimeBlock_;
            inCompileTimeBlock_ = true;
            if (check(Tok::LBrace)) {
                proc->body = parseBlock();
            } else {
                auto block = std::make_unique<BlockStmt>();
                block->loc = directive.loc;
                block->stmts.push_back(parseStmt());
                proc->body = std::move(block);
            }
            inCompileTimeBlock_ = previousCompileTimeBlock;
            program.procs.push_back(std::move(proc));
            return;
        }
        if (peek().text == "if") {
            parseTopLevelConditional(program);
            return;
        }
        if (peek().text == "assert") {
            auto decl = std::make_unique<AssertDecl>();
            const Token& directive = advance();
            decl->loc = directive.loc;
            decl->file = file_;
            if (match(Tok::LParen)) {
                decl->condition = parseExpr();
                if (match(Tok::Comma)) {
                    decl->message = parseExpr();
                    while (match(Tok::Comma)) parseExpr();
                }
                expect(Tok::RParen, "')'");
            } else {
                decl->condition = parseExpr();
                // Both "#assert cond, "message";" and "#assert cond "message";"
                // occur in existing Jai code; the message is optional.
                if (match(Tok::Comma) || check(Tok::StringLit)) decl->message = parseExpr();
            }
            match(Tok::Semicolon);
            program.asserts.push_back(std::move(decl));
            return;
        }
        if (peek().text == "load") {
            const Token& directive = advance();
            const Token& s = expect(Tok::StringLit, "a file path string after '#load'");
            match(Tok::Semicolon);
            std::string path = s.stringValue;
            bool absolute = !path.empty() && (path[0] == '/' || path[0] == '\\' ||
                                              (path.size() > 1 && path[1] == ':'));
            if (!absolute) {
                // Resolve relative to the file that contains this "#load",
                // which may itself have been loaded from another directory.
                const std::string& base = directive.file.empty() ? file_ : directive.file;
                size_t slash = base.find_last_of("/\\");
                if (slash != std::string::npos) path = base.substr(0, slash + 1) + path;
            }
            if (!dai::sourceFileExists(path)) {
                error(directive, "cannot open '#load' file '" + path + "'");
            }
            // The file is parsed by Sema once the enclosing top-level "#if"
            // branches are resolved, so platform-specific files in unselected
            // branches are never parsed.
            Program::LoadDecl load;
            load.path = path;
            load.file = directive.file.empty() ? file_ : directive.file;
            load.loc = directive.loc;
            program.loads.push_back(std::move(load));
            return;
        }
        if (peek().text == "scope_file" || peek().text == "scope_export" ||
            peek().text == "scope_module") {
            // Scope markers stand alone and apply to the declarations below.
            exportScope_ = peek().text == "scope_export";
            fileScope_ = peek().text == "scope_file";
            moduleScope_ = peek().text == "scope_module";
            advance();
            match(Tok::Semicolon);
            return;
        }
        if (peek().text == "system_library" || peek().text == "library" ||
            peek().text == "foreign_library" ||
            peek().text == "foreign_system_library") {
            advance();
            int depth = 0;
            while (!atEnd()) {
                Tok k = peek().kind;
                if (k == Tok::LParen || k == Tok::LBracket || k == Tok::LBrace) ++depth;
                else if (k == Tok::RParen || k == Tok::RBracket || k == Tok::RBrace) --depth;
                else if (k == Tok::Semicolon && depth <= 0) {
                    advance();
                    break;
                }
                advance();
            }
            return;
        }
        if (peek().text == "add_context") {
            advance();
            while (check(Tok::Identifier) && peek(1).kind == Tok::Colon) {
                StructFieldDecl field;
                field.name = expectIdent("a context field name").text;
                expect(Tok::Colon, "':'");
                field.typeExpr = parseType();
                if (match(Tok::Eq)) field.defaultValue = parseExpr();
                expect(Tok::Semicolon, "';'");
                program.addedContextFields.push_back(std::move(field));
            }
            // "name := value": the type is inferred. Dai's Context already
            // declares the commonly used members, so the declaration is skipped.
            while (check(Tok::Identifier) && peek(1).kind == Tok::ColonEq) {
                advance();
                advance();
                parseExpr();
                expect(Tok::Semicolon, "';'");
            }
            return;
        }
        if (peek().text == "module_parameters") {
            advance();
            // Both lists declare parameters: the first configures the module
            // instance, the second the single program-wide instance. Either may
            // carry a type ("Count: s64 = 1") and a default value.
            auto parseParamList = [&]() {
                expect(Tok::LParen, "'('");
                while (!check(Tok::RParen) && !atEnd()) {
                    const Token& paramName = expectIdent("a module parameter name");
                    auto var = std::make_unique<VarDecl>();
                    var->name = paramName.text;
                    var->loc = paramName.loc;
                    var->file = paramName.file;
                    var->isConst = true;
                    var->isGlobal = true;
                    var->isModuleParam = true;
                    if (match(Tok::Colon)) {
                        // Typed module parameter: "Name: Type = default".
                        var->typeExpr = parseType();
                        if (match(Tok::Eq)) {
                            // "xx EXPR": the value comes from the importer's scope.
                            if (checkIdent("xx")) advance();
                            var->init = parseExpr();
                        } else if (var->typeExpr &&
                                   var->typeExpr->kind == TypeExpr::Kind::Named &&
                                   var->typeExpr->name == "string") {
                            // A required string parameter has no value until an
                            // importer supplies one; an empty string keeps the
                            // module checkable on its own.
                            auto* empty = new StringLitExpr();
                            empty->loc = paramName.loc;
                            var->init = ExprPtr(empty);
                        } else {
                            auto* zero = new IntLitExpr();
                            zero->loc = paramName.loc;
                            zero->value = 0;
                            var->init = ExprPtr(zero);
                        }
                    } else if (match(Tok::ColonEq) || match(Tok::Eq)) {
                        var->init = parseExpr();
                    } else {
                        error(peek(), "expected ':=' or '=' after a module parameter name");
                    }
                    if (auto* codeExpr = dynamic_cast<CodeExpr*>(var->init.get())) {
                        codeLocations_[var->name] = codeExpr->loc;
                    }
                    // A struct body's "#if PARAM" is decided while parsing, so
                    // the declared default must be visible unless the importer
                    // already supplied an override.
                    int64_t simpleValue = 0;
                    if (var->init && simpleConsts_.find(var->name) == simpleConsts_.end() &&
                        evalSimpleConst(var->init.get(), simpleValue)) {
                        simpleConsts_[var->name] = simpleValue;
                    }
                    program.constants.push_back(std::move(var));
                    if (!match(Tok::Comma)) break;
                }
                expect(Tok::RParen, "')'");
            };
            parseParamList();
            if (check(Tok::LParen)) parseParamList();
            // "#module_parameters (...) { ... }": the braced block holds the
            // declarations that the parameters scope over.
            if (check(Tok::LBrace)) {
                advance();
                while (!check(Tok::RBrace) && !atEnd()) parseTopLevelItem(program);
                expect(Tok::RBrace, "'}'");
            }
            match(Tok::Semicolon);
            return;
        }
        if (peek().text == "no_reset") {
            // "#no_reset name ...": globals always start from their initializer
            // here, so the directive only needs to be skipped.
            advance();
            parseTopLevelItem(program);
            return;
        }
        if (peek().text == "poke_name") {
            // "#poke_name Module proc;": modules share one namespace here, so
            // the injected name is already visible; the directive is a no-op.
            advance();
            int depth = 0;
            while (!atEnd()) {
                Tok k = peek().kind;
                if (k == Tok::LParen || k == Tok::LBracket || k == Tok::LBrace) ++depth;
                else if (k == Tok::RParen || k == Tok::RBracket || k == Tok::RBrace) --depth;
                else if (k == Tok::Semicolon && depth <= 0) {
                    advance();
                    break;
                }
                advance();
            }
            return;
        }
        if (peek().text == "placeholder") {
            // "#placeholder NAME;": NAME is usually supplied by a build string.
            // Without one it stands for an empty code fragment, so that
            // "#insert NAME" and "#code NAME" still work while checking.
            advance();
            std::string name;
            Token nameToken;
            nameToken.loc = peek().loc;
            if (check(Tok::Identifier)) {
                nameToken = advance();
                name = nameToken.text;
            }
            match(Tok::Semicolon);
            if (!name.empty()) {
                auto var = std::make_unique<VarDecl>();
                var->name = name;
                var->loc = nameToken.loc;
                var->file = nameToken.file;
                var->isConst = true;
                auto code = std::make_unique<CodeExpr>();
                code->loc = nameToken.loc;
                code->fragment = makeCodeFragment();
                var->init = std::move(code);
                program.constants.push_back(std::move(var));
            }
            return;
        }
        if (peek().text == "program_export") {
            // "#program_export" / "#program_export "Name"" applies to the
            // declaration that follows and keeps its link-time symbol name.
            advance();
            std::string exportName;
            if (check(Tok::StringLit)) exportName = advance().stringValue;
            match(Tok::Semicolon);
            size_t before = program.procs.size();
            parseTopLevelItem(program);
            for (size_t i = before; i < program.procs.size(); ++i) {
                ProcDecl* proc = program.procs[i].get();
                if (proc->isForeign) continue;
                proc->isProgramExport = true;
                if (!exportName.empty()) proc->exportName = exportName;
            }
            return;
        }
        if (peek().text == "code") {
            const Token& directive = advance();
            const Token& s = expect(Tok::StringLit, "a string literal after '#code'");
            parseCodeTopLevel(program, s.stringValue,
                              file_ + ":" + std::to_string(directive.loc.line));
            return;
        }
        if (peek().text == "insert") {
            // "#insert #run macro(...)": the operand is executed at compile time
            // and the declarations it produces are spliced in here.
            const Token& directive = advance();
            Program::CodeInsert insert;
            insert.loc = directive.loc;
            insert.file = file_;
            insert.expr = parseExpr();
            match(Tok::Semicolon);
            program.inserts.push_back(std::move(insert));
            return;
        }
        error(peek(), "unsupported top-level directive '#" + peek().text + "'");
    }

    if (check(Tok::Semicolon)) {
        advance();
        return;
    }

    // "using,only(...) <declaration>;" / "using,except(...) <declaration>;"
    // narrows which names a re-export exposes. Names already share one flat
    // application scope here, so only the declaration itself matters.
    if (checkIdent("using") && peek(1).kind == Tok::Comma) {
        advance(); // 'using'
        advance(); // ','
        if (!checkIdent("only") && !checkIdent("except")) {
            error(peek(), "expected 'only' or 'except' after 'using,'");
        }
        advance();
        if (match(Tok::LParen)) {
            int depth = 1;
            while (!atEnd() && depth > 0) {
                Tok k = peek().kind;
                if (k == Tok::LParen) {
                    ++depth;
                } else if (k == Tok::RParen) {
                    --depth;
                }
                advance();
            }
        }
        // "using,only(...) Mod;" re-exports an already loaded module, which
        // needs no further declaration.
        if (check(Tok::Identifier) &&
            (peek(1).kind == Tok::Semicolon || peek(1).kind == Tok::Dot)) {
            while (!check(Tok::Semicolon) && !atEnd() && !check(Tok::RBrace)) advance();
            match(Tok::Semicolon);
            return;
        }
        parseTopLevelItem(program);
        return;
    }

    // "using #import "Mod";" brings a module's names into scope. There is one
    // flat application scope here, so only the import itself matters.
    if (checkIdent("using") && peek(1).kind == Tok::Directive) {
        advance(); // 'using'
        parseExpr();
        match(Tok::Semicolon);
        return;
    }

    // "using _Basics;" re-exports a whole module. Names already share one flat
    // application scope here, so the statement is skipped.
    if (checkIdent("using") && peek(1).kind == Tok::Identifier &&
        peek(2).kind == Tok::Semicolon) {
        advance();
        advance();
        advance();
        return;
    }

    // "using A.b.c;" imports named members of a module. Names already share one
    // flat application scope here, so the statement is skipped entirely.
    if (checkIdent("using") && peek(1).kind == Tok::Identifier && peek(2).kind == Tok::Dot) {
        bool plainImport = true;
        for (int i = 3; i < 64; ++i) {
            Tok k = peek(i).kind;
            if (k == Tok::Semicolon) break;
            if (k == Tok::ColonColon || k == Tok::LBrace || k == Tok::RBrace ||
                k == Tok::End) {
                plainImport = false;
                break;
            }
        }
        if (plainImport) {
            advance(); // 'using'
            while (!check(Tok::Semicolon) && !atEnd() && !check(Tok::RBrace)) advance();
            match(Tok::Semicolon);
            return;
        }
    }

    // "using Alias :: #import "Module";" re-exports the module's names here.
    // "using Name :: <declaration>" re-exports any declaration; names already
    // share one flat application scope, so the keyword is simply skipped.
    if (checkIdent("using") && peek(1).kind == Tok::Identifier &&
        peek(2).kind == Tok::ColonColon) {
        advance();
        usingMemberDecl_ = true;
    }

    // "using name: Type;" declares a global whose struct fields are promoted
    // into the enclosing scope ("modules/Wayland/client-core.jai").
    bool globalUsing = false;
    if (checkIdent("using") && peek(1).kind == Tok::Identifier &&
        (peek(2).kind == Tok::Colon || peek(2).kind == Tok::ColonEq)) {
        advance();
        globalUsing = true;
    }

    if (!check(Tok::Identifier)) {
        error(peek(), "expected a declaration");
    }

    const Token& name = advance();
    if (name.text == "operator" &&
        (isOverloadableOperator(peek().kind) || peek().kind == Tok::LBracket ||
         (peek().kind == Tok::Star && peek(1).kind == Tok::LBracket))) {
        parseOperator(program, name);
        return;
    }
    if (check(Tok::ColonColon) || check(Tok::Comma)) {
        if (check(Tok::Comma)) {
            // "a, b :: value;" declares several constants; "a, b : Type;" (and
            // "a, b : Type : value;") declares several globals of one type.
            std::vector<Token> names;
            names.push_back(name);
            while (match(Tok::Comma)) names.push_back(expectIdent("a name"));
            if (match(Tok::ColonColon)) {
                parseTopLevelConstants(program, names);
                return;
            }
            if (match(Tok::Colon)) {
                TypeExprPtr type = parseType();
                bool typedConstant = false;
                ExprPtr init;
                if (match(Tok::Eq)) {
                    init = parseExpr();
                } else if (match(Tok::Colon)) {
                    init = parseExpr();
                    typedConstant = true;
                }
                const bool hasInit = init != nullptr;
                for (size_t i = 0; i < names.size(); ++i) {
                    auto multi = std::make_unique<VarDecl>();
                    multi->name = names[i].text;
                    multi->loc = names[i].loc;
                    multi->file = names[i].file;
                    multi->isGlobal = true;
                    multi->isConst = typedConstant;
                    multi->isExported = exportScope_;
                    multi->isFileScoped = fileScope_;
                    multi->isModuleScoped = moduleScope_;
                    multi->isUsing = globalUsing;
                    multi->typeExpr = cloneTypeExpr(type.get());
                    multi->typeIsExplicit = true;
                    if (i == 0) {
                        multi->init = std::move(init);
                    } else if (hasInit) {
                        // Every name takes a copy of the initializer.
                        Expr* first = typedConstant ? program.constants.back()->init.get()
                                                    : program.globals.back()->init.get();
                        AstCloner cloner;
                        multi->init = cloner.expr(first);
                    }
                    if (typedConstant) {
                        program.constants.push_back(std::move(multi));
                    } else {
                        program.globals.push_back(std::move(multi));
                    }
                }
                match(Tok::Semicolon);
                return;
            }
            error(peek(), "expected '::' or ':' after global names");
        }
        parseTopLevel(program, name);
        return;
    }

    // "name := struct { ... }" names an anonymous struct/union type.
    if (check(Tok::ColonEq) && peek(1).kind == Tok::Identifier &&
        (peek(1).text == "struct" || peek(1).text == "union") &&
        peek(2).kind == Tok::LBrace) {
        advance(); // ':='
        TypeAliasDecl alias;
        alias.name = name.text;
        alias.loc = name.loc;
        alias.file = name.file;
        alias.expr = parseType();
        match(Tok::Semicolon);
        program.aliases.push_back(std::move(alias));
        return;
    }

    auto var = std::make_unique<VarDecl>();
    var->name = name.text;
    var->loc = name.loc;
    var->file = name.file;
    var->isGlobal = true;
    var->isExported = exportScope_;
    var->isFileScoped = fileScope_;
    var->isModuleScoped = moduleScope_;
    var->isUsing = globalUsing;

    // "NAME : Type : value" declares a typed compile-time constant.
    bool typedConstant = false;
    if (check(Tok::ColonEq)) {
        advance();
        var->init = parseExpr();
    } else if (match(Tok::Colon)) {
        var->typeExpr = parseType();
        var->typeIsExplicit = true;
        if (match(Tok::Eq)) {
            var->init = parseExpr();
        } else if (match(Tok::Colon)) {
            var->init = parseExpr();
            typedConstant = true;
        }
    } else {
        error(peek(), "expected '::', ':=' or ':' after a global name");
    }
    // Global directives such as "#align 64" follow the type. Only directives
    // that belong to the declaration are consumed here; anything else (for
    // example a following "#import") starts the next top-level item.
    while (check(Tok::Directive) &&
           (peek().text == "align" || peek().text == "elsewhere")) {
        const Token& d = advance();
        if (d.text == "align" && check(Tok::IntLit)) {
            var->explicitAlign = static_cast<int>(advance().intValue);
        } else if (d.text == "elsewhere") {
            // "name: Type #elsewhere Library" declares storage that belongs to
            // another library; "#elsewhere library "SYMBOL"" names the symbol.
            var->isExtern = true;
            if (checkIdent("library")) advance();
            // The library name may or may not be followed by a symbol string.
            if (check(Tok::Identifier) && peek(1).kind == Tok::StringLit) advance();
            if (check(Tok::StringLit)) {
                var->externSymbol = advance().stringValue;
            } else if (check(Tok::Identifier)) {
                advance(); // library name
            }
        }
    }
    // A "#string TERM ... TERM" initializer needs no trailing semicolon.
    // An anonymous struct/union/enum type consumes its own closing ';'.
    bool endedWithBrace = previous().kind == Tok::RBrace;
    if (!match(Tok::Semicolon) && !dynamic_cast<StringLitExpr*>(var->init.get()) &&
        !dynamic_cast<CodeExpr*>(var->init.get()) && !endedWithBrace) {
        error(peek(), std::string("expected ';', got ") + tokenKindName(peek().kind));
    }
    if (typedConstant) {
        var->isConst = true;
        int64_t simpleValue = 0;
        if (evalSimpleConst(var->init.get(), simpleValue)) {
            simpleConsts_[var->name] = simpleValue;
        }
        program.constants.push_back(std::move(var));
        return;
    }
    program.globals.push_back(std::move(var));
}

Program Parser::parseProgram() {
    Program program;
    program.file = file_;
    currentProgram_ = &program;

    while (!atEnd()) parseTopLevelItem(program);

    return program;
}

// ---------------------------------------------------------------------------
// Statements
// ---------------------------------------------------------------------------

StmtPtr Parser::parseBlock() {
    SourceLoc loc = peek().loc;
    expect(Tok::LBrace, "'{'");
    auto block = std::make_unique<BlockStmt>();
    block->loc = loc;
    while (!check(Tok::RBrace) && !atEnd()) {
        block->stmts.push_back(parseStmt());
    }
    expect(Tok::RBrace, "'}'");
    return block;
}

bool Parser::mixedDeclAhead() const {
    int last = static_cast<int>(tokens_.size()) - 1;
    auto kindAt = [&](int index) -> Tok {
        if (index < 0) index = 0;
        if (index > last) index = last;
        return tokens_[index].kind;
    };
    int i = static_cast<int>(pos_);
    bool marked = false;
    int names = 0;
    for (;;) {
        if (kindAt(i) != Tok::Identifier) return false;
        ++i;
        ++names;
        // "name=" / "name:" mark a single entry of a mixed declaration. The
        // marker may also sit right before the list terminator:
        // "num, success= := parse_int(*token);".
        if (kindAt(i) == Tok::Eq &&
            (kindAt(i + 1) == Tok::Comma || kindAt(i + 1) == Tok::ColonEq ||
             kindAt(i + 1) == Tok::Eq || kindAt(i + 1) == Tok::Colon)) {
            marked = true;
            ++i;
        } else if (kindAt(i) == Tok::Colon && kindAt(i + 1) == Tok::Comma) {
            marked = true;
            ++i;
        }
        if (kindAt(i) == Tok::Comma) {
            ++i;
            continue;
        }
        break;
    }
    if (!marked || names < 2) return false;
    Tok k = kindAt(i);
    return k == Tok::ColonEq || k == Tok::Eq || k == Tok::Colon;
}

StmtPtr Parser::parseDeclStmt() {
    // A leading backtick on a declaration ("`x := ...") makes the declared
    // name belong to the macro caller's scope; it is not an expression marker.
    bool callerScopeDecl = backtickNext_;
    backtickNext_ = false;
    SourceLoc loc = peek().loc;
    auto decl = std::make_unique<DeclStmt>();
    decl->loc = loc;

    std::vector<std::string> names;
    std::vector<SourceLoc> locs;
    // 0 = declare, 1 = assign to an existing variable, 2 = declare with a
    // default value and then assign.
    std::vector<int> modes;
    for (;;) {
        // Each name may carry its own backtick ("`s, `e := f();").
        if (check(Tok::Backtick)) {
            advance();
            callerScopeDecl = true;
        }
        const Token& n = expectIdent("a variable name");
        names.push_back(n.text);
        locs.push_back(n.loc);
        int mode = 0;
        if (check(Tok::Eq) &&
            (peek(1).kind == Tok::Comma || peek(1).kind == Tok::ColonEq ||
             peek(1).kind == Tok::Eq || peek(1).kind == Tok::Colon)) {
            advance();
            mode = 1;
        } else if (check(Tok::Colon) && peek(1).kind == Tok::Comma) {
            advance();
            mode = 2;
        }
        modes.push_back(mode);
        if (!match(Tok::Comma)) break;
    }

    bool mixed = false;
    for (int m : modes) {
        if (m != 0) mixed = true;
    }
    if (mixed) {
        // "a, b=, c := 1, 2, 3;": each name declares or assigns individually.
        int defaultMode = 0;
        bool hasValues = true;
        if (match(Tok::ColonEq)) {
            defaultMode = 0;
        } else if (match(Tok::Eq)) {
            defaultMode = 1;
        } else {
            expect(Tok::Colon, "':=' or '='");
            defaultMode = 2;
            hasValues = false;
        }
        std::vector<ExprPtr> values;
        if (hasValues) {
            for (;;) {
                values.push_back(parseExpr());
                if (!match(Tok::Comma)) break;
            }
        }
        expect(Tok::Semicolon, "';'");
        if (!values.empty() && values.size() != names.size()) {
            if (values.size() == 1 && names.size() > 1) {
                // "... a:, b:, c = f();": a single call may return one value
                // per name.  Route it through temporaries so the existing
                // multiple-return handling can unpack it.
                auto seq = std::make_unique<BlockStmt>();
                seq->loc = loc;
                seq->scoped = false;
                auto temps = std::make_unique<DeclStmt>();
                temps->loc = loc;
                std::vector<std::string> tempNames;
                for (size_t i = 0; i < names.size(); ++i) {
                    std::string temp = "__multi_" +
                                       std::to_string(multiTempCounter_++) + "_" +
                                       std::to_string(i);
                    tempNames.push_back(temp);
                    auto tempVar = std::make_unique<VarDecl>();
                    tempVar->name = temp;
                    tempVar->loc = locs[i];
                    temps->vars.push_back(std::move(tempVar));
                }
                temps->initExprs.push_back(std::move(values[0]));
                seq->stmts.push_back(std::move(temps));
                for (size_t i = 0; i < names.size(); ++i) {
                    int mode = modes[i] == 0 ? defaultMode : modes[i];
                    auto value = std::make_unique<IdentExpr>();
                    value->loc = locs[i];
                    value->name = tempNames[i];
                    if (mode == 1) {
                        auto assign = std::make_unique<AssignExpr>();
                        assign->loc = locs[i];
                        assign->op = Tok::Eq;
                        auto target = std::make_unique<IdentExpr>();
                        target->loc = locs[i];
                        target->name = names[i];
                        assign->target = std::move(target);
                        assign->value = std::move(value);
                        auto stmt = std::make_unique<ExprStmt>();
                        stmt->loc = locs[i];
                        stmt->expr = std::move(assign);
                        seq->stmts.push_back(std::move(stmt));
                        continue;
                    }
                    auto one = std::make_unique<DeclStmt>();
                    one->loc = locs[i];
                    auto var = std::make_unique<VarDecl>();
                    var->name = names[i];
                    var->loc = locs[i];
                    one->vars.push_back(std::move(var));
                    one->initExprs.push_back(std::move(value));
                    seq->stmts.push_back(std::move(one));
                }
                return seq;
            }
            error(peek(), "the number of initializers does not match the number of variables");
        }
        auto seq = std::make_unique<BlockStmt>();
        seq->loc = loc;
        seq->scoped = false;
        for (size_t i = 0; i < names.size(); ++i) {
            int mode = modes[i] == 0 ? defaultMode : modes[i];
            ExprPtr value;
            if (!values.empty()) value = std::move(values[i]);
            if (mode == 1) {
                auto assign = std::make_unique<AssignExpr>();
                assign->loc = locs[i];
                assign->op = Tok::Eq;
                auto target = std::make_unique<IdentExpr>();
                target->loc = locs[i];
                target->name = names[i];
                assign->target = std::move(target);
                assign->value = std::move(value);
                auto stmt = std::make_unique<ExprStmt>();
                stmt->loc = locs[i];
                stmt->expr = std::move(assign);
                seq->stmts.push_back(std::move(stmt));
                continue;
            }
            auto one = std::make_unique<DeclStmt>();
            one->loc = locs[i];
            auto var = std::make_unique<VarDecl>();
            var->name = names[i];
            var->loc = locs[i];
            one->vars.push_back(std::move(var));
            if (value) one->initExprs.push_back(std::move(value));
            seq->stmts.push_back(std::move(one));
        }
        return seq;
    }

    if (match(Tok::ColonEq)) {
        for (;;) {
            decl->initExprs.push_back(parseExpr());
            if (!match(Tok::Comma)) break;
        }
    } else {
        expect(Tok::Colon, "':' or ':='");
        if (match(Tok::Eq)) {
            // "name: = expr;" infers the type from an explicit initializer.
            for (;;) {
                decl->initExprs.push_back(parseExpr());
                if (!match(Tok::Comma)) break;
            }
            for (size_t i = 0; i < names.size(); ++i) {
                auto var = std::make_unique<VarDecl>();
                var->name = names[i];
                var->loc = locs[i];
                decl->vars.push_back(std::move(var));
            }
            if (decl->initExprs.size() != 1 &&
                decl->initExprs.size() != decl->vars.size()) {
                error(peek(), "the number of initializers does not match the number of variables");
            }
            expect(Tok::Semicolon, "';'");
            return decl;
        }
        TypeExprPtr type = parseType();
        int explicitAlign = 0;
        while (check(Tok::Directive)) {
            const Token& d = advance();
            if (d.text == "align" && check(Tok::IntLit)) {
                explicitAlign = static_cast<int>(advance().intValue);
            }
        }
        for (size_t i = 0; i < names.size(); ++i) {
            auto var = std::make_unique<VarDecl>();
            var->name = names[i];
            var->loc = locs[i];
            var->typeExpr = cloneTypeExpr(type.get());
            var->typeIsExplicit = true;
            var->explicitAlign = explicitAlign;
            decl->vars.push_back(std::move(var));
        }
        if (match(Tok::Eq)) {
            for (;;) {
                decl->initExprs.push_back(parseExpr());
                if (!match(Tok::Comma)) break;
            }
        } else if (match(Tok::Colon)) {
            // "name : Type : value;" declares a typed constant. Each variable
            // gets its own copy so Sema can fold it like "name :: value;".
            decl->initExprs.push_back(parseExpr());
            for (auto& var : decl->vars) {
                var->isConst = true;
                AstCloner cloner;
                var->init = cloner.expr(decl->initExprs[0].get());
            }
        }
        expect(Tok::Semicolon, "';'");
        return decl;
    }

    for (size_t i = 0; i < names.size(); ++i) {
        auto var = std::make_unique<VarDecl>();
        var->name = names[i];
        var->loc = locs[i];
        decl->vars.push_back(std::move(var));
    }
    if (decl->initExprs.size() != 1 && decl->initExprs.size() != decl->vars.size()) {
        error(peek(), "the number of initializers does not match the number of variables");
    }
    // A "#string TERM ... TERM" initializer needs no trailing semicolon.
    if (!match(Tok::Semicolon) &&
        !(decl->initExprs.size() == 1 &&
          (dynamic_cast<StringLitExpr*>(decl->initExprs[0].get()) ||
           dynamic_cast<CodeExpr*>(decl->initExprs[0].get())))) {
        error(peek(), std::string("expected ';', got ") + tokenKindName(peek().kind));
    }
    if (callerScopeDecl) {
        for (auto& v : decl->vars) v->callerScope = true;
    }
    return decl;
}

StmtPtr Parser::parseIfStmt() {
    bool compileTime = false;
    SourceLoc loc;
    if (check(Tok::Directive) && peek().text == "if") {
        loc = advance().loc;
        compileTime = true;
    } else {
        loc = advance().loc; // 'if'
    }

    auto stmt = std::make_unique<IfStmt>();
    stmt->loc = loc;
    stmt->isCompileTime = compileTime;

    if (check(Tok::Directive) && peek().text == "complete") advance();

    if (!compileTime && ifCaseAhead()) return parseIfCaseBody(loc);

    bool previousNoAnonProc = noAnonProc_;
    noAnonProc_ = true;
    stmt->cond = parseExpr();
    noAnonProc_ = previousNoAnonProc;
    matchIdent("then");

    // A compile-time condition whose value is already known decides the branch
    // here, while parsing: an unselected branch's "#import"s must never be
    // loaded (public-window's "#if OS == .LINUX X11 :: #import "X11";").
    int64_t knownCondition = 0;
    if (compileTime && evalSimpleConst(stmt->cond.get(), knownCondition)) {
        auto skipBranch = [&]() {
            if (check(Tok::LBrace)) {
                int close = findMatching(static_cast<int>(pos_), Tok::LBrace, Tok::RBrace);
                if (close < 0) error(peek(), "unterminated '#if' block");
                pos_ = static_cast<size_t>(close) + 1;
                return;
            }
            // An unbraced branch is one statement. When that statement is a
            // block statement ("#if false if c { ... }"), it ends at the "}"
            // closing its body; the ";" searched for below would belong to the
            // statement after it and swallow that one instead.
            const bool blockStatement = checkIdent("if") || checkIdent("ifx") ||
                                        checkIdent("while") || checkIdent("for");
            int depth = 0;
            while (!atEnd()) {
                Tok k = peek().kind;
                if (k == Tok::LParen || k == Tok::LBracket || k == Tok::LBrace) {
                    ++depth;
                    advance();
                    continue;
                }
                if (k == Tok::RParen || k == Tok::RBracket || k == Tok::RBrace) {
                    if (depth == 0) {
                        if (k == Tok::RBrace) advance();
                        break;
                    }
                    --depth;
                    advance();
                    if (depth == 0 && k == Tok::RBrace && blockStatement) {
                        // "if c { ... } else { ... }" is still one statement.
                        if (checkIdent("else")) continue;
                        break;
                    }
                    continue;
                }
                if (k == Tok::Semicolon && depth == 0) {
                    advance();
                    break;
                }
                advance();
            }
        };
        if (knownCondition) {
            stmt->thenBranch = parseStmt();
            if (matchIdent("else")) {
                if (check(Tok::Directive) && peek().text == "if") {
                    // Parse the dead chain to consume it; its own conditions skip
                    // the branches they rule out.
                    auto dead = parseIfStmt();
                    (void)dead;
                } else {
                    skipBranch();
                }
            }
        } else {
            skipBranch();
            if (matchIdent("else")) {
                if (check(Tok::Directive) && peek().text == "if") {
                    stmt->elseBranch = parseIfStmt();
                } else {
                    stmt->elseBranch = parseStmt();
                }
            }
        }
        return stmt;
    }

    stmt->thenBranch = parseStmt();
    if (matchIdent("else")) {
        if (compileTime && check(Tok::Directive) && peek().text == "if") {
            stmt->elseBranch = parseIfStmt();
        } else {
            stmt->elseBranch = parseStmt();
        }
    }
    return stmt;
}

// "if SUBJECT == { case VALUE; ... }". The "ifx" spelling is a statement too
// ("ifx mode == { case .A; ... }"), so both entry points share this body.
StmtPtr Parser::parseIfCaseBody(const SourceLoc& loc) {
    auto caseStmt = std::make_unique<IfCaseStmt>();
    caseStmt->loc = loc;
    caseStmt->subject = parseComparison();
    expect(Tok::EqEq, "'=='");
    expect(Tok::LBrace, "'{'");
    while (!check(Tok::RBrace) && !atEnd()) {
        CaseClause clause;
        if (!matchIdent("case")) error(peek(), "expected 'case' in an if-case statement");
        if (!check(Tok::Semicolon)) {
            clause.values.push_back(parseExpr());
            while (match(Tok::Comma)) clause.values.push_back(parseExpr());
        }
        expect(Tok::Semicolon, "';'");
        for (;;) {
            if (check(Tok::RBrace) || atEnd()) break;
            if (check(Tok::Directive) && peek().text == "through") {
                advance();
                expect(Tok::Semicolon, "';'");
                clause.through = true;
                break;
            }
            if (checkIdent("case")) break;
            clause.body.push_back(parseStmt());
        }
        caseStmt->cases.push_back(std::move(clause));
    }
    expect(Tok::RBrace, "'}'");
    return caseStmt;
}

StmtPtr Parser::parseWhileStmt() {
    SourceLoc loc = advance().loc;
    auto stmt = std::make_unique<WhileStmt>();
    stmt->loc = loc;
    // "while cond := expr { ... }" and its macro form "while `cond := ...".
    match(Tok::Backtick);
    if (check(Tok::Identifier) && peek(1).kind == Tok::ColonEq) {
        stmt->condName = advance().text;
        advance();
    }
    bool previousNoAnonProc = noAnonProc_;
    noAnonProc_ = true;
    stmt->cond = parseExpr();
    noAnonProc_ = previousNoAnonProc;
    stmt->body = parseStmt();
    return stmt;
}

StmtPtr Parser::parseForStmt() {
    SourceLoc loc = advance().loc; // 'for'
    auto stmt = std::make_unique<ForStmt>();
    stmt->loc = loc;
    stmt->fromMacroBody = inExpandMacroBody_;

    stmt->reverse = match(Tok::Lt);
    stmt->byPointer = match(Tok::Star);

    // "for :name ..." dispatches to the for-expansion macro "name".
    if (match(Tok::Colon)) {
        // The macro may be named through a module: "for: U.utf8_iter text".
        Token first = expectIdent("a for-expansion macro name");
        std::string name = first.text;
        while (check(Tok::Dot) && peek(1).kind == Tok::Identifier) {
            advance(); // '.'
            name = advance().text;
        }
        stmt->macroName = name;
    }

    auto skipBacktick = [&]() {
        if (check(Tok::Backtick)) advance();
    };

    skipBacktick();
    if (match(Tok::Star)) {
        stmt->byPointer = true;
        skipBacktick();
        stmt->varName = expectIdent("an iteration variable").text;
        expect(Tok::Colon, "':'");
    } else if (check(Tok::Identifier) &&
               (peek(1).kind == Tok::Colon || peek(1).kind == Tok::Comma)) {
        stmt->varName = advance().text;
        if (match(Tok::Comma)) {
            skipBacktick();
            stmt->indexName = expectIdent("an index variable").text;
        }
        expect(Tok::Colon, "':'");
    }

    bool previousNoAnonProc = noAnonProc_;
    noAnonProc_ = true;
    stmt->rangeStart = parseExpr();
    if (match(Tok::DotDot)) {
        stmt->mode = ForStmt::Mode::Range;
        stmt->rangeEnd = parseExpr();
    } else {
        stmt->mode = ForStmt::Mode::Array;
        stmt->arrayExpr = std::move(stmt->rangeStart);
    }
    noAnonProc_ = previousNoAnonProc;

    // Iteration directives ("for i: 0..N #no_abc { ... }") sit between the
    // loop header and its body and only relax run-time checks.
    while (check(Tok::Directive)) advance();

    stmt->body = parseStmt();
    return stmt;
}

StmtPtr Parser::parseForExpansionStmt() {
    SourceLoc loc = advance().loc; // 'for_expansion'
    auto stmt = std::make_unique<ForExpansionStmt>();
    stmt->loc = loc;

    stmt->reverse = match(Tok::Lt);

    if (check(Tok::Identifier) &&
        (peek(1).kind == Tok::Colon || peek(1).kind == Tok::Comma)) {
        stmt->varName = advance().text;
        if (match(Tok::Comma)) {
            stmt->indexName = expectIdent("an index variable").text;
        }
        expect(Tok::Colon, "':'");
    }

    ExprPtr first = parseExpr();
    if (match(Tok::DotDot)) {
        stmt->isRange = true;
        stmt->rangeStart = std::move(first);
        stmt->rangeEnd = parseExpr();
    } else {
        stmt->isRange = false;
        stmt->arrayExpr = std::move(first);
    }

    stmt->body = parseStmt();
    return stmt;
}

StmtPtr Parser::parseForFieldsStmt() {
    SourceLoc loc = advance().loc; // 'for_fields'
    auto stmt = std::make_unique<ForFieldsStmt>();
    stmt->loc = loc;
    stmt->varName = expectIdent("a loop variable").text;
    expect(Tok::Colon, "':'");
    stmt->infoExpr = parseExpr();
    stmt->body = parseStmt();
    return stmt;
}

StmtPtr Parser::parseReturnStmt() {
    SourceLoc loc = advance().loc;
    auto stmt = std::make_unique<ReturnStmt>();
    stmt->loc = loc;
    if (!check(Tok::Semicolon)) {
        for (;;) {
            stmt->values.push_back(parseExpr());
            if (!match(Tok::Comma)) break;
        }
    }
    expect(Tok::Semicolon, "';'");
    return stmt;
}

StmtPtr Parser::parseDeferStmt() {
    SourceLoc loc = advance().loc;
    auto stmt = std::make_unique<DeferStmt>();
    stmt->loc = loc;
    if (check(Tok::LBrace)) {
        stmt->body = parseBlock();
    } else {
        // "defer if cond stmt;" defers any statement, not just an expression.
        stmt->body = parseStmt();
    }
    return stmt;
}

StmtPtr Parser::parseAsmStmt() {
    const Token& directive = advance(); // '#asm'
    auto stmt = std::make_unique<AsmStmt>();
    stmt->loc = directive.loc;
    // Optional feature list: "#asm AVX, AVX2 { ... }".
    while (check(Tok::Identifier) || check(Tok::Comma)) {
        if (check(Tok::Identifier)) stmt->features.push_back(advance().text);
        else advance();
    }
    if (!check(Tok::LBrace)) error(peek(), "expected '{' after '#asm'");
    advance();
    while (!check(Tok::RBrace) && !atEnd()) {
        if (match(Tok::Semicolon)) continue;
        AsmInstr instr;
        instr.loc = peek().loc;
        if (check(Tok::Identifier) && peek(1).kind == Tok::Colon &&
            peek(2).kind == Tok::Identifier) {
            // "name: type [=== value];"
            instr.kind = AsmInstr::Kind::Declare;
            instr.name = advance().text;
            advance(); // ':'
            instr.typeName = advance().text;
            if (check(Tok::EqEq) && peek(1).kind == Tok::Eq) {
                advance();
                advance();
                instr.operands.push_back(parseAsmOperand());
            }
            match(Tok::Semicolon);
        } else if (check(Tok::Identifier) && peek(1).kind == Tok::EqEq &&
                   peek(2).kind == Tok::Eq) {
            // "variable === register;"
            instr.kind = AsmInstr::Kind::Bind;
            instr.name = advance().text;
            advance();
            advance();
            instr.operands.push_back(parseAsmOperand());
            match(Tok::Semicolon);
        } else {
            instr.kind = AsmInstr::Kind::Instruction;
            const Token& mnemonic = expectIdent("an assembly mnemonic");
            instr.mnemonic = mnemonic.text;
            if (match(Tok::Dot)) {
                instr.suffix = expectIdent("an instruction size suffix").text;
            }
            while (!check(Tok::Semicolon) && !check(Tok::RBrace) && !atEnd()) {
                instr.operands.push_back(parseAsmOperand());
                if (!match(Tok::Comma)) break;
            }
            match(Tok::Semicolon);
        }
        stmt->instrs.push_back(std::move(instr));
    }
    expect(Tok::RBrace, "'}'");
    match(Tok::Semicolon);
    return stmt;
}

AsmOperand Parser::parseAsmOperand() {
    AsmOperand op;
    if (match(Tok::LBracket)) {
        op.kind = AsmOperand::Kind::Memory;
        op.memBase = expectIdent("a memory base register").text;
        while (check(Tok::Plus) || check(Tok::Minus)) {
            int64_t sign = check(Tok::Minus) ? -1 : 1;
            advance();
            if (check(Tok::Identifier)) {
                op.memIndex = advance().text;
                op.memScale = 1;
                if (match(Tok::Star)) {
                    const Token& scale = expect(Tok::IntLit, "an address scale");
                    op.memScale = scale.intValue;
                }
            } else if (check(Tok::IntLit)) {
                op.memDisp += sign * advance().intValue;
            } else {
                error(peek(), "expected an index register or displacement");
            }
        }
        expect(Tok::RBracket, "']'");
        return op;
    }
    bool negative = false;
    if (match(Tok::Minus)) negative = true;
    if (check(Tok::IntLit)) {
        op.kind = AsmOperand::Kind::Immediate;
        op.intValue = advance().intValue;
        if (negative) op.intValue = -op.intValue;
        return op;
    }
    if (check(Tok::FloatLit)) {
        op.kind = AsmOperand::Kind::Immediate;
        op.isFloat = true;
        op.floatValue = advance().floatValue;
        if (negative) op.floatValue = -op.floatValue;
        return op;
    }
    if (negative) error(peek(), "expected a number after '-'");
    op.kind = AsmOperand::Kind::Register;
    op.name = expectIdent("an assembly operand").text;
    if (match(Tok::Colon)) {
        op.isDestDecl = true;
        if (check(Tok::Identifier)) op.declType = advance().text;
        if (check(Tok::EqEq) && peek(1).kind == Tok::Eq) {
            advance();
            advance();
            op.hasBind = true;
            bool negate = match(Tok::Minus);
            if (check(Tok::IntLit)) {
                op.bindIsImmediate = true;
                op.bindInt = advance().intValue;
                if (negate) op.bindInt = -op.bindInt;
            } else if (check(Tok::FloatLit)) {
                op.bindIsImmediate = true;
                op.bindInt = static_cast<int64_t>(advance().floatValue);
            } else {
                op.bindName = expectIdent("a bound register").text;
            }
        }
    }
    return op;
}

StmtPtr Parser::parseBytesStmt() {
    const Token& directive = advance(); // '#bytes'
    auto stmt = std::make_unique<BytesStmt>();
    stmt->loc = directive.loc;
    // Optional flags: "#bytes,no_align".
    while (match(Tok::Comma)) {
        if (check(Tok::Identifier)) advance();
    }
    bool braced = match(Tok::LBrace);
    while (!atEnd()) {
        if (braced && check(Tok::RBrace)) break;
        if (!braced && check(Tok::Semicolon)) break;
        if (check(Tok::IntLit)) {
            const Token& t = advance();
            if (t.intValue < 0 || t.intValue > 255) {
                error(t, "a byte value must be between 0 and 255");
            }
            stmt->bytes.push_back(static_cast<uint8_t>(t.intValue));
        } else if (check(Tok::StringLit)) {
            const Token& t = advance();
            for (unsigned char c : t.stringValue) stmt->bytes.push_back(c);
        } else {
            error(peek(), "expected a byte value in '#bytes'");
        }
        if (!match(Tok::Comma)) break;
    }
    if (braced) expect(Tok::RBrace, "'}'");
    match(Tok::Semicolon);
    return stmt;
}

StmtPtr Parser::parseStmt() {
    // A leading backtick marks a statement that belongs to the macro caller's
    // scope: names in it resolve in the caller, so hygiene must not rename them.
    bool savedBacktick = backtickNext_;
    bool statementBacktick = false;
    if (check(Tok::Backtick)) {
        advance();
        backtickNext_ = true;
        statementBacktick = true;
    }
    StmtPtr stmt = parseStmtInner();
    if (statementBacktick) {
        // "`return" returns from the procedure that called the macro.
        if (auto* ret = dynamic_cast<ReturnStmt*>(stmt.get())) ret->callerScope = true;
        // "`defer" runs when the caller's scope ends, not when the expansion's does.
        if (auto* defer = dynamic_cast<DeferStmt*>(stmt.get())) defer->callerScope = true;
    }
    backtickNext_ = savedBacktick;
    return stmt;
}

StmtPtr Parser::parseStmtInner() {
    if (check(Tok::Semicolon)) {
        // Stray empty statement.
        SourceLoc loc = advance().loc;
        auto stmt = std::make_unique<BlockStmt>();
        stmt->loc = loc;
        return stmt;
    }
    if (check(Tok::Directive) && (peek().text == "scope_file" || peek().text == "scope_export" ||
                                  peek().text == "scope_module")) {
        while (!atEnd() && !check(Tok::Semicolon)) advance();
        match(Tok::Semicolon);
        auto stmt = std::make_unique<BlockStmt>();
        stmt->loc = peek().loc;
        return stmt;
    }
    if (check(Tok::Directive) && peek().text == "import" && currentProgram_) {
        // A bare "#import "Module";" inside a block (typically a "#run"
        // block) registers the module and produces no code.
        parseImport(*currentProgram_);
        auto stmt = std::make_unique<BlockStmt>();
        stmt->loc = previous().loc;
        return stmt;
    }
    if (check(Tok::Directive) && peek().text == "asm") return parseAsmStmt();
    if (check(Tok::Directive) && peek().text == "bytes") return parseBytesStmt();
    if (check(Tok::Directive) && peek().text == "assert") {
        const Token& d = advance();
        auto stmt = std::make_unique<AssertStmt>();
        stmt->loc = d.loc;
        // "#assert(cond, "message");" ends right after the parenthesis, while
        // "#assert (a % 2) == 0;" is a parenthesized expression: look past the
        // matching ')' to tell them apart.
        bool callForm = false;
        if (check(Tok::LParen)) {
            int close = findMatching(static_cast<int>(pos_), Tok::LParen, Tok::RParen);
            if (close >= 0) {
                callForm = peek(close - static_cast<int>(pos_) + 1).kind == Tok::Semicolon;
            }
        }
        if (callForm) {
            match(Tok::LParen);
            stmt->condition = parseExpr();
            if (match(Tok::Comma)) {
                stmt->message = parseExpr();
                while (match(Tok::Comma)) parseExpr();
            }
            expect(Tok::RParen, "')'");
        } else {
            stmt->condition = parseExpr();
            // Both "#assert cond, "message";" and "#assert cond "message";" occur
            // in existing Jai code; the message is optional.
            if (match(Tok::Comma) || check(Tok::StringLit)) stmt->message = parseExpr();
        }
        match(Tok::Semicolon);
        return stmt;
    }
    if (check(Tok::Directive) && peek().text == "code") {
        const Token& d = advance();
        if (check(Tok::LBrace)) {
            auto stmt = std::make_unique<CodeStmt>();
            stmt->loc = d.loc;
            auto block = parseBlock();
            if (auto* b = dynamic_cast<BlockStmt*>(block.get())) {
                stmt->stmts = std::move(b->stmts);
            }
            stmt->parsed = true;
            return stmt;
        }
        const Token& s = expect(Tok::StringLit, "a string literal after '#code'");
        auto stmt = std::make_unique<CodeStmt>();
        stmt->loc = d.loc;
        stmt->source = s.stringValue;
        match(Tok::Semicolon);
        return stmt;
    }
    if (check(Tok::Directive) && peek().text == "insert") {
        const Token& d = advance();
        skipInsertScope();
        auto stmt = std::make_unique<InsertStmt>();
        stmt->loc = d.loc;
        // "#insert (name = code, ...) body;": the parenthesized group binds
        // code fragments that the inserted body may refer to by name.
        if (check(Tok::LParen)) {
            advance();
            while (!check(Tok::RParen) && !atEnd()) {
                std::string bindingName;
                if (check(Tok::Identifier) && peek(1).kind == Tok::Eq) {
                    bindingName = peek().text;
                    advance(); // bound name
                    advance(); // '='
                }
                ExprPtr bindingCode;
                if (check(Tok::LBrace)) {
                    auto code = std::make_unique<CodeExpr>();
                    code->loc = peek().loc;
                    auto block = parseBlock();
                    code->fragment = makeCodeFragment();
                    if (auto* b = dynamic_cast<BlockStmt*>(block.get())) {
                        code->fragment->stmts = std::move(b->stmts);
                    }
                    bindingCode = std::move(code);
                } else if (!check(Tok::RParen)) {
                    bindingCode = parseExpr();
                }
                if (!bindingName.empty() && bindingCode) {
                    stmt->bindings.emplace_back(bindingName, std::move(bindingCode));
                }
                if (!match(Tok::Comma)) break;
            }
            expect(Tok::RParen, "')'");
        }
        if (match(Tok::Arrow)) {
            // "#insert -> Type { ... }": run the block at compile time.
            auto run = std::make_unique<InsertRunStmt>();
            run->loc = d.loc;
            run->resultType = parseType();
            auto block = parseBlock();
            if (auto* b = dynamic_cast<BlockStmt*>(block.get())) {
                run->body = std::move(b->stmts);
            }
            match(Tok::Semicolon);
            return run;
        }
        if (check(Tok::LBrace)) {
            // "#insert { ... }" is a shorthand for "#insert #code { ... }".
            auto code = std::make_unique<CodeExpr>();
            code->loc = d.loc;
            auto block = parseBlock();
            code->fragment = makeCodeFragment();
            if (auto* b = dynamic_cast<BlockStmt*>(block.get())) {
                code->fragment->stmts = std::move(b->stmts);
            }
            stmt->code = std::move(code);
        } else {
            stmt->code = parseExpr();
        }
        match(Tok::Semicolon);
        return stmt;
    }
    if (check(Tok::Directive) && peek().text == "run" && currentProgram_) {
        int offset = 1;
        if (peek(1).kind == Tok::Comma && peek(2).text == "stallable") offset = 3;
        if (peek(offset).kind == Tok::LBrace) {
            // A statement-level "#run { ... }" block executes at compile time; it is
            // collected as a synthetic compile-time procedure and leaves no code.
            const Token& d = advance();
            if (match(Tok::Comma)) matchIdent("stallable");
            if (procBodyDepth_ > 0) {
                // Inside a procedure body the block must see that procedure's
                // scope (parameters, compile-time bindings), so it runs when the
                // procedure is checked instead of as a file-level procedure.
                auto run = std::make_unique<RunExpr>();
                run->loc = d.loc;
                run->isBlock = true;
                auto voidType = std::make_unique<TypeExpr>();
                voidType->loc = d.loc;
                voidType->kind = TypeExpr::Kind::Named;
                voidType->name = "void";
                run->resultType = std::move(voidType);
                bool previousCompileTimeBlock = inCompileTimeBlock_;
                inCompileTimeBlock_ = true;
                auto block = parseBlock();
                inCompileTimeBlock_ = previousCompileTimeBlock;
                if (auto* b = dynamic_cast<BlockStmt*>(block.get())) {
                    run->body = std::move(b->stmts);
                }
                auto stmt = std::make_unique<ExprStmt>();
                stmt->loc = d.loc;
                stmt->expr = std::move(run);
                match(Tok::Semicolon);
                return stmt;
            }
            auto proc = std::make_unique<ProcDecl>();
            proc->name = "__run_" + std::to_string(currentProgram_->procs.size());
            proc->loc = d.loc;
            proc->isGlobal = true;
            proc->hasBody = true;
            proc->isCompileTime = true;
            bool previousCompileTimeBlock = inCompileTimeBlock_;
            inCompileTimeBlock_ = true;
            ++procBodyDepth_;
            proc->body = parseBlock();
            --procBodyDepth_;
            inCompileTimeBlock_ = previousCompileTimeBlock;
            currentProgram_->procs.push_back(std::move(proc));
            auto stmt = std::make_unique<BlockStmt>();
            stmt->loc = d.loc;
            match(Tok::Semicolon);
            return stmt;
        }
    }
    if (check(Tok::Directive) && peek().text == "if") return parseIfStmt();
    // "ifx mode == { case .A; ... }" is written as a statement.
    if (checkIdent("ifx") && peek(1).kind != Tok::ColonColon && ifCaseAhead()) {
        SourceLoc loc = advance().loc;
        return parseIfCaseBody(loc);
    }
    if (check(Tok::LBrace)) return parseBlock();
    if (checkIdent("if")) return parseIfStmt();
    if (checkIdent("while")) return parseWhileStmt();
    if (checkIdent("for")) return parseForStmt();
    if (checkIdent("for_expansion") && peek(1).kind != Tok::ColonColon) {
        return parseForExpansionStmt();
    }
    if (checkIdent("for_fields") && peek(1).kind != Tok::ColonColon) {
        return parseForFieldsStmt();
    }
    // A backtick before "push_context" only marks the directive's scope, as
    // with "`push_context,defer_pop copied;" inside a macro.
    if (check(Tok::Backtick) && peek(1).kind == Tok::Identifier &&
        peek(1).text == "push_context") {
        advance();
    }
    if (checkIdent("push_context") && peek(1).kind != Tok::ColonColon) {
        SourceLoc loc = advance().loc;
        // The directive itself runs in the caller's scope, but its value is an
        // ordinary expression: a macro-local ("`push_context,defer_pop mapped;")
        // must keep the macro's hygiene.
        backtickNext_ = false;
        // "push_context,defer_pop ctx;" keeps the context until the end of the
        // enclosing block instead of using a nested one. The form is not used by
        // the runtime or the examples, so it keeps the old no-op behavior.
        if (match(Tok::Comma)) {
            if (check(Tok::Identifier)) advance(); // "defer_pop"
            auto s = std::make_unique<PushContextStmt>();
            s->loc = loc;
            s->deferPop = true;
            if (!check(Tok::Semicolon) && !check(Tok::LBrace) && !atEnd()) {
                s->value = parseExpr();
            }
            if (check(Tok::LBrace)) s->body = parseBlock();
            match(Tok::Semicolon);
            return s;
        }
        // "push_context << ctx { ... }" / "push_context ctx.* { ... }": the
        // block runs with "value" installed as the program context.
        match(Tok::Shl);
        auto s = std::make_unique<PushContextStmt>();
        s->loc = loc;
        if (!check(Tok::LBrace) && !check(Tok::Semicolon) && !atEnd()) s->value = parseExpr();
        if (check(Tok::LBrace)) {
            s->body = parseBlock();
        } else if (!check(Tok::Semicolon) && !check(Tok::RBrace) && !atEnd()) {
            // "push_context ctx statement;" runs the one following statement
            // with the context installed, like the braced form.
            s->body = parseStmt();
            return s;
        }
        match(Tok::Semicolon);
        return s;
    }
    if (checkIdent("return")) return parseReturnStmt();
    if (checkIdent("defer")) return parseDeferStmt();
    if (checkIdent("break")) {
        SourceLoc loc = advance().loc;
        auto s = std::make_unique<BreakStmt>();
        s->loc = loc;
        if (check(Tok::Identifier)) s->label = advance().text;
        expect(Tok::Semicolon, "';'");
        return s;
    }
    if (checkIdent("continue")) {
        SourceLoc loc = advance().loc;
        auto s = std::make_unique<ContinueStmt>();
        s->loc = loc;
        if (check(Tok::Identifier)) s->label = advance().text;
        expect(Tok::Semicolon, "';'");
        return s;
    }
    if (checkIdent("else")) error(peek(), "'else' without a matching 'if'");

    // A bare anonymous struct/union statement declares an unnamed type:
    //     struct { x: int; y: int; }
    // Nothing is bound, so the statement produces no code.
    if (currentProgram_ && (checkIdent("struct") || checkIdent("union"))) {
        int look = 1;
        while (peek(look).kind == Tok::Directive) ++look;
        if (peek(look).kind == Tok::LBrace) {
            int close = findMatching(static_cast<int>(pos_) + look, Tok::LBrace, Tok::RBrace);
            Tok after = close >= 0 ? peek(close - static_cast<int>(pos_) + 1).kind : Tok::End;
            // Only a statement of its own; "struct { ... }.{...}" is an
            // expression and takes the normal path.
            if (after == Tok::Semicolon || after == Tok::RBrace || after == Tok::End) {
                SourceLoc loc = peek().loc;
                parseType(); // registers the anonymous struct in the program
                auto stmt = std::make_unique<BlockStmt>();
                stmt->loc = loc;
                match(Tok::Semicolon);
                return stmt;
            }
        }
    }

    if (check(Tok::Identifier) && peek(1).kind == Tok::ColonColon) {
        const Token& name = advance();
        advance(); // '::'
        if (looksLikeProcDecl()) {
            auto stmt = std::make_unique<ProcDeclStmt>();
            stmt->loc = name.loc;
            stmt->proc = parseProcForLocal(name);
            return stmt;
        }
        // "name :: x => expr" declares a local one-parameter procedure.
        if (check(Tok::Identifier) && peek(1).kind == Tok::FatArrow) {
            const Token& paramName = advance();
            advance(); // "=>"
            auto proc = std::make_unique<ProcDecl>();
            proc->name = name.text;
            proc->loc = name.loc;
            if (currentProgram_) proc->file = currentProgram_->file;
            Param param;
            param.name = paramName.text;
            proc->params.push_back(std::move(param));
            std::string previousProcName = currentProcName_;
            currentProcName_ = proc->name;
            if (check(Tok::LBrace)) {
                ++procBodyDepth_;
                proc->body = parseBlock();
                --procBodyDepth_;
            } else {
                proc->exprBody = parseExpr();
                expect(Tok::Semicolon, "';'");
            }
            currentProcName_ = previousProcName;
            proc->hasBody = true;
            ProcDecl* rawProc = proc.get();
            if (currentProgram_) currentProgram_->procs.push_back(std::move(proc));
            auto stmt = std::make_unique<ProcDeclStmt>();
            stmt->loc = name.loc;
            stmt->proc = rawProc;
            return stmt;
        }
        if (currentProgram_ && (checkIdent("struct") || checkIdent("union") ||
                                checkIdent("enum") || checkIdent("enum_flags"))) {
            // A type declared inside a procedure body; types live at file scope.
            if (checkIdent("enum") || checkIdent("enum_flags")) {
                parseEnum(*currentProgram_, name);
            } else {
                parseStruct(*currentProgram_, name, checkIdent("union"));
            }
            match(Tok::Semicolon);
            auto stmt = std::make_unique<BlockStmt>();
            stmt->loc = name.loc;
            return stmt;
        }
        auto decl = std::make_unique<DeclStmt>();
        decl->loc = name.loc;
        auto var = std::make_unique<VarDecl>();
        var->name = name.text;
        var->loc = name.loc;
        var->isConst = true;
        var->init = parseExpr();
        // "Local :: #import "Module";" makes "Local" a module alias.
        if (currentProgram_ && dynamic_cast<ImportAliasExpr*>(var->init.get())) {
            currentProgram_->moduleAliases.push_back(name.text);
            if (auto* alias = dynamic_cast<ImportAliasExpr*>(var->init.get());
                alias && !alias->module.empty()) {
                currentProgram_->moduleAliasPaths[name.text] = alias->module;
            }
        }
        decl->vars.push_back(std::move(var));
        // A "#string TERM ... TERM" literal or a block-form "#run" needs no ';'.
        bool blockRun = false;
        if (auto* run = dynamic_cast<RunExpr*>(decl->vars.back()->init.get())) {
            blockRun = run->isBlock;
        }
        if (!match(Tok::Semicolon) &&
            !dynamic_cast<StringLitExpr*>(decl->vars.back()->init.get()) &&
            !dynamic_cast<CodeExpr*>(decl->vars.back()->init.get()) && !blockRun) {
            error(peek(), std::string("expected ';', got ") + tokenKindName(peek().kind));
        }
        return decl;
    }

    // "inline proc(...)" / "no_inline proc(...)" in statement position.
    if ((checkIdent("inline") || checkIdent("no_inline")) &&
        peek(1).kind == Tok::Identifier) {
        advance();
    }

    // "using expr;" brings the fields of a struct into the current scope.
    if (checkIdent("using")) {
        SourceLoc loc = advance().loc;
        // "using,only(...) value;" / "using,except(...) value;": the filter is
        // kept for reflection (Code_Using.filter_type/filter_expression), while
        // the statement itself still brings the fields into scope.
        int filterType = 0;
        ExprPtr filterExpr;
        if (check(Tok::Comma)) {
            advance(); // ','
            if (!checkIdent("only") && !checkIdent("except")) {
                error(peek(), "expected 'only' or 'except' after 'using,'");
            }
            filterType = advance().text == "only" ? 1 : 2;
            if (match(Tok::LParen)) {
                if (!check(Tok::RParen)) filterExpr = parseExpr();
                expect(Tok::RParen, "')'");
            }
        }
        // "using name: Type;" declares a local and brings its fields into
        // scope: the field references below it resolve through the local.
        if (check(Tok::Identifier)) {
            size_t save = pos_;
            const Token& name = advance();
            if (check(Tok::Colon) || check(Tok::ColonEq)) {
                bool hasValue = check(Tok::ColonEq);
                advance();
                auto seq = std::make_unique<BlockStmt>();
                seq->loc = loc;
                seq->scoped = false;
                auto decl = std::make_unique<DeclStmt>();
                decl->loc = name.loc;
                auto var = std::make_unique<VarDecl>();
                var->name = name.text;
                var->loc = name.loc;
                if (!hasValue) {
                    var->typeExpr = parseType();
                    var->typeIsExplicit = true;
                } else {
                    decl->initExprs.push_back(parseExpr());
                }
                decl->vars.push_back(std::move(var));
                expect(Tok::Semicolon, "';'");
                seq->stmts.push_back(std::move(decl));

                auto usingStmt = std::make_unique<UsingStmt>();
                usingStmt->loc = name.loc;
                auto ident = std::make_unique<IdentExpr>();
                ident->loc = name.loc;
                ident->name = name.text;
                usingStmt->expr = std::move(ident);
                usingStmt->filterType = filterType;
                usingStmt->filterExpr = std::move(filterExpr);
                seq->stmts.push_back(std::move(usingStmt));
                return seq;
            }
            pos_ = save;
        }
        auto stmt = std::make_unique<UsingStmt>();
        stmt->loc = loc;
        stmt->filterType = filterType;
        stmt->filterExpr = std::move(filterExpr);
        stmt->expr = parseExpr();
        expect(Tok::Semicolon, "';'");
        return stmt;
    }

    // "remove;" removes the current element of a for-loop array. The optional
    // "remove it;" form names the element the loop variable holds.
    if (checkIdent("remove") && peek(1).kind != Tok::LParen &&
        peek(1).kind != Tok::Dot && peek(1).kind != Tok::Eq &&
        peek(1).kind != Tok::ColonEq) {
        SourceLoc loc = advance().loc;
        auto stmt = std::make_unique<RemoveStmt>();
        stmt->loc = loc;
        if (!check(Tok::Semicolon)) stmt->value = parseExpr();
        expect(Tok::Semicolon, "';'");
        return stmt;
    }

    if (check(Tok::Identifier) && mixedDeclAhead()) {
        return parseDeclStmt();
    }

    if (check(Tok::Identifier)) {
        // Multi-assignment: "a, b = ...", "v.x, v.y = ...", "a[0], b = ...".
        int depth = 0;
        bool comma = false;
        Tok assignOp = Tok::End;
        for (size_t i = pos_; i < tokens_.size(); ++i) {
            Tok k = tokens_[i].kind;
            if (depth == 0) {
                if (isAssignmentOp(k)) {
                    assignOp = k;
                    break;
                }
                if (k == Tok::Comma) comma = true;
                if (k == Tok::Semicolon || k == Tok::ColonEq || k == Tok::Colon ||
                    k == Tok::End || k == Tok::RBrace || k == Tok::RParen ||
                    k == Tok::RBracket) {
                    // A declaration ("a, b : T = ...") or statement end.
                    break;
                }
            }
            if (k == Tok::LParen || k == Tok::LBracket || k == Tok::LBrace) ++depth;
            else if (k == Tok::RParen || k == Tok::RBracket || k == Tok::RBrace) --depth;
        }
        if (comma && assignOp != Tok::End) {
            auto e = std::make_unique<MultiAssignExpr>();
            e->loc = peek().loc;
            e->op = assignOp;
            for (;;) {
                e->targets.push_back(parseOr());
                if (!match(Tok::Comma)) break;
            }
            advance(); // the assignment operator
            for (;;) {
                e->values.push_back(parseAssign());
                if (!match(Tok::Comma)) break;
            }
            // "#string END ... END" already terminates the statement.
            if (!previous().isHashString) {
                expect(Tok::Semicolon, "';'");
            }
            auto stmt = std::make_unique<ExprStmt>();
            stmt->loc = e->loc;
            stmt->expr = std::move(e);
            return stmt;
        }
    }

    if (looksLikeDeclStart()) {
        return parseDeclStmt();
    }

    auto stmt = std::make_unique<ExprStmt>();
    stmt->loc = peek().loc;
    stmt->expr = parseExpr();
    // Jai requires every expression statement to end with a semicolon, except
    // when it ends with a "#string END ... END" literal.
    if (!previous().isHashString) {
        expect(Tok::Semicolon, "';'");
    }
    return stmt;
}

// ---------------------------------------------------------------------------
// Expressions
// ---------------------------------------------------------------------------

ExprPtr Parser::parseExpr() {
    return parseAssign();
}

ExprPtr Parser::parseAssign() {
    ExprPtr lhs = parseOr();
    if (isAssignmentOp(peek().kind)) {
        Tok op = advance().kind;
        auto e = std::make_unique<AssignExpr>();
        e->loc = lhs->loc;
        e->op = op;
        e->target = std::move(lhs);
        e->value = parseAssign();
        return e;
    }
    return lhs;
}

ExprPtr Parser::parseOr() {
    ExprPtr lhs = parseAnd();
    while (check(Tok::PipePipe)) {
        SourceLoc loc = advance().loc;
        auto e = std::make_unique<BinaryExpr>();
        e->loc = loc;
        e->op = Tok::PipePipe;
        e->lhs = std::move(lhs);
        e->rhs = parseAnd();
        lhs = std::move(e);
    }
    return lhs;
}

ExprPtr Parser::parseAnd() {
    ExprPtr lhs = parseEquality();
    while (check(Tok::AmpAmp)) {
        SourceLoc loc = advance().loc;
        auto e = std::make_unique<BinaryExpr>();
        e->loc = loc;
        e->op = Tok::AmpAmp;
        e->lhs = std::move(lhs);
        e->rhs = parseEquality();
        lhs = std::move(e);
    }
    return lhs;
}

// Jai binds bitwise and shift operators tighter than comparisons, so
// "n & 1 == 0" means "(n & 1) == 0" (unlike C).
ExprPtr Parser::parseBitwise() {
    ExprPtr lhs = parseAdditive();
    while (check(Tok::Amp) || check(Tok::Pipe) || check(Tok::Caret) ||
           check(Tok::Shl) || check(Tok::Shr) || check(Tok::Shl3) ||
           check(Tok::Shr3)) {
        Tok op = advance().kind;
        SourceLoc loc = previous().loc;
        auto e = std::make_unique<BinaryExpr>();
        e->loc = loc;
        e->op = op;
        e->lhs = std::move(lhs);
        e->rhs = parseAdditive();
        lhs = std::move(e);
    }
    return lhs;
}

ExprPtr Parser::parseEquality() {
    ExprPtr lhs = parseComparison();
    while (check(Tok::EqEq) || check(Tok::NotEq)) {
        Tok op = advance().kind;
        SourceLoc loc = previous().loc;
        auto e = std::make_unique<BinaryExpr>();
        e->loc = loc;
        e->op = op;
        e->lhs = std::move(lhs);
        e->rhs = parseComparison();
        lhs = std::move(e);
    }
    return lhs;
}

ExprPtr Parser::parseComparison() {
    ExprPtr lhs = parseBitwise();
    while (check(Tok::Lt) || check(Tok::LtEq) || check(Tok::Gt) || check(Tok::GtEq)) {
        Tok op = advance().kind;
        SourceLoc loc = previous().loc;
        auto e = std::make_unique<BinaryExpr>();
        e->loc = loc;
        e->op = op;
        e->lhs = std::move(lhs);
        e->rhs = parseBitwise();
        lhs = std::move(e);
    }
    return lhs;
}

ExprPtr Parser::parseAdditive() {
    ExprPtr lhs = parseMultiplicative();
    while (check(Tok::Plus) || check(Tok::Minus)) {
        Tok op = advance().kind;
        SourceLoc loc = previous().loc;
        auto e = std::make_unique<BinaryExpr>();
        e->loc = loc;
        e->op = op;
        e->lhs = std::move(lhs);
        e->rhs = parseMultiplicative();
        lhs = std::move(e);
    }
    return lhs;
}

ExprPtr Parser::parseMultiplicative() {
    ExprPtr lhs = parseUnary();
    while (check(Tok::Star) || check(Tok::Slash) || check(Tok::Percent)) {
        Tok op = advance().kind;
        SourceLoc loc = previous().loc;
        auto e = std::make_unique<BinaryExpr>();
        e->loc = loc;
        e->op = op;
        e->lhs = std::move(lhs);
        e->rhs = parseUnary();
        lhs = std::move(e);
    }
    return lhs;
}

ExprPtr Parser::parseUnary() {
    // "inline proc(args)" / "no_inline proc(args)" force (or forbid) inlining
    // of one call. It is a hint, so the marker is simply consumed here.
    if ((checkIdent("inline") || checkIdent("no_inline")) &&
        (peek(1).kind == Tok::Identifier || peek(1).kind == Tok::LParen ||
         peek(1).kind == Tok::Star || peek(1).kind == Tok::Amp)) {
        advance();
    }
    // A backtick marks a name as referring to the macro caller's scope.
    if (check(Tok::Backtick)) {
        advance();
        backtickNext_ = true;
        ExprPtr inner = parseUnary();
        backtickNext_ = false;
        return inner;
    }
    if (check(Tok::Minus) && peek(1).kind == Tok::Minus && peek(2).kind == Tok::Minus) {
        SourceLoc loc = advance().loc;
        advance();
        advance();
        auto e = std::make_unique<UninitExpr>();
        e->loc = loc;
        return e;
    }
    if (check(Tok::Star) && peek(1).kind == Tok::LBracket) {
        // "*[N] T" in expression position is a type value.
        auto toe = std::make_unique<TypeOfExpr>();
        toe->loc = peek().loc;
        toe->typeTarget = parseType();
        return toe;
    }
    if (check(Tok::Bang) || check(Tok::Minus) || check(Tok::Plus) || check(Tok::Tilde) ||
        check(Tok::Star)) {
        Tok op = advance().kind;
        auto e = std::make_unique<UnaryExpr>();
        e->loc = previous().loc;
        e->op = op;
        e->operand = parseUnary();
        return e;
    }
    // "xx value" is Jai's auto-cast: convert to whatever type is expected.
    // It also accepts a parenthesized operand: "xx (a + b)".
    if (checkIdent("xx") && peek(1).kind != Tok::Dot) {
        SourceLoc loc = advance().loc;
        // Optional flags: "xx,no_check value" / "xx,loose value".
        while (check(Tok::Comma)) {
            advance();
            if (check(Tok::Identifier)) advance();
        }
        auto c = std::make_unique<CastExpr>();
        c->loc = loc;
        c->isAutoCast = true;
        c->value = parseUnary();
        return c;
    }
    if (check(Tok::Shl)) {
        Tok op = advance().kind;
        auto e = std::make_unique<UnaryExpr>();
        e->loc = previous().loc;
        e->op = op; // dereference
        e->operand = parseUnary();
        return e;
    }
    return parsePostfix();
}

ExprPtr Parser::parsePostfix() {
    return parsePostfixOps(parsePrimary());
}

ExprPtr Parser::parsePostfixOps(ExprPtr expr) {
    for (;;) {
        if (check(Tok::LParen)) {
            // "(.*)x" is the dereference prefix, not a call whose first
            // argument starts with ". *". Stop before it so a following
            // statement (e.g. an unbraced "if" body) can parse it.
            if (peek(1).kind == Tok::Dot && peek(2).kind == Tok::Star &&
                peek(3).kind == Tok::RParen) {
                break;
            }
            expr = parseCallArgs(std::move(expr));
            continue;
        }
        if (match(Tok::LBracket)) {
            SourceLoc loc = previous().loc;
            if (check(Tok::DotDot)) {
                advance();
                auto slice = std::make_unique<SliceExpr>();
                slice->loc = loc;
                slice->base = std::move(expr);
                if (!check(Tok::RBracket)) slice->end = parseExpr();
                expect(Tok::RBracket, "']'");
                expr = std::move(slice);
                continue;
            }
            auto e = std::make_unique<IndexExpr>();
            e->loc = loc;
            e->base = std::move(expr);
            e->index = parseExpr();
            if (match(Tok::DotDot)) {
                auto slice = std::make_unique<SliceExpr>();
                slice->loc = loc;
                slice->base = std::move(e->base);
                slice->start = std::move(e->index);
                if (!check(Tok::RBracket)) slice->end = parseExpr();
                expect(Tok::RBracket, "']'");
                expr = std::move(slice);
                continue;
            }
            expect(Tok::RBracket, "']'");
            expr = std::move(e);
            continue;
        }
        if (check(Tok::Arrow)) {
            // "ptr->field" is "(*ptr).field".
            const Token& arrow = advance();
            const Token& member = expectIdent("a field name");
            auto deref = std::make_unique<UnaryExpr>();
            deref->loc = arrow.loc;
            deref->op = Tok::Shl;
            deref->operand = std::move(expr);
            auto e = std::make_unique<MemberExpr>();
            e->loc = member.loc;
            e->base = std::move(deref);
            e->name = member.text;
            expr = std::move(e);
            continue;
        }
        if (check(Tok::Dot)) {
            if (peek(1).kind == Tok::LBrace) {
                advance(); // '.'
                std::string typeName;
                TypeExprPtr typeExpr;
                if (auto* ident = dynamic_cast<IdentExpr*>(expr.get())) {
                    typeName = ident->name;
                } else if (auto* member = dynamic_cast<MemberExpr*>(expr.get())) {
                    // "Module.Type.{ ... }": keep the module qualifier so the
                    // lookup picks that module's type over a same-named one.
                    std::vector<std::string> parts;
                    Expr* cursor = expr.get();
                    while (auto* m = dynamic_cast<MemberExpr*>(cursor)) {
                        parts.push_back(m->name);
                        cursor = m->base.get();
                    }
                    if (auto* root = dynamic_cast<IdentExpr*>(cursor)) parts.push_back(root->name);
                    typeName.clear();
                    for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
                        if (!typeName.empty()) typeName += ".";
                        typeName += *it;
                    }
                } else if (auto* call = dynamic_cast<CallExpr*>(expr.get())) {
                    // "Node(int).{ ... }": a polymorphic type as the literal type.
                    // "Args.Help(Cli).{ ... }": the same, with a module qualifier.
                    std::string calleeName;
                    SourceLoc calleeLoc;
                    if (auto* callee = dynamic_cast<IdentExpr*>(call->callee.get())) {
                        calleeName = callee->name;
                        calleeLoc = callee->loc;
                    } else if (auto* callee = dynamic_cast<MemberExpr*>(call->callee.get())) {
                        calleeName = callee->name;
                        calleeLoc = callee->loc;
                    }
                    if (!calleeName.empty()) {
                        typeName = calleeName;
                        typeExpr = std::make_unique<TypeExpr>();
                        typeExpr->kind = TypeExpr::Kind::Named;
                        typeExpr->loc = calleeLoc;
                        typeExpr->name = calleeName;
                        for (auto& arg : call->args) {
                            typeExpr->args.push_back(
                                std::shared_ptr<Expr>(arg.release()));
                        }
                    }
                }
                if (typeName.empty() && !dynamic_cast<TypeOfExpr*>(expr.get())) {
                    error(peek(), "a struct literal needs a type name");
                }
                ExprPtr literal = parseStructLiteralBody(typeName);
                if (typeExpr) {
                    static_cast<StructLitExpr*>(literal.get())->typeExpr =
                        std::move(typeExpr);
                }
                if (dynamic_cast<TypeOfExpr*>(expr.get())) {
                    static_cast<StructLitExpr*>(literal.get())->typeOfExpr = std::move(expr);
                }
                expr = std::move(literal);
                continue;
            }
            if (peek(1).kind == Tok::LBracket) {
                advance(); // '.'
                std::string typeName;
                if (auto* ident = dynamic_cast<IdentExpr*>(expr.get())) {
                    typeName = ident->name;
                } else if (auto* member = dynamic_cast<MemberExpr*>(expr.get())) {
                    // "Module.Type.[ ... ]": modules share the global type
                    // namespace, so the last name identifies the type.
                    typeName = member->name;
                } else if (auto* call = dynamic_cast<CallExpr*>(expr.get())) {
                    // "Node(int).[ ... ]": a polymorphic type as the element type.
                    if (auto* callee = dynamic_cast<IdentExpr*>(call->callee.get())) {
                        typeName = callee->name;
                    }
                }
                if (typeName.empty()) {
                    error(peek(), "an array literal needs an element type");
                }
                expr = parseArrayLiteralBody(typeName);
                continue;
            }
            if (peek(1).kind == Tok::Identifier) {
                advance(); // '.'
                const Token& member = advance();
                std::string memberName = member.text;
                // "Module.operator +" / "Module.operator []" names an
                // overloaded operator declared in that module.
                if (memberName == "operator") {
                    if (check(Tok::LBracket)) {
                        advance();
                        expect(Tok::RBracket, "']'");
                        memberName = match(Tok::Eq) ? "operator[]=" : "operator[]";
                    } else if (isOverloadableOperator(peek().kind)) {
                        memberName = "operator" + operatorSymbol(advance().kind);
                    }
                }
                auto e = std::make_unique<MemberExpr>();
                e->loc = member.loc;
                e->base = std::move(expr);
                e->name = memberName;
                expr = std::move(e);
                continue;
            }
            if (peek(1).kind == Tok::Star) {
                // "ptr.*" dereferences, matching "<<ptr".
                const Token& dot = advance();
                advance(); // '*'
                auto e = std::make_unique<UnaryExpr>();
                e->loc = dot.loc;
                e->op = Tok::Shl;
                e->operand = std::move(expr);
                expr = std::move(e);
                continue;
            }
            error(peek(), "expected a member name or a literal after '.'");
        }
        break;
    }
    return expr;
}

ExprPtr Parser::parseCallArgs(ExprPtr callee) {
    SourceLoc loc = peek().loc;
    expect(Tok::LParen, "'('");
    auto call = std::make_unique<CallExpr>();
    call->loc = loc;
    call->callee = std::move(callee);

    while (!check(Tok::RParen) && !atEnd()) {
        bool spread = false;
        bool omitted = false;
        if (check(Tok::Comma)) {
            // "f(a, b,, ctx)": the context override, not an omitted argument.
            advance();
            call->context = parseExpr();
            break;
        } else if (check(Tok::Identifier) && peek(1).kind == Tok::Eq &&
                   peek(2).kind == Tok::DotDot) {
            std::string name = advance().text;
            call->argNames.push_back(name);
            advance(); // '='
            advance(); // '..'
            spread = true;
            call->args.push_back(parseExpr());
        } else if (check(Tok::DotDot)) {
            advance();
            spread = true;
            call->argNames.push_back("");
            call->args.push_back(parseExpr());
        } else if (check(Tok::Identifier) && peek(1).kind == Tok::Eq) {
            std::string name = advance().text;
            advance(); // '='
            call->argNames.push_back(name);
            call->args.push_back(parseExpr());
        } else {
            call->argNames.push_back("");
            // "Variant(struct { a: int; })": an anonymous struct written as a
            // polymorphic type argument, not a value expression.
            bool anonymousStruct = check(Tok::Identifier) &&
                                   (peek().text == "struct" || peek().text == "union");
            int look = 1;
            while (anonymousStruct && peek(look).kind == Tok::Directive) ++look;
            if (anonymousStruct && peek(look).kind == Tok::LBrace) {
                auto toe = std::make_unique<TypeOfExpr>();
                toe->loc = peek().loc;
                toe->typeTarget = parseType();
                call->args.push_back(std::move(toe));
            } else {
                call->args.push_back(parseExpr());
            }
        }
        call->argSpreads.push_back(spread);
        call->argOmitted.push_back(omitted);
        if (!match(Tok::Comma)) break;
    }
    expect(Tok::RParen, "')'");
    // "add_build_string("X :: 1;", ...)" inside a "#run" block compiles the
    // string into the program, which is how "#placeholder" symbols are filled.
    if (currentProgram_ && inCompileTimeBlock_) {
        if (auto* ident = dynamic_cast<IdentExpr*>(call->callee.get())) {
            if (ident->name == "add_build_string") {
                for (auto& arg : call->args) {
                    auto* text = dynamic_cast<StringLitExpr*>(arg.get());
                    if (!text) continue;
                    if (!injectedBuildStrings_.insert(text->value).second) continue;
                    parseCodeTopLevel(*currentProgram_, text->value, file_);
                }
            }
        }
    }
    return call;
}

ExprPtr Parser::parseStructLiteralBody(const std::string& typeName) {
    SourceLoc loc = peek().loc;
    expect(Tok::LBrace, "'{'");
    auto lit = std::make_unique<StructLitExpr>();
    lit->loc = loc;
    lit->typeName = typeName;

    while (!check(Tok::RBrace) && !atEnd()) {
        FieldInit field;
        bool namedField = false;
        if (check(Tok::Identifier)) {
            if (peek(1).kind == Tok::Eq) {
                namedField = true;
            } else if (peek(1).kind == Tok::LBracket) {
                // "name[i] = value" is a named field with an element index;
                // "name[i].x" at the start of an entry is a positional value.
                size_t i = pos_ + 1;
                bool ok = true;
                while (ok && i < tokens_.size() && tokens_[i].kind == Tok::LBracket) {
                    int depth = 0;
                    for (; i < tokens_.size(); ++i) {
                        Tok k = tokens_[i].kind;
                        if (k == Tok::LBracket) {
                            ++depth;
                        } else if (k == Tok::RBracket) {
                            if (--depth == 0) {
                                ++i;
                                break;
                            }
                        } else if (k == Tok::End || k == Tok::Comma) {
                            ok = false;
                            break;
                        }
                    }
                }
                namedField = ok && i < tokens_.size() && tokens_[i].kind == Tok::Eq;
            }
        }
        if (namedField) {
            field.name = advance().text;
            while (match(Tok::LBracket)) {
                field.indices.push_back(parseExpr());
                expect(Tok::RBracket, "']'");
            }
            expect(Tok::Eq, "'='");
        }
        field.value = parseExpr();
        lit->fields.push_back(std::move(field));
        if (!match(Tok::Comma)) break;
    }
    expect(Tok::RBrace, "'}'");
    return lit;
}

ExprPtr Parser::parseArrayLiteralBody(const std::string& typeName) {
    SourceLoc loc = peek().loc;
    expect(Tok::LBracket, "'['");
    auto lit = std::make_unique<ArrayLitExpr>();
    lit->loc = loc;
    lit->elemTypeName = typeName;
    while (!check(Tok::RBracket) && !atEnd()) {
        lit->elements.push_back(parseExpr());
        if (!match(Tok::Comma)) break;
    }
    expect(Tok::RBracket, "']'");
    return lit;
}

ExprPtr Parser::parsePrimary() {
    if (check(Tok::Minus) && peek(1).kind == Tok::Minus && peek(2).kind == Tok::Minus) {
        SourceLoc loc = advance().loc;
        advance();
        advance();
        auto e = std::make_unique<UninitExpr>();
        e->loc = loc;
        return e;
    }
    if (check(Tok::IntLit)) {
        const Token& t = advance();
        auto e = std::make_unique<IntLitExpr>();
        e->loc = t.loc;
        e->value = t.intValue;
        e->isUnsigned = t.intIsUnsigned;
        // "0xFFFF_FFFF_FFFF_FFFF" spells a bit pattern, which may not fit the
        // signed 64-bit value the lexer stores.
        e->isHex = t.text.size() > 2 && t.text[0] == '0' &&
                   (t.text[1] == 'x' || t.text[1] == 'X' || t.text[1] == 'b' ||
                    t.text[1] == 'B' || t.text[1] == 'o' || t.text[1] == 'O');
        return e;
    }
    if (check(Tok::FloatLit)) {
        const Token& t = advance();
        auto e = std::make_unique<FloatLitExpr>();
        e->loc = t.loc;
        e->value = t.floatValue;
        if (t.text.size() > 2 && t.text[0] == '0' &&
            (t.text[1] == 'h' || t.text[1] == 'H')) {
            e->isBits = true;
            e->bits = std::strtoull(t.text.c_str() + 2, nullptr, 16);
        }
        return e;
    }
    if (check(Tok::StringLit)) {
        const Token& t = advance();
        auto e = std::make_unique<StringLitExpr>();
        e->loc = t.loc;
        e->value = t.stringValue;
        return e;
    }

    if (check(Tok::Directive)) {
        const Token& d = advance();
        if (d.text == "procedure_name") {
            if (check(Tok::LParen)) {
                advance();
                expect(Tok::RParen, "')'");
            }
            auto e = std::make_unique<StringLitExpr>();
            e->loc = d.loc;
            e->value = currentProcName_;
            return e;
        }
        if (d.text == "system_library" || d.text == "library" ||
            d.text == "foreign_library" || d.text == "foreign_system_library") {
            // Optional flags such as "#foreign_library,no_dll,link_always".
            bool noDll = false;
            bool linkAlways = false;
            bool systemFlag = false;
            while (check(Tok::Comma)) {
                advance();
                if (check(Tok::Identifier)) {
                    if (peek().text == "no_dll") noDll = true;
                    if (peek().text == "link_always") linkAlways = true;
                    if (peek().text == "system") systemFlag = true;
                    advance();
                }
            }
            const Token& s = expect(Tok::StringLit, "a library name string");
            auto e = std::make_unique<StringLitExpr>();
            e->loc = d.loc;
            e->value = s.stringValue;
            e->libraryPath = true;
            e->systemLibrary = systemFlag || d.text == "system_library" ||
                               d.text == "foreign_system_library";
            e->noDll = noDll;
            e->linkAlways = linkAlways;
            return e;
        }
        if (d.text == "compile_time") {
            auto e = std::make_unique<BoolLitExpr>();
            e->loc = d.loc;
            e->value = false;
            e->compileTimeDirective = true;
            return e;
        }
        if (d.text == "bake_constants") {
            // Dai already specializes polymorphic calls, so baked procedures can
            // be treated as their plain templates.
            return parseExpr();
        }
        if (d.text == "bake_arguments") {
            // "#bake_arguments proc(Row = Row)": the specialized procedure's
            // value, e.g. stored in a procedure-typed field.
            const Token& target = expectIdent("a procedure name");
            auto e = std::make_unique<IdentExpr>();
            e->loc = d.loc;
            e->name = target.text;
            e->isBakeArguments = true;
            expect(Tok::LParen, "'('");
            while (!check(Tok::RParen) && !atEnd()) {
                e->bakeSpecs.push_back(parseBakedArgSpec());
                if (!match(Tok::Comma)) break;
            }
            expect(Tok::RParen, "')'");
            return e;
        }
        if (d.text == "this") {
            // "#this(...)" refers to the enclosing procedure.
            auto e = std::make_unique<IdentExpr>();
            e->loc = d.loc;
            e->name = currentProcName_;
            return e;
        }
        if (d.text == "char") {
            const Token& s = expect(Tok::StringLit, "a one-character string");
            if (s.stringValue.empty()) error(s, "#char expects a non-empty string");
            auto e = std::make_unique<IntLitExpr>();
            e->loc = d.loc;
            e->value = static_cast<unsigned char>(s.stringValue[0]);
            return e;
        }
        if (d.text == "filepath") {
            auto e = std::make_unique<StringLitExpr>();
            e->loc = d.loc;
            size_t slash = file_.find_last_of("/\\");
            // Jai's "#filepath" names the directory and ends with the separator,
            // so "join(#filepath, \"assets\")" (which concatenates) lands inside it.
            e->value = slash == std::string::npos ? std::string("./") : file_.substr(0, slash + 1);
            return e;
        }
        if (d.text == "file") {
            auto e = std::make_unique<StringLitExpr>();
            e->loc = d.loc;
            e->value = file_;
            return e;
        }
        if (d.text == "line") {
            auto e = std::make_unique<IntLitExpr>();
            e->loc = d.loc;
            e->value = d.loc.line;
            return e;
        }
        if (d.text == "caller_location") {
            auto e = std::make_unique<StructLitExpr>();
            e->loc = d.loc;
            e->typeName = "Source_Code_Location";
            e->callerLocation = true;
            FieldInit filename;
            auto fileLit = std::make_unique<StringLitExpr>();
            fileLit->loc = d.loc;
            fileLit->value = file_;
            filename.name = "fully_pathed_filename";
            filename.value = std::move(fileLit);
            e->fields.push_back(std::move(filename));
            FieldInit line;
            auto lineLit = std::make_unique<IntLitExpr>();
            lineLit->loc = d.loc;
            lineLit->value = d.loc.line;
            line.name = "line_number";
            line.value = std::move(lineLit);
            e->fields.push_back(std::move(line));
            FieldInit column;
            auto colLit = std::make_unique<IntLitExpr>();
            colLit->loc = d.loc;
            colLit->value = d.loc.column;
            column.name = "character_number";
            column.value = std::move(colLit);
            e->fields.push_back(std::move(column));
            return e;
        }
        if (d.text == "location") {
            // "#location" is this site; "#location(code_value)" reports where
            // that Code value came from.
            SourceLoc where = d.loc;
            if (match(Tok::LParen)) {
                // "#location()" names this site; "#location(code_value)" names
                // where that Code value came from.
                if (!check(Tok::RParen)) {
                    ExprPtr target = parseExpr();
                    if (auto* ident = dynamic_cast<IdentExpr*>(target.get())) {
                        auto it = codeLocations_.find(ident->name);
                        if (it != codeLocations_.end()) where = it->second;
                    }
                }
                expect(Tok::RParen, "')'");
            }
            auto e = std::make_unique<StructLitExpr>();
            e->loc = d.loc;
            e->typeName = "Source_Code_Location";
            FieldInit filename;
            auto fileLit = std::make_unique<StringLitExpr>();
            fileLit->loc = d.loc;
            fileLit->value = file_;
            filename.name = "fully_pathed_filename";
            filename.value = std::move(fileLit);
            e->fields.push_back(std::move(filename));
            FieldInit line;
            auto lineLit = std::make_unique<IntLitExpr>();
            lineLit->loc = d.loc;
            lineLit->value = where.line;
            line.name = "line_number";
            line.value = std::move(lineLit);
            e->fields.push_back(std::move(line));
            FieldInit column;
            auto colLit = std::make_unique<IntLitExpr>();
            colLit->loc = d.loc;
            colLit->value = where.column;
            column.name = "character_number";
            column.value = std::move(colLit);
            e->fields.push_back(std::move(column));
            return e;
        }
        if (d.text == "code") {
            auto e = std::make_unique<CodeExpr>();
            e->loc = d.loc;
            // "#code,null" allows the code value to be omitted at a call site.
            if (check(Tok::Comma) && peek(1).kind == Tok::Identifier &&
                peek(1).text == "null") {
                advance();
                advance();
            }
            if (check(Tok::LBrace)) {
                auto block = parseBlock();
                e->fragment = makeCodeFragment();
                if (auto* b = dynamic_cast<BlockStmt*>(block.get())) {
                    e->fragment->stmts = std::move(b->stmts);
                }
                return e;
            }
            if (check(Tok::StringLit)) {
                // A quoted literal is a code value holding that literal, not
                // source text to parse: "#code "SELECT 1"" reflects a
                // Code_Literal whose source position is the literal's own.
                const Token& s = advance();
                auto lit = std::make_unique<StringLitExpr>();
                lit->loc = s.loc;
                lit->value = s.stringValue;
                auto stmt = std::make_unique<ExprStmt>();
                stmt->loc = s.loc;
                stmt->expr = std::move(lit);
                e->fragment = makeCodeFragment();
                e->fragment->stmts.push_back(std::move(stmt));
                return e;
            }
            // "#code name := expr;" captures a statement as a Code value.
            if (check(Tok::Identifier) && peek(1).kind == Tok::ColonEq) {
                StmtPtr stmt = parseDeclStmt();
                e->fragment = makeCodeFragment();
                if (stmt) e->fragment->stmts.push_back(std::move(stmt));
                return e;
            }
            // "#code name :: value;" captures a constant declaration.
            if (check(Tok::Identifier) && peek(1).kind == Tok::ColonColon) {
                StmtPtr stmt = parseStmt();
                e->fragment = makeCodeFragment();
                if (stmt) e->fragment->stmts.push_back(std::move(stmt));
                return e;
            }
            // "#code" with no body (a default argument) is an empty code value.
            if (check(Tok::Comma) || check(Tok::RParen) || check(Tok::Semicolon) ||
                check(Tok::RBrace) || atEnd()) {
                e->fragment = makeCodeFragment();
                return e;
            }
            // "#code <expr>" captures the expression as a Code value.
            auto exprStmt = std::make_unique<ExprStmt>();
            exprStmt->loc = d.loc;
            exprStmt->expr = parseExpr();
            e->fragment = makeCodeFragment();
            e->fragment->stmts.push_back(std::move(exprStmt));
            return e;
        }
        if (d.text == "type") {
            // "#type (int) -> int" is a type value. "#type,distinct u32" and
            // friends only affect assignability.
            while (match(Tok::Comma)) {
                if (!check(Tok::Identifier)) break;
                advance();
            }
            auto e = std::make_unique<TypeOfExpr>();
            e->loc = d.loc;
            e->typeTarget = parseType();
            return e;
        }
        if (d.text == "run") {
            auto e = std::make_unique<RunExpr>();
            e->loc = d.loc;
            // "#run,stallable" / "#run,host": modifiers accepted as written.
            while (match(Tok::Comma)) {
                if (!check(Tok::Identifier)) break;
                if (peek().text == "stallable") e->stallable = true;
                advance();
            }
            if (match(Tok::Arrow)) {
                // "#run -> Type { ... }": execute the block and yield a value.
                e->resultType = parseType();
                auto block = parseBlock();
                if (auto* b = dynamic_cast<BlockStmt*>(block.get())) {
                    e->body = std::move(b->stmts);
                }
                e->isBlock = true;
                return e;
            }
            e->expr = parseExpr();
            return e;
        }
        if (d.text == "insert") {
            skipInsertScope();
            auto e = std::make_unique<InsertExpr>();
            e->loc = d.loc;
            // "#insert (name = code, ...) body;": the parenthesized group binds
            // code fragments that the inserted body may refer to by name.
            if (check(Tok::LParen)) {
                advance();
                while (!check(Tok::RParen) && !atEnd()) {
                    if (check(Tok::Identifier) && peek(1).kind == Tok::Eq) {
                        advance(); // bound name
                        advance(); // '='
                    }
                    if (check(Tok::LBrace)) parseBlock();
                    else if (!check(Tok::RParen)) parseExpr();
                    if (!match(Tok::Comma)) break;
                }
                expect(Tok::RParen, "')'");
            }
            e->code = parseExpr();
            return e;
        }
        if (d.text == "ifx") {
            // "#ifx COND then A else B" mirrors the identifier form.
            auto e = std::make_unique<IfxExpr>();
            e->loc = d.loc;
            e->cond = parseExpr();
            if (matchIdent("then")) {
                e->thenExpr = parseExpr();
            } else if (!check(Tok::Identifier) || peek().text != "else") {
                if (!check(Tok::Semicolon) && !check(Tok::RParen) && !check(Tok::RBrace) &&
                    !check(Tok::Comma) && !check(Tok::RBracket) && !atEnd()) {
                    e->thenExpr = parseExpr();
                }
            }
            // "#ifx COND then A; else B": a semicolon may precede "else".
            if (check(Tok::Semicolon) && peek(1).kind == Tok::Identifier &&
                peek(1).text == "else") {
                advance();
            }
            if (matchIdent("else")) e->elseExpr = parseExpr();
            return e;
        }
        if (d.text == "library" || d.text == "system_library" ||
            d.text == "foreign_library" || d.text == "foreign_system_library") {
            // "#library "name"" names a library that "#foreign" declarations
            // can refer to. Dai resolves the DLL name from a string constant,
            // so the value is represented as an ordinary string literal.
            bool noDll = false;
            bool linkAlways = false;
            bool systemFlag = false;
            while (check(Tok::Comma)) {
                advance();
                if (check(Tok::Identifier)) {
                    if (peek().text == "no_dll") noDll = true;
                    if (peek().text == "link_always") linkAlways = true;
                    if (peek().text == "system") systemFlag = true;
                    advance();
                }
            }
            const Token& s = expect(Tok::StringLit, "a library name string after '#library'");
            auto e = std::make_unique<StringLitExpr>();
            e->loc = d.loc;
            e->value = s.stringValue;
            e->libraryPath = true;
            e->systemLibrary = systemFlag || d.text == "system_library" ||
                               d.text == "foreign_system_library";
            e->noDll = noDll;
            e->linkAlways = linkAlways;
            return e;
        }
        if (d.text == "exists") {
            // "#exists(NAME)": a compile-time check for whether NAME exists.
            auto e = std::make_unique<ExistsExpr>();
            e->loc = d.loc;
            bool parenthesized = match(Tok::LParen);
            std::string name;
            if (check(Tok::Identifier)) {
                name = advance().text;
                while (check(Tok::Dot) && peek(1).kind == Tok::Identifier) {
                    advance();
                    name += ".";
                    name += advance().text;
                }
            }
            if (parenthesized) expect(Tok::RParen, "')'");
            e->name = name;
            return e;
        }
        if (d.text == "procedure_of_call") {
            auto e = std::make_unique<ProcedureOfCallExpr>();
            e->loc = d.loc;
            e->call = parseExpr();
            return e;
        }
        if (d.text == "caller_code") {
            auto e = std::make_unique<CallerCodeExpr>();
            e->loc = d.loc;
            return e;
        }
        if (d.text == "import") {
            // "#import "Name"" in expression position binds a module alias.
            if (match(Tok::Comma)) {
                while (check(Tok::Identifier) || check(Tok::Comma)) advance();
            }
            const Token& s = expect(Tok::StringLit, "a module path string");
            auto e = std::make_unique<ImportAliasExpr>();
            e->loc = d.loc;
            e->module = importPathText(s);
            if (currentProgram_) currentProgram_->imports.push_back(e->module);
            // Optional module parameters: "()", or "(NAME = value)" groups.
            bool firstGroup = true;
            while (check(Tok::LParen)) {
                advance();
                while (!check(Tok::RParen) && !atEnd()) {
                    const Token& paramName = expectIdent("a module parameter name");
                    if (!match(Tok::ColonEq) && !match(Tok::Eq)) {
                        error(peek(), "expected ':=' or '=' after a module parameter name");
                    }
                    ExprPtr value = parseExpr();
                    if (currentProgram_) {
                        Program::ImportParam param;
                        param.module = e->module;
                        param.name = paramName.text;
                        param.file = file_;
                        param.loc = paramName.loc;
                        param.programWide = !firstGroup;
                        param.value = std::move(value);
                        currentProgram_->importParams.push_back(std::move(param));
                    }
                    if (!match(Tok::Comma)) break;
                }
                expect(Tok::RParen, "')'");
                firstGroup = false;
            }
            return e;
        }
        if (d.text == "Context") {
            // "#Context" names the compiler's context type wherever a type is
            // expected, including inside "type_info(#Context)".
            auto e = std::make_unique<TypeOfExpr>();
            e->loc = d.loc;
            e->typeTarget = std::make_unique<TypeExpr>();
            e->typeTarget->kind = TypeExpr::Kind::Named;
            e->typeTarget->loc = d.loc;
            e->typeTarget->name = "Context";
            return e;
        }
        if (d.text == "add_context") {
            // "#code #add_context #as using base: Context_Base" declares a member
            // added to the runtime Context. Dai's Context already carries the
            // members the standard library asks for, so the declaration is
            // consumed without adding anything.
            if (check(Tok::Directive) && peek().text == "as") advance();
            matchIdent("using");
            if (check(Tok::Identifier) && peek(1).kind == Tok::Colon) {
                advance(); // field name
                advance(); // ':'
                parseType();
            }
            auto e = std::make_unique<CodeExpr>();
            e->loc = d.loc;
            e->fragment = makeCodeFragment();
            return e;
        }
        error(d, "unsupported expression directive '#" + d.text + "'");
    }

    // "x => expr" / "x => { ... }" is a one-parameter lambda.
    if (check(Tok::Identifier) && peek(1).kind == Tok::FatArrow) {
        const Token& pname = advance();
        advance(); // "=>"
        auto proc = std::make_unique<ProcDecl>();
        proc->name = uniqueSyntheticName("__anon_");
        proc->loc = pname.loc;
        Param p;
        p.name = pname.text;
        proc->params.push_back(std::move(p));
        // "#this" inside the lambda refers to the lambda itself.
        std::string previousProcName = currentProcName_;
        currentProcName_ = proc->name;
        if (check(Tok::LBrace)) {
            ++procBodyDepth_;
            proc->body = parseBlock();
            --procBodyDepth_;
        } else {
            proc->exprBody = parseExpr();
        }
        currentProcName_ = previousProcName;
        proc->hasBody = true;
        auto e = std::make_unique<AnonProcExpr>();
        e->loc = pname.loc;
        e->proc = std::move(proc);
        return e;
    }
    // "[2] int.[1, 0]": a fixed-size array type followed by a literal body.
    // "[] u8.{ count, data }": a slice type followed by a struct literal.
    if (check(Tok::LBracket)) {
        int close = findMatching(static_cast<int>(pos_), Tok::LBracket, Tok::RBracket);
        if (close > 0 && static_cast<size_t>(close + 3) < tokens_.size() &&
            tokens_[close + 1].kind == Tok::Identifier &&
            tokens_[close + 2].kind == Tok::Dot &&
            (tokens_[close + 3].kind == Tok::LBracket ||
             tokens_[close + 3].kind == Tok::LBrace)) {
            bool structBody = tokens_[close + 3].kind == Tok::LBrace;
            TypeExprPtr type = parseType();
            expect(Tok::Dot, "'.'");
            if (structBody) {
                ExprPtr lit = parseStructLiteralBody("");
                if (auto* s = dynamic_cast<StructLitExpr*>(lit.get())) {
                    s->typeExpr = std::move(type);
                }
                return lit;
            }
            ExprPtr lit = parseArrayLiteralBody("");
            if (auto* arr = dynamic_cast<ArrayLitExpr*>(lit.get())) {
                arr->elemTypeExpr = std::move(type);
            }
            return lit;
        }
    }
    // A type used as a value, e.g. "x := *[10] int;".
    if (check(Tok::LBracket)) {
        auto toe = std::make_unique<TypeOfExpr>();
        toe->loc = peek().loc;
        toe->typeTarget = parseType();
        return toe;
    }
    // "(.*)x" is the prefix spelling of "x.*", a pointer dereference.
    if (check(Tok::LParen) && peek(1).kind == Tok::Dot &&
        peek(2).kind == Tok::Star && peek(3).kind == Tok::RParen) {
        SourceLoc loc = peek().loc;
        advance(); // '('
        advance(); // '.'
        advance(); // '*'
        advance(); // ')'
        auto e = std::make_unique<UnaryExpr>();
        e->loc = loc;
        e->op = Tok::Shl;
        e->operand = parseUnary();
        return e;
    }
    if (check(Tok::LParen)) {
        // "(s64, bool) -> string" without a body is a procedure type used as a
        // value, e.g. inside "type_info(...)". With a body it is a procedure
        // literal, "(a, b) -> R { ... }".
        bool procType = false;
        int typeClose = findMatching(static_cast<int>(pos_), Tok::LParen, Tok::RParen);
        if (typeClose > 0 && static_cast<size_t>(typeClose + 1) < tokens_.size() &&
            tokens_[typeClose + 1].kind == Tok::Arrow) {
            int depth = 0;
            bool hasBody = false;
            for (int i = typeClose + 2; i < static_cast<int>(tokens_.size()); ++i) {
                Tok k = tokens_[i].kind;
                if (k == Tok::LParen || k == Tok::LBracket) {
                    ++depth;
                } else if (k == Tok::RParen || k == Tok::RBracket) {
                    if (depth == 0) break;
                    --depth;
                } else if (k == Tok::LBrace) {
                    if (depth == 0) hasBody = true;
                    break;
                } else if (depth == 0 && (k == Tok::Semicolon || k == Tok::Comma ||
                                          k == Tok::RBrace || k == Tok::Eq)) {
                    break;
                }
            }
            procType = !hasBody;
        }
        if (procType) {
            auto toe = std::make_unique<TypeOfExpr>();
            toe->loc = peek().loc;
            toe->typeTarget = parseType();
            return toe;
        }
        if (!noAnonProc_ && looksLikeProcDecl()) return parseAnonProc();
        int close = findMatching(static_cast<int>(pos_), Tok::LParen, Tok::RParen);
        // "([] T).{ count, data }" / "((..) -> R).{ ... }": a literal whose type
        // is written in parentheses, including non-named types.
        if (close > 0 && static_cast<size_t>(close + 2) < tokens_.size() &&
            tokens_[close + 1].kind == Tok::Dot &&
            tokens_[close + 2].kind == Tok::LBrace) {
            advance(); // '('
            TypeExprPtr type = parseType();
            expect(Tok::RParen, "')'");
            expect(Tok::Dot, "'.'");
            ExprPtr lit = parseStructLiteralBody("");
            if (auto* s = dynamic_cast<StructLitExpr*>(lit.get())) {
                s->typeExpr = std::move(type);
            }
            return lit;
        }
        if (close > 0 && static_cast<size_t>(close + 2) < tokens_.size() &&
            tokens_[close + 1].kind == Tok::Dot &&
            tokens_[close + 2].kind == Tok::LBracket) {
            advance(); // '('
            TypeExprPtr elem = parseType();
            expect(Tok::RParen, "')'");
            expect(Tok::Dot, "'.'");
            ExprPtr lit = parseArrayLiteralBody("");
            if (auto* arr = dynamic_cast<ArrayLitExpr*>(lit.get())) {
                arr->elemTypeExpr = std::move(elem);
            }
            return lit;
        }
        advance();
        ExprPtr e = parseExpr();
        expect(Tok::RParen, "')'");
        return e;
    }

    // A bare "{ ... }" literal uses the type the context expects, like
    // "x: Vector2 = { 5.0, 4.0 };" and the older "field = value" spelling.
    if (check(Tok::LBrace)) {
        return parseStructLiteralBody("");
    }

    if (check(Tok::Dot)) {
        advance();
        if (check(Tok::LBrace)) {
            return parseStructLiteralBody("");
        }
        if (check(Tok::LBracket)) {
            return parseArrayLiteralBody("");
        }
        const Token& member = expectIdent("an enum member name");
        auto e = std::make_unique<EnumValueExpr>();
        e->loc = member.loc;
        e->member = member.text;
        return e;
    }

    if (check(Tok::Identifier)) {
        const Token& t = advance();

        if (t.text == "true" || t.text == "false") {
            auto e = std::make_unique<BoolLitExpr>();
            e->loc = t.loc;
            e->value = (t.text == "true");
            return e;
        }
        if (t.text == "null") {
            auto e = std::make_unique<NullLitExpr>();
            e->loc = t.loc;
            return e;
        }
        if (t.text == "cast") {
            // "cast(T) x", "cast(T)(x)", "cast, no_check(T) x" and
            // "cast(T.loose) x" are all accepted.
            auto e = std::make_unique<CastExpr>();
            e->loc = t.loc;
            if (match(Tok::Comma)) {
                while (check(Tok::Identifier) || check(Tok::Comma)) {
                    if (check(Tok::Identifier) && peek().text == "no_check") e->noCheck = true;
                    // "cast,force(T)": reinterpret the bits, as in the float
                    // and integer views the Json number code takes.
                    if (check(Tok::Identifier) && peek().text == "force") e->force = true;
                    advance();
                }
            }
            expect(Tok::LParen, "'('");
            e->targetExpr = parseType();
            // ".loose" / ".no_check" cast modifiers follow the type name.
            if (match(Tok::Dot)) {
                if (check(Tok::Identifier)) {
                    if (peek().text == "no_check") e->noCheck = true;
                    advance();
                }
            }
            // "cast(T, value)" keeps the value inside the parentheses.
            if (match(Tok::Comma)) {
                e->value = parseExpr();
                expect(Tok::RParen, "')'");
                return e;
            }
            expect(Tok::RParen, "')'");
            if (match(Tok::LParen)) {
                e->value = parseExpr();
                expect(Tok::RParen, "')'");
                // Postfix operators may follow the parenthesized value:
                // "cast(float64) (cast(*float32) p).*".
                e->value = parsePostfixOps(std::move(e->value));
            } else {
                e->value = parseUnary();
            }
            return e;
        }
        if (t.text == "size_of" || t.text == "align_of") {
            expect(Tok::LParen, "'('");
            auto e = std::make_unique<SizeOfExpr>();
            e->loc = t.loc;
            e->isAlign = (t.text == "align_of");
            // The argument may be a type ("size_of(u32)") or a value
            // ("size_of(view.data[0])"); only a type leaves ')' right after it.
            size_t typeStart = pos_;
            bool isType = false;
            try {
                e->targetExpr = parseType();
                isType = check(Tok::RParen);
            } catch (const CompileError&) {
                isType = false;
            }
            if (!isType) {
                pos_ = typeStart;
                e->targetExpr = nullptr;
                e->value = parseExpr();
            }
            expect(Tok::RParen, "')'");
            return e;
        }
        if (t.text == "type_info") {
            expect(Tok::LParen, "'('");
            auto e = std::make_unique<TypeInfoExpr>();
            e->loc = t.loc;
            e->target = parseExpr();
            expect(Tok::RParen, "')'");
            return e;
        }
        if (t.text == "type_of") {
            expect(Tok::LParen, "'('");
            auto e = std::make_unique<TypeOfExpr>();
            e->loc = t.loc;
            // "*name" is a pointer type only when "name" is a builtin type
            // ("*u8"); otherwise it is a dereference of a value ("type_of(*font)").
            int starLook = 0;
            while (peek(starLook).kind == Tok::Star) ++starLook;
            bool starNamesBuiltin =
                starLook > 0 && peek(starLook).kind == Tok::Identifier &&
                isBuiltinTypeName(peek(starLook).text);
            if (check(Tok::LBracket) ||
                (check(Tok::Identifier) && isBuiltinTypeName(peek().text)) || starNamesBuiltin) {
                e->typeTarget = parseType();
            } else {
                e->target = parseExpr();
            }
            expect(Tok::RParen, "')'");
            return e;
        }
        if (t.text == "ifx") {
            auto e = std::make_unique<IfxExpr>();
            e->loc = t.loc;
            e->cond = parseExpr();
            // Both the "then" keyword and the then-value itself are optional:
            // "ifx x else 1", "ifx x > 5 else 0", "ifx f(x)".
            if (matchIdent("then")) {
                e->thenExpr = parseExpr();
            } else if (!check(Tok::Identifier) || peek().text != "else") {
                if (!check(Tok::Semicolon) && !check(Tok::RParen) && !check(Tok::RBrace) &&
                    !check(Tok::Comma) && !check(Tok::RBracket) && !atEnd()) {
                    e->thenExpr = parseExpr();
                }
            }
            if (matchIdent("else")) e->elseExpr = parseExpr();
            return e;
        }

        // "operator -(a, b)" calls the overload directly.
        if (t.text == "operator" && isOverloadableOperator(peek().kind)) {
            Tok op = peek().kind;
            advance();
            auto e = std::make_unique<IdentExpr>();
            e->loc = t.loc;
            e->name = "operator" + operatorSymbol(op);
            return e;
        }
        auto e = std::make_unique<IdentExpr>();
        e->loc = t.loc;
        e->name = t.text;
        e->callerScope = backtickNext_;
        if (backtickNext_ && currentProcDecl_) {
            currentProcDecl_->callerNames.push_back(t.text);
        }
        backtickNext_ = false;
        return e;
    }

    error(peek(), "expected an expression");
}

// A local procedure declaration must push into the program's procedure list,
// which is handled by the caller. This helper is defined out of line in
// parser.cpp through a static thread-local pointer set by parseProgram.
ProcDecl* Parser::parseProcForLocal(const Token& name) {
    ProcDecl* proc = parseProc(*currentProgram_, name);
    // A procedure declared inside a body is local to that procedure; it must
    // not be picked up as a global declaration.
    proc->isGlobal = false;
    match(Tok::Semicolon); // local procs may end with "};"
    return proc;
}

// "() { ... }" / "(x: int) -> int { ... }" in expression position.
ExprPtr Parser::parseAnonProc() {
    Token name;
    name.kind = Tok::Identifier;
    name.loc = peek().loc;
    name.text = uniqueSyntheticName("__anon_");

    // "(x) => expr" is a lambda: no trailing semicolon after its body.
    int close = findMatching(static_cast<int>(pos_), Tok::LParen, Tok::RParen);
    bool isLambda = close > 0 && static_cast<size_t>(close + 1) < tokens_.size() &&
                    tokens_[close + 1].kind == Tok::FatArrow;

    ProcDecl* proc = parseProc(*currentProgram_, name, isLambda);
    auto owned = std::move(currentProgram_->procs.back());
    currentProgram_->procs.pop_back();
    if (owned->name != name.text) {
        // A procedure declared inside the anonymous body pushed after it; the
        // newest entry is that local, not this lambda.
        std::fprintf(stderr, "[anon-pop] expected %s got %s\n", name.text.c_str(),
                     owned->name.c_str());
    }

    auto e = std::make_unique<AnonProcExpr>();
    e->loc = name.loc;
    e->proc = std::move(owned);
    return e;
}

// "operator + (a: Vec2, b: Vec2) -> Vec2 { ... }"
void Parser::parseOperator(Program& program, const Token& name) {
    const Token& opTok = advance();
    Tok op = opTok.kind;
    std::string symbol = operatorSymbol(op);
    if (op == Tok::LBracket) {
        expect(Tok::RBracket, "']'");
        if (match(Tok::Eq)) {
            op = Tok::IndexWrite;
            symbol = "[]=";
        } else {
            op = Tok::IndexRead;
            symbol = "[]";
        }
    } else if (op == Tok::Star && check(Tok::LBracket)) {
        advance();
        expect(Tok::RBracket, "']'");
        op = Tok::IndexPtrOp;
        symbol = "*[]";
    }
    Token procName;
    procName.kind = Tok::Identifier;
    procName.loc = name.loc;
    procName.text = "operator" + symbol;

    match(Tok::ColonColon); // optional, allows "operator + :: (...)"
    ProcDecl* proc = parseProc(program, procName);
    proc->isOperator = true;
    proc->operatorOp = op;
}

// ---------------------------------------------------------------------------
// "#code" fragments
// ---------------------------------------------------------------------------

ExprPtr Parser::parseCodeExpression(const std::string& source, const std::string& file) {
    Lexer lexer(source, file);
    Parser parser(lexer.tokenize(), file);
    ExprPtr result = parser.parseExpr();
    if (!parser.atEnd()) {
        parser.error(parser.peek(), "unexpected trailing tokens in '#code'");
    }
    return result;
}

std::vector<StmtPtr> Parser::parseCodeStatements(const std::string& source,
                                                 const std::string& file,
                                                 Program* program) {
    size_t nul = source.find_first_of(std::string("\0\r", 2));
    if (nul != std::string::npos && std::getenv("DAI_DUMP_INSERT")) {
        static int nullSequence = 0;
        const char* temp = std::getenv("TEMP");
        std::string path = std::string(temp ? temp : ".") + "\\dai_probe\\null_" +
                           std::to_string(nullSequence++) + ".txt";
        if (FILE* out = std::fopen(path.c_str(), "wb")) {
            std::fwrite(source.data(), 1, source.size(), out);
            std::fclose(out);
        }
        std::fprintf(stderr, "[nullcode] %s size=%zu nul=%zu file=%s\n", path.c_str(),
                     source.size(), nul, file.c_str());
    }
    Lexer lexer(source, file);
    Parser parser(lexer.tokenize(), file);
    // Generated code may declare local procedures ("h_option :: (...) {...}");
    // they are owned by "program" when the caller has one.
    static Program scratch;
    parser.currentProgram_ = program ? program : &scratch;
    std::vector<StmtPtr> stmts;
    while (!parser.atEnd()) stmts.push_back(parser.parseStmt());
    return stmts;
}

void Parser::parseCodeTopLevel(Program& program, const std::string& source,
                               const std::string& file) {
    size_t nul = source.find_first_of(std::string("\0\r", 2));
    if (std::getenv("DAI_DUMP_INSERT")) {
        static int topSequence = 0;
        const char* temp = std::getenv("TEMP");
        std::string path = std::string(temp ? temp : ".") + "\\dai_probe\\top_" +
                           std::to_string(topSequence++) + ".txt";
        if (FILE* out = std::fopen(path.c_str(), "wb")) {
            std::fwrite(source.data(), 1, source.size(), out);
            std::fclose(out);
        }
        std::fprintf(stderr, "[crfloat] %s size=%zu at=%zu file=%s\n", path.c_str(),
                     source.size(), nul, file.c_str());
    }
    Lexer lexer(source, file);
    Parser parser(lexer.tokenize(), file);
    parser.currentProgram_ = &program;
    while (!parser.atEnd()) parser.parseTopLevelItem(program);
}

void Parser::parseToplevelInsert(Program& program, const std::string& source,
                                 const std::string& file) {
    parseCodeTopLevel(program, source, file);
}

std::vector<StructFieldDecl> Parser::parseStructFields(const std::string& source,
                                                       const std::string& file,
                                                       Program* owner,
                                                       StructDecl* constantsOut) {
    std::string wrapped = "__Generated :: struct {\n" + source + "\n}\n";
    Lexer lexer(wrapped, file);
    Parser parser(lexer.tokenize(), file);
    Program program;
    parser.currentProgram_ = &program;
    while (!parser.atEnd()) parser.parseTopLevelItem(program);
    std::vector<StructFieldDecl> fields;
    StructDecl* wrapper = program.structs.empty() ? nullptr : program.structs.back().get();
    if (wrapper) {
        for (auto& field : wrapper->fields) fields.push_back(std::move(field));
    }
    if (owner) {
        // Member constants of the generated body ("payload_size :: 1;") belong
        // to the instance whose members are being produced.
        if (constantsOut && wrapper) {
            for (auto& constant : wrapper->constants) {
                constantsOut->constants.push_back(std::move(constant));
            }
        }
        for (auto& decl : program.structs) {
            if (decl.get() == wrapper) continue;
            if (decl->nestedParent == wrapper) decl->nestedParent = nullptr;
            decl->isNested = false;
            // The wrapper's name is an implementation detail of this helper.
            if (decl->name.rfind("__Generated.", 0) == 0) decl->name.erase(0, 12);
            owner->structs.push_back(std::move(decl));
        }
        // Enums declared by the generated text ("Kind :: enum #specified { ... }")
        // are members of the struct just like generated fields.
        for (auto& decl : program.enums) {
            if (decl->name.rfind("__Generated.", 0) == 0) decl->name.erase(0, 12);
            owner->enums.push_back(std::move(decl));
        }
    }
    return fields;
}

} // namespace dai
