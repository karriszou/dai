#include "interpret.h"

#include "ast_clone.h"

#include "diagnostics.h"

#include "parser.h"

#include "runtime.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef _MSC_VER
#include <intrin.h>
#include <malloc.h>
#endif

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace dai {

// Program data registered through the Compiler module ("#compiler"
// procedures). Code generation reads this after semantic analysis.
static std::vector<CompilerDataSegmentInfo> g_compilerSegments;
// User segments added with "add_data_segment", in handle order (handle = index
// + 1).
struct CompilerUserSegmentInfo {
    std::string name;
    int alignment = 16;
};
static std::vector<CompilerUserSegmentInfo> g_compilerUserSegments;

const std::vector<CompilerDataSegmentInfo>& compilerDataSegments() {
    return g_compilerSegments;
}

int compilerDataSegmentIndexFor(int64_t addr) {
    for (size_t i = 0; i < g_compilerSegments.size(); ++i) {
        if (g_compilerSegments[i].addr == addr) return static_cast<int>(i);
    }
    return -1;
}

void resetCompilerDataSegments() {
    g_compilerSegments.clear();
    g_compilerUserSegments.clear();
}

namespace {

// One node of the reflection tree returned by "compiler_get_nodes".
struct ReflNode {
    std::string kindName; // "IDENT", "LITERAL", ...
    int64_t kind = 0;     // the Code_Node_Kind enum value
    int64_t flags = 0;    // the Code_Node_Flags value
    Type* type = nullptr;
    Expr* ast = nullptr; // source expression this node was built from
    std::vector<std::shared_ptr<ReflNode>> children;

    bool isLiteral = false;
    int64_t valueType = 0; // the Code_Literal_Value_Type enum value
    std::string valueTypeName; // "NUMBER", "STRING", ...
    bool isFloatLit = false;
    int64_t s64 = 0;
    double f64 = 0.0;
    std::string text; // literal text or identifier name

    bool isDeclaration = false;
    bool declConst = false;
    std::string declName;
    std::shared_ptr<ReflNode> declExpr;

    std::vector<std::shared_ptr<ReflNode>> arguments;
    std::shared_ptr<CodeFragment> fragment; // set on the root node
    // Source file the node came from, reported as "enclosing_load".
    std::string file;
    // "using,only(...)": Code_Using.filter_type and the filter expression.
    int64_t filterType = 0;
    std::shared_ptr<ReflNode> filterExpr;
    // The statement block of a "PROCEDURE_BODY" (Code_Procedure_Body.block).
    std::shared_ptr<ReflNode> bodyBlock;
    // "using,only(...) x: T" parameters: filter type plus filter expression.
    std::vector<std::pair<int64_t, std::shared_ptr<ReflNode>>> paramUsings;
    // "this.array_literal_info.array_members" of a LITERAL with value_type ARRAY.
    std::vector<std::shared_ptr<ReflNode>> arrayMembers;
};

// A compile-time "workspace" created with compiler_create_workspace: the source
// added to it is parsed once its messages are first requested.
struct HostWorkspace {
    std::string name;
    std::string source;
    // The file "add_build_file" loaded, reported as the messages' filename.
    std::string file;
    bool parsed = false;
    bool parsedOk = true;
    int64_t nextMessage = 0; // 0: the TYPECHECKED batch, then COMPLETE
    // Intercept_Flags of "compiler_begin_intercept": which performance reports
    // the build script asked for.
    int64_t interceptFlags = 0;
    bool performanceSent = false;
    // The workspace's source was built into its output executable (the build
    // the messages report), and whether that build succeeded.
    bool built = false;
    bool buildOk = true;
    std::unique_ptr<Program> nested;
};

struct Value {
    enum class Kind {
        Void,
        Int,
        Float,
        Bool,
        String,
        Struct,
        Array,
        Pointer,
        Code,
        Type,
        Node,
        Tuple,
        Proc,
        // A struct's "constant_storage" blob; pointer arithmetic on it selects
        // the constant at that slot ("storage.data + offset").
        ConstantStorage
    } kind = Kind::Void;
    int64_t i = 0;
    double f = 0.0;
    bool b = false;
    std::string s;
    // A compile-time string is a window into "sourceText", starting at
    // "sourceOffset". Taking "s.data" keeps the window's place in the source,
    // so "end(piece) - start(names)" counts the bytes between the two pointers
    // ("piece.data + piece.count - names.data").
    std::shared_ptr<const std::string> sourceText;
    int64_t sourceOffset = 0;
    std::vector<Value> items; // struct fields (by FieldDecl order) or array elements
    StructDecl* structDecl = nullptr;
    std::shared_ptr<CodeFragment> code;
    Type* runtimeType = nullptr; // Kind::Type
    std::shared_ptr<ReflNode> node; // Kind::Node
    ProcDecl* proc = nullptr; // Kind::Proc: a procedure used as a value
    // A slice's "count" may be lowered while its storage keeps the removed
    // tail ("array.count -= 1" then "array.data[array.count]"); -1 means the
    // element vector itself is the count.
    int64_t countOverride = -1;
    // Pointer identity for compile-time element pointers ("arr.data + i",
    // "*place" stored in an array). Only values that explicitly name storage
    // carry it, so ordinary pointer parameters keep the value model.
    Value* pointee = nullptr;
    int64_t pointeeIndex = -1;
    bool pointeeArray = false;
    // Generation of the place "pointee" names when this pointer was made (0:
    // unknown). A place address can be reused by a later declaration; a pointer
    // from the old lifetime must not write into the new variable.
    int64_t pointeeGeneration = 0;
    // Element type of a pointer into host memory ("cast(*T) malloc(...)").
    Type* pointerElem = nullptr;
    // An array whose elements live at a host address: "table.entries =
    // .{ count, cast(*Entry) memory }". Elements are decoded up front and the
    // whole array is encoded back after a write.
    int64_t hostAddr = 0;
    Type* hostElem = nullptr;
    int64_t hostCount = 0;
    int64_t hostStride = 0;
    // The whole [hostAddr, hostAddr + hostCount * hostStride) range lies in a
    // block the compile-time host allocator handed out, so scalar element
    // reads and writes can address it directly instead of going through the
    // typed view cache.
    bool hostTrusted = false;
    // Static type of the expression the value came from. An "Any" value keeps
    // its payload itself, so "arg.type"/"arg.value_pointer" read this type.
    Type* staticType = nullptr;

    bool isNullPointer() const {
        return kind == Kind::Pointer && i == 0 && pointee == nullptr;
    }
};

// The place a compile-time pointer value addresses, or null when it has no
// provenance, when the place died with its scope, or when its element slot is
// out of range.
Value* pointerTarget(const Value& v,
                     const std::unordered_map<const Value*, int64_t>* alive = nullptr) {
    if (!v.pointee) return nullptr;
    // A slice view keeps its source array in the same provenance fields a
    // pointer uses. The view is the value itself, not an address, so a
    // dereference must keep the slice instead of selecting its first element.
    if (v.kind == Value::Kind::Array && v.pointeeArray &&
        v.pointee->kind == Value::Kind::Array) {
        return nullptr;
    }
    Value* target = v.pointee;
    if (alive) {
        // Only places the interpreter knows about can be checked; a nested
        // element inside a live owner is not registered (see the owner+index
        // form set by "setProvenance").
        auto found = alive->find(target);
        if (found != alive->end()) {
            if (found->second < 0) return nullptr;
            if (v.pointeeGeneration != 0 && found->second != v.pointeeGeneration) {
                return nullptr;
            }
        }
    }
    if (v.pointeeArray) {
        if (target->kind != Value::Kind::Array) return nullptr;
    } else if (v.kind != Value::Kind::Pointer && target->kind != v.kind) {
        return nullptr;
    } else if (v.kind == Value::Kind::Struct && target->structDecl != v.structDecl) {
        return nullptr;
    }
    if (v.pointeeIndex < 0) return target;
    if (static_cast<size_t>(v.pointeeIndex) >= target->items.size()) return nullptr;
    return &target->items[static_cast<size_t>(v.pointeeIndex)];
}

// A pointer into the storage of an array value: "arr.data" and the elements
// "arr.data + i" select that array's slot i.
Value elementPointer(Value* storage, int64_t index) {
    Value p;
    p.kind = Value::Kind::Pointer;
    // Elements of a slice over host memory are addressed by their real address,
    // so a pointer returned across a call keeps naming that storage.
    if (storage->hostAddr != 0 && storage->hostStride > 0) {
        p.i = storage->hostAddr + index * storage->hostStride;
        p.pointerElem = storage->hostElem;
        return p;
    }
    p.pointee = storage;
    p.pointeeIndex = index;
    p.pointeeArray = true;
    return p;
}

// Whether "target" is the value "v" itself or lives inside what it holds
// (struct fields, array elements).
bool valueHolds(const Value& v, const Value* target) {
    if (&v == target) return true;
    for (const auto& item : v.items) {
        if (valueHolds(item, target)) return true;
    }
    return false;
}

// The number of elements a compile-time array value holds.
int64_t logicalCount(const Value& v) {
    if (v.countOverride >= 0) return v.countOverride;
    if (v.hostAddr != 0) return v.hostCount;
    return static_cast<int64_t>(v.items.size());
}

// The element at "index" of a compile-time array. A slice view reads through
// the source array its provenance names, so later writes to that storage are
// visible while iterating the view.
Value* arrayElementAt(Value& v, int64_t index) {
    if (index < 0) return nullptr;
    if (v.kind == Value::Kind::Array && v.pointee && v.pointeeArray &&
        v.pointee->kind == Value::Kind::Array) {
        int64_t at = (v.pointeeIndex < 0 ? 0 : v.pointeeIndex) + index;
        if (static_cast<size_t>(at) >= v.pointee->items.size()) return nullptr;
        return &v.pointee->items[static_cast<size_t>(at)];
    }
    if (static_cast<size_t>(index) >= v.items.size()) return nullptr;
    return &v.items[static_cast<size_t>(index)];
}

const Value* arrayElementAt(const Value& v, int64_t index) {
    if (index < 0) return nullptr;
    if (v.kind == Value::Kind::Array && v.pointee && v.pointeeArray &&
        v.pointee->kind == Value::Kind::Array) {
        int64_t at = (v.pointeeIndex < 0 ? 0 : v.pointeeIndex) + index;
        if (static_cast<size_t>(at) >= v.pointee->items.size()) return nullptr;
        return &v.pointee->items[static_cast<size_t>(at)];
    }
    if (static_cast<size_t>(index) >= v.items.size()) return nullptr;
    return &v.items[static_cast<size_t>(index)];
}

// Gives a view its own copy of the elements, so a later append only changes
// this array ("copy := source; array_add(*copy, x)").
void materializeArrayView(Value& v) {
    if (v.kind != Value::Kind::Array || !v.pointee || !v.pointeeArray ||
        v.pointee->kind != Value::Kind::Array) {
        return;
    }
    int64_t start = v.pointeeIndex < 0 ? 0 : v.pointeeIndex;
    int64_t count = logicalCount(v);
    std::vector<Value> copy;
    if (count > 0) copy.reserve(static_cast<size_t>(count));
    for (int64_t i = 0; i < count; ++i) {
        int64_t at = start + i;
        if (at >= 0 && static_cast<size_t>(at) < v.pointee->items.size()) {
            copy.push_back(v.pointee->items[static_cast<size_t>(at)]);
        } else {
            copy.emplace_back();
        }
    }
    v.items = std::move(copy);
    v.pointee = nullptr;
    v.pointeeIndex = -1;
    v.pointeeArray = false;
    v.countOverride = -1;
}

Value nodeValue(std::shared_ptr<ReflNode> node) {
    Value r;
    r.kind = Value::Kind::Node;
    r.node = std::move(node);
    return r;
}

// A constant declared in a struct body ("Context_Base.default_allocator"),
// including ones promoted through "using" fields; this is what
// "context.default_allocator" names at compile time.
Expr* structBodyConstant(StructDecl* decl, const std::string& name, int depth = 0) {
    if (!decl || depth > 8) return nullptr;
    for (auto& entry : decl->constants) {
        if (entry.first == name) return entry.second.get();
    }
    for (auto& field : decl->fields) {
        if (!field.isUsing || !field.type) continue;
        if (Expr* found = structBodyConstant(field.type->structDecl, name, depth + 1)) {
            return found;
        }
    }
    return nullptr;
}

Value arrayValue(std::vector<Value> items) {
    Value r;
    r.kind = Value::Kind::Array;
    r.items = std::move(items);
    return r;
}

Value voidValue() { return Value(); }

// A call with several results keeps the first one in a single-value context.
Value firstValue(Value value) {
    if (value.kind == Value::Kind::Tuple) {
        return value.items.empty() ? voidValue() : value.items.front();
    }
    return value;
}

Value intValue(int64_t v) {
    Value r;
    r.kind = Value::Kind::Int;
    r.i = v;
    return r;
}

Value floatValue(double v) {
    Value r;
    r.kind = Value::Kind::Float;
    r.f = v;
    return r;
}

Value boolValue(bool v) {
    Value r;
    r.kind = Value::Kind::Bool;
    r.b = v;
    return r;
}

Value stringValue(std::string v) {
    Value r;
    r.kind = Value::Kind::String;
    r.s = std::move(v);
    return r;
}

// "string.{ count, data }" at compile time: the bytes at a data pointer, read
// from the text the pointer points into, and still a window into that text.
Value stringFromData(const Value& data, int64_t count) {
    if (count < 0) count = 0;
    const std::string* source = data.sourceText.get();
    int64_t at = data.sourceOffset;
    std::string text;
    if (source && at >= 0 && static_cast<size_t>(at) <= source->size()) {
        text = source->substr(static_cast<size_t>(at));
    } else {
        text = data.s;
        at = 0;
    }
    if (static_cast<size_t>(count) < text.size())
        text.resize(static_cast<size_t>(count));
    Value r = stringValue(std::move(text));
    if (source) {
        r.sourceText = data.sourceText;
        r.sourceOffset = at;
    }
    return r;
}

Value typeValue(Type* t) {
    Value r;
    r.kind = Value::Kind::Type;
    r.runtimeType = t;
    return r;
}

// The "Type_Info_Tag" value of a compile-time type (mirrors Basic's enum).
int64_t interpretTypeTag(Type* t) {
    if (!t) return 10;
    switch (t->kind) {
    case TypeKind::Void: return 6;
    case TypeKind::Bool: return 2;
    case TypeKind::Int: return 0;
    case TypeKind::Float: return 1;
    case TypeKind::String: return 3;
    case TypeKind::Pointer: return 4;
    case TypeKind::Proc: return 5;
    case TypeKind::Struct: return 7;
    case TypeKind::Array:
    case TypeKind::Slice:
    case TypeKind::DynArray: return 8;
    case TypeKind::Enum: return 11;
    case TypeKind::TypeInfo: return 13;
    case TypeKind::Code: return 14;
    default: return 10;
    }
}

Value codeValue(std::shared_ptr<CodeFragment> code) {
    Value r;
    r.kind = Value::Kind::Code;
    r.code = std::move(code);
    return r;
}

std::shared_ptr<CodeFragment> cloneFragment(const CodeFragment* fragment) {
    auto result = std::make_shared<CodeFragment>();
    result->file = fragment->file;
    AstCloner cloner;
    // The fragment may already hold checked code, whose node types the clone
    // must keep for argument conversions at code generation time.
    cloner.copyTypes = true;
    for (auto& stmt : fragment->stmts) result->stmts.push_back(cloner.stmt(stmt.get()));
    return result;
}

const char* opText(Tok op) {
    switch (op) {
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
    case Tok::AmpAmp: return "&&";
    case Tok::PipePipe: return "||";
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
    default: return "?";
    }
}

std::string exprText(const Expr* e);

// A downcast whose target is a leaf AST node type. Every Expr/Stmt subclass
// derives directly from Expr/Stmt and reports its NodeKind, so this is the
// exact check dynamic_cast would make, done as one virtual call and an enum
// compare. The interpreter evaluates millions of nodes, so this dispatch is
// on its hot path.
template <typename To, typename From>
inline To* kindCast(From* from) {
    using Plain = typename std::remove_const<To>::type;
    if (!from || from->nodeKind() != Plain::staticKind) return nullptr;
    return static_cast<To*>(from);
}

std::string literalText(const Expr* e) {
    if (auto* s = kindCast<const StringLitExpr>(e)) {
        return "\"" + s->value + "\"";
    }
    if (auto* b = kindCast<const BoolLitExpr>(e)) return b->value ? "true" : "false";
    if (kindCast<const NullLitExpr>(e)) return "null";
    if (auto* f = kindCast<const FloatLitExpr>(e)) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%g", f->value);
        return buf;
    }
    return "";
}

std::string exprListText(const std::vector<ExprPtr>& list) {
    std::string out;
    for (size_t i = 0; i < list.size(); ++i) {
        if (i) out += ", ";
        out += exprText(list[i].get());
    }
    return out;
}

std::string exprText(const Expr* e) {
    if (!e) return "";
    if (auto* x = kindCast<const IntLitExpr>(e)) {
        return std::to_string(x->value);
    }
    if (kindCast<const FloatLitExpr>(e) || kindCast<const StringLitExpr>(e) ||
        kindCast<const BoolLitExpr>(e) || kindCast<const NullLitExpr>(e)) {
        return literalText(e);
    }
    if (auto* x = kindCast<const IdentExpr>(e)) return x->name;
    if (auto* x = kindCast<const UnaryExpr>(e)) {
        return opText(x->op) + exprText(x->operand.get());
    }
    if (auto* x = kindCast<const BinaryExpr>(e)) {
        return exprText(x->lhs.get()) + " " + opText(x->op) + " " + exprText(x->rhs.get());
    }
    if (auto* x = kindCast<const AssignExpr>(e)) {
        return exprText(x->target.get()) + " " + opText(x->op) + " " +
               exprText(x->value.get());
    }
    if (auto* x = kindCast<const CallExpr>(e)) {
        return exprText(x->callee.get()) + "(" + exprListText(x->args) + ")";
    }
    if (auto* x = kindCast<const MemberExpr>(e)) {
        return exprText(x->base.get()) + "." + x->name;
    }
    if (auto* x = kindCast<const IndexExpr>(e)) {
        return exprText(x->base.get()) + "[" + exprText(x->index.get()) + "]";
    }
    if (auto* x = kindCast<const SliceExpr>(e)) {
        return exprText(x->base.get()) + "[" + exprText(x->start.get()) + ".." +
               exprText(x->end.get()) + "]";
    }
    if (auto* x = kindCast<const CastExpr>(e)) {
        return std::string(x->isAutoCast ? "auto_cast(" : "cast(") + typeName(x->target) +
               ") " + exprText(x->value.get());
    }
    if (auto* x = kindCast<const StructLitExpr>(e)) {
        std::string out = x->typeName + ".{";
        for (size_t i = 0; i < x->fields.size(); ++i) {
            if (i) out += ", ";
            if (!x->fields[i].name.empty()) out += x->fields[i].name + " = ";
            out += exprText(x->fields[i].value.get());
        }
        out += "}";
        return out;
    }
    if (auto* x = kindCast<const ArrayLitExpr>(e)) {
        std::string out = x->elemTypeName + ".[";
        for (size_t i = 0; i < x->elements.size(); ++i) {
            if (i) out += ", ";
            out += exprText(x->elements[i].get());
        }
        out += "]";
        return out;
    }
    if (auto* x = kindCast<const EnumValueExpr>(e)) {
        return x->enumName.empty() ? "." + x->member : x->enumName + "." + x->member;
    }
    return "code";
}

std::string stmtText(const Stmt* s) {
    if (!s) return "";
    if (auto* x = kindCast<const ExprStmt>(s)) return exprText(x->expr.get());
    if (auto* x = kindCast<const DeclStmt>(s)) {
        std::string out;
        for (size_t i = 0; i < x->vars.size(); ++i) {
            if (i) out += "; ";
            out += x->vars[i]->name;
            out += x->vars[i]->isConst ? " :: " : " := ";
            if (i < x->initExprs.size()) out += exprText(x->initExprs[i].get());
            else if (!x->initExprs.empty()) out += exprText(x->initExprs[0].get());
        }
        return out;
    }
    if (auto* x = kindCast<const ReturnStmt>(s)) {
        return "return " + (x->values.empty() ? std::string() : exprText(x->values[0].get()));
    }
    return "";
}

std::string nodeText(const ReflNode* n) {
    if (!n) return "";
    if (n->isDeclaration) {
        return n->declName + (n->declConst ? " :: " : " := ") + nodeText(n->declExpr.get());
    }
    if (n->kindName == "USING") {
        // "using,only(...) x": the same text Program_Print writes back.
        std::string out = "using";
        if (n->filterType != 0) {
            out += n->filterType == 2 ? ",except(" : ",only(";
            out += nodeText(n->filterExpr.get());
            out += ")";
        }
        out += " ";
        if (!n->children.empty()) out += nodeText(n->children.front().get());
        return out;
    }
    if (n->isLiteral) {
        if (n->valueTypeName == "ARRAY") {
            std::string out = ".[";
            for (size_t i = 0; i < n->arrayMembers.size(); ++i) {
                if (i) out += ", ";
                out += nodeText(n->arrayMembers[i].get());
            }
            out += "]";
            return out;
        }
        if (n->valueTypeName == "STRING") return "\"" + n->text + "\"";
        if (n->valueTypeName == "BOOLEAN") return n->s64 != 0 ? "true" : "false";
        if (n->valueTypeName == "NULL_VALUE") return "null";
        if (n->isFloatLit) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%g", n->f64);
            return buf;
        }
        return std::to_string(n->s64);
    }
    if (!n->text.empty() && n->kindName == "IDENT") return n->text;
    return exprText(n->ast);
}


namespace {

std::function<void(ProcDecl*)>& globalEnsureChecked() {
    static std::function<void(ProcDecl*)> fn;
    return fn;
}

std::function<void(StructDecl*)>& globalEnsureStructResolved() {
    static std::function<void(StructDecl*)> fn;
    return fn;
}

// ---------------------------------------------------------------------------
// Native process execution for compile-time code
//
// Some compile-time code (a build plugin running its result, Autorun's
// run_native, and a workspace's own build) executes programs. The interpreter
// has no run-time process layer of its own, so these helpers start the child
// directly and wait for it.
// ---------------------------------------------------------------------------

std::string quoteProcessArgument(const std::string& arg) {
    std::string out = "\"";
    int backslashes = 0;
    for (char c : arg) {
        if (c == '\\') {
            ++backslashes;
            continue;
        }
        if (c == '"') {
            out.append(static_cast<size_t>(backslashes) * 2 + 1, '\\');
            out.push_back('"');
            backslashes = 0;
            continue;
        }
        out.append(static_cast<size_t>(backslashes), '\\');
        backslashes = 0;
        out.push_back(c);
    }
    out.append(static_cast<size_t>(backslashes) * 2, '\\');
    out.push_back('"');
    return out;
}

// Runs "commandLine" to completion and returns its exit code. The child's
// output is collected into "output" (and discarded when null) so a nested
// build never writes into the compiler's own stdout.
int runProcessCommand(const std::string& commandLine, std::string* output,
                      const std::string& workingDirectory = std::string()) {
#ifdef _WIN32
    std::vector<char> mutableCommand(commandLine.begin(), commandLine.end());
    mutableCommand.push_back('\0');
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, TRUE};
    HANDLE readEnd = nullptr;
    HANDLE writeEnd = nullptr;
    bool capture = output != nullptr;
    if (capture) {
        if (!CreatePipe(&readEnd, &writeEnd, &attributes, 0)) return -1;
        SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);
    }
    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    if (capture) {
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdOutput = writeEnd;
        startup.hStdError = writeEnd;
        startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    }
    PROCESS_INFORMATION process{};
    BOOL started = CreateProcessA(nullptr, mutableCommand.data(), nullptr, nullptr,
                                  capture ? TRUE : FALSE, CREATE_NO_WINDOW, nullptr,
                                  workingDirectory.empty() ? nullptr : workingDirectory.c_str(),
                                  &startup, &process);
    if (capture) CloseHandle(writeEnd);
    if (!started) {
        if (capture) CloseHandle(readEnd);
        return -1;
    }
    if (capture) {
        char buffer[4096];
        DWORD count = 0;
        while (ReadFile(readEnd, buffer, sizeof(buffer), &count, nullptr) && count > 0) {
            output->append(buffer, count);
        }
        CloseHandle(readEnd);
    }
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return static_cast<int>(code);
#else
    std::string line = commandLine;
    if (!workingDirectory.empty()) {
        line = "cd \"" + workingDirectory + "\" && " + line;
    }
    if (!output) return std::system(line.c_str());
    FILE* pipe = popen((line + " 2>&1").c_str(), "r");
    if (!pipe) return -1;
    char buffer[4096];
    size_t count = 0;
    while ((count = fread(buffer, 1, sizeof(buffer), pipe)) > 0) output->append(buffer, count);
    return pclose(pipe);
#endif
}

std::string currentExecutablePath() {
#ifdef _WIN32
    char buffer[MAX_PATH];
    DWORD length = GetModuleFileNameA(nullptr, buffer, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return {};
    return std::string(buffer, length);
#else
    char buffer[4096];
    ssize_t length = readlink("/proc/self/exe", buffer, sizeof(buffer));
    if (length <= 0) return {};
    return std::string(buffer, static_cast<size_t>(length));
#endif
}

int64_t currentProcessIdValue() {
#ifdef _WIN32
    return static_cast<int64_t>(GetCurrentProcessId());
#else
    return static_cast<int64_t>(getpid());
#endif
}

} // namespace

// Compile-time execution sampling: "DAI_PROF=<file>" has a background thread
// record the procedure and statement being interpreted every 20ms, so a slow
// compile-time procedure can be located without per-statement tracing.
namespace {
std::atomic<const ProcDecl*> g_profProc{nullptr};
std::atomic<const Stmt*> g_profStmt{nullptr};
std::atomic<long long> g_profLine{0};
bool g_profEnabled = std::getenv("DAI_PROF") != nullptr;
bool g_profStarted = false;

// The trace switches are read once: "getenv" walks the whole environment on
// every call, which would dominate the compile-time evaluator's inner loops.
bool traceEvalEnabled() {
    static const bool enabled = std::getenv("DAI_TRACE_EVAL") != nullptr;
    return enabled;
}
bool traceCallsEnabled() {
    static const bool enabled = std::getenv("DAI_TRACE") != nullptr;
    return enabled;
}
bool traceHostEnabled() {
    static const bool enabled = std::getenv("DAI_TRACE_HOST") != nullptr;
    return enabled;
}
bool debugStackEnabled() {
    static const bool enabled = std::getenv("DAI_DEBUG_STACK") != nullptr;
    return enabled;
}

void startProfiler() {
    if (g_profStarted) return;
    g_profStarted = true;
    const char* path = std::getenv("DAI_PROF");
    if (!path || !*path) return;
    std::string outPath = path;
    std::thread([outPath] {
        FILE* out = std::fopen(outPath.c_str(), "w");
        if (!out) return;
        while (true) {
            const ProcDecl* proc = g_profProc.load(std::memory_order_relaxed);
            const Stmt* stmt = g_profStmt.load(std::memory_order_relaxed);
            long long line = g_profLine.load(std::memory_order_relaxed);
            std::fprintf(out, "%s\t%s\t%lld\n", proc ? proc->name.c_str() : "-",
                         stmt ? typeid(*stmt).name() : "-", line);
            std::fflush(out);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }).detach();
}
} // namespace


class Interpreter {
public:
    Interpreter(Program& program, TypeContext& types) : program_(program), types_(types) {
        ensureChecked_ = globalEnsureChecked();
        ensureStructResolved_ = globalEnsureStructResolved();
        startProfiler();
    }

    // Called before an interpreted procedure body runs. Sema uses it to
    // type-check a callee whose body has not been reached yet.
    void setEnsureChecked(std::function<void(ProcDecl*)> fn) { ensureChecked_ = std::move(fn); }

    // Lays out a struct declaration whose fields have no types yet, so
    // compile-time reflection can report them.
    void ensureStructLayout(StructDecl* decl) {
        if (!decl || decl->isResolved || decl->isPolyTemplate) return;
        if (ensureStructResolved_) ensureStructResolved_(decl);
    }

    void run(ProcDecl* proc) {
        size_t scopeDepth = scopes_.size();
        size_t deferDepth = defers_.size();
        int savedDepth = depth_;
        try {
            pushScope();
            callProc(proc, {});
            popScope();
        } catch (...) {
            popScopesTo(scopeDepth);
            defers_.resize(deferDepth);
            depth_ = savedDepth;
            throw;
        }
    }

    Value evalTop(Expr* expr) {
        size_t scopeDepth = scopes_.size();
        size_t deferDepth = defers_.size();
        int savedDepth = depth_;
        Value savedReturn = returnValue_;
        try {
            pushScope();
            Value value = eval(expr);
            popScope();
            return value;
        } catch (...) {
            // The caller may catch a CompileError (speculative instantiation)
            // and keep interpreting, so leave no half-open scopes behind.
            popScopesTo(scopeDepth);
            defers_.resize(deferDepth);
            depth_ = savedDepth;
            returnValue_ = savedReturn;
            throw;
        }
    }

    // Captures compile-time output instead of writing it immediately.
    void setOutput(std::string* output) { output_ = output; }

    // Exposes compile-time constants of the enclosing procedure to the run.
    void seedScope(const std::unordered_map<std::string, RunSeed>& seeds) {
        pushScope();
        for (auto& entry : seeds) {
            const RunSeed& seed = entry.second;
            Value value;
            if (seed.isString) {
                value = stringValue(seed.s);
            } else if (seed.isBool) {
                value = boolValue(seed.i != 0);
            } else if (seed.isFloat) {
                value = floatValue(seed.f);
            } else {
                value = intValue(seed.i);
            }
            defineVar(entry.first, std::move(value));
        }
    }

    std::shared_ptr<CodeFragment> runForCode(ProcDecl* proc) {
        pushScope();
        Value value = callProc(proc, {});
        popScope();
        if (value.kind != Value::Kind::Code || !value.code) {
            fail(proc->loc, "macro '" + proc->name + "' did not produce a Code value");
        }
        return value.code;
    }

    std::string runForString(ProcDecl* proc) {
        pushScope();
        Value value = callProc(proc, {});
        popScope();
        if (value.kind != Value::Kind::String) {
            fail(proc->loc, "compile-time block did not produce a string");
        }
        return value.s;
    }

    Value runForValue(ProcDecl* proc) {
        pushScope();
        Value value = callProc(proc, {});
        popScope();
        return value;
    }

    std::string evalString(Expr* expr) {
        Value value = evalTop(expr);
        if (value.kind != Value::Kind::String) {
            fail(expr->loc, "the expression does not produce a string at compile time");
        }
        return value.s;
    }

private:
    enum class Flow { Normal, Break, Continue, Return };

    Program& program_;
    TypeContext& types_;
    std::function<void(ProcDecl*)> ensureChecked_;
    std::function<void(StructDecl*)> ensureStructResolved_;

    // A deque, not a vector: evaluating an expression may open a scope, and
    // callers hold references to values ("Value& target = builderTarget(...)")
    // across such evaluations. Growing a vector would dangle them.
    std::deque<std::unordered_map<std::string, Value>> scopes_;
    // Lvalues produced by a user-defined indexing operator ("array[i] = v"
    // through "operator *[]"): the delegate is a temporary, so it lives here.
    std::deque<Value> tempValues_;
    std::vector<std::unordered_map<std::string, Value*>> aliasScopes_;
    std::unordered_set<VarDecl*> resolvingConstants_;
    // Structs whose "constant_storage" is being built, so a constant that
    // reflects its own struct does not recurse forever.
    std::unordered_set<StructDecl*> constantStorageStack_;
    // Variables declared "using" in each scope: their struct fields are also
    // in scope by their plain names.
    std::vector<std::unordered_set<std::string>> usingScopes_;
    std::vector<std::vector<Stmt*>> defers_;
    std::unordered_map<const VarDecl*, Value> globals_;
    Value returnValue_;
    int depth_ = 0;
    // Nesting of "eval" calls, to stop runaway recursion before the C++ stack
    // runs out (the failure would be an access violation in the unwinder).
    int evalDepth_ = 0;
    // Procedures being interpreted, innermost last (for diagnostics).
    std::vector<ProcDecl*> procStack_;
    std::string* output_ = nullptr;
    // Mutable fields of reflection nodes ("literal._s64 = ...").
    std::unordered_map<const ReflNode*, std::unordered_map<std::string, Value>> nodeFields_;
    // Source file of the Code fragment whose reflection nodes are being built.
    std::string reflectionFile_;
    // Compile-time workspaces ("compiler_create_workspace") and the messages
    // waiting to be read from the intercepted one.
    std::unordered_map<int64_t, HostWorkspace> hostWorkspaces_;
    // Build options as compile-time code last set them ("set_build_options"):
    // the script-level ones and one per workspace, so "get_build_options"
    // returns what was stored.
    Value scriptBuildOptions_;
    std::unordered_map<int64_t, Value> workspaceBuildOptions_;
    int64_t nextHostWorkspace_ = 1;
    int64_t activeHostWorkspace_ = 0;
    // Whether a place a compile-time pointer names is still alive, and which
    // declaration generation owns it. Values in scopes live in unordered_map
    // nodes, so their addresses are stable; a pointer that outlives its scope
    // must not be followed (writing through it would corrupt unrelated values).
    std::unordered_map<const Value*, int64_t> placeAlive_;
    int64_t placeGeneration_ = 0;
    // The element returned by the last successful "lvalue(IndexExpr)", so a
    // pointer to it can be recorded as owner+index instead of a raw address.
    Value* lastElementPlace_ = nullptr;
    Value* lastElementOwner_ = nullptr;
    int64_t lastElementIndex_ = -1;
    // Identifier lookups hash their name on every read, which dominates tight
    // compile-time loops. Which binding a name resolves to only changes when a
    // scope pops or a name is defined, so a small direct-mapped cache keyed by
    // the identifier node is exact within one "bindingEpoch_".
    struct IdentSlot {
        const Expr* expr = nullptr;
        Value* slot = nullptr;
        uint64_t epoch = 0;
    };
    static constexpr size_t kIdentSlotCount = 512;
    std::array<IdentSlot, kIdentSlotCount> identSlots_{};
    uint64_t bindingEpoch_ = 1;
    // Live "using" variables across all scopes, so the field scan in
    // findUsingMember is skipped when no scope has one.
    size_t usingVarCount_ = 0;
    // Name-indexed views of the program's top-level declarations. The
    // fallbacks for identifiers the checker did not bind (a module-level
    // constant referenced from interpreted code, a procedure used as a value)
    // scanned every declaration on each evaluation, which made a constant
    // like a large "#string" table quadratic to read.
    std::unordered_map<std::string, std::vector<VarDecl*>> constantIndex_;
    std::unordered_map<std::string, std::vector<VarDecl*>> globalIndex_;
    std::unordered_map<std::string, std::vector<ProcDecl*>> procIndex_;
    size_t constantIndexSize_ = static_cast<size_t>(-1);
    size_t globalIndexSize_ = static_cast<size_t>(-1);
    size_t procIndexSize_ = static_cast<size_t>(-1);

    void refreshDeclarationIndexes() {
        if (constantIndexSize_ != program_.constants.size()) {
            constantIndex_.clear();
            constantIndexSize_ = program_.constants.size();
            for (auto& constant : program_.constants) {
                if (constant && constant->init)
                    constantIndex_[constant->name].push_back(constant.get());
            }
        }
        if (globalIndexSize_ != program_.globals.size()) {
            globalIndex_.clear();
            globalIndexSize_ = program_.globals.size();
            for (auto& global : program_.globals) {
                if (global) globalIndex_[global->name].push_back(global.get());
            }
        }
        if (procIndexSize_ != program_.procs.size()) {
            procIndex_.clear();
            procIndexSize_ = program_.procs.size();
            for (auto& proc : program_.procs) {
                if (proc && !proc->isPolyTemplate)
                    procIndex_[proc->name].push_back(proc.get());
            }
        }
    }

    // ---------------------------------------------------------------------
    // Host memory used by compile-time code that allocates
    //
    // The default allocator and the C library are replaced with host calls
    // ("evalHostAllocatorProc"/"evalHostForeignProc"), so a compile-time
    // pointer can hold a real address. Typed access through such a pointer
    // decodes the bytes it names into a "HostPlace" view; a write commits the
    // view back and invalidates overlapping views.
    // ---------------------------------------------------------------------
    struct HostPlace {
        int64_t addr = 0;
        Type* type = nullptr;
        Value value;
        bool valid = false;
        // Bytes the type occupies, kept so commits and invalidation do not
        // recompute the layout on every access.
        size_t width = 0;
    };

    // Host memory follows the layout semantic analysis computed (field
    // offsets and alignment), unlike the interpreter's value model, which
    // stores struct fields back to back.
    size_t hostAlign(Type* t) {
        if (!t) return 8;
        switch (t->kind) {
        case TypeKind::Bool: return 1;
        case TypeKind::Void: return 1;
        case TypeKind::Int:
        case TypeKind::Float:
            return static_cast<size_t>(t->bits > 0 ? t->bits / 8 : 8);
        case TypeKind::Enum:
            return t->enumDecl && t->enumDecl->underlyingType
                       ? hostAlign(t->enumDecl->underlyingType)
                       : 8;
        case TypeKind::Pointer:
        case TypeKind::Proc:
        case TypeKind::String:
        case TypeKind::Slice:
        case TypeKind::DynArray:
            return 8;
        case TypeKind::Array:
            return hostAlign(t->elem);
        case TypeKind::Struct: {
            ensureStructLayout(t->structDecl);
            size_t align = 1;
            if (t->structDecl) {
                for (auto& field : t->structDecl->fields) {
                    align = std::max(align, hostAlign(field.type));
                }
            }
            return align;
        }
        default:
            return 8;
        }
    }

    static size_t alignUp(size_t value, size_t align) {
        if (align <= 1) return value;
        return (value + align - 1) / align * align;
    }

    size_t hostSize(Type* t) {
        if (!t) return 8;
        switch (t->kind) {
        case TypeKind::Void: return 0;
        case TypeKind::Bool: return 1;
        case TypeKind::Int:
        case TypeKind::Float:
            return static_cast<size_t>(t->bits > 0 ? t->bits / 8 : 8);
        case TypeKind::Enum:
            return t->enumDecl && t->enumDecl->underlyingType
                       ? hostSize(t->enumDecl->underlyingType)
                       : 8;
        case TypeKind::Pointer:
        case TypeKind::Proc: return 8;
        case TypeKind::String:
        case TypeKind::Slice:
        case TypeKind::DynArray: return 16;
        case TypeKind::Array:
            return static_cast<size_t>(t->count > 0 ? t->count : 0) *
                   alignUp(hostSize(t->elem), hostAlign(t->elem));
        case TypeKind::Struct: {
            ensureStructLayout(t->structDecl);
            if (!t->structDecl) return 0;
            size_t align = 1;
            size_t total = 0;
            bool unionLayout = t->structDecl->isUnion;
            for (auto& field : t->structDecl->fields) {
                align = std::max(align, hostAlign(field.type));
                size_t fieldSize = hostSize(field.type);
                if (unionLayout) {
                    total = std::max(total, fieldSize);
                } else {
                    total = std::max(
                        total, static_cast<size_t>(field.offset) + fieldSize);
                }
            }
            return alignUp(total, align);
        }
        default:
            return 8;
        }
    }

    void hostReserve(std::vector<uint8_t>& bytes, size_t size) {
        if (bytes.size() < size) bytes.resize(size, 0);
    }

    void hostEncodeAt(Type* t, const Value& v, std::vector<uint8_t>& bytes,
                      size_t base) {
        if (!t) return;
        size_t size = hostSize(t);
        hostReserve(bytes, base + size);
        switch (t->kind) {
        case TypeKind::Void:
            return;
        case TypeKind::Bool:
            bytes[base] = (v.kind == Value::Kind::Bool ? v.b : v.i != 0) ? 1 : 0;
            return;
        case TypeKind::Enum:
            if (t->enumDecl && t->enumDecl->underlyingType) {
                hostEncodeAt(t->enumDecl->underlyingType, v, bytes, base);
                return;
            }
            break;
        case TypeKind::Int:
        case TypeKind::Float:
        case TypeKind::Pointer: {
            int64_t bits = v.kind == Value::Kind::Float
                               ? static_cast<int64_t>(v.f)
                           : v.kind == Value::Kind::Bool ? (v.b ? 1 : 0) : v.i;
            if (t->kind == TypeKind::Float && t->bits == 32) {
                float narrow = static_cast<float>(v.kind == Value::Kind::Float
                                                      ? v.f
                                                      : static_cast<double>(v.i));
                uint32_t raw = 0;
                std::memcpy(&raw, &narrow, sizeof(raw));
                bits = raw;
            } else if (t->kind == TypeKind::Float) {
                double wide = v.kind == Value::Kind::Float ? v.f
                                                           : static_cast<double>(v.i);
                uint64_t raw = 0;
                std::memcpy(&raw, &wide, sizeof(raw));
                bits = static_cast<int64_t>(raw);
            }
            for (size_t i = 0; i < size; ++i) {
                bytes[base + i] = static_cast<uint8_t>((bits >> (8 * i)) & 0xff);
            }
            return;
        }
        case TypeKind::String: {
            int64_t count = static_cast<int64_t>(v.s.size());
            int64_t address = 0;
            if (count > 0) {
                void* memory = std::malloc(static_cast<size_t>(count));
                std::memcpy(memory, v.s.data(), static_cast<size_t>(count));
                hostBlocks_[reinterpret_cast<uint64_t>(memory)] =
                    static_cast<size_t>(count);
                address = reinterpret_cast<int64_t>(memory);
            }
            std::memcpy(bytes.data() + base, &count, 8);
            std::memcpy(bytes.data() + base + 8, &address, 8);
            return;
        }
        case TypeKind::Slice:
        case TypeKind::DynArray: {
            int64_t count = logicalCount(v);
            int64_t address = v.hostAddr;
            if (address == 0 && count > 0 && t->elem) {
                size_t stride = alignUp(hostSize(t->elem), hostAlign(t->elem));
                std::vector<uint8_t> elements;
                elements.resize(stride * static_cast<size_t>(count), 0);
                for (size_t i = 0; i < v.items.size() && static_cast<int64_t>(i) < count;
                     ++i) {
                    hostEncodeAt(t->elem, v.items[i], elements, i * stride);
                }
                void* memory = std::malloc(elements.size());
                std::memcpy(memory, elements.data(), elements.size());
                hostBlocks_[reinterpret_cast<uint64_t>(memory)] = elements.size();
                address = reinterpret_cast<int64_t>(memory);
            }
            std::memcpy(bytes.data() + base, &count, 8);
            std::memcpy(bytes.data() + base + 8, &address, 8);
            return;
        }
        case TypeKind::Array: {
            if (v.hostAddr != 0 && v.hostStride > 0) {
                size_t stride = alignUp(hostSize(t->elem), hostAlign(t->elem));
                size_t count = static_cast<size_t>(std::max<int64_t>(0, logicalCount(v)));
                for (size_t i = 0; i < count; ++i) {
                    std::memcpy(bytes.data() + base + i * stride,
                                reinterpret_cast<void*>(v.hostAddr +
                                                        static_cast<int64_t>(i) *
                                                            v.hostStride),
                                std::min(stride, hostSize(t->elem)));
                }
                return;
            }
            size_t stride = alignUp(hostSize(t->elem), hostAlign(t->elem));
            size_t count = static_cast<size_t>(std::max<int64_t>(0, logicalCount(v)));
            for (size_t i = 0; i < count; ++i) {
                if (i >= v.items.size()) break;
                hostEncodeAt(t->elem, v.items[i], bytes, base + i * stride);
            }
            return;
        }
        case TypeKind::Struct: {
            if (!t->structDecl) return;
            if (t->structDecl->isUnion) {
                if (!t->structDecl->fields.empty() && !v.items.empty()) {
                    hostEncodeAt(t->structDecl->fields[0].type, v.items[0], bytes, base);
                }
                return;
            }
            for (size_t i = 0; i < t->structDecl->fields.size() && i < v.items.size();
                 ++i) {
                const StructFieldDecl& field = t->structDecl->fields[i];
                hostEncodeAt(field.type, v.items[i], bytes, base + field.offset);
            }
            return;
        }
        default:
            return;
        }
        // Integer-like enum without an underlying type.
        int64_t bits = v.i;
        for (size_t i = 0; i < size; ++i) {
            bytes[base + i] = static_cast<uint8_t>((bits >> (8 * i)) & 0xff);
        }
    }

    void hostDecodeAt(Type* t, const std::vector<uint8_t>& bytes, size_t base,
                      Value& dest) {
        if (!t) return;
        if (base + hostSize(t) > bytes.size()) {
            dest = makeDefault(t);
            return;
        }
        switch (t->kind) {
        case TypeKind::Void:
            dest = Value();
            return;
        case TypeKind::Bool:
            dest = boolValue(bytes[base] != 0);
            return;
        case TypeKind::Enum:
            if (t->enumDecl && t->enumDecl->underlyingType) {
                hostDecodeAt(t->enumDecl->underlyingType, bytes, base, dest);
                return;
            }
            break;
        case TypeKind::Int:
        case TypeKind::Pointer: {
            size_t size = hostSize(t);
            uint64_t bits = 0;
            for (size_t i = 0; i < size && base + i < bytes.size(); ++i) {
                bits |= static_cast<uint64_t>(bytes[base + i]) << (8 * i);
            }
            if (t->kind == TypeKind::Pointer) {
                Value pointer;
                pointer.kind = Value::Kind::Pointer;
                pointer.i = static_cast<int64_t>(bits);
                pointer.pointerElem = t->elem;
                dest = pointer;
            } else {
                dest = intValue(static_cast<int64_t>(bits));
            }
            return;
        }
        case TypeKind::Float: {
            if (t->bits == 32) {
                uint32_t raw = 0;
                std::memcpy(&raw, bytes.data() + base, 4);
                float narrow = 0;
                std::memcpy(&narrow, &raw, sizeof(narrow));
                dest = floatValue(static_cast<double>(narrow));
            } else {
                uint64_t raw = 0;
                std::memcpy(&raw, bytes.data() + base, 8);
                double wide = 0;
                std::memcpy(&wide, &raw, sizeof(wide));
                dest = floatValue(wide);
            }
            return;
        }
        case TypeKind::String: {
            int64_t count = 0;
            int64_t address = 0;
            std::memcpy(&count, bytes.data() + base, 8);
            std::memcpy(&address, bytes.data() + base + 8, 8);
            std::string text;
            if (count > 0 && count <= 100000000 && address != 0) {
                // A stale block can leave a garbage pointer in a string field;
                // reading it would fault instead of failing the program.
                if (hostRangeMapped(address, static_cast<size_t>(count))) {
                    text.resize(static_cast<size_t>(count));
                    std::memcpy(text.data(), reinterpret_cast<void*>(address),
                                static_cast<size_t>(count));
                }
            }
            dest = stringValue(std::move(text));
            return;
        }
        case TypeKind::Slice:
        case TypeKind::DynArray: {
            int64_t count = 0;
            int64_t address = 0;
            std::memcpy(&count, bytes.data() + base, 8);
            std::memcpy(&address, bytes.data() + base + 8, 8);
            if (count < 0 || count > 100000000) {
                count = 0;
                address = 0;
            }
            dest = hostArrayValue(address, t->elem, count);
            return;
        }
        case TypeKind::Array: {
            Value result = makeDefault(t);
            size_t stride = alignUp(hostSize(t->elem), hostAlign(t->elem));
            for (size_t i = 0; i < result.items.size(); ++i) {
                hostDecodeAt(t->elem, bytes, base + i * stride, result.items[i]);
            }
            dest = std::move(result);
            return;
        }
        case TypeKind::Struct: {
            Value result = makeDefault(t);
            if (!t->structDecl) {
                dest = std::move(result);
                return;
            }
            result.items.resize(t->structDecl->fields.size());
            if (t->structDecl->isUnion) {
                if (!t->structDecl->fields.empty()) {
                    hostDecodeAt(t->structDecl->fields[0].type, bytes, base,
                                 result.items[0]);
                    dest = std::move(result);
                    syncUnionMember(dest, 0);
                } else {
                    dest = std::move(result);
                }
                return;
            }
            for (size_t i = 0; i < t->structDecl->fields.size(); ++i) {
                const StructFieldDecl& field = t->structDecl->fields[i];
                hostDecodeAt(field.type, bytes, base + field.offset, result.items[i]);
            }
            dest = std::move(result);
            return;
        }
        default: {
            size_t size = hostSize(t);
            uint64_t bits = 0;
            for (size_t i = 0; i < size && base + i < bytes.size(); ++i) {
                bits |= static_cast<uint64_t>(bytes[base + i]) << (8 * i);
            }
            dest = intValue(static_cast<int64_t>(bits));
            return;
        }
        }
        int64_t bits = 0;
        size_t size = hostSize(t);
        for (size_t i = 0; i < size && base + i < bytes.size(); ++i) {
            bits |= static_cast<int64_t>(bytes[base + i]) << (8 * i);
        }
        dest = intValue(bits);
    }
    std::deque<HostPlace> hostPlaces_;
    std::map<std::pair<int64_t, Type*>, size_t> hostPlaceIndex_;
    size_t maxHostPlaceWidth_ = 0;
    // Space handed out by "ensure_contiguous_space" until the caller reports
    // how much it used ("advance_through_ensured_space").
    struct PendingEnsure {
        Value* place = nullptr;
        int64_t addr = 0;
        int64_t oldCount = 0;
    };
    std::vector<PendingEnsure> pendingEnsures_;
    HostPlace* lastHostPlace_ = nullptr;
    Value* lastHostArray_ = nullptr;
    int64_t lastHostArrayAddr_ = 0;
    // Blocks handed out at compile time, by contents address.
    std::map<uint64_t, size_t> hostBlocks_;

    static bool isHostPointer(const Value& v) {
        return v.kind == Value::Kind::Pointer && v.i != 0 && v.pointee == nullptr;
    }

    static Type* hostElemType(const Value& v, Type* declared) {
        if (v.pointerElem) return v.pointerElem;
        if (declared && declared->kind == TypeKind::Pointer) return declared->elem;
        if (declared && declared->kind == TypeKind::Slice) return declared->elem;
        return nullptr;
    }

    bool hostRangeMapped(int64_t addr, size_t size) const {
        if (size == 0) return true;
        // The blocks do not overlap, so the one that could hold the range is
        // the last block starting at or before "addr".
        auto it = hostBlocks_.upper_bound(static_cast<uint64_t>(addr));
        if (it == hostBlocks_.begin()) return false;
        --it;
        int64_t base = static_cast<int64_t>(it->first);
        int64_t end = base + static_cast<int64_t>(it->second);
        return addr >= base && addr + static_cast<int64_t>(size) <= end;
    }

    HostPlace* hostPlace(int64_t addr, Type* type, const char* site = nullptr) {
        if (!type) return nullptr;
        auto key = std::make_pair(addr, type);
        HostPlace* place = nullptr;
        auto found = hostPlaceIndex_.find(key);
        if (found == hostPlaceIndex_.end()) {
            hostPlaces_.emplace_back();
            place = &hostPlaces_.back();
            place->addr = addr;
            place->type = type;
            place->width = hostSize(type);
            if (place->width > maxHostPlaceWidth_) maxHostPlaceWidth_ = place->width;
            hostPlaceIndex_[key] = hostPlaces_.size() - 1;
        } else {
            place = &hostPlaces_[found->second];
        }
        if (!place->valid) {
            size_t size = hostSize(type);
            std::vector<uint8_t> bytes(size, 0);
            if (size > 0) {
                if (hostRangeMapped(addr, size)) {
                    std::memcpy(bytes.data(), reinterpret_cast<void*>(addr), size);
                } else if (debugStackEnabled()) {
                    std::string stackText;
                    for (auto* p : procStack_) stackText += p->name + " <- ";
                    std::fprintf(stderr,
                                 "[hostPlace] unmapped addr=%llx size=%zu type=%s site=%s stack=%s\n",
                                 static_cast<unsigned long long>(addr), size,
                                 typeName(type).c_str(), site ? site : "?",
                                 stackText.c_str());
                    for (const auto& entry : hostBlocks_) {
                        int64_t base = static_cast<int64_t>(entry.first);
                        int64_t end = base + static_cast<int64_t>(entry.second);
                        if (addr >= base - 64 && addr < end + 64) {
                            std::fprintf(stderr, "  near block base=%llx size=%zu\n",
                                         static_cast<unsigned long long>(base),
                                         entry.second);
                        }
                    }
                }
            }
            hostDecodeAt(type, bytes, 0, place->value);
            place->valid = true;
            placeAlive_[&place->value] = ++placeGeneration_;
        }
        lastHostPlace_ = place;
        return place;
    }

    void invalidateHostViews(int64_t addr, size_t size, HostPlace* except) {
        // The index is ordered by address, so only the views that could reach
        // into the written range need a look.
        int64_t from = addr - static_cast<int64_t>(maxHostPlaceWidth_);
        auto it = hostPlaceIndex_.lower_bound(std::make_pair(from, static_cast<Type*>(nullptr)));
        for (; it != hostPlaceIndex_.end(); ++it) {
            HostPlace& place = hostPlaces_[it->second];
            if (place.addr >= addr + static_cast<int64_t>(size)) break;
            if (!place.valid || &place == except || !place.type) continue;
            if (addr < place.addr + static_cast<int64_t>(place.width)) {
                place.valid = false;
            }
        }
    }

    // Writes back the view the last typed access named, so another view (or a
    // raw byte operation) sees the same bytes.
    void hostCommit() {
        if (lastHostPlace_) {
            HostPlace* place = lastHostPlace_;
            lastHostPlace_ = nullptr;
            size_t need = place->width ? place->width : hostSize(place->type);
            std::vector<uint8_t> bytes(need, 0);
            hostEncodeAt(place->type, place->value, bytes, 0);
            if (need > 0) {
                if (hostRangeMapped(place->addr, need)) {
                    std::memcpy(reinterpret_cast<void*>(place->addr), bytes.data(), need);
                } else if (debugStackEnabled()) {
                    std::string stackText;
                    for (auto* p : procStack_) stackText += p->name + " <- ";
                    std::fprintf(stderr,
                                 "[hostCommit] unmapped addr=%llx size=%zu type=%s stack=%s\n",
                                 static_cast<unsigned long long>(place->addr), need,
                                 typeName(place->type).c_str(), stackText.c_str());
                }
            }
            invalidateHostViews(place->addr, need, place);
        }
        if (lastHostArray_ && lastHostArrayAddr_ != 0) {
            Value* array = lastHostArray_;
            int64_t base = lastHostArrayAddr_;
            Type* elem = array->hostElem;
            int64_t count = std::min<int64_t>(array->hostCount,
                                              static_cast<int64_t>(array->items.size()));
            lastHostArray_ = nullptr;
            lastHostArrayAddr_ = 0;
            if (elem && count > 0) {
                std::vector<uint8_t> bytes;
                for (int64_t i = 0; i < count; ++i) {
                    encodeValue(elem, array->items[static_cast<size_t>(i)], bytes);
                }
                std::memcpy(reinterpret_cast<void*>(base), bytes.data(), bytes.size());
                invalidateHostViews(base, bytes.size(), nullptr);
            }
        }
    }

    // A slice over "count" elements at a host address. The memory itself is the
    // storage: every view of it reads and writes the same bytes, so copies of
    // the value stay consistent.
    Value hostArrayValue(int64_t addr, Type* elem, int64_t count) {
        Value array;
        array.kind = Value::Kind::Array;
        if (count < 0 || count > 100000000) {
            if (debugStackEnabled()) {
                std::fprintf(stderr, "[hostArray] addr=%llx count=%lld elem=%s\n",
                             static_cast<unsigned long long>(addr),
                             static_cast<long long>(count),
                             elem ? typeName(elem).c_str() : "?");
            }
            return array;
        }
        array.hostAddr = addr;
        array.hostElem = elem;
        array.hostCount = count < 0 ? 0 : count;
        array.hostStride = static_cast<int64_t>(alignUp(hostSize(elem), hostAlign(elem)));
        array.hostTrusted =
            count <= 0 || hostRangeMapped(addr, static_cast<size_t>(count) *
                                                    static_cast<size_t>(array.hostStride));
        return array;
    }

    // Reads one element of a host-backed array.
    Value hostArrayElement(const Value& array, int64_t index) {
        if (!array.hostElem) return Value();
        return hostPlace(array.hostAddr + index * array.hostStride, array.hostElem,
                         "array")
            ->value;
    }

    Value& hostArrayElementRef(Value& array, int64_t index) {
        return hostPlace(array.hostAddr + index * array.hostStride, array.hostElem,
                         "arrayref")
            ->value;
    }

    // The storage type of a host-array element when it is a plain scalar: an
    // int, bool, float, pointer, or an enum over one of those. Structs,
    // strings and nested arrays still need the typed view cache.
    static Type* hostScalarType(Type* t) {
        if (!t) return nullptr;
        if (t->kind == TypeKind::Enum) {
            if (t->enumDecl && t->enumDecl->underlyingType) {
                return hostScalarType(t->enumDecl->underlyingType);
            }
            return nullptr;
        }
        if (t->kind == TypeKind::Int || t->kind == TypeKind::Bool ||
            t->kind == TypeKind::Float || t->kind == TypeKind::Pointer) {
            return t;
        }
        return nullptr;
    }

    // A scalar element read straight from the bytes of a host array, without
    // the "(address,type) view" the general path creates. That path decodes
    // through a temporary vector and marks the view for a write-back at the
    // next statement boundary, which made every element read of a table walk
    // (the Regex DFA build) cost a map lookup and an encode.
    bool hostScalarRead(const Value& array, int64_t index, Value& out) {
        Type* scalar = hostScalarType(array.hostElem);
        if (!scalar) return false;
        size_t size = hostSize(scalar);
        if (size == 0 || size > 8) return false;
        int64_t addr = array.hostAddr + index * array.hostStride;
        if (!array.hostTrusted && !hostRangeMapped(addr, size)) return false;
        if (lastHostPlace_ || lastHostArray_) hostCommit();
        const uint8_t* bytes = reinterpret_cast<const uint8_t*>(addr);
        uint64_t bits = 0;
        for (size_t i = 0; i < size; ++i) {
            bits |= static_cast<uint64_t>(bytes[i]) << (8 * i);
        }
        switch (scalar->kind) {
        case TypeKind::Bool:
            out = boolValue(bits != 0);
            return true;
        case TypeKind::Float:
            if (scalar->bits == 32) {
                uint32_t raw = static_cast<uint32_t>(bits);
                float narrow = 0;
                std::memcpy(&narrow, &raw, sizeof(narrow));
                out = floatValue(static_cast<double>(narrow));
            } else {
                double wide = 0;
                std::memcpy(&wide, &bits, sizeof(wide));
                out = floatValue(wide);
            }
            return true;
        case TypeKind::Pointer: {
            Value pointer;
            pointer.kind = Value::Kind::Pointer;
            pointer.i = static_cast<int64_t>(bits);
            pointer.pointerElem = scalar->elem;
            out = pointer;
            return true;
        }
        default:
            out = intValue(static_cast<int64_t>(bits));
            return true;
        }
    }

    // Stores one scalar element into the bytes of a host array; see
    // "hostScalarRead" for why the general view path is bypassed.
    bool hostScalarWrite(Value& array, int64_t index, const Value& value) {
        Type* scalar = hostScalarType(array.hostElem);
        if (!scalar) return false;
        size_t size = hostSize(scalar);
        if (size == 0 || size > 8) return false;
        int64_t addr = array.hostAddr + index * array.hostStride;
        if (!array.hostTrusted && !hostRangeMapped(addr, size)) return false;
        uint64_t bits = 0;
        switch (scalar->kind) {
        case TypeKind::Bool:
            bits = (value.kind == Value::Kind::Bool ? value.b : value.i != 0) ? 1 : 0;
            break;
        case TypeKind::Float: {
            if (scalar->bits == 32) {
                float narrow = static_cast<float>(value.kind == Value::Kind::Float
                                                      ? value.f
                                                      : static_cast<double>(value.i));
                uint32_t raw = 0;
                std::memcpy(&raw, &narrow, sizeof(raw));
                bits = raw;
            } else {
                double wide = value.kind == Value::Kind::Float
                                  ? value.f
                                  : static_cast<double>(value.i);
                std::memcpy(&bits, &wide, sizeof(bits));
            }
            break;
        }
        default:
            bits = static_cast<uint64_t>(value.kind == Value::Kind::Float
                                             ? static_cast<int64_t>(value.f)
                                             : value.i);
            break;
        }
        uint8_t* bytes = reinterpret_cast<uint8_t*>(addr);
        for (size_t i = 0; i < size; ++i) {
            bytes[i] = static_cast<uint8_t>((bits >> (8 * i)) & 0xff);
        }
        // Any view over these bytes now holds a stale copy.
        invalidateHostViews(addr, size, nullptr);
        return true;
    }

    // Copies a host-backed array into ordinary items, for operations that grow
    // it ("array_add").
    void materializeHostArray(Value& array) {
        if (array.hostAddr == 0 || !array.hostElem) return;
        int64_t count = std::min<int64_t>(array.hostCount,
                                          logicalCount(array));
        for (int64_t i = 0; i < count; ++i) {
            array.items.push_back(hostArrayElement(array, i));
        }
        array.hostAddr = 0;
        array.hostElem = nullptr;
        array.hostCount = 0;
        array.hostStride = 0;
    }

    // The host shims for the default allocator ("modules/internal/allocation/
    // default-heaps.jai"). Compile-time code only needs real storage; the
    // bookkeeping the allocator does at run time is not modelled.
    bool evalHostAllocatorProc(const ProcDecl* proc, const std::vector<Value>& args,
                               Value& result) {
        if (!proc || proc->name != "allocator_proc") return false;
        std::string file = proc->file;
        std::replace(file.begin(), file.end(), '\\', '/');
        if (file.find("internal/allocation/default-heaps.jai") == std::string::npos) {
            return false;
        }
        auto pointer = [](void* memory) {
            Value v;
            v.kind = Value::Kind::Pointer;
            v.i = reinterpret_cast<int64_t>(memory);
            return v;
        };
        auto allocate = [&](int64_t size) {
            void* memory = std::malloc(static_cast<size_t>(size > 0 ? size : 1));
            if (memory) hostBlocks_[reinterpret_cast<uint64_t>(memory)] = static_cast<size_t>(size);
            if (traceHostEnabled()) {
                std::fprintf(stderr, "[hostAlloc] addr=%llx size=%lld\n",
                             static_cast<unsigned long long>(
                                 reinterpret_cast<uint64_t>(memory)),
                             static_cast<long long>(size));
            }
            return memory;
        };
        int64_t mode = args.empty() ? -1 : asInt(args[0]);
        switch (mode) {
        case 0: { // ALLOCATE
            result = pointer(allocate(args.size() > 1 ? asInt(args[1]) : 0));
            return true;
        }
        case 1: { // RESIZE
            int64_t size = args.size() > 1 ? asInt(args[1]) : 0;
            int64_t oldSize = args.size() > 2 ? asInt(args[2]) : 0;
            void* old = args.size() > 3 && args[3].kind == Value::Kind::Pointer
                            ? reinterpret_cast<void*>(args[3].i)
                            : nullptr;
            void* memory = allocate(size);
            if (memory && old && oldSize > 0) {
                std::memcpy(memory, old,
                            static_cast<size_t>(std::min(size, oldSize)));
            }
            result = pointer(memory);
            return true;
        }
        case 2: // FREE: compile-time storage is left allocated.
            result = Value();
            return true;
        case 7: { // CREATE_HEAP
            result = pointer(allocate(8));
            return true;
        }
        case 9: { // IS_THIS_YOURS
            int64_t address = args.size() > 3 ? args[3].i : 0;
            result = pointer(reinterpret_cast<void*>(
                hostBlocks_.count(static_cast<uint64_t>(address)) ? 1 : 0));
            return true;
        }
        case 10: { // CAPS
            const int64_t caps = 0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x02000000;
            result = pointer(reinterpret_cast<void*>(caps));
            return true;
        }
        default:
            result = Value();
            return true;
        }
    }

    static bool hostForeignName(const ProcDecl* proc, std::string& name) {
        if (!proc) return false;
        name = proc->foreignName.empty() ? proc->name : proc->foreignName;
        return name == "malloc" || name == "calloc" || name == "realloc" ||
               name == "free" || name == "memmove" || name == "memcpy" ||
               name == "memset";
    }

    // The C library calls compile-time code makes (the allocator's "c_malloc",
    // "c_free", ...). They operate on real host memory.
    bool evalHostForeignProc(const ProcDecl* proc, const std::vector<Value>& args,
                             Value& result) {
        std::string name;
        if (!hostForeignName(proc, name)) return false;
        auto pointer = [](void* memory) {
            Value v;
            v.kind = Value::Kind::Pointer;
            v.i = reinterpret_cast<int64_t>(memory);
            return v;
        };
        auto argAddress = [&](size_t index) -> void* {
            return index < args.size() && args[index].kind == Value::Kind::Pointer
                       ? reinterpret_cast<void*>(args[index].i)
                       : nullptr;
        };
        if (name == "malloc") {
            int64_t size = args.empty() ? 0 : asInt(args[0]);
            void* memory = std::malloc(static_cast<size_t>(size > 0 ? size : 1));
            if (memory) hostBlocks_[reinterpret_cast<uint64_t>(memory)] = static_cast<size_t>(size);
            result = pointer(memory);
            return true;
        }
        if (name == "calloc") {
            int64_t count = args.empty() ? 0 : asInt(args[0]);
            int64_t size = args.size() < 2 ? 0 : asInt(args[1]);
            void* memory = std::calloc(static_cast<size_t>(count > 0 ? count : 1),
                                       static_cast<size_t>(size > 0 ? size : 1));
            if (memory) {
                hostBlocks_[reinterpret_cast<uint64_t>(memory)] =
                    static_cast<size_t>((count > 0 ? count : 1) * (size > 0 ? size : 1));
            }
            result = pointer(memory);
            return true;
        }
        if (name == "realloc") {
            void* old = argAddress(0);
            int64_t size = args.size() < 2 ? 0 : asInt(args[1]);
            size_t oldSize = 0;
            auto found = hostBlocks_.find(reinterpret_cast<uint64_t>(old));
            if (old && found != hostBlocks_.end()) oldSize = found->second;
            void* memory = std::malloc(static_cast<size_t>(size > 0 ? size : 1));
            if (memory && old && oldSize > 0) {
                std::memcpy(memory, old,
                            std::min(oldSize, static_cast<size_t>(size > 0 ? size : 0)));
            }
            if (memory) hostBlocks_[reinterpret_cast<uint64_t>(memory)] = static_cast<size_t>(size);
            if (traceHostEnabled()) {
                std::fprintf(stderr, "[hostRealloc] old=%llx new=%llx size=%lld\n",
                             static_cast<unsigned long long>(
                                 reinterpret_cast<uint64_t>(old)),
                             static_cast<unsigned long long>(
                                 reinterpret_cast<uint64_t>(memory)),
                             static_cast<long long>(size));
            }
            result = pointer(memory);
            return true;
        }
        if (name == "free") {
            // Compile-time storage stays allocated; a "HostPlace" view may
            // still name it after the program frees it.
            result = Value();
            return true;
        }
        if (name == "memset") {
            void* dest = argAddress(0);
            int64_t value = args.size() > 1 ? asInt(args[1]) : 0;
            int64_t count = args.size() > 2 ? asInt(args[2]) : 0;
            if (dest && count > 0) {
                std::memset(dest, static_cast<int>(value & 0xff), static_cast<size_t>(count));
                invalidateHostViews(reinterpret_cast<int64_t>(dest),
                                    static_cast<size_t>(count), nullptr);
            }
            result = pointer(dest);
            return true;
        }
        void* dest = argAddress(0);
        void* source = argAddress(1);
        int64_t count = args.size() > 2 ? asInt(args[2]) : 0;
        if (dest && source && count > 0) {
            if (name == "memmove") {
                std::memmove(dest, source, static_cast<size_t>(count));
            } else {
                std::memcpy(dest, source, static_cast<size_t>(count));
            }
            invalidateHostViews(reinterpret_cast<int64_t>(dest),
                                static_cast<size_t>(count), nullptr);
        }
        result = pointer(dest);
        return true;
    }

    [[noreturn]] void fail(const SourceLoc& loc, const std::string& message) {
        std::string text = message;
        if (debugStackEnabled()) {
            for (auto* proc : procStack_) text += " <- " + proc->name;
            text += " [" + diagnosticFile() + "]";
        }
        throw CompileError(loc, text);
    }

    // Temporary diagnostic: "DAI_LOOP_LIMIT=<n>" turns a runaway compile-time
    // loop into an error that names the loop and the procedure stack.
    int64_t debugLoopCount_ = 0;
    void noteLoopIteration(const SourceLoc& loc) {
        static const char* limitText = std::getenv("DAI_LOOP_LIMIT");
        if (!limitText) return;
        int64_t limit = std::atoll(limitText);
        if (limit > 0 && ++debugLoopCount_ > limit) {
            fail(loc, "compile-time loop exceeded " + std::to_string(limit) + " iterations");
        }
    }

    // "pointerTarget" plus the liveness check for this interpreter's places.
    Value* targetOf(const Value& v) { return pointerTarget(v, &placeAlive_); }

    // A struct value arrived as an element pointer ("array[i]" lowered to
    // "*(array.data + i)"): the place wears the element's value. Storing the
    // pointer itself in an array or field would turn later reads of that slot
    // into pointers, so value positions take the pointee here. A slot that
    // already holds a pointer is followed as well (older stores did that).
    void derefValueForType(Value& value, Type* type) {
        if (!type || type->kind == TypeKind::Pointer) return;
        for (int depth = 0; depth < 4 && value.kind == Value::Kind::Pointer; ++depth) {
            Value* target = targetOf(value);
            if (!target) break;
            value = *target;
        }
    }

    void setProvenance(Value& value, Value* place) {
        if (!place) return;
        bool wasElement = place == lastElementPlace_ && lastElementOwner_ &&
                          lastElementOwner_ != place;
        Value* elementOwner = lastElementOwner_;
        int64_t elementIndex = lastElementIndex_;
        lastElementPlace_ = nullptr;
        lastElementOwner_ = nullptr;
        lastElementIndex_ = -1;
        if (wasElement) {
            value.pointee = elementOwner;
            value.pointeeIndex = elementIndex;
            value.pointeeArray = true;
            auto found = placeAlive_.find(elementOwner);
            value.pointeeGeneration = found == placeAlive_.end() ? 0 : found->second;
            return;
        }
        value.pointee = place;
        value.pointeeIndex = -1;
        value.pointeeArray = false;
        auto found = placeAlive_.find(place);
        value.pointeeGeneration = found == placeAlive_.end() ? 0 : found->second;
    }

    void pushScope() {
        scopes_.emplace_back();
        aliasScopes_.emplace_back();
        usingScopes_.emplace_back();
    }
    void popScope() {
        for (auto& entry : scopes_.back()) placeAlive_[&entry.second] = -1;
        usingVarCount_ -= usingScopes_.back().size();
        scopes_.pop_back();
        aliasScopes_.pop_back();
        usingScopes_.pop_back();
        ++bindingEpoch_;
    }
    // Leaves no half-open scopes behind after an error; every dropped place is
    // marked dead so stale pointers cannot be followed.
    void popScopesTo(size_t depth) {
        while (scopes_.size() > depth) popScope();
    }

    Value* findVar(const std::string& name) {
        // A pointer is represented by the pointed-to value itself, so
        // "out := *g.out" aliases the place instead of copying it. Both maps
        // have one entry per scope, innermost last.
        for (size_t i = scopes_.size(); i-- > 0;) {
            if (i < aliasScopes_.size() && !aliasScopes_[i].empty()) {
                auto alias = aliasScopes_[i].find(name);
                if (alias != aliasScopes_[i].end()) return alias->second;
            }
            auto found = scopes_[i].find(name);
            if (found != scopes_[i].end()) return &found->second;
        }
        return nullptr;
    }

    // findVar with a per-identifier-node cache. The cached slot stays valid
    // while its scope lives; a pop or a new definition bumps bindingEpoch_.
    Value* findVarCached(const Expr* expr, const std::string& name) {
        size_t index = (reinterpret_cast<uintptr_t>(expr) >> 4) & (kIdentSlotCount - 1);
        IdentSlot& entry = identSlots_[index];
        if (entry.expr == expr && entry.epoch == bindingEpoch_) return entry.slot;
        Value* found = findVar(name);
        entry.expr = expr;
        entry.slot = found;
        entry.epoch = bindingEpoch_;
        return found;
    }

    // The alias slot of "name" when the innermost binding of the name is a
    // reference ("level := *top"), or null when the innermost binding is an
    // ordinary variable.
    Value** aliasSlotFor(const std::string& name) {
        for (size_t i = scopes_.size(); i-- > 0;) {
            if (i < aliasScopes_.size()) {
                auto alias = aliasScopes_[i].find(name);
                if (alias != aliasScopes_[i].end()) return &alias->second;
            }
            if (scopes_[i].find(name) != scopes_[i].end()) return nullptr;
        }
        return nullptr;
    }

    // The field "name" of a value reached through "using": a "using" parameter
    // ("using builder: *String_Builder") or a "using" struct field puts the
    // fields of its value in scope by their plain names ("if failed").
    Value* usingMember(Value& value, const std::string& name, int depth) {
        if (depth > 8) return nullptr;
        // A pointer into array storage stands for the element it names.
        if (Value* target = targetOf(value)) {
            return usingMember(*target, name, depth + 1);
        }
        if (value.kind != Value::Kind::Struct || !value.structDecl) return nullptr;
        const auto& fields = value.structDecl->fields;
        size_t count = std::min(fields.size(), value.items.size());
        for (size_t i = 0; i < count; ++i) {
            if (fields[i].name == name) return &value.items[i];
        }
        for (size_t i = 0; i < count; ++i) {
            if (!fields[i].isUsing) continue;
            if (Value* found = usingMember(value.items[i], name, depth + 1)) return found;
        }
        return nullptr;
    }

    // Looks "name" up as a field of a "using" variable in scope, innermost
    // first.
    Value* findUsingMember(const std::string& name) {
        if (usingVarCount_ == 0) return nullptr;
        for (size_t depth = scopes_.size(); depth-- > 0;) {
            if (depth >= usingScopes_.size()) continue;
            for (const std::string& varName : usingScopes_[depth]) {
                auto found = scopes_[depth].find(varName);
                if (found == scopes_[depth].end()) continue;
                if (Value* member = usingMember(found->second, name, 0)) return member;
                if (traceHostEnabled() && name == "failed") {
                    const Value& v = found->second;
                    std::fprintf(stderr,
                                 "[using] var=%s kind=%d pointee=%p target=%p struct=%s\n",
                                 varName.c_str(), static_cast<int>(v.kind),
                                 static_cast<void*>(v.pointee),
                                 static_cast<void*>(targetOf(v)),
                                 v.structDecl ? v.structDecl->name.c_str() : "?");
                }
            }
        }
        return nullptr;
    }

    void defineVar(const std::string& name, Value value) {
        auto& slot = scopes_.back()[name];
        slot = std::move(value);
        placeAlive_[&slot] = ++placeGeneration_;
        ++bindingEpoch_;
    }

    // "name := *place" binds the name to that storage, matching the way the
    // interpreter represents pointers by their pointed-to value.
    void defineVarAlias(const std::string& name, Value* target) {
        aliasScopes_.back()[name] = target;
        ++bindingEpoch_;
    }

    // ---------------------------------------------------------------------
    // Values
    // ---------------------------------------------------------------------

    // A field's value in a fresh struct: its declared default when it has one
    // ("ok := true" in "Analysis"), otherwise the type's zero value.
    Value makeFieldValue(const StructFieldDecl& field) {
        if (field.defaultValue) {
            try {
                return convert(eval(field.defaultValue.get()), field.type);
            } catch (const CompileError&) {
                // A default may read run-time state; it has no compile-time
                // value, so the compile-time struct holds the zero.
            }
        }
        return makeDefault(field.type);
    }

    Value makeDefault(Type* type) {
        if (!type) return voidValue();
        switch (type->kind) {
        case TypeKind::Float:
            return floatValue(0.0);
        case TypeKind::Bool:
            return boolValue(false);
        case TypeKind::String:
            return stringValue("");
        case TypeKind::Pointer: {
            Value v;
            v.kind = Value::Kind::Pointer;
            return v;
        }
        case TypeKind::Proc: {
            Value v;
            v.kind = Value::Kind::Proc;
            return v;
        }
        case TypeKind::Array:
        case TypeKind::DynArray:
        case TypeKind::Slice: {
            Value v;
            v.kind = Value::Kind::Array;
            if (type->kind == TypeKind::Array) {
                v.items.assign(static_cast<size_t>(type->count > 0 ? type->count : 0),
                               makeDefault(type->elem));
            }
            return v;
        }
        case TypeKind::Struct: {
            Value v;
            v.kind = Value::Kind::Struct;
            v.structDecl = type->structDecl;
            if (type->structDecl) {
                for (auto& field : type->structDecl->fields) {
                    v.items.push_back(makeFieldValue(field));
                }
            }
            return v;
        }
        case TypeKind::Void:
            return voidValue();
        case TypeKind::Code:
            return codeValue(std::make_shared<CodeFragment>());
        default:
            return intValue(0);
        }
    }

    Value convert(const Value& value, Type* type) {
        if (!type) return value;
        switch (type->kind) {
        case TypeKind::Void:
            return voidValue();
        case TypeKind::Bool:
            if (value.kind == Value::Kind::Bool) return value;
            if (value.kind == Value::Kind::Int) return boolValue(value.i != 0);
            if (value.kind == Value::Kind::Float) return boolValue(value.f != 0.0);
            return value;
        case TypeKind::Int:
        case TypeKind::Enum:
            if (value.kind == Value::Kind::Int) return value;
            if (value.kind == Value::Kind::Bool) return intValue(value.b ? 1 : 0);
            if (value.kind == Value::Kind::Float) return intValue(static_cast<int64_t>(value.f));
            return value;
        case TypeKind::Float:
            if (value.kind == Value::Kind::Float) return value;
            if (value.kind == Value::Kind::Int) return floatValue(static_cast<double>(value.i));
            if (value.kind == Value::Kind::Bool) return floatValue(value.b ? 1.0 : 0.0);
            return value;
        default:
            return value;
        }
    }

    static bool numeric(const Value& v) {
        // A compile-time pointer is just a value here ("addr % alignment" while
        // laying out generated memory); its address lives in "i".
        return v.kind == Value::Kind::Int || v.kind == Value::Kind::Float ||
               v.kind == Value::Kind::Bool || v.kind == Value::Kind::Pointer;
    }

    static double asDouble(const Value& v) {
        if (v.kind == Value::Kind::Float) return v.f;
        if (v.kind == Value::Kind::Bool) return v.b ? 1.0 : 0.0;
        return static_cast<double>(v.i);
    }

    static int64_t asInt(const Value& v) {
        if (v.kind == Value::Kind::Float) return static_cast<int64_t>(v.f);
        if (v.kind == Value::Kind::Bool) return v.b ? 1 : 0;
        return v.i;
    }

    // Jai's truthiness (book 6.2.5.2): zero, null and empty values are false.
    // Sema already accepts numbers, pointers, strings and arrays in a
    // condition, so the interpreter must agree with it.
    bool asCondition(const Value& v, const SourceLoc& loc) {
        switch (v.kind) {
        case Value::Kind::Bool: return v.b;
        case Value::Kind::Int: return v.i != 0;
        case Value::Kind::Float: return v.f != 0.0;
        case Value::Kind::Pointer: return v.i != 0 || v.pointee != nullptr;
        case Value::Kind::Proc: return v.proc != nullptr;
        case Value::Kind::String: return !v.s.empty();
        case Value::Kind::Array: return !v.items.empty();
        case Value::Kind::ConstantStorage: return !v.items.empty();
        // A multi-return call used as a single value yields its first result
        // ("if contains(text, dot)" where contains returns (bool, string)).
        case Value::Kind::Tuple:
            return !v.items.empty() && asCondition(v.items.front(), loc);
        // Compile-time pointers are represented by the pointed-to value itself
        // ("for *field: fields" leaves the struct in the loop variable), so a
        // struct where a pointer is expected is a non-null pointer.
        case Value::Kind::Struct: return true;
        // A compile-time pointer to type information ("enum_info: *Type_Info_Enum")
        // is represented by the type value itself.
        case Value::Kind::Type: return v.runtimeType != nullptr;
        case Value::Kind::Node: return v.node != nullptr;
        case Value::Kind::Code: return v.code != nullptr;
        default: break;
        }
        fail(loc, "condition must be a bool");
        return false;
    }

    // A compile-time string used as a byte pointer ("s.data", "(cast(*u8) s)")
    // keeps naming the string's storage, so dereferences and indexed stores
    // write through to it.
    static Value* stringStorageOf(const Value& v) {
        if (v.kind != Value::Kind::String) return nullptr;
        if (!v.pointee || v.pointee->kind != Value::Kind::String) return nullptr;
        return v.pointee;
    }

    static int64_t stringStorageStart(const Value& v) {
        return v.pointeeIndex < 0 ? 0 : v.pointeeIndex;
    }

    // The bytes a string pointer reads: the owner's storage, else the text the
    // string was sliced from. Bytes past the end read as zero.
    static int64_t readStringPointer(const Value& v, size_t width) {
        const std::string* text = nullptr;
        int64_t at = 0;
        if (Value* owner = stringStorageOf(v)) {
            text = &owner->s;
            at = stringStorageStart(v);
        } else if (v.sourceText) {
            text = v.sourceText.get();
            at = v.sourceOffset;
        } else {
            text = &v.s;
        }
        uint64_t value = 0;
        for (size_t i = 0; i < width; ++i) {
            uint8_t byte = 0;
            if (at >= 0 && static_cast<size_t>(at) < text->size()) {
                byte = static_cast<uint8_t>((*text)[static_cast<size_t>(at)]);
            }
            value |= static_cast<uint64_t>(byte) << (8 * i);
            ++at;
        }
        return static_cast<int64_t>(value);
    }

    // Stores "value" into the string a pointer names. False when the pointer is
    // only a read-only window into its source text.
    static bool writeStringPointer(const Value& v, int64_t value, size_t width) {
        Value* owner = stringStorageOf(v);
        if (!owner) return false;
        int64_t at = stringStorageStart(v);
        if (at < 0) return true;
        size_t need = static_cast<size_t>(at) + width;
        if (owner->s.size() < need) owner->s.resize(need, '\0');
        for (size_t i = 0; i < width; ++i) {
            owner->s[static_cast<size_t>(at) + i] =
                static_cast<char>((static_cast<uint64_t>(value) >> (8 * i)) & 0xff);
        }
        return true;
    }

    // The number of bytes "*p" reads or writes ("*(cast(*u64) p)" is 8).
    static size_t derefWidth(const Type* t) {
        if (t && t->kind == TypeKind::Int && t->bits > 0) {
            size_t bytes = static_cast<size_t>((t->bits + 7) / 8);
            return bytes == 0 ? 1 : (bytes > 8 ? 8 : bytes);
        }
        return 1;
    }

    // ---------------------------------------------------------------------
    // Statements
    // ---------------------------------------------------------------------

    void runDefers(size_t depth) {
        auto& list = defers_[depth];
        for (auto it = list.rbegin(); it != list.rend(); ++it) execStmt(*it);
        list.clear();
    }

    Flow execBlock(BlockStmt* block) {
        pushScope();
        defers_.emplace_back();
        Flow flow = Flow::Normal;
        for (auto& stmt : block->stmts) {
            flow = execStmt(stmt.get());
            if (flow != Flow::Normal) break;
        }
        runDefers(defers_.size() - 1);
        defers_.pop_back();
        popScope();
        return flow;
    }

    // Compile-time execution of "#asm" blocks: integer operations on
    // registers and variables. Instructions involving memory are ignored.
    Flow execAsm(AsmStmt* stmt) {
        std::unordered_map<std::string, Value> regs;
        auto readOperand = [&](const AsmOperand& op) -> Value {
            if (op.kind == AsmOperand::Kind::Immediate) return intValue(op.intValue);
            if (op.kind == AsmOperand::Kind::Memory) return intValue(0);
            if (Value* value = findVar(op.name)) return *value;
            auto it = regs.find(op.name);
            if (it != regs.end()) return it->second;
            return intValue(0);
        };
        auto writeOperand = [&](const AsmOperand& op, const Value& value) {
            if (Value* target = findVar(op.name)) {
                *target = value;
                return;
            }
            regs[op.name] = value;
        };
        auto asInteger = [](const Value& value) -> int64_t {
            if (value.kind == Value::Kind::Float) return static_cast<int64_t>(value.f);
            if (value.kind == Value::Kind::Bool) return value.b ? 1 : 0;
            return value.i;
        };
        for (auto& instr : stmt->instrs) {
            if (instr.kind == AsmInstr::Kind::Declare ||
                instr.kind == AsmInstr::Kind::Bind ||
                instr.kind == AsmInstr::Kind::Instruction) {
                if (instr.kind == AsmInstr::Kind::Instruction &&
                    !instr.operands.empty() &&
                    instr.operands[0].kind == AsmOperand::Kind::Memory) {
                    continue;
                }
                if (instr.kind != AsmInstr::Kind::Instruction) {
                    Value value = instr.operands.empty() ? intValue(0)
                                                         : readOperand(instr.operands[0]);
                    if (Value* target = findVar(instr.name)) *target = value;
                    else regs[instr.name] = value;
                    continue;
                }
                AsmOperand& dst = instr.operands[0];
                const std::string& mnemonic = instr.mnemonic;
                if (mnemonic == "mov") {
                    if (instr.operands.size() < 2) continue;
                    writeOperand(dst, readOperand(instr.operands[1]));
                    continue;
                }
                if (mnemonic == "cpuid") {
                    // "cpuid a, b, c, d": EAX and ECX in, EAX/EBX/ECX/EDX out.
                    // The host CPU answers, so compile-time feature checks see
                    // the same machine the program will run on.
                    if (instr.operands.size() < 4) continue;
                    int registers[4] = {0, 0, 0, 0};
#ifdef _MSC_VER
                    __cpuidex(registers,
                              static_cast<int>(static_cast<uint32_t>(
                                  asInteger(readOperand(instr.operands[0])))),
                              static_cast<int>(static_cast<uint32_t>(
                                  asInteger(readOperand(instr.operands[2])))));
#endif
                    for (int i = 0; i < 4; ++i) {
                        writeOperand(instr.operands[static_cast<size_t>(i)],
                                     intValue(static_cast<uint32_t>(registers[i])));
                    }
                    continue;
                }
                if (mnemonic == "lzcnt" || mnemonic == "tzcnt" || mnemonic == "popcnt") {
                    // Bit counts, as the code generator lowers them: zero gives
                    // the operand width for lzcnt/tzcnt.
                    if (instr.operands.size() < 2) continue;
                    uint64_t value = static_cast<uint64_t>(
                        asInteger(readOperand(instr.operands[1])));
                    int64_t result = 0;
                    if (mnemonic == "popcnt") {
                        while (value) {
                            result += static_cast<int64_t>(value & 1);
                            value >>= 1;
                        }
                    } else if (mnemonic == "lzcnt") {
                        if (value == 0) {
                            result = 64;
                        } else {
                            while ((value & 0x8000'0000'0000'0000ull) == 0) {
                                value <<= 1;
                                ++result;
                            }
                        }
                    } else {
                        if (value == 0) {
                            result = 64;
                        } else {
                            while ((value & 1) == 0) {
                                value >>= 1;
                                ++result;
                            }
                        }
                    }
                    writeOperand(dst, intValue(result));
                    continue;
                }
                bool isBinary = mnemonic == "add" || mnemonic == "sub" ||
                                mnemonic == "mul" || mnemonic == "and" ||
                                mnemonic == "or" || mnemonic == "xor" ||
                                mnemonic == "shl" || mnemonic == "shr";
                if (!isBinary) continue;
                const AsmOperand* a =
                    instr.operands.size() >= 3 ? &instr.operands[1] : &dst;
                const AsmOperand* b = instr.operands.size() >= 3
                                          ? &instr.operands[2]
                                          : (instr.operands.size() > 1
                                                 ? &instr.operands[1]
                                                 : nullptr);
                int64_t left = asInteger(readOperand(*a));
                int64_t right = b ? asInteger(readOperand(*b)) : 1;
                int64_t result = 0;
                if (mnemonic == "add") result = left + right;
                else if (mnemonic == "sub") result = left - right;
                else if (mnemonic == "mul") result = left * right;
                else if (mnemonic == "and") result = left & right;
                else if (mnemonic == "or") result = left | right;
                else if (mnemonic == "xor") result = left ^ right;
                else if (mnemonic == "shl") result = left << (right & 63);
                else result = static_cast<int64_t>(
                    static_cast<uint64_t>(left) >> (right & 63));
                writeOperand(dst, intValue(result));
            }
        }
        return Flow::Normal;
    }

    Flow execStmt(Stmt* stmt) {
        if (g_profEnabled) {
            g_profStmt.store(stmt, std::memory_order_relaxed);
            g_profLine.store(stmt ? stmt->loc.line : 0, std::memory_order_relaxed);
        }
        const bool trace = traceCallsEnabled();
        if (stmt && trace) {
            std::fprintf(stderr, "[stmt] %s:%d:%d %s\n", diagnosticFile().c_str(),
                         stmt->loc.line, stmt->loc.column, typeid(*stmt).name());
        }
        Flow flow = execStmtImpl(stmt);
        if (trace) std::fprintf(stderr, "[commit]\n");
        // A statement boundary is where writes into host memory are encoded
        // back, so raw byte operations and other views see them.
        hostCommit();
        if (trace) std::fprintf(stderr, "[done]\n");
        return flow;
    }

    Flow execStmtImpl(Stmt* stmt) {
        if (!stmt) return Flow::Normal;

        if (auto* asmStmt = kindCast<AsmStmt>(stmt)) return execAsm(asmStmt);
        if (kindCast<BytesStmt>(stmt)) return Flow::Normal;

        if (auto* s = kindCast<BlockStmt>(stmt)) return execBlock(s);

        // "push_context value { ... }": compile-time code runs the block with
        // that context installed ("context.logger" and the allocator).
        if (auto* s = kindCast<PushContextStmt>(stmt)) {
            Value* context = contextGlobalValue();
            Value saved;
            bool replaced = false;
            if (context && s->value) {
                Value pushed = eval(s->value.get());
                if (pushed.kind == Value::Kind::Struct &&
                    context->kind == Value::Kind::Struct) {
                    saved = *context;
                    *context = std::move(pushed);
                    replaced = true;
                }
            }
            Flow flow = s->body ? execStmt(s->body.get()) : Flow::Normal;
            if (replaced) *context = std::move(saved);
            return flow;
        }

        if (auto* s = kindCast<ExprStmt>(stmt)) {
            eval(s->expr.get());
            return Flow::Normal;
        }

        if (auto* s = kindCast<DeclStmt>(stmt)) {
            if (s->initExprs.size() == 1) {
                Value result = eval(s->initExprs[0].get());
                if (s->vars.size() > 1) {
                    if (result.kind != Value::Kind::Tuple) {
                        fail(s->loc, "the initializer does not produce multiple values");
                    }
                    for (size_t i = 0; i < s->vars.size(); ++i) {
                        VarDecl* var = s->vars[i].get();
                        Value value = i < result.items.size()
                                          ? convert(result.items[i], var->type)
                                          : makeDefault(var->type);
                        defineVar(var->name, std::move(value));
                    }
                    return Flow::Normal;
                }
                VarDecl* var = s->vars[0].get();
                // "out := *builder" names the pointed-to storage: a compile-time
                // pointer stands for its pointee, so binding the place keeps the
                // aliasing the source relies on. "*array[i]" through
                // "operator *[]" is a pointer value, not a place to alias.
                if (auto* deref = kindCast<UnaryExpr>(s->initExprs[0].get());
                    deref && (deref->op == Tok::Star || deref->op == Tok::Shl ||
                              deref->valueDeref)) {
                    auto* index = kindCast<IndexExpr>(deref->operand.get());
                    if (!(index && index->pointerIndex)) {
                        try {
                            defineVarAlias(var->name, &lvalue(deref->operand.get()));
                            return Flow::Normal;
                        } catch (const CompileError&) {
                            // Not a place ("x := *make()"); fall back to the value.
                        }
                    }
                }
                Value stored = convert(firstValue(result), var->type);
                defineVar(var->name, stored);
                return Flow::Normal;
            }
            for (size_t i = 0; i < s->vars.size(); ++i) {
                VarDecl* var = s->vars[i].get();
                Value value;
                if (s->initExprs.size() == s->vars.size()) {
                    if (auto* uninit = kindCast<UninitExpr>(s->initExprs[i].get());
                        uninit && !uninit->type && var->type) {
                        value = makeDefault(var->type);
                    } else {
                        value = convert(eval(s->initExprs[i].get()), var->type);
                    }
                } else if (s->initExprs.empty() && var->init) {
                    // Local constants ("prefix :: \"short=\"") keep their value
                    // on the declaration rather than in "initExprs".
                    // "---" takes its type from the declaration when the
                    // expression itself has none ("result: V = ---;").
                    if (auto* uninit = kindCast<UninitExpr>(var->init.get());
                        uninit && !uninit->type && var->type) {
                        value = makeDefault(var->type);
                    } else {
                        value = convert(eval(var->init.get()), var->type);
                    }
                } else {
                    value = makeDefault(var->type);
                }
                defineVar(var->name, std::move(value));
            }
            return Flow::Normal;
        }

        if (auto* s = kindCast<IfStmt>(stmt)) {
            bool take = false;
            if (s->isCompileTime) {
                // '#if' is decided by sema, but a condition over template
                // parameters ("#if size_of(T) == 1 && N >= 16") was left
                // undecided until the instantiation; evaluate it against the
                // bindings the interpreted frame has now.
                std::function<bool(Expr*)> mentionsParam = [&](Expr* e) -> bool {
                    if (!e) return false;
                    if (auto* id = kindCast<IdentExpr>(e)) {
                        if (id->isType || id->typeValue) return true;
                        if (Value* bound = findVar(id->name))
                            if (bound->kind == Value::Kind::Type) return true;
                        if (!procStack_.empty()) {
                            for (auto& param : procStack_.back()->params) {
                                std::string plain = param.name;
                                if (!plain.empty() && plain[0] == '$') plain.erase(0, 1);
                                if (plain == id->name) return true;
                            }
                        }
                        return false;
                    }
                    if (kindCast<TypeInfoExpr>(e) || kindCast<TypeOfExpr>(e))
                        return true;
                    if (auto* b = kindCast<BinaryExpr>(e))
                        return mentionsParam(b->lhs.get()) || mentionsParam(b->rhs.get());
                    if (auto* u = kindCast<UnaryExpr>(e))
                        return mentionsParam(u->operand.get());
                    if (auto* c = kindCast<CastExpr>(e))
                        return c->typeValueCast || mentionsParam(c->value.get());
                    if (auto* m = kindCast<MemberExpr>(e))
                        return mentionsParam(m->base.get());
                    if (auto* i = kindCast<IndexExpr>(e))
                        return mentionsParam(i->base.get()) || mentionsParam(i->index.get());
                    if (auto* call = kindCast<CallExpr>(e)) {
                        for (auto& arg : call->args)
                            if (mentionsParam(arg.get())) return true;
                        return mentionsParam(call->callee.get());
                    }
                    if (auto* ifx = kindCast<IfxExpr>(e))
                        return mentionsParam(ifx->cond.get()) ||
                               mentionsParam(ifx->thenExpr.get()) ||
                               mentionsParam(ifx->elseExpr.get());
                    return false;
                };
                bool evaluated = false;
                if (mentionsParam(s->cond.get())) {
                    try {
                        Value cond = eval(s->cond.get());
                        if (cond.kind == Value::Kind::Bool || cond.kind == Value::Kind::Int ||
                            cond.kind == Value::Kind::Float) {
                            take = asCondition(cond, s->cond->loc);
                            evaluated = true;
                        }
                    } catch (const CompileError&) {
                    }
                }
                if (!evaluated) take = s->compileTimeValue;
            } else {
                Value cond = eval(s->cond.get());
                take = asCondition(cond, s->cond->loc);
            }

            if (take) {
                return s->thenBranch ? execStmt(s->thenBranch.get()) : Flow::Normal;
            }
            return s->elseBranch ? execStmt(s->elseBranch.get()) : Flow::Normal;
        }

        if (auto* s = kindCast<WhileStmt>(stmt)) {
            while (true) {
                noteLoopIteration(s->loc);
                Value cond = eval(s->cond.get());
                if (!asCondition(cond, s->cond->loc)) break;
                Flow flow = execStmt(s->body.get());
                if (flow == Flow::Break) break;
                if (flow == Flow::Return) return flow;
            }
            return Flow::Normal;
        }

        if (auto* s = kindCast<ForStmt>(stmt)) {
            // A body Sema checked only speculatively (a template whose body is
            // checked per instantiation) has no "it"/"it_index" declarations;
            // the interpreter still binds the conventional names.
            const std::string loopVar =
                s->var ? s->var->name : (s->varName.empty() ? "it" : s->varName);
            const std::string loopIndex =
                s->indexVar ? s->indexVar->name
                            : (s->indexName.empty() ? "it_index" : s->indexName);
            Value loopDefault = s->var ? makeDefault(s->var->type) : voidValue();
            if (s->mode == ForStmt::Mode::Range) {
                int64_t start = asInt(eval(s->rangeStart.get()));
                int64_t end = asInt(eval(s->rangeEnd.get()));
                // "for < i: 0..n" counts down from "n" to "0": the bounds are
                // always written low..high, matching the generated loop.
                int64_t v = s->reverse ? end : start;
                const int64_t bound = s->reverse ? start : end;
                const int64_t step = s->reverse ? -1 : 1;
                pushScope();
                defineVar(loopVar, loopDefault);
                defineVar(loopIndex, intValue(0));
                // Defining body locals pushes new scopes but never moves these
                // entries, so the loop can assign through cached slots.
                Value* varSlot = findVar(loopVar);
                Value* indexSlot = findVar(loopIndex);
                int64_t index = 0;
                while (step > 0 ? v <= bound : v >= bound) {
                    noteLoopIteration(s->loc);
                    *varSlot = intValue(v);
                    *indexSlot = intValue(index);
                    ++index;
                    v += step;
                    Flow flow = execStmt(s->body.get());
                    if (flow == Flow::Break) break;
                    if (flow == Flow::Return) {
                        popScope();
                        return flow;
                    }
                }
                popScope();
                return Flow::Normal;
            }

            if (s->byPointer) {
                // "for *item: array" iterates by reference. The interpreter keeps
                // the element in the loop variable and writes changes back after
                // each pass, so "item.* = x" updates the array.
                Value fallback;
                Value* base = nullptr;
                try {
                    base = &lvalue(s->arrayExpr.get());
                } catch (const CompileError&) {
                    base = nullptr;
                }
                if (!base || (base->kind != Value::Kind::Array &&
                              base->kind != Value::Kind::String)) {
                    fallback = eval(s->arrayExpr.get());
                    base = &fallback;
                }
                // "for *s" over a string iterates its bytes (and can rewrite
                // them); the loop runs over an array copy that is turned back
                // into a string afterwards.
                Value* original = base->kind == Value::Kind::String ? base : nullptr;
                if (original) {
                    Value bytes;
                    bytes.kind = Value::Kind::Array;
                    for (unsigned char c : original->s) {
                        bytes.items.push_back(intValue(static_cast<int64_t>(c)));
                    }
                    fallback = std::move(bytes);
                    base = &fallback;
                }
                if (base->kind != Value::Kind::Array &&
                    base->kind != Value::Kind::ConstantStorage) {
                    fail(s->loc, std::string("compile-time 'for' needs a fixed-size array [kind=") +
                                     std::to_string(static_cast<int>(base->kind)) + " type=" +
                                     (s->arrayExpr->type ? typeName(s->arrayExpr->type) : "?") +
                                     "]");
                }
                pushScope();
                defineVar(loopVar, loopDefault);
                defineVar(loopIndex, intValue(0));
                auto writeBackString = [&]() {
                    if (!original) return;
                    std::string rebuilt;
                    rebuilt.reserve(base->items.size());
                    for (auto& item : base->items) {
                        rebuilt.push_back(static_cast<char>(asInt(item) & 0xff));
                    }
                    original->s = std::move(rebuilt);
                };
                for (size_t i = 0; i < static_cast<size_t>(logicalCount(*base)); ++i) {
                    noteLoopIteration(s->loc);
                    Value& element =
                        base->hostAddr != 0
                            ? hostArrayElementRef(*base, static_cast<int64_t>(i))
                            : *arrayElementAt(*base, static_cast<int64_t>(i));
                    *findVar(loopVar) = element;
                    *findVar(loopIndex) = intValue(static_cast<int64_t>(i));
                    Flow flow = execStmt(s->body.get());
                    element = *findVar(loopVar);
                    if (flow == Flow::Break) break;
                    if (flow == Flow::Return) {
                        writeBackString();
                        popScope();
                        return flow;
                    }
                }
                writeBackString();
                popScope();
                return Flow::Normal;
            }
            Value base = eval(s->arrayExpr.get());
            if (base.kind == Value::Kind::String) {
                // Jai iterates a string's bytes with "for ORDER".
                pushScope();
                defineVar(loopVar, loopDefault);
                defineVar(loopIndex, intValue(0));
                for (size_t i = 0; i < base.s.size(); ++i) {
                    noteLoopIteration(s->loc);
                    *findVar(loopVar) =
                        intValue(static_cast<int64_t>(static_cast<unsigned char>(base.s[i])));
                    *findVar(loopIndex) = intValue(static_cast<int64_t>(i));
                    Flow flow = execStmt(s->body.get());
                    if (flow == Flow::Break) break;
                    if (flow == Flow::Return) {
                        popScope();
                        return flow;
                    }
                }
                popScope();
                return Flow::Normal;
            }
            if (base.kind != Value::Kind::Array &&
                base.kind != Value::Kind::ConstantStorage) {
                fail(s->loc, std::string("compile-time 'for' needs a fixed-size array [kind=") +
                                 std::to_string(static_cast<int>(base.kind)) + " type=" +
                                 (s->arrayExpr->type ? typeName(s->arrayExpr->type) : "?") +
                                 "]");
            }
            pushScope();
            defineVar(loopVar, loopDefault);
            defineVar(loopIndex, intValue(0));
            for (size_t i = 0; i < static_cast<size_t>(logicalCount(base)); ++i) {
                noteLoopIteration(s->loc);
                if (base.hostAddr != 0) {
                    Value element;
                    if (!hostScalarRead(base, static_cast<int64_t>(i), element)) {
                        element = hostArrayElement(base, static_cast<int64_t>(i));
                    }
                    *findVar(loopVar) = element;
                } else {
                    Value* element = arrayElementAt(base, static_cast<int64_t>(i));
                    *findVar(loopVar) = element ? *element : base.items[i];
                }
                *findVar(loopIndex) = intValue(static_cast<int64_t>(i));
                Flow flow = execStmt(s->body.get());
                if (flow == Flow::Break) break;
                if (flow == Flow::Return) {
                    popScope();
                    return flow;
                }
            }
            popScope();
            return Flow::Normal;
        }

        if (auto* s = kindCast<ReturnStmt>(stmt)) {
            // ".{}" with no fields is the default value of the declared return
            // type ("return .{}, false;" from a "(string, bool)" procedure).
            auto defaultValueFor = [&](size_t index, Expr* value, Value& out) -> bool {
                auto* lit = dynamic_cast<StructLitExpr*>(value);
                if (!lit || !lit->fields.empty()) return false;
                // "Some_Struct.{}" names a real struct whose zero value the
                // literal builds; an untyped ".{}" (or one typed with a
                // non-struct placeholder) stands for the result's default.
                if (lit->structType && lit->structType->structDecl) return false;
                if (procStack_.empty()) return false;
                ProcDecl* current = procStack_.back();
                if (index >= current->returns.size() || !current->returns[index].type) {
                    return false;
                }
                out = makeDefault(current->returns[index].type);
                return true;
            };
            if (s->values.size() > 1) {
                Value tuple;
                tuple.kind = Value::Kind::Tuple;
                for (size_t k = 0; k < s->values.size(); ++k) {
                    Value value;
                    if (!defaultValueFor(k, s->values[k].get(), value)) {
                        value = eval(s->values[k].get());
                    }
                    tuple.items.push_back(std::move(value));
                }
                returnValue_ = std::move(tuple);
                return Flow::Return;
            }
            Value returned;
            if (!s->values.empty() &&
                !defaultValueFor(0, s->values[0].get(), returned)) {
                returned = s->values.empty() ? voidValue() : eval(s->values[0].get());
            }
            returnValue_ = std::move(returned);
            // "return data[i]" through a pointer can leave an element pointer in
            // the value; the declared result type takes the element itself.
            if (!procStack_.empty() && procStack_.back()->returns.size() == 1) {
                derefValueForType(returnValue_, procStack_.back()->returns[0].type);
            }
            return Flow::Return;
        }

        if (kindCast<BreakStmt>(stmt)) return Flow::Break;
        if (kindCast<ContinueStmt>(stmt)) return Flow::Continue;

        if (auto* s = kindCast<DeferStmt>(stmt)) {
            if (defers_.empty()) fail(s->loc, "'defer' outside of a block");
            defers_.back().push_back(s->body.get());
            return Flow::Normal;
        }

        if (auto* s = kindCast<CodeStmt>(stmt)) {
            for (auto& inner : s->stmts) {
                Flow flow = execStmt(inner.get());
                if (flow != Flow::Normal) return flow;
            }
            return Flow::Normal;
        }

        if (auto* s = kindCast<IfCaseStmt>(stmt)) {
            Value subject = eval(s->subject.get());
            int chosen = -1;
            int defaultValue = -1;
            for (size_t i = 0; i < s->cases.size() && chosen < 0; ++i) {
                auto& clause = s->cases[i];
                if (clause.values.empty()) {
                    if (defaultValue < 0) defaultValue = static_cast<int>(i);
                    continue;
                }
                for (auto& valueExpr : clause.values) {
                    Value candidate = eval(valueExpr.get());
                    Value eq = evalBinary(Tok::EqEq, subject, candidate, stmt->loc);
                    if (eq.kind == Value::Kind::Bool && eq.b) {
                        chosen = static_cast<int>(i);
                        break;
                    }
                }
            }
            if (chosen < 0) chosen = defaultValue;
            if (chosen < 0) return Flow::Normal;
            pushScope();
            for (size_t i = static_cast<size_t>(chosen); i < s->cases.size(); ++i) {
                for (auto& inner : s->cases[i].body) {
                    Flow flow = execStmt(inner.get());
                    if (flow != Flow::Normal) {
                        popScope();
                        return flow;
                    }
                }
                if (!s->cases[i].through) break;
            }
            popScope();
            return Flow::Normal;
        }

        if (auto* local = kindCast<ProcDeclStmt>(stmt)) {
            // A local procedure becomes a procedure value the body can call;
            // "#run" helpers declare small helpers this way ("quick_sort" with
            // a comparison procedure).
            if (local->proc) {
                Value fn;
                fn.kind = Value::Kind::Proc;
                fn.proc = local->proc;
                std::string name = local->proc->name;
                if (!name.empty()) defineVar(name, std::move(fn));
            }
            return Flow::Normal;
        }

        if (kindCast<InsertStmt>(stmt)) {
            fail(stmt->loc, "'#insert' must be expanded by the compiler");
        }

        if (kindCast<InsertRunStmt>(stmt)) {
            fail(stmt->loc, "'#insert -> Type' must be expanded by the compiler");
        }

        if (kindCast<ForExpansionStmt>(stmt)) {
            fail(stmt->loc, "'for_expansion' must be expanded by the compiler");
        }

        if (auto* s = kindCast<AssertStmt>(stmt)) {
            Value condition = eval(s->condition.get());
            if (!asCondition(condition, s->condition->loc)) {
                std::string message = "assert failed at compile time";
                if (s->message) {
                    Value text = eval(s->message.get());
                    if (text.kind == Value::Kind::String && !text.s.empty())
                        message += ": " + text.s;
                }
                fail(stmt->loc, message);
            }
            return Flow::Normal;
        }

        fail(stmt->loc, "statement is not supported at compile time");
    }

    // ---------------------------------------------------------------------
    // Expressions
    // ---------------------------------------------------------------------

    // The file whose procedure is being interpreted, innermost first.
    std::string currentProcFile() const {
        for (size_t i = procStack_.size(); i-- > 0;) {
            if (!procStack_[i]->file.empty()) return procStack_[i]->file;
        }
        return std::string();
    }

    StructDecl* findStructDecl(const std::string& name) {
        // Several modules may declare the same struct name ("Leaf"), so the
        // declaring file of the procedure being interpreted wins, then its
        // directory (a module's own files).
        const std::string file = currentProcFile();
        const std::string dir = fileDir(file);
        StructDecl* sameDir = nullptr;
        StructDecl* any = nullptr;
        for (auto& decl : program_.structs) {
            if (!decl || decl->name != name) continue;
            if (!file.empty() && decl->file == file) return decl.get();
            if (!sameDir && !dir.empty() && fileDir(decl->file) == dir) sameDir = decl.get();
            if (!any) any = decl.get();
        }
        return sameDir ? sameDir : any;
    }

    static std::string fileDir(const std::string& file) {
        size_t slash = file.find_last_of("/\\");
        if (slash == std::string::npos) return std::string();
        return file.substr(0, slash);
    }

    // Struct declarations synthesized by Sema (polymorphic instances) are not
    // in Program::structs.
    StructDecl* findAnyStructDecl(const std::string& name) {
        if (StructDecl* decl = findStructDecl(name)) return decl;
        for (auto& decl : program_.syntheticStructs) {
            if (decl && decl->name == name) return decl.get();
        }
        return nullptr;
    }

    Value makeStructValue(StructDecl* decl) {
        Value v;
        v.kind = Value::Kind::Struct;
        v.structDecl = decl;
        if (decl) {
            for (auto& field : decl->fields) v.items.push_back(makeFieldValue(field));
        }
        return v;
    }

    Value makeStructValue(const std::string& name) {
        return makeStructValue(findAnyStructDecl(name));
    }

    static void setStructField(Value& value, const std::string& name, Value field) {
        if (!value.structDecl) return;
        for (size_t i = 0; i < value.structDecl->fields.size(); ++i) {
            if (value.structDecl->fields[i].name != name) continue;
            if (i < value.items.size()) value.items[i] = std::move(field);
            return;
        }
    }

    static const Value* structField(const Value& value, const char* name) {
        if (!value.structDecl) return nullptr;
        for (size_t i = 0; i < value.structDecl->fields.size() && i < value.items.size(); ++i) {
            if (value.structDecl->fields[i].name == name) return &value.items[i];
        }
        return nullptr;
    }

    // The "Message.kind" value with this name (the enum is nested in Message).
    int64_t messageKindValue(const std::string& member) {
        for (auto& decl : program_.enums) {
            if (!decl) continue;
            bool typechecked = false;
            bool complete = false;
            for (auto& m : decl->members) {
                if (m.name == "TYPECHECKED") typechecked = true;
                if (m.name == "COMPLETE") complete = true;
            }
            if (!typechecked || !complete) continue;
            for (auto& m : decl->members) {
                if (m.name == member) return m.value;
            }
        }
        return member == "COMPLETE" ? 6 : 5;
    }

    Value makeCompilerMessage(int64_t kind, int64_t workspace) {
        Value message = makeStructValue("Message");
        setStructField(message, "kind", intValue(kind));
        setStructField(message, "workspace", intValue(workspace));
        return message;
    }

    // "Typechecked(T)": a typechecked node of type T and the nodes inside it.
    Value makeTypecheckedNode(Value expression) {
        Value node = makeStructValue("Typechecked");
        if (!node.items.empty()) node.items[0] = std::move(expression);
        return node;
    }

    Value makeTypeInfoStructValue(StructDecl* decl) {
        Value info = makeStructValue("Type_Info_Struct");
        setStructField(info, "name", stringValue(decl ? decl->name : std::string()));
        Value members;
        members.kind = Value::Kind::Array;
        if (decl) {
            for (auto& field : decl->fields) {
                Value member = makeStructValue("Type_Info_Struct_Member");
                setStructField(member, "name", stringValue(field.name));
                Value notes;
                notes.kind = Value::Kind::Array;
                for (auto& note : field.notes) notes.items.push_back(stringValue(note));
                setStructField(member, "notes", std::move(notes));
                members.items.push_back(std::move(member));
            }
        }
        setStructField(info, "members", std::move(members));
        return info;
    }

    Value makeCodeStructValue(StructDecl* decl) {
        Value node = makeStructValue("Code_Struct");
        setStructField(node, "defined_type", makeTypeInfoStructValue(decl));
        return node;
    }

    Value makeCodeDeclarationValue(const std::string& name,
                                   const std::vector<std::string>& notes) {
        Value node = makeStructValue("Code_Declaration");
        Value entry = makeStructValue("Code_Scope_Entry");
        setStructField(entry, "name", stringValue(name));
        setStructField(node, "entry", std::move(entry));
        Value noteList;
        noteList.kind = Value::Kind::Array;
        for (auto& text : notes) {
            Value note = makeStructValue("Code_Note");
            setStructField(note, "text", stringValue(text));
            noteList.items.push_back(std::move(note));
        }
        setStructField(node, "notes", std::move(noteList));
        return node;
    }

    // Parses the source added to a workspace once, so its structs and noted
    // declarations can be reported in the TYPECHECKED message.
    void parseHostWorkspace(HostWorkspace& workspace) {
        if (workspace.parsed) return;
        workspace.parsed = true;
        workspace.nested = std::make_unique<Program>();
        const std::string fileName =
            workspace.file.empty() ? "<build string>" : workspace.file;
        try {
            Parser::parseToplevelInsert(*workspace.nested, workspace.source, fileName);
        } catch (const CompileError&) {
            // A build string may use syntax this front end does not accept;
            // the inspection still completes, just with less to report.
            workspace.parsedOk = false;
        }
    }

    Value makeTypecheckedMessage(int64_t handle, HostWorkspace& workspace) {
        // The declarations belong to the loaded file, so "C.get_filename" and
        // the Program_Print plugin group them by it.
        struct FileRestore {
            std::string& slot;
            std::string value;
            ~FileRestore() { slot = std::move(value); }
        } fileRestore{reflectionFile_, reflectionFile_};
        if (!workspace.file.empty()) reflectionFile_ = workspace.file;
        Value message = makeStructValue("Message_Typechecked");
        setStructField(message, "m",
                       makeCompilerMessage(messageKindValue("TYPECHECKED"), handle));
        Value structs;
        structs.kind = Value::Kind::Array;
        Value declarations;
        declarations.kind = Value::Kind::Array;
        Value procedureBodies;
        procedureBodies.kind = Value::Kind::Array;
        if (workspace.nested) {
            // Each procedure with a body, as "Typechecked(Code_Procedure_Body)":
            // its header (name, parameters) and its statement block.
            for (auto& proc : workspace.nested->procs) {
                if (!proc || (!proc->body && !proc->exprBody)) continue;
                auto header = makeNode("PROCEDURE_HEADER");
                header->declName = proc->name;
                auto block = makeNode("BLOCK");
                if (proc->body) {
                    block->children = buildStmtNodes(proc->body.get());
                } else if (auto expr = buildExprNode(proc->exprBody.get())) {
                    block->children.push_back(expr);
                }
                auto bodyNode = makeNode("PROCEDURE_BODY");
                bodyNode->children.push_back(header);
                bodyNode->children.push_back(block);
                procedureBodies.items.push_back(
                    makeTypecheckedNode(nodeValue(bodyNode)));
            }
        }
        if (workspace.nested) {
            for (auto& decl : workspace.nested->structs) {
                if (!decl || decl->isNested || decl->isLocal || decl->isPolyTemplate) continue;
                structs.items.push_back(
                    makeTypecheckedNode(makeCodeStructValue(decl.get())));
            }
            for (auto& proc : workspace.nested->procs) {
                if (!proc || proc->notes.empty()) continue;
                declarations.items.push_back(
                    makeTypecheckedNode(makeCodeDeclarationValue(proc->name, proc->notes)));
            }
            // "value :: 47": a constant declaration, reported as a
            // Code_Declaration whose expression is its literal initializer.
            for (auto& constant : workspace.nested->constants) {
                if (!constant || constant->name.empty() || constant->isModuleParam) continue;
                if (!dynamic_cast<IntLitExpr*>(constant->init.get()) &&
                    !dynamic_cast<StringLitExpr*>(constant->init.get()) &&
                    !dynamic_cast<BoolLitExpr*>(constant->init.get()) &&
                    !dynamic_cast<FloatLitExpr*>(constant->init.get())) {
                    continue;
                }
                auto wrapper = makeNode("TYPE_CHECKED");
                auto declared = std::make_shared<ReflNode>();
                declared->kindName = "DECLARATION";
                declared->kind = enumMemberValue("Code_Node_Kind", "DECLARATION", 25);
                declared->file = reflectionFile_;
                declared->isDeclaration = true;
                declared->declName = constant->name;
                declared->declConst = true;
                // Code_Declaration_Flags.IS_CONSTANT: the printer writes "::".
                declared->flags = 0x1;
                declared->declExpr = buildExprNode(constant->init.get());
                if (declared->declExpr) {
                    declared->children.push_back(declared->declExpr);
                    wrapper->children.push_back(declared);
                }
                wrapper->arguments.push_back(declared);
                declarations.items.push_back(nodeValue(wrapper));
            }
        }
        setStructField(message, "structs", std::move(structs));
        setStructField(message, "declarations", std::move(declarations));
        setStructField(message, "procedure_bodies", std::move(procedureBodies));
        return message;
    }

    // The last message of a build, with its outcome code (.NONE / .COMPILATION_FAILED).
    Value makeCompleteMessage(int64_t handle, bool ok) {
        Value message = makeStructValue("Message_Complete");
        setStructField(message, "m", makeCompilerMessage(messageKindValue("COMPLETE"), handle));
        setStructField(message, "error_code", intValue(ok ? 0 : 1));
        return message;
    }

    Value makeImportMessage(int64_t handle) {
        Value message = makeStructValue("Message_Import");
        setStructField(message, "m", makeCompilerMessage(messageKindValue("IMPORT"), handle));
        setStructField(message, "module_name", stringValue("main"));
        setStructField(message, "fully_pathed_filename", stringValue("<build string>"));
        // module_type: MAIN_PROGRAM
        setStructField(message, "module_type", intValue(3));
        return message;
    }

    Value makeFileMessage(int64_t handle) {
        std::string fileName = "<build string>";
        auto it = hostWorkspaces_.find(handle);
        if (it != hostWorkspaces_.end() && !it->second.file.empty()) {
            fileName = it->second.file;
        }
        Value message = makeStructValue("Message_File");
        setStructField(message, "m", makeCompilerMessage(messageKindValue("FILE"), handle));
        setStructField(message, "fully_pathed_filename", stringValue(fileName));
        setStructField(message, "from_a_string", boolValue(fileName == "<build string>"));
        return message;
    }

    // The declaration of the elements a "[] T" member holds, which names a
    // nested report record exactly ("Run_Directive_Report.records: [] Record").
    StructDecl* reportArrayElement(StructDecl* parent, const char* fieldName) {
        if (!parent) return nullptr;
        for (auto& field : parent->fields) {
            if (field.name != fieldName || !field.type) continue;
            Type* elem = field.type->elem;
            return elem ? elem->structDecl : nullptr;
        }
        return nullptr;
    }

    static Value nonNullReportPointer() {
        Value v;
        v.kind = Value::Kind::Pointer;
        v.i = 1;
        return v;
    }

    // "Message_Performance_Report": the stand-in for a nested build's timing
    // and polymorph counts when the intercept asks for the report.
    Value makePerformanceReportMessage(int64_t handle, int64_t flags) {
        constexpr int64_t kReportPolymorphs = 0x1000;
        constexpr int64_t kReportRuns = 0x2000;
        bool runs = (flags & kReportRuns) != 0;
        bool polys = (flags & kReportPolymorphs) != 0;

        Value message = makeStructValue("Message_Performance_Report");
        setStructField(message, "m",
                       makeCompilerMessage(messageKindValue("PERFORMANCE_REPORT"), handle));

        Value timeReport = makeStructValue("Time_Report");
        setStructField(timeReport, "run_directives", floatValue(runs ? 1.0 : 0.0));
        setStructField(timeReport, "bytecode_inlining", floatValue(0.0));
        setStructField(timeReport, "bytecode_generating", floatValue(0.0));
        setStructField(message, "time_report", std::move(timeReport));

        Value runReport = makeStructValue("Run_Directive_Report");
        setStructField(runReport, "reported", boolValue(runs));
        std::vector<Value> runRecords;
        if (runs) {
            Value record = makeStructValue(
                reportArrayElement(findAnyStructDecl("Run_Directive_Report"), "records"));
            setStructField(record, "callee", nonNullReportPointer());
            setStructField(record, "num_stalls", intValue(0));
            setStructField(record, "elapsed_time", floatValue(0.0));
            runRecords.push_back(std::move(record));
        }
        setStructField(runReport, "records", arrayValue(std::move(runRecords)));
        setStructField(message, "run_directive_report", std::move(runReport));

        Value polymorphReport = makeStructValue("Polymorph_Report");
        setStructField(polymorphReport, "reported", boolValue(polys));
        setStructField(polymorphReport, "num_solves_invoked", intValue(polys ? 1 : 0));
        setStructField(polymorphReport, "num_solves_used", intValue(polys ? 1 : 0));
        std::vector<Value> polymorphRecords;
        if (polys) {
            StructDecl* polymorphDecl = findAnyStructDecl("Polymorph_Report");
            StructDecl* recordDecl = reportArrayElement(polymorphDecl, "records");
            Value record = makeStructValue(recordDecl);
            StructDecl* instanceDecl = reportArrayElement(recordDecl, "distinct_polymorphs");
            Value instance = makeStructValue(instanceDecl);
            setStructField(instance, "polymorphed", nonNullReportPointer());
            std::vector<Value> instances;
            instances.push_back(std::move(instance));
            setStructField(record, "source", nonNullReportPointer());
            setStructField(record, "num_call_sites", intValue(1));
            setStructField(record, "distinct_polymorphs",
                           arrayValue(std::move(instances)));
            polymorphRecords.push_back(std::move(record));
        }
        setStructField(polymorphReport, "records", arrayValue(std::move(polymorphRecords)));
        setStructField(message, "polymorph_report", std::move(polymorphReport));

        Value bytecodeReport = makeStructValue("Bytecode_Report");
        setStructField(bytecodeReport, "num_calls_total", intValue(1));
        setStructField(bytecodeReport, "num_instructions_total", intValue(1));
        setStructField(message, "bytecode_report", std::move(bytecodeReport));
        return message;
    }

    // The compiler-supplied procedures of the Compiler module ("#compiler").
    // They have no Jai body; at compile time the interpreter stands in for the
    // nested build, reporting the parsed declarations as messages.
    bool evalCompilerHostProc(const ProcDecl* proc, const std::vector<Value>& args,
                              Value& result, const CallExpr* call = nullptr) {
        const std::string& name = proc->name;
        // Named arguments may be written in any order ("add_data_segment(name,
        // alignment = 64)"); look the value up by parameter name, then by its
        // position among the unnamed arguments.
        auto argument = [&](const char* paramName, size_t positionalIndex) -> const Value* {
            if (call) {
                for (size_t i = 0; i < call->args.size() && i < args.size(); ++i) {
                    if (i < call->argNames.size() && call->argNames[i] == paramName) {
                        return &args[i];
                    }
                }
                size_t position = 0;
                for (size_t i = 0; i < call->args.size() && i < args.size(); ++i) {
                    bool named = i < call->argNames.size() && !call->argNames[i].empty();
                    if (named) continue;
                    if (position == positionalIndex) return &args[i];
                    ++position;
                }
                return nullptr;
            }
            return positionalIndex < args.size() ? &args[positionalIndex] : nullptr;
        };
        if (name == "add_data_segment") {
            const Value* nameArg = argument("section_name", 0);
            const Value* alignmentArg = argument("alignment", 2);
            std::string segmentName =
                nameArg && nameArg->kind == Value::Kind::String ? nameArg->s
                                                                : std::string();
            int64_t alignment = alignmentArg ? asInt(*alignmentArg) : 16;
            if (debugStackEnabled()) {
                std::fprintf(stderr, "[addSeg] args=%zu align=%lld name=%s\n", args.size(),
                             static_cast<long long>(alignment), segmentName.c_str());
            }
            if (alignment < 1) alignment = 16;
            if ((alignment & (alignment - 1)) != 0) alignment = 16;
            g_compilerUserSegments.push_back(
                {segmentName, static_cast<int>(alignment)});
            Value handle;
            handle.kind = Value::Kind::Pointer;
            handle.i = static_cast<int64_t>(g_compilerUserSegments.size());
            Value tuple;
            tuple.kind = Value::Kind::Tuple;
            tuple.items.push_back(handle);
            tuple.items.push_back(boolValue(false));
            result = tuple;
            return true;
        }
        if (name == "add_global_data") {
            const Value* dataArg = argument("data", 0);
            const Value* segmentArg = argument("segment", 1);
            const Value* userArg = argument("user_segment", 2);
            std::vector<uint8_t> bytes;
            if (dataArg) {
                const Value& data = *dataArg;                if (data.kind == Value::Kind::String) {
                    bytes.assign(data.s.begin(), data.s.end());
                } else if (data.kind == Value::Kind::Array && data.hostAddr != 0 &&
                           data.hostStride > 0) {
                    size_t count = static_cast<size_t>(
                        std::max<int64_t>(0, logicalCount(data)) * data.hostStride);
                    bytes.resize(count);
                    std::memcpy(bytes.data(), reinterpret_cast<void*>(data.hostAddr),
                                count);
                } else if (data.kind == Value::Kind::Array) {
                    for (auto& item : data.items) {
                        bytes.push_back(static_cast<uint8_t>(asInt(item) & 0xff));
                    }
                }
            }
            int64_t which = segmentArg ? asInt(*segmentArg) : 0;
            if (debugStackEnabled()) {
                std::fprintf(stderr, "[addGlobal] args=%zu which=%lld userHandle=%lld\n",
                             args.size(), static_cast<long long>(which),
                             userArg ? static_cast<long long>(asInt(*userArg)) : -1);
            }
            CompilerDataSegmentInfo segment;
            segment.name = "dai_global_data_" + std::to_string(g_compilerSegments.size());
            segment.alignment = 16;
            switch (which) {
            case 0: segment.tag = 1; break;                       // WRITABLE
            case 1: segment.tag = 3; break;                       // WRITABLE_NO_RESET
            case 2: segment.tag = 2; segment.readOnly = true; break; // READ_ONLY
            case 3: segment.tag = 0; segment.zeroed = true; break;   // BSS
            case 16: {                                            // USER_SEGMENT
                segment.tag = 5;
                int64_t handle = userArg ? asInt(*userArg) : 0;
                if (handle >= 1 &&
                    handle <= static_cast<int64_t>(g_compilerUserSegments.size())) {
                    segment.alignment =
                        g_compilerUserSegments[static_cast<size_t>(handle - 1)].alignment;
                }
                break;
            }
            default: segment.tag = 1; break;
            }
            size_t size = bytes.empty() ? 1 : bytes.size();
            if (segment.alignment < 1 ||
                (segment.alignment & (segment.alignment - 1)) != 0) {
                segment.alignment = 16;
            }
            if (debugStackEnabled()) {
                std::fprintf(stderr, "[addGlobal] pre-malloc size=%zu align=%d\n", size,
                             segment.alignment);
            }
#ifdef _MSC_VER
            void* memory = _aligned_malloc(size, static_cast<size_t>(segment.alignment));
#else
            void* memory = std::aligned_alloc(static_cast<size_t>(segment.alignment),
                                              ((size + segment.alignment - 1) /
                                               segment.alignment) *
                                                  segment.alignment);
#endif
            if (!memory) {
                fail(proc->loc, "compile-time data segment allocation failed");
            }
            if (debugStackEnabled()) {
                std::fprintf(stderr, "[addGlobal] malloc=%p bytes=%zu\n", memory,
                             bytes.size());
            }
            std::memcpy(memory, bytes.data(), bytes.size());
            if (bytes.size() < size) {
                std::memset(static_cast<uint8_t*>(memory) + bytes.size(), 0,
                            size - bytes.size());
            }
            hostBlocks_[reinterpret_cast<uint64_t>(memory)] = size;
            segment.addr = reinterpret_cast<int64_t>(memory);
            segment.count = static_cast<int64_t>(bytes.size());
            segment.bytes = std::move(bytes);
            g_compilerSegments.push_back(std::move(segment));
            const CompilerDataSegmentInfo& stored = g_compilerSegments.back();
            if (debugStackEnabled()) {
                std::fprintf(stderr, "[addGlobal] addr=%llx count=%lld align=%d tag=%d\n",
                             static_cast<unsigned long long>(stored.addr),
                             static_cast<long long>(stored.count), stored.alignment,
                             stored.tag);
            }
            result = hostArrayValue(stored.addr, types_.intType(8, false), stored.count);
            return true;
        }
        if (name == "get_runtime_info") {
            Value info = makeStructValue("Runtime_Info");
            Value table;
            table.kind = Value::Kind::Array;
            setStructField(info, "type_table", std::move(table));
            Value dataInfo = makeStructValue("Global_Data_Info");
            setStructField(dataInfo, "version_stamp", intValue(1));
            Value segmentInfo;
            segmentInfo.kind = Value::Kind::Array;
            for (auto& segment : g_compilerSegments) {
                Value entry = makeStructValue("Global_Data_Segment_Info");
                setStructField(entry, "segment_tag", intValue(segment.tag));
                setStructField(entry, "data",
                               hostArrayValue(segment.addr, types_.intType(8, false),
                                              segment.count));
                segmentInfo.items.push_back(std::move(entry));
            }
            setStructField(dataInfo, "segment_info", std::move(segmentInfo));
            setStructField(info, "global_data_info", std::move(dataInfo));
            result = info;
            return true;
        }
        if (name == "get_type_table") {
            Value table;
            table.kind = Value::Kind::Array;
            result = table;
            return true;
        }
        if (name == "get_root_type") {
            // The type a typed Code value stands for. An empty Code value (the
            // "#code,null" default) answers INPUT_IS_CODE_NULL; an expression
            // the checker never typed answers NOT_TYPED.
            int64_t status = 2;
            Type* rootType = types_.voidType();
            if (!args.empty()) {
                Value code = firstValue(args[0]);
                if (code.kind == Value::Kind::Code && code.code) {
                    if (code.code->stmts.empty()) {
                        status = 2;
                    } else if (code.code->stmts.size() == 1 &&
                               kindCast<ExprStmt>(code.code->stmts[0].get())) {
                        Expr* expr = kindCast<ExprStmt>(code.code->stmts[0].get())->expr.get();
                        if (expr && expr->type) {
                            status = 1;
                            rootType = expr->type;
                        } else {
                            status = 4;
                        }
                    } else {
                        status = 3;
                    }
                }
            }
            Value tuple;
            tuple.kind = Value::Kind::Tuple;
            tuple.items.push_back(intValue(status));
            tuple.items.push_back(typeValue(rootType));
            result = tuple;
            return true;
        }
        if (name == "compiler_create_workspace") {
            int64_t handle = nextHostWorkspace_++;
            HostWorkspace workspace;
            if (!args.empty() && args[0].kind == Value::Kind::String) workspace.name = args[0].s;
            hostWorkspaces_[handle] = std::move(workspace);
            activeHostWorkspace_ = handle;
            result = intValue(handle);
            return true;
        }
        if (name == "compiler_destroy_workspace") {
            if (!args.empty() && args[0].kind == Value::Kind::Int) {
                hostWorkspaces_.erase(args[0].i);
                workspaceBuildOptions_.erase(args[0].i);
                if (activeHostWorkspace_ == args[0].i) activeHostWorkspace_ = 0;
            }
            result = voidValue();
            return true;
        }
        if (name == "get_name") {
            std::string workspaceName;
            if (!args.empty() && args[0].kind == Value::Kind::Int) {
                auto it = hostWorkspaces_.find(args[0].i);
                if (it != hostWorkspaces_.end()) workspaceName = it->second.name;
            }
            result = stringValue(workspaceName);
            return true;
        }
        if (name == "get_build_options") {
            // The example only changes the output type; a zeroed set of
            // options is enough for compile-time code to read and edit.
            int64_t handle = -1;
            if (!args.empty() && args[0].kind == Value::Kind::Int) handle = args[0].i;
            Value& options =
                handle >= 0 ? workspaceBuildOptions_[handle] : scriptBuildOptions_;
            if (options.kind == Value::Kind::Void) {
                options = makeStructValue("Build_Options");
            }
            result = options;
            return true;
        }
        if (name == "set_build_options" || name == "set_build_options_dc") {
            // Options for the running build (no workspace handle, or -1) drive
            // the driver's own output; workspace handles are host builds.
            bool scriptLevel =
                args.size() < 2 || (args[1].kind == Value::Kind::Int && args[1].i < 0);
            if (scriptLevel && !args.empty()) {
                bool doOutput = true;
                std::string outputPath;
                std::string outputName;
                if (const Value* field = structField(args[0], "do_output");
                    field && field->kind == Value::Kind::Bool) {
                    doOutput = field->b;
                }
                if (const Value* field = structField(args[0], "output_path");
                    field && field->kind == Value::Kind::String) {
                    outputPath = field->s;
                }
                if (const Value* field = structField(args[0], "output_executable_name");
                    field && field->kind == Value::Kind::String) {
                    outputName = field->s;
                }
                if (const Value* field = structField(args[0], "temporary_storage_size");
                    field && field->kind == Value::Kind::Int) {
                    dai::setScriptTemporaryStorageSize(field->i);
                }
                scriptBuildOptions_ = args[0];
                dai::setScriptBuildOptions(doOutput, outputPath, outputName);
            } else if (args.size() > 1 && args[1].kind == Value::Kind::Int) {
                workspaceBuildOptions_[args[1].i] = args[0];
            }
            result = voidValue();
            return true;
        }
        if (name == "compiler_end_intercept") {
            result = voidValue();
            return true;
        }
        if (name == "compiler_begin_intercept") {
            if (!args.empty() && args[0].kind == Value::Kind::Int)
                activeHostWorkspace_ = args[0].i;
            auto it = hostWorkspaces_.find(activeHostWorkspace_);
            if (it != hostWorkspaces_.end()) {
                it->second.nextMessage = 0;
                it->second.interceptFlags =
                    args.size() > 1 && args[1].kind == Value::Kind::Int ? args[1].i : 0;
                it->second.performanceSent = false;
            }
            result = voidValue();
            return true;
        }
        if (name == "compiler_modify_procedure") {
            // The body tree the script edited is accepted; the nested build is
            // simulated, so its outcome does not depend on re-running it.
            result = voidValue();
            return true;
        }
        if (name == "add_build_file") {
            // The nested build is simulated, but the file is read: plugins that
            // print each loaded unit inspect the declarations it holds.
            int64_t handle = activeHostWorkspace_;
            if (args.size() > 1 && args[1].kind == Value::Kind::Int) handle = args[1].i;
            auto it = hostWorkspaces_.find(handle);
            if (it != hostWorkspaces_.end() && !args.empty() &&
                args[0].kind == Value::Kind::String) {
                std::string path = args[0].s;
                std::ifstream in(path, std::ios::binary);
                if (!in) {
                    // Paths are relative to the working directory; fall back to
                    // the directory of the file being compiled.
                    std::string base = diagnosticFile();
                    size_t slash = base.find_last_of("/\\");
                    if (slash != std::string::npos) {
                        std::string candidate = base.substr(0, slash + 1) + path;
                        in.open(candidate, std::ios::binary);
                        if (in) path = candidate;
                    }
                }
                if (in) {
                    std::string bytes((std::istreambuf_iterator<char>(in)),
                                      std::istreambuf_iterator<char>());
                    if (!it->second.source.empty()) it->second.source += "\n";
                    it->second.source += bytes;
                    std::error_code ec;
                    std::filesystem::path full = std::filesystem::absolute(path, ec);
                    it->second.file = ec ? path : full.generic_string();
                    it->second.parsed = false;
                    if (it->second.nextMessage >= 2) it->second.nextMessage = 1;
                }
            }
            result = voidValue();
            return true;
        }
        if (name == "add_build_string") {
            int64_t handle = activeHostWorkspace_;
            if (args.size() > 1 && args[1].kind == Value::Kind::Int) handle = args[1].i;
            auto it = hostWorkspaces_.find(handle);
            if (it != hostWorkspaces_.end() && !args.empty() &&
                args[0].kind == Value::Kind::String) {
                it->second.source += args[0].s;
                it->second.source += "\n";
                it->second.parsed = false;
                // New source gets its own file and typechecked messages before
                // the build completes.
                if (it->second.nextMessage >= 2) it->second.nextMessage = 1;
            }
            result = voidValue();
            return true;
        }
        if (name == "compiler_wait_for_message") {
            auto it = hostWorkspaces_.find(activeHostWorkspace_);
            if (it == hostWorkspaces_.end()) {
                result = makeCompilerMessage(messageKindValue("COMPLETE"), 0);
                return true;
            }
            HostWorkspace& workspace = it->second;
            // A build reports its import, the file it read, the typechecked
            // batch and then the completion, in that order.
            if (workspace.nextMessage == 0) {
                workspace.nextMessage = 1;
                result = makeImportMessage(it->first);
                return true;
            }
            if (workspace.nextMessage == 1) {
                workspace.nextMessage = 2;
                result = makeFileMessage(it->first);
                return true;
            }
            if (workspace.nextMessage == 2) {
                workspace.nextMessage = 3;
                parseHostWorkspace(workspace);
                result = makeTypecheckedMessage(it->first, workspace);
                return true;
            }
            // A report the build script asked for arrives before completion.
            if (!workspace.performanceSent && (workspace.interceptFlags & 0x3000) != 0) {
                workspace.performanceSent = true;
                result = makePerformanceReportMessage(it->first, workspace.interceptFlags);
                return true;
            }
            buildWorkspaceExecutable(it->first, workspace);
            result = makeCompleteMessage(it->first, workspace.parsedOk && workspace.buildOk);
            return true;
        }
        // Owned serialization metadata has no compile-time counterpart: the
        // accumulated values are empty (Program_Print's syntax helpers).
        if (name == "__jaic_syntax_int") {
            result = intValue(0);
            return true;
        }
        if (name == "__jaic_syntax_child") {
            Value nullNode;
            nullNode.kind = Value::Kind::Pointer;
            result = nullNode;
            return true;
        }
        if (name == "__jaic_syntax_string") {
            result = voidValue();
            return true;
        }
        return false;
    }

    int64_t enumMemberValue(const std::string& enumName, const std::string& member,
                            int64_t fallback) {
        // A struct-body enum is spelled "Code_Node.Kind" in the sources; the
        // host code here names the flattened form ("Code_Node_Kind").
        auto matches = [&](const EnumDecl* decl) {
            if (!decl) return false;
            if (decl->name == enumName) return true;
            size_t dot = decl->name.rfind('.');
            if (dot == std::string::npos) return false;
            std::string flattened = decl->name;
            flattened[dot] = '_';
            return flattened == enumName;
        };
        for (auto& decl : program_.enums) {
            if (!matches(decl.get())) continue;
            for (auto& m : decl->members) {
                if (m.name == member) return m.value;
            }
        }
        return fallback;
    }

    // ---------------------------------------------------------------------
    // Code reflection: nodes built from a Code fragment
    // ---------------------------------------------------------------------

    std::shared_ptr<ReflNode> makeNode(const std::string& kindName) {
        auto node = std::make_shared<ReflNode>();
        node->kindName = kindName;
        node->kind = enumMemberValue("Code_Node_Kind", kindName, 0);
        node->file = reflectionFile_;
        return node;
    }

    std::shared_ptr<ReflNode> buildExprNode(Expr* e) {
        if (!e) return nullptr;
        if (auto* x = kindCast<IntLitExpr>(e)) {
            auto node = makeNode("LITERAL");
            node->ast = e;
            node->isLiteral = true;
            node->valueTypeName = "NUMBER";
            node->valueType = enumMemberValue("Code_Literal_Value_Type", "NUMBER", 1);
            node->s64 = x->value;
            return node;
        }
        if (auto* x = kindCast<FloatLitExpr>(e)) {
            auto node = makeNode("LITERAL");
            node->ast = e;
            node->isLiteral = true;
            node->isFloatLit = true;
            node->valueTypeName = "NUMBER";
            node->valueType = enumMemberValue("Code_Literal_Value_Type", "NUMBER", 1);
            node->f64 = x->value;
            return node;
        }
        if (auto* x = kindCast<StringLitExpr>(e)) {
            auto node = makeNode("LITERAL");
            node->ast = e;
            node->isLiteral = true;
            node->valueTypeName = "STRING";
            node->valueType = enumMemberValue("Code_Literal_Value_Type", "STRING", 2);
            node->text = x->value;
            return node;
        }
        if (auto* x = kindCast<BoolLitExpr>(e)) {
            auto node = makeNode("LITERAL");
            node->ast = e;
            node->isLiteral = true;
            node->valueTypeName = "BOOLEAN";
            node->valueType = enumMemberValue("Code_Literal_Value_Type", "BOOLEAN", 3);
            node->s64 = x->value ? 1 : 0;
            return node;
        }
        if (kindCast<NullLitExpr>(e)) {
            auto node = makeNode("LITERAL");
            node->ast = e;
            node->isLiteral = true;
            node->valueTypeName = "NULL_VALUE";
            node->valueType = enumMemberValue("Code_Literal_Value_Type", "NULL_VALUE", 4);
            return node;
        }
        if (auto* x = kindCast<IdentExpr>(e)) {
            auto node = makeNode("IDENT");
            node->ast = e;
            node->type = e->type;
            node->text = x->name;
            return node;
        }
        if (auto* x = kindCast<StructLitExpr>(e)) {
            auto node = makeNode("TYPE_INSTANTIATION");
            node->ast = e;
            node->type = x->structType;
            for (auto& field : x->fields) {
                auto child = buildExprNode(field.value.get());
                if (child) node->children.push_back(child);
            }
            return node;
        }
        if (auto* x = kindCast<CallExpr>(e)) {
            auto node = makeNode("PROCEDURE_CALL");
            node->ast = e;
            node->type = e->type;
            auto callee = buildExprNode(x->callee.get());
            if (callee) node->children.push_back(callee);
            for (auto& argument : x->args) {
                auto child = buildExprNode(argument.get());
                if (!child) continue;
                node->children.push_back(child);
                node->arguments.push_back(child);
            }
            return node;
        }
        if (auto* x = kindCast<MemberExpr>(e)) {
            auto node = makeNode("DOT");
            node->ast = e;
            node->type = e->type;
            node->children.push_back(buildExprNode(x->base.get()));
            return node;
        }
        if (auto* x = kindCast<BinaryExpr>(e)) {
            auto node = makeNode("BINARY_OPERATOR");
            node->ast = e;
            node->type = e->type;
            node->children.push_back(buildExprNode(x->lhs.get()));
            node->children.push_back(buildExprNode(x->rhs.get()));
            return node;
        }
        if (auto* x = kindCast<UnaryExpr>(e)) {
            auto node = makeNode("UNARY_OPERATOR");
            node->ast = e;
            node->type = e->type;
            node->children.push_back(buildExprNode(x->operand.get()));
            return node;
        }
        if (auto* x = kindCast<AssignExpr>(e)) {
            auto node = makeNode("BINARY_OPERATOR");
            node->ast = e;
            node->children.push_back(buildExprNode(x->target.get()));
            node->children.push_back(buildExprNode(x->value.get()));
            return node;
        }
        if (auto* x = kindCast<CastExpr>(e)) {
            auto node = makeNode("CAST");
            node->ast = e;
            node->type = e->type;
            node->children.push_back(buildExprNode(x->value.get()));
            return node;
        }
        if (auto* x = kindCast<IndexExpr>(e)) {
            auto node = makeNode("ARRAY_ACCESS");
            node->ast = e;
            node->type = e->type;
            node->children.push_back(buildExprNode(x->base.get()));
            node->children.push_back(buildExprNode(x->index.get()));
            return node;
        }
        if (auto* x = kindCast<SliceExpr>(e)) {
            auto node = makeNode("ARRAY_ACCESS");
            node->ast = e;
            node->type = e->type;
            node->children.push_back(buildExprNode(x->base.get()));
            node->children.push_back(buildExprNode(x->start.get()));
            node->children.push_back(buildExprNode(x->end.get()));
            return node;
        }
        if (auto* x = kindCast<ArrayLitExpr>(e)) {
            auto node = makeNode("ARRAY_LITERAL");
            node->ast = e;
            node->type = e->type;
            for (auto& element : x->elements) {
                auto child = buildExprNode(element.get());
                if (child) node->children.push_back(child);
            }
            return node;
        }
        if (auto* anon = kindCast<AnonProcExpr>(e)) {
            // "#code (args) { ... }" reflects as the procedure's header, with
            // its parameter filters and its body block.
            ProcDecl* proc = anon->resolved ? anon->resolved : anon->proc.get();
            auto header = makeNode("PROCEDURE_HEADER");
            header->ast = e;
            if (proc) {
                header->declName = proc->name;
                for (auto& param : proc->params) {
                    if (!param.isUsing) continue;
                    auto filter = buildFilterExprNode(param.usingFilterExpr.get());
                    header->paramUsings.emplace_back(param.usingFilterType, std::move(filter));
                }
                auto block = makeNode("BLOCK");
                if (proc->body) {
                    block->children = buildStmtNodes(proc->body.get());
                } else if (auto body = buildExprNode(proc->exprBody.get())) {
                    block->children.push_back(body);
                }
                auto bodyNode = makeNode("PROCEDURE_BODY");
                bodyNode->bodyBlock = block;
                header->children.push_back(bodyNode);
            }
            return header;
        }
        auto node = makeNode("EXPRESSION");
        node->ast = e;
        node->type = e->type;
        return node;
    }

    // "using,only(.["x"])": the filter is a literal array of field names, which
    // reflects as a Code_Literal with value_type ARRAY.
    std::shared_ptr<ReflNode> buildFilterExprNode(Expr* e) {
        if (auto* arr = kindCast<ArrayLitExpr>(e)) {
            auto node = makeNode("LITERAL");
            node->ast = e;
            node->isLiteral = true;
            node->valueTypeName = "ARRAY";
            node->valueType = enumMemberValue("Code_Literal_Value_Type", "ARRAY", 6);
            for (auto& element : arr->elements) {
                if (auto child = buildExprNode(element.get())) {
                    node->arrayMembers.push_back(child);
                }
            }
            return node;
        }
        return buildExprNode(e);
    }

    std::vector<std::shared_ptr<ReflNode>> buildStmtNodes(Stmt* stmt) {
        std::vector<std::shared_ptr<ReflNode>> out;
        if (auto* decl = kindCast<DeclStmt>(stmt)) {
            for (size_t i = 0; i < decl->vars.size(); ++i) {
                VarDecl* var = decl->vars[i].get();
                auto node = makeNode("DECLARATION");
                node->isDeclaration = true;
                node->declName = var->name;
                node->declConst = var->isConst;
                node->flags = enumMemberValue("Code_Node_Flags", "ALLOWED_BY_CONTEXT", 1);
                auto ident = makeNode("IDENT");
                ident->text = var->name;
                node->children.push_back(ident);
                Expr* init = nullptr;
                if (decl->initExprs.size() == decl->vars.size()) init = decl->initExprs[i].get();
                else if (decl->initExprs.size() == 1) init = decl->initExprs[0].get();
                else if (var->init) init = var->init.get();
                node->declExpr = buildExprNode(init);
                if (node->declExpr) node->children.push_back(node->declExpr);
                out.push_back(node);
            }
            return out;
        }
        if (auto* expr = kindCast<ExprStmt>(stmt)) {
            auto node = buildExprNode(expr->expr.get());
            if (node) out.push_back(node);
            return out;
        }
        if (auto* pc = kindCast<PushContextStmt>(stmt)) {
            auto node = makeNode("PUSH_CONTEXT");
            // Code_Push_Context flags: IS_BACKTICKED (0x1), DEFER_POP (0x2).
            node->s64 = 1 | (pc->deferPop ? 2 : 0);
            std::shared_ptr<ReflNode> target;
            if (pc->value) target = buildExprNode(pc->value.get());
            if (!target) {
                // "`push_context {}" pushes the current context implicitly.
                target = makeNode("IDENT");
                target->text = "context";
            }
            node->children.push_back(target);
            if (pc->body) {
                auto block = makeNode("BLOCK");
                block->children = buildStmtNodes(pc->body.get());
                node->children.push_back(block);
            }
            out.push_back(node);
            return out;
        }
        if (auto* usingStmt = kindCast<UsingStmt>(stmt)) {
            auto node = makeNode("USING");
            node->ast = nullptr;
            auto target = buildExprNode(usingStmt->expr.get());
            if (target) {
                node->children.push_back(target);
                node->arguments.push_back(target);
            }
            node->filterType = usingStmt->filterType;
            node->filterExpr = buildFilterExprNode(usingStmt->filterExpr.get());
            out.push_back(node);
            return out;
        }
        if (auto* block = kindCast<BlockStmt>(stmt)) {
            for (auto& inner : block->stmts) {
                auto part = buildStmtNodes(inner.get());
                for (auto& node : part) out.push_back(node);
            }
            return out;
        }
        if (auto* ret = kindCast<ReturnStmt>(stmt)) {
            auto node = makeNode("RETURN");
            for (auto& value : ret->values) {
                auto child = buildExprNode(value.get());
                if (!child) continue;
                node->children.push_back(child);
                node->arguments.push_back(child);
            }
            out.push_back(node);
            return out;
        }
        auto node = makeNode("EXPRESSION");
        out.push_back(node);
        return out;
    }

    std::shared_ptr<ReflNode> buildFragmentNode(
        const std::shared_ptr<CodeFragment>& fragment) {
        std::string savedFile = reflectionFile_;
        reflectionFile_ = fragment->file;
        struct FileRestore {
            std::string& slot;
            std::string value;
            ~FileRestore() { slot = std::move(value); }
        } fileRestore{reflectionFile_, std::move(savedFile)};
        std::vector<std::shared_ptr<ReflNode>> nodes;
        for (auto& stmt : fragment->stmts) {
            auto part = buildStmtNodes(stmt.get());
            for (auto& node : part) nodes.push_back(node);
        }
        std::shared_ptr<ReflNode> root;
        if (nodes.size() == 1) {
            root = nodes.front();
        } else {
            // "#code { a; b; }" is a block: its statements are the children.
            root = makeNode("BLOCK");
            root->children = nodes;
        }
        root->fragment = fragment;
        return root;
    }

    static void flattenNodes(const std::shared_ptr<ReflNode>& node,
                             std::vector<std::shared_ptr<ReflNode>>& out) {
        if (!node) return;
        if (node->isDeclaration) {
            for (auto& child : node->children) flattenNodes(child, out);
            out.push_back(node);
        } else {
            out.push_back(node);
            for (auto& child : node->children) flattenNodes(child, out);
        }
    }

    Value nodeFieldValue(ReflNode* node, const std::string& name) {
        if (name == "kind") return intValue(node->kind);
        if (name == "node_flags" || name == "flags") return intValue(node->flags);
        if (name == "type_inst" || name == "alignment_expression") {
            return nodeValue(nullptr);
        }
        if (name == "type") {
            return typeValue(node->type ? node->type : types_.voidType());
        }
        if (name == "subexpressions") {
            std::vector<Value> items;
            for (auto& child : node->children) items.push_back(nodeValue(child));
            return arrayValue(std::move(items));
        }
        // The two sides of a binary operator or assignment.
        if (name == "left") {
            return nodeValue(node->children.size() > 0 ? node->children[0] : nullptr);
        }
        if (name == "right") {
            return nodeValue(node->children.size() > 1 ? node->children[1] : nullptr);
        }
        if (name == "push_context_flags") return intValue(node->s64);
        if (name == "to_push") {
            return nodeValue(node->children.empty() ? nullptr : node->children.front());
        }
        if (name == "block") {
            if (node->bodyBlock) return nodeValue(node->bodyBlock);
            return nodeValue(node->children.size() > 1 ? node->children[1] : nullptr);
        }
        if (name == "header") {
            return nodeValue(node->children.empty() ? nullptr : node->children.front());
        }
        if (name == "body_or_null") {
            return nodeValue(node->children.empty() ? nullptr : node->children.front());
        }
        if (name == "filter_type") return intValue(node->filterType);
        if (name == "no_parameters") return boolValue(false);
        if (name == "filter_expression") return nodeValue(node->filterExpr);
        if (name == "array_literal_info") {
            Value info = makeStructValue(findAnyStructDecl("Code_Array_Literal_Info"));
            Value nullPointer;
            nullPointer.kind = Value::Kind::Pointer;
            setStructField(info, "element_type", nullPointer);
            setStructField(info, "alignment", nullPointer);
            std::vector<Value> members;
            for (auto& member : node->arrayMembers) members.push_back(nodeValue(member));
            setStructField(info, "array_members", arrayValue(std::move(members)));
            return info;
        }
        if (name == "parameter_usings") {
            std::vector<Value> items;
            StructDecl* usingDecl = findAnyStructDecl("Code_Using");
            for (auto& entry : node->paramUsings) {
                Value v = makeStructValue(usingDecl);
                setStructField(v, "filter_type", intValue(entry.first));
                if (entry.second) {
                    setStructField(v, "filter_expression", nodeValue(entry.second));
                }
                items.push_back(std::move(v));
            }
            return arrayValue(std::move(items));
        }
        if (name == "statements") {
            std::vector<Value> items;
            for (auto& child : node->children) items.push_back(nodeValue(child));
            return arrayValue(std::move(items));
        }
        if (name == "enclosing_load") {
            if (node->file.empty()) {
                Value v;
                v.kind = Value::Kind::Pointer;
                return v;
            }
            StructDecl* fileDecl = findStructDecl("Message_File");
            if (!fileDecl) {
                Value v;
                v.kind = Value::Kind::Pointer;
                return v;
            }
            Value v;
            v.kind = Value::Kind::Struct;
            v.structDecl = fileDecl;
            for (auto& field : fileDecl->fields) v.items.push_back(makeFieldValue(field));
            for (size_t i = 0; i < fileDecl->fields.size() && i < v.items.size(); ++i) {
                if (fileDecl->fields[i].name == "fully_pathed_filename") {
                    v.items[i] = stringValue(node->file);
                }
            }
            return v;
        }
        if (name == "l0" || name == "c0" || name == "l1" || name == "c1") {
            int64_t line = node->ast ? node->ast->loc.line : 0;
            int64_t column = node->ast ? node->ast->loc.column : 0;
            if (name == "l0") return intValue(line);
            if (name == "c0") return intValue(column);
            // The end of a literal: single-line tokens run to the end of their
            // value, everything else reports its start.
            if (name == "l1") return intValue(line);
            return intValue(column + static_cast<int64_t>(node->text.size()));
        }
        if (name == "value_type") return intValue(node->valueType);
        // Reflected literals carry no source-format flags (hex, binary, ...).
        if (name == "value_flags") return intValue(0);
        if (name == "_s64" || name == "_u64") return intValue(node->s64);
        if (name == "_f64") return floatValue(node->f64);
        if (name == "_string") return stringValue(node->text);
        if (name == "name") return stringValue(node->declName);
        if (name == "expression") {
            if (node->isDeclaration && node->declExpr) return nodeValue(node->declExpr);
            if (!node->arguments.empty()) return nodeValue(node->arguments.front());
            return nodeValue(nullptr);
        }
        if (name == "notes") return arrayValue({});
        if (name == "arguments_unsorted") {
            StructDecl* argumentDecl = findStructDecl("Code_Argument");
            std::vector<Value> items;
            for (auto& argument : node->arguments) {
                Value v;
                v.kind = Value::Kind::Struct;
                v.structDecl = argumentDecl;
                v.items.push_back(nodeValue(argument));
                items.push_back(std::move(v));
            }
            return arrayValue(std::move(items));
        }
        fail(SourceLoc{}, "unknown code node field '" + name + "'");
    }

    Value& nodeField(ReflNode* node, const std::string& name) {
        auto& slots = nodeFields_[node];
        auto it = slots.find(name);
        if (it == slots.end()) {
            it = slots.emplace(name, nodeFieldValue(node, name)).first;
        }
        return it->second;
    }

    int64_t literalInt(const ReflNode* node) {
        auto found = nodeFields_.find(node);
        if (found != nodeFields_.end()) {
            auto slot = found->second.find("_s64");
            if (slot != found->second.end()) return asInt(slot->second);
        }
        return node->s64;
    }

    double literalFloat(const ReflNode* node) {
        auto found = nodeFields_.find(node);
        if (found != nodeFields_.end()) {
            auto slot = found->second.find("_f64");
            if (slot != found->second.end()) return asDouble(slot->second);
        }
        return node->f64;
    }

    std::string literalString(const ReflNode* node) {
        auto found = nodeFields_.find(node);
        if (found != nodeFields_.end()) {
            auto slot = found->second.find("_string");
            if (slot != found->second.end()) return slot->second.s;
        }
        return node->text;
    }

    static void collectLiteralNodes(const std::shared_ptr<ReflNode>& node,
                                    std::vector<ReflNode*>& out) {
        if (!node) return;
        if (node->isLiteral) out.push_back(node.get());
        for (auto& child : node->children) collectLiteralNodes(child, out);
    }

    static void collectLiteralsInExpr(Expr* e, std::vector<Expr*>& out) {
        if (!e) return;
        if (kindCast<IntLitExpr>(e) || kindCast<FloatLitExpr>(e) ||
            kindCast<StringLitExpr>(e) || kindCast<BoolLitExpr>(e) ||
            kindCast<NullLitExpr>(e)) {
            out.push_back(e);
            return;
        }
        if (auto* x = kindCast<UnaryExpr>(e)) {
            collectLiteralsInExpr(x->operand.get(), out);
            return;
        }
        if (auto* x = kindCast<BinaryExpr>(e)) {
            collectLiteralsInExpr(x->lhs.get(), out);
            collectLiteralsInExpr(x->rhs.get(), out);
            return;
        }
        if (auto* x = kindCast<AssignExpr>(e)) {
            collectLiteralsInExpr(x->target.get(), out);
            collectLiteralsInExpr(x->value.get(), out);
            return;
        }
        if (auto* x = kindCast<CallExpr>(e)) {
            collectLiteralsInExpr(x->callee.get(), out);
            for (auto& argument : x->args) collectLiteralsInExpr(argument.get(), out);
            return;
        }
        if (auto* x = kindCast<MemberExpr>(e)) {
            collectLiteralsInExpr(x->base.get(), out);
            return;
        }
        if (auto* x = kindCast<IndexExpr>(e)) {
            collectLiteralsInExpr(x->base.get(), out);
            collectLiteralsInExpr(x->index.get(), out);
            return;
        }
        if (auto* x = kindCast<SliceExpr>(e)) {
            collectLiteralsInExpr(x->base.get(), out);
            collectLiteralsInExpr(x->start.get(), out);
            collectLiteralsInExpr(x->end.get(), out);
            return;
        }
        if (auto* x = kindCast<CastExpr>(e)) {
            collectLiteralsInExpr(x->value.get(), out);
            return;
        }
        if (auto* x = kindCast<StructLitExpr>(e)) {
            for (auto& field : x->fields) collectLiteralsInExpr(field.value.get(), out);
            return;
        }
        if (auto* x = kindCast<ArrayLitExpr>(e)) {
            for (auto& element : x->elements) collectLiteralsInExpr(element.get(), out);
            return;
        }
    }

    // Mirrors exactly what "buildStmtNodes" reflects: statements it turns into a
    // bare EXPRESSION node have no literal children, so their literals must not
    // shift the pairing here.
    static void collectLiteralsInStmt(Stmt* s, std::vector<Expr*>& out) {
        if (!s) return;
        if (auto* x = kindCast<ExprStmt>(s)) {
            collectLiteralsInExpr(x->expr.get(), out);
            return;
        }
        if (auto* x = kindCast<DeclStmt>(s)) {
            for (size_t i = 0; i < x->vars.size(); ++i) {
                VarDecl* var = x->vars[i].get();
                Expr* init = nullptr;
                if (x->initExprs.size() == x->vars.size()) init = x->initExprs[i].get();
                else if (x->initExprs.size() == 1) init = x->initExprs[0].get();
                else if (var->init) init = var->init.get();
                collectLiteralsInExpr(init, out);
            }
            return;
        }
        if (auto* x = kindCast<BlockStmt>(s)) {
            for (auto& inner : x->stmts) collectLiteralsInStmt(inner.get(), out);
        }
    }

    Value evalCompilerGetNodes(CallExpr* call) {
        if (call->args.empty()) fail(call->loc, "compiler_get_nodes needs a Code value");
        Value codeArg = firstValue(eval(call->args[0].get()));
        if (codeArg.kind != Value::Kind::Code || !codeArg.code) {
            fail(call->loc, "compiler_get_nodes needs a Code value");
        }
        auto root = buildFragmentNode(codeArg.code);
        std::vector<std::shared_ptr<ReflNode>> flat;
        flattenNodes(root, flat);
        Value result;
        result.kind = Value::Kind::Tuple;
        result.items.push_back(nodeValue(root));
        std::vector<Value> list;
        for (auto& node : flat) list.push_back(nodeValue(node));
        result.items.push_back(arrayValue(std::move(list)));
        return result;
    }

    Value evalCompilerGetCode(CallExpr* call) {
        if (call->args.empty()) fail(call->loc, "compiler_get_code needs a code node");
        Value rootArg = firstValue(eval(call->args[0].get()));
        if (rootArg.kind != Value::Kind::Node || !rootArg.node) {
            fail(call->loc, "compiler_get_code needs a code node");
        }
        std::shared_ptr<CodeFragment> clone;
        if (rootArg.node->fragment) {
            clone = cloneFragment(rootArg.node->fragment.get());
        } else if (call->args.size() >= 2) {
            // A node inside a code value rather than the fragment root:
            // rebuild that code's statements and clone the one this node came
            // from, so its text keeps the surrounding syntax.
            Value codeArg = firstValue(eval(call->args[1].get()));
            if (codeArg.kind == Value::Kind::Code && codeArg.code) {
                auto rebuilt = buildFragmentNode(codeArg.code);
                const auto& stmts = codeArg.code->stmts;
                std::vector<std::shared_ptr<ReflNode>> top;
                if (stmts.size() == 1) top.push_back(rebuilt);
                else if (rebuilt->kindName == "BLOCK" &&
                         rebuilt->children.size() == stmts.size()) {
                    top = rebuilt->children;
                }
                if (top.size() == stmts.size()) {
                    for (size_t i = 0; i < top.size(); ++i) {
                        if (top[i]->kindName != rootArg.node->kindName) continue;
                        if (top[i]->filterType != rootArg.node->filterType) continue;
                        clone = std::make_shared<CodeFragment>();
                        clone->file = codeArg.code->file;
                        AstCloner cloner;
                        cloner.copyTypes = true;
                        clone->stmts.push_back(cloner.stmt(stmts[i].get()));
                        break;
                    }
                }
            }
        }
        if (!clone) {
            fail(call->loc, "compiler_get_code needs the root node of a Code value");
        }
        std::vector<ReflNode*> nodeLiterals;
        collectLiteralNodes(rootArg.node, nodeLiterals);
        std::vector<Expr*> exprLiterals;
        for (auto& stmt : clone->stmts) collectLiteralsInStmt(stmt.get(), exprLiterals);
        for (size_t i = 0; i < nodeLiterals.size() && i < exprLiterals.size(); ++i) {
            ReflNode* node = nodeLiterals[i];
            Expr* expr = exprLiterals[i];
            if (auto* x = kindCast<IntLitExpr>(expr)) {
                x->value = literalInt(node);
            } else if (auto* x = kindCast<FloatLitExpr>(expr)) {
                x->value = literalFloat(node);
            } else if (auto* x = kindCast<StringLitExpr>(expr)) {
                x->value = literalString(node);
            } else if (auto* x = kindCast<BoolLitExpr>(expr)) {
                x->value = literalInt(node) != 0;
            }
        }
        return codeValue(clone);
    }

    Value evalPrintExpression(CallExpr* call) {
        if (call->args.size() < 2) fail(call->loc, "print_expression needs (builder, node)");
        Value& target = builderTarget(call->args[0].get());
        Value nodeArg = firstValue(eval(call->args[1].get()));
        if (nodeArg.kind == Value::Kind::Struct && !nodeArg.items.empty()) {
            nodeArg = firstValue(nodeArg.items.front());
        }
        if (nodeArg.kind != Value::Kind::Node || !nodeArg.node) {
            fail(call->loc, "print_expression needs a code node");
        }
        if (target.kind != Value::Kind::String) target = stringValue("");
        target.s += nodeText(nodeArg.node.get());
        return boolValue(true);
    }

    // The struct body's constants, in declaration order, as the
    // "constant_storage" blob that ".members" offsets index into.
    // Constants generated by a "#insert" may name the struct body's type
    // aliases ("collect_infos(case_type_0, ...)"); a later check runs outside
    // the struct-body scope, so mark those identifiers from the decl.
    void markNestedTypeIdents(Expr* expr, StructDecl* decl) {
        if (!expr || !decl) return;
        if (auto* id = kindCast<IdentExpr>(expr)) {
            auto it = decl->nestedTypes.find(id->name);
            if (it != decl->nestedTypes.end() && it->second) {
                id->isType = true;
                id->typeValue = it->second;
                id->typeNameText = it->second->name;
                id->type = types_.typeInfoType();
            }
            return;
        }
        if (auto* run = kindCast<RunExpr>(expr)) {
            markNestedTypeIdents(run->expr.get(), decl);
            return;
        }
        if (auto* call = kindCast<CallExpr>(expr)) {
            markNestedTypeIdents(call->callee.get(), decl);
            for (auto& arg : call->args) markNestedTypeIdents(arg.get(), decl);
            return;
        }
        if (auto* un = kindCast<UnaryExpr>(expr)) {
            markNestedTypeIdents(un->operand.get(), decl);
            return;
        }
        if (auto* bin = kindCast<BinaryExpr>(expr)) {
            markNestedTypeIdents(bin->lhs.get(), decl);
            markNestedTypeIdents(bin->rhs.get(), decl);
            return;
        }
        if (auto* mem = kindCast<MemberExpr>(expr)) {
            markNestedTypeIdents(mem->base.get(), decl);
            return;
        }
        if (auto* idx = kindCast<IndexExpr>(expr)) {
            markNestedTypeIdents(idx->base.get(), decl);
            markNestedTypeIdents(idx->index.get(), decl);
            return;
        }
        if (auto* castExpr = kindCast<CastExpr>(expr)) {
            markNestedTypeIdents(castExpr->value.get(), decl);
            return;
        }
        if (auto* arr = kindCast<ArrayLitExpr>(expr)) {
            for (auto& element : arr->elements) markNestedTypeIdents(element.get(), decl);
            return;
        }
        if (auto* lit = kindCast<StructLitExpr>(expr)) {
            for (auto& field : lit->fields) markNestedTypeIdents(field.value.get(), decl);
            return;
        }
        if (auto* ifx = kindCast<IfxExpr>(expr)) {
            markNestedTypeIdents(ifx->cond.get(), decl);
            markNestedTypeIdents(ifx->thenExpr.get(), decl);
            markNestedTypeIdents(ifx->elseExpr.get(), decl);
        }
    }

    Value makeConstantStorage(StructDecl* decl) {
        Value storage;
        storage.kind = Value::Kind::ConstantStorage;
        if (!decl || !constantStorageStack_.insert(decl).second) return storage;
        for (auto& constant : decl->constants) {
            Value item;
            if (constant.second) {
                markNestedTypeIdents(constant.second.get(), decl);
                try {
                    item = eval(constant.second.get());
                } catch (const CompileError&) {
                    // A constant with no compile-time value keeps an empty slot.
                }
            }
            storage.items.push_back(std::move(item));
        }
        constantStorageStack_.erase(decl);
        return storage;
    }

    // Field access on a compile-time type value ("T.type", "T.members", ...).
    Value reflectTypeMember(MemberExpr* e, Type* t) {
        if (!t) fail(e->loc, "type information is unavailable at compile time");
        if (t->kind == TypeKind::Struct && t->structDecl) {
            for (auto& constant : t->structDecl->constants) {
                if (constant.first == e->name && constant.second) {
                    return eval(constant.second.get());
                }
            }
        }
        if (t->kind == TypeKind::Struct && t->structDecl) {
            StructDecl* decl = t->structDecl;
            // A compile-time parameter of the instantiation: "Path(\"id\", int).NAME"
            // (and the "A0.T" in Http's generated code) reads it from the type.
            auto stringBound = decl->polyStringBindings.find(e->name);
            if (stringBound != decl->polyStringBindings.end())
                return stringValue(stringBound->second);
            auto intBound = decl->polyIntBindings.find(e->name);
            if (intBound != decl->polyIntBindings.end()) return intValue(intBound->second);
            auto typeBound = decl->polyTypeBindings.find(e->name);
            if (typeBound != decl->polyTypeBindings.end()) return typeValue(typeBound->second);
            auto valueBound = decl->polyValueBindings.find(e->name);
            if (valueBound != decl->polyValueBindings.end() && valueBound->second)
                return eval(valueBound->second.get());
        }
        if (e->name == "type") return intValue(interpretTypeTag(t));
        // "cast(*Type_Info_Array) info" keeps the Type value, so these
        // descriptor fields answer from the type itself.
        if (e->name == "element_type") return typeValue(t->elem);
        if (e->name == "array_count")
            return intValue(t->kind == TypeKind::Array ? t->count : 0);
        if (e->name == "array_type") {
            if (t->kind == TypeKind::DynArray) return intValue(2); // RESIZABLE
            if (t->kind == TypeKind::Slice) return intValue(1);    // VIEW
            return intValue(0);                                    // FIXED
        }
        if (e->name == "pointer_to") return typeValue(t->elem);
        // "cast(*Type_Info_Variant) info).variant_of": a "#type,distinct" /
        // "#type,isa" type reflects the type it was made from.
        if (e->name == "variant_of")
            return typeValue(t->variantOf ? t->variantOf : t);
        if (e->name == "internal_type") {
            if (t->kind == TypeKind::Enum) {
                if (t->enumDecl && t->enumDecl->underlyingType)
                    return typeValue(t->enumDecl->underlyingType);
                return typeValue(t);
            }
            return typeValue(t);
        }
        if ((e->name == "names" || e->name == "values") &&
            t->kind == TypeKind::Enum && t->enumDecl) {
            Value list;
            list.kind = Value::Kind::Array;
            for (auto& m : t->enumDecl->members) {
                list.items.push_back(e->name == "names" ? stringValue(m.name)
                                                        : intValue(m.value));
            }
            return list;
        }
        // Slices that the compile-time descriptor leaves empty: no parameters
        // are recorded for an instance.
        if (e->name == "parameters" || e->name == "specified_parameters" ||
            e->name == "tagged_union_bindings") {
            Value list;
            list.kind = Value::Kind::Array;
            return list;
        }
        // "constant_storage": the struct body's constants, in declaration
        // order; ".members" reports their offsets into this blob. A compile-time
        // pointer is the value it points at, so "storage.data + offset" yields
        // the constant itself.
        if (e->name == "constant_storage" && t->kind == TypeKind::Struct && t->structDecl) {
            return makeConstantStorage(t->structDecl);
        }
        if (e->name == "status_flags") return intValue(0);
        if (e->name == "enum_type_flags") {
            // Mirrors the runtime descriptor: Enum_Type_Flags.FLAGS (1) for an
            // "enum_flags" declaration, COMPLETE (2) otherwise. Reporting 0 for
            // a flags enum made the Json decoder expect member names while the
            // encoder wrote the bit pattern as a number.
            bool flags = t->kind == TypeKind::Enum && t->enumDecl && t->enumDecl->isFlags;
            return intValue(flags ? 0x1 : 0x2);
        }
        if (e->name == "runtime_size" || e->name == "size") {
            // A "#run" constant can run before the struct has been laid out; lay
            // it out now so the size is the real one, not zero.
            if (t->kind == TypeKind::Struct && t->structDecl) ensureStructLayout(t->structDecl);
            return intValue(sizeOfType(t));
        }
        if (e->name == "alignment") {
            if (t->kind == TypeKind::Struct && t->structDecl) ensureStructLayout(t->structDecl);
            return intValue(alignOfType(t));
        }
        if (t->kind == TypeKind::Int && (e->name == "signed" || e->name == "unsigned")) {
            return boolValue(e->name == "signed" ? t->isSigned : !t->isSigned);
        }
        if (e->name == "bits" && (t->kind == TypeKind::Int || t->kind == TypeKind::Float))
            return intValue(t->bits);
        if (e->name == "name") {
            // Reflection reports the name the type was declared with, not the
            // mangled name of a polymorphic instance ("State", not "State__24").
            if (t->kind == TypeKind::Struct && t->structDecl) {
                StructDecl* decl = t->structDecl->polySource ? t->structDecl->polySource
                                                             : t->structDecl;
                // "struct { ... }" written inline has no user-visible name;
                // Variant's named-case form tests exactly that.
                if (decl->name.rfind("__anonymous_", 0) == 0 ||
                    decl->name.rfind("__nested_", 0) == 0) {
                    return stringValue("");
                }
                return stringValue(decl->name);
            }
            return stringValue(typeName(t));
        }
        // Struct declarations here have no union/padding flags; a literal zero
        // makes "flags & .UNION" tests false.
        if (e->name == "textual_flags" || e->name == "nontextual_flags")
            return intValue(0);
        if (e->name == "notes") {
            // The notes written above a struct declaration ("#toml(...)").
            Value list;
            list.kind = Value::Kind::Array;
            StructDecl* decl =
                t->kind == TypeKind::Struct && t->structDecl ? t->structDecl : nullptr;
            if (decl) {
                for (auto& note : decl->notes) list.items.push_back(stringValue(note));
            }
            return list;
        }
        if (e->name == "members") {
            if (t->kind != TypeKind::Struct || !t->structDecl) {
                fail(e->loc, "'.members' needs a struct type");
            }
            // A polymorphic instance keeps the concrete field types (and the
            // offsets laid out for it); the template's fields are never
            // resolved, so reflect the instance itself. Its field names are the
            // ones written in the template, so nothing is lost.
            StructDecl* decl = t->structDecl->fields.empty() && t->structDecl->polySource
                                   ? t->structDecl->polySource
                                   : t->structDecl;
            // A "#run" constant runs before the structs are laid out, so the
            // field types may still be missing here.
            ensureStructLayout(decl);
            StructDecl* memberDecl = findStructDecl("Type_Info_Struct_Member");
            int64_t constantFlag = enumMemberValue("Type_Info_Struct_Flags", "CONSTANT", 1);
            Value list;
            list.kind = Value::Kind::Array;
            // Member constants ("case_infos :: ...") are members with the
            // CONSTANT flag; Variant's is_variant_type looks for exactly that.
            for (size_t constantIndex = 0; constantIndex < decl->constants.size();
                 ++constantIndex) {
                auto& constant = decl->constants[constantIndex];
                Value member;
                member.kind = Value::Kind::Struct;
                member.structDecl = memberDecl;
                member.items.push_back(stringValue(constant.first));
                member.items.push_back(typeValue(nullptr));
                member.items.push_back(intValue(0));
                member.items.push_back(intValue(constantFlag));
                {
                    Value notes;
                    notes.kind = Value::Kind::Array;
                    member.items.push_back(std::move(notes));
                }
                // The constant's slot in "constant_storage" (see reflectTypeMember).
                member.items.push_back(intValue(static_cast<int64_t>(constantIndex)));
                list.items.push_back(std::move(member));
            }
            for (auto& field : decl->fields) {
                Value member;
                member.kind = Value::Kind::Struct;
                member.structDecl = memberDecl;
                member.items.push_back(stringValue(field.name));
                member.items.push_back(typeValue(field.type));
                member.items.push_back(intValue(field.offset));
                int64_t memberFlags = field.placeTarget.empty() ? 0 : constantFlag;
                if (field.isUsing) memberFlags |= 0x4;   // Flags.USING
                if (field.isAsUsing) memberFlags |= 0x10; // Flags.AS
                member.items.push_back(intValue(memberFlags));
                {
                    Value notes;
                    notes.kind = Value::Kind::Array;
                    for (auto& note : field.notes) notes.items.push_back(stringValue(note));
                    member.items.push_back(std::move(notes));
                }
                member.items.push_back(intValue(0));
                list.items.push_back(std::move(member));
            }
            return list;
        }
        // A polymorphic instance reports the template it was instantiated from;
        // other structs have no polymorphic source.
        if (e->name == "polymorph_source_struct") {
            if (t->kind == TypeKind::Struct && t->structDecl && t->structDecl->polySource) {
                return typeValue(t->structDecl->polySource->type);
            }
            return typeValue(nullptr);
        }
        if ((e->name == "argument_types" || e->name == "return_types") &&
            t->kind == TypeKind::Proc) {
            Value list;
            list.kind = Value::Kind::Array;
            const std::vector<Type*>& types =
                e->name == "argument_types" ? t->params : t->returns;
            for (Type* each : types) list.items.push_back(typeValue(each));
            return list;
        }
        fail(e->loc, "unsupported member '" + e->name + "' on a compile-time type");
    }

    static size_t typeSize(Type* t) {
        if (!t) return 8;
        switch (t->kind) {
        case TypeKind::Bool: return 1;
        case TypeKind::Void: return 0;
        case TypeKind::Int:
        case TypeKind::Float:
            return static_cast<size_t>(t->bits > 0 ? t->bits / 8 : 8);
        case TypeKind::String:
            // { count, data }
            return 16;
        case TypeKind::Enum:
            return t->enumDecl && t->enumDecl->underlyingType
                       ? typeSize(t->enumDecl->underlyingType)
                       : 8;
        case TypeKind::Struct: {
            if (!t->structDecl) return 0;
            if (t->structDecl->isUnion) {
                // Members of a union share storage: the union is as wide as its
                // widest member, not the sum of them.
                size_t largest = 0;
                for (auto& field : t->structDecl->fields) {
                    largest = std::max(largest, typeSize(field.type));
                }
                return largest;
            }
            size_t total = 0;
            for (auto& field : t->structDecl->fields) total += typeSize(field.type);
            return total;
        }
        case TypeKind::Array:
            return static_cast<size_t>(t->count > 0 ? t->count : 0) * typeSize(t->elem);
        case TypeKind::Slice:
        case TypeKind::DynArray: return 16;
        default: return 8;
        }
    }

    static void appendBytes(std::vector<uint8_t>& out, int64_t v) {
        for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xff));
    }

    void flattenValue(const Value& v, std::vector<uint8_t>& out) {
        switch (v.kind) {
        case Value::Kind::Int:
        case Value::Kind::Pointer: appendBytes(out, v.i); break;
        case Value::Kind::Bool: out.push_back(v.b ? 1 : 0); break;
        case Value::Kind::String:
            out.insert(out.end(), v.s.begin(), v.s.end());
            break;
        case Value::Kind::Float: {
            int64_t bits = 0;
            std::memcpy(&bits, &v.f, 8);
            appendBytes(out, bits);
            break;
        }
        case Value::Kind::Struct:
        case Value::Kind::Array:
            if (v.kind == Value::Kind::Array && v.hostAddr != 0 && v.hostStride > 0) {
                size_t count = static_cast<size_t>(
                    std::max<int64_t>(0, logicalCount(v)) * v.hostStride);
                size_t start = out.size();
                out.resize(start + count);
                std::memcpy(out.data() + start, reinterpret_cast<void*>(v.hostAddr),
                            count);
                break;
            }
            if (v.kind == Value::Kind::Array) {
                // An alias view holds no elements of its own.
                for (int64_t i = 0; i < logicalCount(v); ++i) {
                    if (const Value* item = arrayElementAt(v, i)) {
                        flattenValue(*item, out);
                    }
                }
                break;
            }
            for (auto& item : v.items) flattenValue(item, out);
            break;
        default: break;
        }
    }

    int64_t readBytes(const std::vector<uint8_t>& bytes, size_t& pos, size_t size) {
        int64_t value = 0;
        for (size_t i = 0; i < size; ++i) {
            if (pos < bytes.size()) value |= static_cast<int64_t>(bytes[pos++]) << (i * 8);
        }
        return value;
    }

    void restoreValue(Value& dest, const std::vector<uint8_t>& bytes, size_t& pos) {
        if (dest.kind != Value::Kind::Struct || !dest.structDecl) return;
        dest.items.resize(dest.structDecl->fields.size());
        for (size_t i = 0; i < dest.structDecl->fields.size(); ++i) {
            Type* fieldType = dest.structDecl->fields[i].type;
            if (fieldType && fieldType->kind == TypeKind::Struct) {
                dest.items[i].kind = Value::Kind::Struct;
                dest.items[i].structDecl = fieldType->structDecl;
                restoreValue(dest.items[i], bytes, pos);
            } else if (fieldType && fieldType->kind == TypeKind::Array) {
                // "lanes: [N] T": one value per element, not one integer for the
                // whole array.
                Value array = makeDefault(fieldType);
                size_t elemSize = typeSize(fieldType->elem);
                for (size_t k = 0; k < array.items.size(); ++k) {
                    array.items[k] = intValue(readBytes(bytes, pos, elemSize));
                }
                dest.items[i] = array;
            } else {
                dest.items[i] = intValue(readBytes(bytes, pos, typeSize(fieldType)));
            }
        }
    }

    // A procedure body that was never type-checked still knows its struct type,
    // so fall back to the declaration order when no field index was recorded.
    int fieldIndexByName(const Value& base, const std::string& name) {
        if (!base.structDecl) return -1;
        for (size_t i = 0; i < base.structDecl->fields.size(); ++i) {
            if (base.structDecl->fields[i].name == name) return static_cast<int>(i);
        }
        return -1;
    }

    // Union members share storage in the compiled program: a write through one
    // member is visible through every other. The compile-time value keeps one
    // slot per member, so writing one member encodes its bytes and decodes them
    // into the remaining slots.
    void encodeValue(Type* t, const Value& v, std::vector<uint8_t>& out) {
        if (!t) {
            appendBytes(out, v.i);
            return;
        }
        switch (t->kind) {
        case TypeKind::Bool:
            out.push_back((v.kind == Value::Kind::Bool ? v.b : v.i != 0) ? 1 : 0);
            return;
        case TypeKind::Enum: {
            Type* underlying = t->enumDecl ? t->enumDecl->underlyingType : nullptr;
            if (underlying) {
                encodeValue(underlying, v, out);
                return;
            }
            appendBytes(out, v.i);
            return;
        }
        case TypeKind::Int:
        case TypeKind::Pointer: {
            size_t size = typeSize(t);
            int64_t bits = v.kind == Value::Kind::Float
                               ? static_cast<int64_t>(v.f)
                           : v.kind == Value::Kind::Bool ? (v.b ? 1 : 0)
                                                         : v.i;
            for (size_t i = 0; i < size; ++i) {
                out.push_back(static_cast<uint8_t>((bits >> (8 * i)) & 0xff));
            }
            return;
        }
        case TypeKind::String: {
            // A "string" is { count, data }: the bytes get their own host block.
            int64_t count = static_cast<int64_t>(v.s.size());
            int64_t address = 0;
            if (count > 0) {
                void* memory = std::malloc(static_cast<size_t>(count));
                std::memcpy(memory, v.s.data(), static_cast<size_t>(count));
                hostBlocks_[reinterpret_cast<uint64_t>(memory)] =
                    static_cast<size_t>(count);
                address = reinterpret_cast<int64_t>(memory);
            }
            appendBytes(out, count);
            appendBytes(out, address);
            return;
        }
        case TypeKind::Slice:
        case TypeKind::DynArray: {
            int64_t count = logicalCount(v);
            int64_t address = v.hostAddr;
            if (address == 0 && count > 0 && t->elem) {
                size_t bytes = typeSize(t->elem) * static_cast<size_t>(count);
                void* memory = std::malloc(bytes > 0 ? bytes : 1);
                hostBlocks_[reinterpret_cast<uint64_t>(memory)] = bytes;
                std::vector<uint8_t> elements;
                for (auto& item : v.items) encodeValue(t->elem, item, elements);
                if (elements.size() < bytes) elements.resize(bytes, 0);
                std::memcpy(memory, elements.data(), bytes);
                address = reinterpret_cast<int64_t>(memory);
            }
            appendBytes(out, count);
            appendBytes(out, address);
            return;
        }
        case TypeKind::Float: {
            if (t->bits == 32) {
                float narrow = static_cast<float>(v.kind == Value::Kind::Float
                                                      ? v.f
                                                      : static_cast<double>(v.i));
                uint32_t bits = 0;
                std::memcpy(&bits, &narrow, sizeof(bits));
                for (size_t i = 0; i < 4; ++i) {
                    out.push_back(static_cast<uint8_t>((bits >> (8 * i)) & 0xff));
                }
            } else {
                double wide =
                    v.kind == Value::Kind::Float ? v.f : static_cast<double>(v.i);
                uint64_t bits = 0;
                std::memcpy(&bits, &wide, sizeof(bits));
                for (size_t i = 0; i < 8; ++i) {
                    out.push_back(static_cast<uint8_t>((bits >> (8 * i)) & 0xff));
                }
            }
            return;
        }
        case TypeKind::Struct: {
            if (!t->structDecl) return;
            if (t->structDecl->isUnion) {
                // Every member holds the same bytes; the first one is enough.
                size_t start = out.size();
                if (!t->structDecl->fields.empty() && !v.items.empty()) {
                    encodeValue(t->structDecl->fields[0].type, v.items[0], out);
                }
                size_t width = typeSize(t);
                if (out.size() - start < width) out.resize(start + width, 0);
                return;
            }
            for (size_t i = 0; i < t->structDecl->fields.size() && i < v.items.size(); ++i) {
                encodeValue(t->structDecl->fields[i].type, v.items[i], out);
            }
            return;
        }
        case TypeKind::Array:
            if (v.hostAddr != 0 && v.hostStride > 0) {
                size_t count = static_cast<size_t>(
                    std::max<int64_t>(0, logicalCount(v)) * v.hostStride);
                size_t start = out.size();
                out.resize(start + count);
                std::memcpy(out.data() + start, reinterpret_cast<void*>(v.hostAddr),
                            count);
                return;
            }
            for (auto& item : v.items) encodeValue(t->elem, item, out);
            return;
        default:
            appendBytes(out, v.i);
            return;
        }
    }

    void decodeValue(Type* t, const std::vector<uint8_t>& bytes, size_t& pos, Value& dest) {
        if (!t) {
            dest = intValue(readBytes(bytes, pos, 8));
            return;
        }
        switch (t->kind) {
        case TypeKind::Bool:
            dest = boolValue(readBytes(bytes, pos, 1) != 0);
            return;
        case TypeKind::Enum: {
            Type* underlying = t->enumDecl ? t->enumDecl->underlyingType : nullptr;
            if (underlying) {
                decodeValue(underlying, bytes, pos, dest);
                return;
            }
            dest = intValue(readBytes(bytes, pos, 8));
            return;
        }
        case TypeKind::Int:
            dest = intValue(readBytes(bytes, pos, typeSize(t)));
            return;
        case TypeKind::Pointer: {
            Value pointer;
            pointer.kind = Value::Kind::Pointer;
            pointer.i = readBytes(bytes, pos, typeSize(t));
            pointer.pointerElem = t->elem;
            dest = pointer;
            return;
        }
        case TypeKind::String: {
            int64_t count = readBytes(bytes, pos, 8);
            int64_t address = readBytes(bytes, pos, 8);
            std::string text;
            if (count > 0 && count <= 100000000 && address != 0) {
                // A stale block can leave a garbage pointer in a string field;
                // reading it would fault instead of failing the program.
                if (hostRangeMapped(address, static_cast<size_t>(count))) {
                    text.resize(static_cast<size_t>(count));
                    std::memcpy(text.data(), reinterpret_cast<void*>(address),
                                static_cast<size_t>(count));
                }
            } else if (count > 100000000 && debugStackEnabled()) {
                std::fprintf(stderr, "[hostString] addr=%llx count=%lld\n",
                             static_cast<unsigned long long>(address),
                             static_cast<long long>(count));
            }
            dest = stringValue(std::move(text));
            return;
        }
        case TypeKind::Slice:
        case TypeKind::DynArray: {
            int64_t count = readBytes(bytes, pos, 8);
            int64_t address = readBytes(bytes, pos, 8);
            if (count < 0 || count > 100000000) {
                if (debugStackEnabled()) {
                    std::fprintf(stderr, "[hostSlice] addr=%llx count=%lld elem=%s\n",
                                 static_cast<unsigned long long>(address),
                                 static_cast<long long>(count),
                                 t->elem ? typeName(t->elem).c_str() : "?");
                }
                count = 0;
                address = 0;
            }
            dest = hostArrayValue(address, t->elem, count);
            return;
        }
        case TypeKind::Float: {
            if (t->bits == 32) {
                uint32_t bits = static_cast<uint32_t>(readBytes(bytes, pos, 4));
                float narrow = 0;
                std::memcpy(&narrow, &bits, sizeof(narrow));
                dest = floatValue(static_cast<double>(narrow));
            } else {
                uint64_t bits = static_cast<uint64_t>(readBytes(bytes, pos, 8));
                double wide = 0;
                std::memcpy(&wide, &bits, sizeof(wide));
                dest = floatValue(wide);
            }
            return;
        }
        case TypeKind::Struct: {
            Value result = makeDefault(t);
            if (t->structDecl && t->structDecl->isUnion) {
                // The union occupies its widest member; read the first member's
                // bytes and let the shared-storage rule fill the others.
                size_t start = pos;
                result.items.resize(t->structDecl->fields.size());
                if (!t->structDecl->fields.empty()) {
                    decodeValue(t->structDecl->fields[0].type, bytes, pos, result.items[0]);
                    syncUnionMember(result, 0);
                }
                dest = std::move(result);
                pos = start + typeSize(t);
                return;
            }
            if (t->structDecl) {
                result.items.resize(t->structDecl->fields.size());
                for (size_t i = 0; i < t->structDecl->fields.size(); ++i) {
                    decodeValue(t->structDecl->fields[i].type, bytes, pos, result.items[i]);
                }
            }
            dest = std::move(result);
            return;
        }
        case TypeKind::Array: {
            Value result = makeDefault(t);
            for (auto& item : result.items) decodeValue(t->elem, bytes, pos, item);
            dest = std::move(result);
            return;
        }
        default:
            dest = intValue(readBytes(bytes, pos, 8));
            return;
        }
    }

    void syncUnionMember(Value& base, int written) {
        if (base.kind != Value::Kind::Struct || !base.structDecl ||
            !base.structDecl->isUnion) {
            return;
        }
        auto& fields = base.structDecl->fields;
        if (written < 0 || static_cast<size_t>(written) >= fields.size() ||
            static_cast<size_t>(written) >= base.items.size()) {
            return;
        }
        Type* writtenType = fields[static_cast<size_t>(written)].type;
        if (!writtenType) return;
        std::vector<uint8_t> bytes;
        encodeValue(writtenType, base.items[static_cast<size_t>(written)], bytes);
        for (size_t i = 0; i < fields.size(); ++i) {
            if (static_cast<int>(i) == written || !fields[i].type) continue;
            if (static_cast<size_t>(i) >= base.items.size()) continue;
            size_t need = typeSize(fields[i].type);
            if (bytes.size() < need) bytes.resize(need, 0);
            size_t pos = 0;
            decodeValue(fields[i].type, bytes, pos, base.items[i]);
        }
    }

    // "#overlay (other) field: T" puts two struct members at one offset
    // (SCOPE_ID's "Value" over "anon_struct"), so writing one must show through
    // the other, exactly like a union member.
    void syncSharedMembers(Value& base, int written) {
        if (base.kind != Value::Kind::Struct || !base.structDecl) return;
        if (base.structDecl->isUnion) {
            syncUnionMember(base, written);
            return;
        }
        ensureStructLayout(base.structDecl);
        auto& fields = base.structDecl->fields;
        if (written < 0 || static_cast<size_t>(written) >= fields.size() ||
            static_cast<size_t>(written) >= base.items.size()) {
            return;
        }
        const StructFieldDecl& writtenField = fields[static_cast<size_t>(written)];
        const int64_t offset = writtenField.offset;
        // Only an explicit "#overlay"/"#place" makes members share memory; equal
        // offsets in a struct that is not laid out yet mean nothing.
        bool shared = !writtenField.placeTarget.empty();
        if (!shared) {
            for (size_t i = 0; i < fields.size() && !shared; ++i) {
                if (static_cast<int>(i) != written && !fields[i].placeTarget.empty() &&
                    fields[i].offset == offset) {
                    shared = true;
                }
            }
        }
        if (!shared) return;
        Type* writtenType = fields[static_cast<size_t>(written)].type;
        if (!writtenType) return;
        std::vector<uint8_t> bytes;
        encodeValue(writtenType, base.items[static_cast<size_t>(written)], bytes);
        for (size_t i = 0; i < fields.size(); ++i) {
            if (static_cast<int>(i) == written || !fields[i].type) continue;
            if (fields[i].offset != offset) continue;
            if (i >= base.items.size()) continue;
            size_t need = typeSize(fields[i].type);
            if (bytes.size() < need) bytes.resize(need, 0);
            size_t pos = 0;
            decodeValue(fields[i].type, bytes, pos, base.items[i]);
        }
    }

    Value& lvalue(Expr* expr) {
        if (auto* e = kindCast<IdentExpr>(expr)) {
            if (Value* found = findVarCached(e, e->name)) return *found;
            if (Value* found = findUsingMember(e->name)) return *found;
            if (e->var && e->var->isGlobal) return globalVar(e->var);
            fail(e->loc, "'" + e->name + "' is not a compile-time variable");
        }
        if (auto* e = kindCast<MemberExpr>(expr)) {
            Value* basePtr = nullptr;
            try {
                basePtr = &lvalue(e->base.get());
            } catch (const CompileError&) {
                basePtr = nullptr;
            }
            if (!basePtr) {
                // A base that is not a place ("cast(*T) memory"): keep the value
                // in the stable temporary storage and write through it.
                tempValues_.push_back(eval(e->base.get()));
                placeAlive_[&tempValues_.back()] = ++placeGeneration_;
                basePtr = &tempValues_.back();
            }
            Value& baseRef = *basePtr;
            // A pointer value names the element it addresses ("bucket.data"
            // where "bucket" came from an array of *My_Bucket). A host pointer
            // names the bytes at its address.
            Value* resolvedPtr = targetOf(baseRef);
            if (!resolvedPtr && isHostPointer(baseRef)) {
                Type* pointee = hostElemType(baseRef, e->base->type);
                if (pointee) resolvedPtr = &hostPlace(baseRef.i, pointee, "lv-member")->value;
            }
            Value& resolved = resolvedPtr ? *resolvedPtr : baseRef;
            Value* view = usingBaseView(resolved, e->base->type);
            Value& base = view ? *view : resolved;
            // "array.data" denotes the array's storage, which the compile-time
            // value holds directly ("memcpy(words.data, *mask, ...)").
            if (e->isData && (base.kind == Value::Kind::Array ||
                              base.kind == Value::Kind::ConstantStorage)) {
                return base;
            }
            if (base.kind == Value::Kind::Node && base.node) {
                return nodeField(base.node.get(), e->name);
            }
            if (base.kind != Value::Kind::Struct) {
                std::string debugStack;
                for (auto* p : procStack_) debugStack += p->name + " < ";
                std::string debugBase = e->base->type ? e->base->type->name : "?";
                fail(e->loc, "field access needs a compile-time struct value [." +
                                 e->name + " on " + debugBase + " via " + debugStack + "]");
            }
            if (!e->fieldPath.empty()) {
                // Walk "using" subobjects ("context.logger" through "base").
                Value* current = &base;
                bool walkable = true;
                for (int step : e->fieldPath) {
                    if (!current || current->kind != Value::Kind::Struct || step < 0 ||
                        static_cast<size_t>(step) >= current->items.size()) {
                        walkable = false;
                        break;
                    }
                    current = &current->items[static_cast<size_t>(step)];
                }
                if (walkable) return *current;
                // The path was recorded for another type of the same expression
                // (a shared node); fall back to the value's own layout.
            }
            int index = e->fieldIndex;
            if (index < 0 || static_cast<size_t>(index) >= base.items.size()) {
                index = fieldIndexByName(base, e->name);
            }
            if (index < 0 || static_cast<size_t>(index) >= base.items.size()) {
                // A struct-body constant ("context.default_allocator") is
                // materialized in stable temporary storage: growing the struct's
                // own items vector here would move the fields, invalidating the
                // pointers that name them ("*table" passed across calls).
                if (Expr* constant = structBodyConstant(base.structDecl, e->name)) {
                    tempValues_.push_back(eval(constant));
                    Value* slot = &tempValues_.back();
                    placeAlive_[slot] = ++placeGeneration_;
                    return *slot;
                }
                fail(e->loc, "unknown field '" + e->name + "' in '" +
                                 (base.structDecl ? base.structDecl->name
                                                  : std::string("<no type>")) + "'");
            }
            return base.items[static_cast<size_t>(index)];
        }
        if (auto* e = kindCast<CastExpr>(expr)) {
            // "(cast(*u16) ptr).* = word": a cast to a pointer names the bytes
            // at that host address. Other casts name no storage, so they keep
            // the value model (a read falls back to the deref evaluation).
            Value cast = firstValue(eval(expr));
            if (isHostPointer(cast)) {
                tempValues_.push_back(std::move(cast));
                Value* slot = &tempValues_.back();
                placeAlive_[slot] = ++placeGeneration_;
                return *slot;
            }
            // A cast of a pointer value keeps naming the storage that pointer
            // names ("cast(*Base) derived.* = ...").
            if (Value* target = targetOf(cast)) return *target;
            fail(e->loc, "cast expression does not name storage");
        }
        if (auto* e = kindCast<UnaryExpr>(expr)) {
            // "ptr.*" parses as '<<': write through the place the pointer
            // names when it has one.
            if (e->op == Tok::Star || e->op == Tok::Shl || e->valueDeref) {
                Value& direct = lvalue(e->operand.get());
                if (Value* target = targetOf(direct)) return *target;
                if (isHostPointer(direct)) {
                    Type* pointee = hostElemType(direct, e->operand->type);
                    if (pointee) return hostPlace(direct.i, pointee, "lv-star")->value;
                }
                return direct;
            }
        }
        if (auto* e = kindCast<IndexExpr>(expr)) {
            // "obj[i]" through a user-defined "operator *[]": the operator
            // returns the element's address.
            if (e->pointerIndex && e->overload) {
                Value base = eval(e->base.get());
                Value slot = eval(e->index.get());
                tempValues_.push_back(callProc(e->overload, {std::move(base), std::move(slot)}));
                Value& produced = tempValues_.back();
                placeAlive_[&produced] = ++placeGeneration_;
                if (Value* target = targetOf(produced)) return *target;
                return produced;
            }
            // The index may call something that grows the locals, so evaluate
            // it before taking a reference into the array.
            int64_t index = asInt(eval(e->index.get()));
            Value* basePtr = nullptr;
            try {
                basePtr = &lvalue(e->base.get());
            } catch (const CompileError&) {
                basePtr = nullptr;
            }
            if (!basePtr) {
                tempValues_.push_back(eval(e->base.get()));
                placeAlive_[&tempValues_.back()] = ++placeGeneration_;
                basePtr = &tempValues_.back();
            }
            Value& base = *basePtr;
            // "p[i]" where "p" points into host memory.
            if (isHostPointer(base)) {
                Type* elem = hostElemType(base, e->base->type);
                if (!elem) fail(e->loc, "cannot index an untyped pointer at compile time");
                HostPlace* place = hostPlace(
                    base.i + index * static_cast<int64_t>(alignUp(hostSize(elem), hostAlign(elem))),
                    elem, "lv-index");
                return place->value;
            }
            // A slice built over host memory: the memory is the storage.
            if (base.kind == Value::Kind::Array && base.hostAddr != 0 &&
                base.hostStride > 0) {
                if (index < 0 || index >= logicalCount(base)) {
                    fail(e->loc, "array index out of bounds at compile time");
                }
                return hostArrayElementRef(base, index);
            }
            Value* container = nullptr;
            int64_t baseIndex = 0;
            // A pointer into an array's value-model storage ("arr.data + i")
            // names that array's slot i, not the element alone: writes through
            // it must reach the array the pointer came from.
            if (base.kind == Value::Kind::Pointer && base.pointee && base.pointeeArray &&
                base.pointee->kind == Value::Kind::Array) {
                container = base.pointee;
                baseIndex = base.pointeeIndex < 0 ? 0 : base.pointeeIndex;
            }
            // A slice view writes into the storage it was made from.
            if (!container && base.kind == Value::Kind::Array && base.pointee &&
                base.pointeeArray && base.pointee->kind == Value::Kind::Array) {
                container = base.pointee;
                baseIndex = base.pointeeIndex < 0 ? 0 : base.pointeeIndex;
            }
            Value* owner = container ? nullptr : targetOf(base);
            if (owner && owner->kind == Value::Kind::Array && base.pointee &&
                base.pointeeArray) {
                container = owner;
                baseIndex = base.pointeeIndex < 0 ? 0 : base.pointeeIndex;
            } else if (owner && owner->kind == Value::Kind::Array) {
                container = owner;
            }
            if (container) {
                int64_t at = baseIndex + index;
                if (at < 0 || static_cast<size_t>(at) >= container->items.size()) {
                    fail(e->loc, "array index out of bounds at compile time");
                }
                lastElementOwner_ = container;
                lastElementIndex_ = at;
                lastElementPlace_ = &container->items[static_cast<size_t>(at)];
                return *lastElementPlace_;
            }
            if (base.kind != Value::Kind::Array &&
                base.kind != Value::Kind::ConstantStorage) {
                fail(e->loc, "compile-time indexing needs an array");
            }
            if (index < 0 || static_cast<size_t>(index) >= base.items.size()) {
                fail(e->loc, "array index out of bounds at compile time");
            }
            lastElementOwner_ = &base;
            lastElementIndex_ = index;
            lastElementPlace_ = &base.items[static_cast<size_t>(index)];
            return *lastElementPlace_;
        }
        fail(expr->loc, std::string("expression is not assignable at compile time [") +
                            typeid(*expr).name() + "]");
    }

    // The place an expression names, or null when it is not a place.
    Value* lvalueOrNull(Expr* expr) {
        try {
            return &lvalue(expr);
        } catch (const CompileError&) {
            return nullptr;
        }
    }

    // A place expression without calls or other side effects, so the read fast
    // paths can take its address instead of evaluating a copy of its value.
    static bool isSimplePlaceExpr(Expr* expr) {
        if (!expr) return false;
        if (kindCast<IdentExpr>(expr)) return true;
        if (auto* member = kindCast<MemberExpr>(expr)) {
            if (member->isCount || member->isData || member->isAllocated ||
                member->isDynAllocator || member->isReflection || member->isType ||
                member->moduleProc || member->isEnumValue || member->isConstant ||
                member->moduleVar) {
                return false;
            }
            return isSimplePlaceExpr(member->base.get());
        }
        if (auto* unary = kindCast<UnaryExpr>(expr)) {
            return (unary->op == Tok::Star || unary->op == Tok::Shl || unary->valueDeref) &&
                   isSimplePlaceExpr(unary->operand.get());
        }
        if (auto* index = kindCast<IndexExpr>(expr)) {
            return !index->overload && isSimplePlaceExpr(index->base.get());
        }
        return false;
    }

    Value* simplePlaceOf(Expr* expr) {
        if (!isSimplePlaceExpr(expr)) return nullptr;
        return lvalueOrNull(expr);
    }

    // A compile-time pointer is the pointed-to value itself. When it is statically
    // a "*Base" but holds a struct derived from Base ("cast(*Message_Typechecked)
    // message" viewed again as "*Message"), its Base lives in the "#as using"
    // field; member access on the base reads through that field.
    static Value* usingBaseView(Value& value, Type* declared) {
        if (value.kind != Value::Kind::Struct || !declared) return nullptr;
        Type* target = declared;
        if (target->kind == TypeKind::Pointer) target = target->elem;
        if (!target || target->kind != TypeKind::Struct || !target->structDecl) return nullptr;
        if (value.structDecl == target->structDecl || !value.structDecl) return nullptr;
        for (size_t i = 0; i < value.structDecl->fields.size() && i < value.items.size(); ++i) {
            auto& field = value.structDecl->fields[i];
            if (!field.isUsing || !field.type || field.type->kind != TypeKind::Struct) continue;
            if (field.type->structDecl == target->structDecl) return &value.items[i];
        }
        return nullptr;
    }

    Value& globalVar(VarDecl* var) {
        auto found = globals_.find(var);
        if (found != globals_.end()) return found->second;
        Value value = var->init ? convert(eval(var->init.get()), var->type)
                                : makeDefault(var->type);
        auto& slot = globals_[var];
        slot = std::move(value);
        placeAlive_[&slot] = ++placeGeneration_;
        return slot;
    }

    // The program's "context" global. Compile-time code reads it and
    // "push_context" replaces it for a block's duration.
    VarDecl* contextDecl_ = nullptr;
    bool contextDeclLookedUp_ = false;
    Value* contextGlobalValue() {
        if (!contextDeclLookedUp_) {
            contextDeclLookedUp_ = true;
            for (auto& global : program_.globals) {
                if (global && global->name == "context") {
                    contextDecl_ = global.get();
                    break;
                }
            }
        }
        if (!contextDecl_) return nullptr;
        return &globalVar(contextDecl_);
    }

    static std::string stringFieldOf(const Value& value, const char* name) {
        const Value* field = structField(value, name);
        return field && field->kind == Value::Kind::String ? field->s : std::string();
    }

    // Reports a message through the logger compile-time code installed
    // ("context.logger"), the way module code would at run time.
    void logCompileTimeMessage(const std::string& text, bool error) {
        if (text.empty()) return;
        Value* context = contextGlobalValue();
        if (!context || context->kind != Value::Kind::Struct) return;
        const Value* logger = structField(*context, "logger");
        if (!logger || logger->kind != Value::Kind::Proc || !logger->proc) return;
        Value info = makeStructValue("Log_Info");
        setStructField(info, "common_flags", intValue(error ? 1 : 0));
        Value data;
        data.kind = Value::Kind::Pointer;
        try {
            callProc(logger->proc, {stringValue(text), std::move(data), std::move(info)});
        } catch (const CompileError&) {
            // A logger that cannot run at compile time must not fail the build.
        }
    }

    // Runs "executable" with "args" for compile-time code ("Autorun.run_native").
    void runNativeAtCompileTime(const std::string& executable,
                                const std::vector<std::string>& args) {
        if (executable.empty()) {
            logCompileTimeMessage("Autorun executable path cannot be resolved\n", true);
            return;
        }
        std::error_code ec;
        std::filesystem::path path(executable);
        if (!std::filesystem::exists(path, ec)) {
            path = std::filesystem::path(executable + ".exe");
        }
        if (!std::filesystem::exists(path, ec)) {
            logCompileTimeMessage("Autorun executable path cannot be resolved\n", true);
            return;
        }
        std::string command = quoteProcessArgument(path.string());
        for (const std::string& arg : args) {
            command += " ";
            command += quoteProcessArgument(arg);
        }
        std::string ignored;
        int code = runProcessCommand(command, &ignored);
        if (code != 0) {
            logCompileTimeMessage(
                "Autorun process failed: exit " + std::to_string(code) + "\n", true);
        }
    }

    // Builds a workspace's source into its output executable when the build
    // reports completion. The build runs the compiler again in a child process
    // (its output is captured so it does not reach this program's stdout).
    void buildWorkspaceExecutable(int64_t handle, HostWorkspace& workspace) {
        if (workspace.built) return;
        workspace.built = true;
        if (workspace.source.empty()) return;
        auto optionsIt = workspaceBuildOptions_.find(handle);
        if (optionsIt == workspaceBuildOptions_.end()) return;
        std::string outputPath = stringFieldOf(optionsIt->second, "output_path");
        std::string outputName =
            stringFieldOf(optionsIt->second, "output_executable_name");
        if (outputName.empty()) return;
        std::filesystem::path executable = outputName;
        if (!executable.is_absolute() && !outputPath.empty()) {
            executable = std::filesystem::path(outputPath) / executable;
        }
        std::filesystem::path source = std::filesystem::temp_directory_path() /
            ("dai_workspace_" + std::to_string(handle) + "_" +
             std::to_string(currentProcessIdValue()) + ".jai");
        {
            std::ofstream out(source, std::ios::binary);
            if (!out) {
                workspace.buildOk = false;
                return;
            }
            out.write(workspace.source.data(),
                      static_cast<std::streamsize>(workspace.source.size()));
        }
        std::error_code ec;
        if (!executable.parent_path().empty()) {
            std::filesystem::create_directories(executable.parent_path(), ec);
        }
        std::string compiler = currentExecutablePath();
        if (compiler.empty()) {
            workspace.buildOk = false;
            std::filesystem::remove(source, ec);
            return;
        }
        std::string command = quoteProcessArgument(compiler) + " -exe " +
                              quoteProcessArgument(executable.string()) + " " +
                              quoteProcessArgument(source.string());
        std::string ignored;
        int code = runProcessCommand(command, &ignored);
        if (code != 0) workspace.buildOk = false;
        std::filesystem::remove(source, ec);
    }

    Value evalBinary(Tok op, Value a, Value b, const SourceLoc& loc,
                     Type* operandType = nullptr) {
        if (op == Tok::AmpAmp || op == Tok::PipePipe) {
            // Conditions use Jai's truthiness ("while rest.count && ...").
            bool left = asCondition(a, loc);
            bool right = asCondition(b, loc);
            return boolValue(op == Tok::AmpAmp ? (left && right) : (left || right));
        }

        if (a.kind == Value::Kind::Type || b.kind == Value::Kind::Type) {
            // "T == Tag.types[i]": a type name used as a value compares equal to
            // the same type from a "[]Type" array.
            if (op != Tok::EqEq && op != Tok::NotEq) {
                fail(loc, "unsupported type operation at compile time");
            }
            auto nameOf = [](const Value& v) -> std::string {
                if (v.kind == Value::Kind::Type) {
                    return v.runtimeType ? typeName(v.runtimeType) : "";
                }
                if (v.kind == Value::Kind::String) return v.s;
                return "";
            };
            std::string an = nameOf(a);
            std::string bn = nameOf(b);
            if (a.kind == Value::Kind::Type && b.kind == Value::Kind::Type &&
                a.runtimeType && b.runtimeType) {
                bool equal = a.runtimeType == b.runtimeType || an == bn;
                return boolValue(op == Tok::EqEq ? equal : !equal);
            }
            bool equal = !an.empty() && an == bn;
            return boolValue(op == Tok::EqEq ? equal : !equal);
        }

        // "p0 != first.data.data": ".data" on a compile-time array names the
        // array itself, while the other side stands for its first element.
        if (op == Tok::EqEq || op == Tok::NotEq) {
            auto asElement = [](const Value& v) -> const Value* {
                if (v.kind == Value::Kind::Array && !v.items.empty()) return &v.items.front();
                return nullptr;
            };
            const Value* ae = asElement(a);
            const Value* be = asElement(b);
            if (ae || be) {
                const Value& x = ae ? *ae : a;
                const Value& y = be ? *be : b;
                bool equal = false;
                if (x.kind == Value::Kind::Int && y.kind == Value::Kind::Int) {
                    equal = x.i == y.i;
                } else if (x.kind == Value::Kind::Bool && y.kind == Value::Kind::Bool) {
                    equal = x.b == y.b;
                } else if (x.kind == Value::Kind::Float && y.kind == Value::Kind::Float) {
                    equal = x.f == y.f;
                } else if (x.kind == Value::Kind::Pointer && y.kind == Value::Kind::Pointer) {
                    equal = x.i == y.i;
                } else {
                    equal = x.kind == y.kind && x.kind == Value::Kind::Void;
                }
                return boolValue(op == Tok::EqEq ? equal : !equal);
            }
        }

        // A compile-time pointer is the pointed-to value itself, so
        // "storage.data + offset" on a struct's constant blob selects the
        // constant at that slot.
        if ((op == Tok::Plus || op == Tok::Minus) &&
            a.kind == Value::Kind::ConstantStorage &&
            (b.kind == Value::Kind::Int || b.kind == Value::Kind::Bool)) {
            int64_t index = asInt(b);
            if (op == Tok::Minus) index = -index;
            if (index < 0 || static_cast<size_t>(index) >= a.items.size()) {
                fail(loc, "constant storage offset is out of range");
            }
            return a.items[static_cast<size_t>(index)];
        }

        // "array.data + i": pointer arithmetic into a compile-time array yields
        // the element at that slot (the pointer model stores the element itself).
        if ((op == Tok::Plus || op == Tok::Minus) &&
            a.kind == Value::Kind::Array &&
            (b.kind == Value::Kind::Int || b.kind == Value::Kind::Bool)) {
            int64_t index = asInt(b);
            if (op == Tok::Minus) index = -index;
            if (index >= 0 && static_cast<size_t>(index) < a.items.size()) {
                return a.items[static_cast<size_t>(index)];
            }
            fail(loc, "array pointer offset is out of range");
        }

        // "ptr + i" / "ptr - i" on a host pointer moves by whole elements.
        if ((op == Tok::Plus || op == Tok::Minus) && isHostPointer(a) &&
            (b.kind == Value::Kind::Int || b.kind == Value::Kind::Bool)) {
            int64_t delta = asInt(b);
            if (op == Tok::Minus) delta = -delta;
            int64_t stride =
                a.pointerElem
                    ? static_cast<int64_t>(alignUp(hostSize(a.pointerElem), hostAlign(a.pointerElem)))
                    : 1;
            Value r = a;
            r.i = a.i + delta * stride;
            return r;
        }
        if (op == Tok::Plus && isHostPointer(b) &&
            (a.kind == Value::Kind::Int || a.kind == Value::Kind::Bool)) {
            int64_t stride =
                b.pointerElem
                    ? static_cast<int64_t>(alignUp(hostSize(b.pointerElem), hostAlign(b.pointerElem)))
                    : 1;
            Value r = b;
            r.i = b.i + asInt(a) * stride;
            return r;
        }

        // "ptr + i" / "ptr - i" on a compile-time pointer with provenance moves
        // along the storage it addresses ("bucket.data.data + slot").
        if ((op == Tok::Plus || op == Tok::Minus) &&
            a.kind == Value::Kind::Pointer && a.pointee &&
            (b.kind == Value::Kind::Int || b.kind == Value::Kind::Bool)) {
            int64_t delta = asInt(b);
            if (op == Tok::Minus) delta = -delta;
            Value r = a;
            r.pointeeIndex = (a.pointeeIndex < 0 ? 0 : a.pointeeIndex) + delta;
            return r;
        }
        if (op == Tok::Plus && b.kind == Value::Kind::Pointer && b.pointee &&
            (a.kind == Value::Kind::Int || a.kind == Value::Kind::Bool)) {
            Value r = b;
            r.pointeeIndex = (b.pointeeIndex < 0 ? 0 : b.pointeeIndex) + asInt(a);
            return r;
        }

        // Two compile-time pointers with provenance compare by the place they
        // address, not by the value stored there.
        if ((op == Tok::EqEq || op == Tok::NotEq) && (a.pointee || b.pointee)) {
            bool equal = a.pointee && b.pointee && a.pointee == b.pointee &&
                         a.pointeeIndex == b.pointeeIndex &&
                         a.pointeeArray == b.pointeeArray;
            return boolValue(op == Tok::EqEq ? equal : !equal);
        }

        if ((op == Tok::EqEq || op == Tok::NotEq) &&
            (a.kind == Value::Kind::Pointer || b.kind == Value::Kind::Pointer ||
             a.kind == Value::Kind::Proc || b.kind == Value::Kind::Proc)) {
            if (debugStackEnabled()) {
                std::fprintf(stderr, "[ptrcmp] a.kind=%d a.i=%llx b.kind=%d b.i=%llx\n",
                             static_cast<int>(a.kind),
                             static_cast<unsigned long long>(a.i),
                             static_cast<int>(b.kind),
                             static_cast<unsigned long long>(b.i));
            }
            // "memory != null": compile-time pointers compare against null.
            auto isNull = [](const Value& v) {
                if (v.kind == Value::Kind::Pointer) return v.i == 0 && !v.pointee;
                if (v.kind == Value::Kind::Proc) return v.proc == nullptr;
                if (v.kind == Value::Kind::String) return v.s.empty();
                // Reflection values stand for pointers too ("block != null").
                if (v.kind == Value::Kind::Node) return v.node == nullptr;
                if (v.kind == Value::Kind::Code) return v.code == nullptr;
                if (v.kind == Value::Kind::Type) return v.runtimeType == nullptr;
                return false;
            };
            bool equal;
            if (isNull(a) || isNull(b)) {
                equal = isNull(a) && isNull(b);
            } else {
                equal = a.i == b.i && a.kind == b.kind;
            }
            return boolValue(op == Tok::EqEq ? equal : !equal);
        }

        // Compile-time pointers stand for the pointed-to value, so comparing two
        // of them (find_heap_locked: "*state.public_heap == heap") compares the
        // structures; a bounded deep compare keeps that terminating even when
        // they hold long lists.
        if ((op == Tok::EqEq || op == Tok::NotEq) &&
            (a.kind == Value::Kind::Struct || a.kind == Value::Kind::Array ||
             a.kind == Value::Kind::Tuple)) {
            std::function<bool(const Value&, const Value&, int)> same =
                [&](const Value& x, const Value& y, int depth) -> bool {
                if (depth > 32) return true;
                if (x.kind != y.kind) return false;
                switch (x.kind) {
                case Value::Kind::Void: return true;
                case Value::Kind::Int: return x.i == y.i;
                case Value::Kind::Float: return x.f == y.f;
                case Value::Kind::Bool: return x.b == y.b;
                case Value::Kind::String: return x.s == y.s;
                case Value::Kind::Pointer: return x.i == y.i;
                case Value::Kind::Proc: return x.proc == y.proc;
                case Value::Kind::Code: return x.code == y.code;
                case Value::Kind::Type: return x.runtimeType == y.runtimeType;
                case Value::Kind::Node: return x.node == y.node;
                case Value::Kind::Struct:
                case Value::Kind::Array:
                case Value::Kind::Tuple: {
                    if (x.kind == Value::Kind::Array) {
                        // An alias view holds no elements of its own.
                        int64_t xCount = logicalCount(x);
                        int64_t yCount = logicalCount(y);
                        if (xCount != yCount) return false;
                        for (int64_t i = 0; i < xCount; ++i) {
                            const Value* xi = arrayElementAt(x, i);
                            const Value* yi = arrayElementAt(y, i);
                            if (!xi || !yi) return false;
                            if (!same(*xi, *yi, depth + 1)) return false;
                        }
                        return true;
                    }
                    if (x.items.size() != y.items.size()) return false;
                    for (size_t i = 0; i < x.items.size(); ++i) {
                        if (!same(x.items[i], y.items[i], depth + 1)) return false;
                    }
                    return true;
                }
                }
                return false;
            };
            bool equal = same(a, b, 0);
            return boolValue(op == Tok::EqEq ? equal : !equal);
        }

        // A one-character string ("text[i]", "#char") is its byte value when it
        // meets a non-string operand in integer arithmetic (hashing bytes).
        // A window produced by "s.data + i" keeps its place in the source text
        // and is never a character, even when the window is empty.
        if (a.kind == Value::Kind::String && a.s.size() <= 1 && !a.sourceText &&
            b.kind != Value::Kind::String) {
            a = intValue(a.s.empty() ? 0 : static_cast<unsigned char>(a.s[0]));
        }
        if (b.kind == Value::Kind::String && b.s.size() <= 1 && !b.sourceText &&
            a.kind != Value::Kind::String) {
            b = intValue(b.s.empty() ? 0 : static_cast<unsigned char>(b.s[0]));
        }

        if (a.kind == Value::Kind::String || b.kind == Value::Kind::String) {
            if (op == Tok::Plus && a.kind == Value::Kind::String &&
                b.kind == Value::Kind::String) {
                return stringValue(a.s + b.s);
            }
            if (op == Tok::Plus && a.kind == Value::Kind::String &&
                (b.kind == Value::Kind::Int || b.kind == Value::Kind::Bool)) {
                // "s.data + index": pointer arithmetic on a compile-time string
                // yields the bytes from "index" on, still inside the text the
                // string was sliced from.
                int64_t offset = asInt(b);
                if (offset < 0) offset = 0;
                if (static_cast<size_t>(offset) > a.s.size())
                    offset = static_cast<int64_t>(a.s.size());
                Value moved = stringValue(offset >= static_cast<int64_t>(a.s.size())
                                              ? std::string()
                                              : a.s.substr(static_cast<size_t>(offset)));
                moved.sourceText = a.sourceText ? a.sourceText
                                                : std::make_shared<const std::string>(a.s);
                moved.sourceOffset = a.sourceOffset + offset;
                // A pointer into an addressable string ("s.data + i") keeps
                // naming that string's byte at the shifted place.
                if (a.pointee && a.pointee->kind == Value::Kind::String) {
                    moved.pointee = a.pointee;
                    moved.pointeeIndex =
                        (a.pointeeIndex < 0 ? 0 : a.pointeeIndex) + offset;
                }
                return moved;
            }
            if (op == Tok::Minus && a.kind == Value::Kind::String &&
                (b.kind == Value::Kind::Int || b.kind == Value::Kind::Bool)) {
                // "s.data - n": pointer arithmetic backwards from the window's
                // place in the source text.
                std::shared_ptr<const std::string> source =
                    a.sourceText ? a.sourceText
                                 : std::make_shared<const std::string>(a.s);
                int64_t at = a.sourceOffset - asInt(b);
                if (at < 0) at = 0;
                if (static_cast<size_t>(at) > source->size())
                    at = static_cast<int64_t>(source->size());
                Value moved = stringValue(source->substr(static_cast<size_t>(at)));
                moved.sourceText = source;
                moved.sourceOffset = at;
                if (a.pointee && a.pointee->kind == Value::Kind::String) {
                    moved.pointee = a.pointee;
                    moved.pointeeIndex =
                        std::max<int64_t>(0, (a.pointeeIndex < 0 ? 0 : a.pointeeIndex) - asInt(b));
                }
                return moved;
            }
            if ((op == Tok::EqEq || op == Tok::NotEq) && a.kind == Value::Kind::String &&
                b.kind == Value::Kind::String) {
                bool equal = a.s == b.s;
                return boolValue(op == Tok::EqEq ? equal : !equal);
            }
            if (op == Tok::Minus && a.kind == Value::Kind::String &&
                b.kind == Value::Kind::String) {
                // Pointer difference on compile-time strings ("piece.data +
                // piece.count - names.data"): two windows into the same text
                // subtract their places; otherwise a suffix's start is located
                // by the bytes it still covers.
                if (a.sourceText && b.sourceText && a.sourceText == b.sourceText) {
                    return intValue(a.sourceOffset - b.sourceOffset);
                }
                if (a.s.size() <= b.s.size() &&
                    b.s.compare(b.s.size() - a.s.size(), a.s.size(), a.s) == 0) {
                    return intValue(static_cast<int64_t>(b.s.size() - a.s.size()));
                }
                if (b.s.size() <= a.s.size() &&
                    a.s.compare(a.s.size() - b.s.size(), b.s.size(), b.s) == 0) {
                    return intValue(static_cast<int64_t>(a.s.size() - b.s.size()));
                }
                return intValue(0);
            }
            fail(loc, "unsupported string operation at compile time");
        }

        if (!numeric(a) || !numeric(b)) fail(loc, "unsupported compile-time operand");

        bool useFloat = a.kind == Value::Kind::Float || b.kind == Value::Kind::Float;
        // A 64-bit unsigned operand holds its value in the signed "i" field, so
        // comparisons and division must run on the unsigned bit pattern.
        bool isUnsigned = !useFloat && operandType && operandType->kind == TypeKind::Int &&
                          operandType->bits == 64 && !operandType->isSigned;
        if (isUnsigned) {
            uint64_t ux = static_cast<uint64_t>(asInt(a));
            uint64_t uy = static_cast<uint64_t>(asInt(b));
            switch (op) {
            case Tok::Lt: return boolValue(ux < uy);
            case Tok::LtEq: return boolValue(ux <= uy);
            case Tok::Gt: return boolValue(ux > uy);
            case Tok::GtEq: return boolValue(ux >= uy);
            default:
                break;
            }
        }

        switch (op) {
        case Tok::EqEq: return boolValue(useFloat ? asDouble(a) == asDouble(b) : asInt(a) == asInt(b));
        case Tok::NotEq: return boolValue(useFloat ? asDouble(a) != asDouble(b) : asInt(a) != asInt(b));
        case Tok::Lt: return boolValue(useFloat ? asDouble(a) < asDouble(b) : asInt(a) < asInt(b));
        case Tok::LtEq: return boolValue(useFloat ? asDouble(a) <= asDouble(b) : asInt(a) <= asInt(b));
        case Tok::Gt: return boolValue(useFloat ? asDouble(a) > asDouble(b) : asInt(a) > asInt(b));
        case Tok::GtEq: return boolValue(useFloat ? asDouble(a) >= asDouble(b) : asInt(a) >= asInt(b));
        default:
            break;
        }

        if (useFloat) {
            double x = asDouble(a);
            double y = asDouble(b);
            switch (op) {
            case Tok::Plus: return floatValue(x + y);
            case Tok::Minus: return floatValue(x - y);
            case Tok::Star: return floatValue(x * y);
            case Tok::Slash:
                if (y == 0.0) fail(loc, "division by zero at compile time");
                return floatValue(x / y);
            default:
                fail(loc, "unsupported floating-point operation at compile time");
            }
        }

        int64_t x = asInt(a);
        int64_t y = asInt(b);
        // Compile-time integers are held in 64 bits, but run-time arithmetic
        // wraps at the operand's own width ("u32" rotations and sums in SHA-256
        // depend on it). Normalize to the operand type before and after.
        int intBits = 0;
        bool intSigned = true;
        if (operandType && operandType->kind == TypeKind::Int && operandType->bits > 0 &&
            operandType->bits < 64) {
            intBits = operandType->bits;
            intSigned = operandType->isSigned;
        }
        auto normInt = [&](int64_t v) -> int64_t {
            if (intBits == 0) return v;
            uint64_t mask = (1ull << intBits) - 1;
            uint64_t raw = static_cast<uint64_t>(v) & mask;
            if (intSigned && ((raw >> (intBits - 1)) & 1)) raw |= ~mask;
            return static_cast<int64_t>(raw);
        };
        x = normInt(x);
        y = normInt(y);
        if (isUnsigned) {
            uint64_t ux = static_cast<uint64_t>(x);
            uint64_t uy = static_cast<uint64_t>(y);
            switch (op) {
            case Tok::Slash:
                if (uy == 0) fail(loc, "division by zero at compile time");
                return intValue(static_cast<int64_t>(ux / uy));
            case Tok::Percent:
                if (uy == 0) fail(loc, "division by zero at compile time");
                return intValue(static_cast<int64_t>(ux % uy));
            case Tok::Shr: return intValue(static_cast<int64_t>(ux >> (uy & 63)));
            default:
                break;
            }
        }
        switch (op) {
        case Tok::Plus: return intValue(normInt(x + y));
        case Tok::Minus: return intValue(normInt(x - y));
        case Tok::Star: return intValue(normInt(x * y));
        case Tok::Slash:
            if (y == 0) fail(loc, "division by zero at compile time");
            return intValue(normInt(x / y));
        case Tok::Percent:
            if (y == 0) fail(loc, "division by zero at compile time");
            return intValue(normInt(x % y));
        case Tok::Shl:
            return intValue(normInt(x << (y & (intBits ? intBits - 1 : 63))));
        case Tok::Shr:
            if (intBits && !intSigned) {
                // A narrow unsigned value shifts logically, as its run-time
                // type does.
                uint64_t shifted = static_cast<uint64_t>(x) >>
                                   (static_cast<uint64_t>(y) &
                                    static_cast<uint64_t>(intBits - 1));
                return intValue(normInt(static_cast<int64_t>(shifted)));
            }
            return intValue(normInt(x >> (y & 63)));
        case Tok::Amp: return intValue(normInt(x & y));
        case Tok::Pipe: return intValue(normInt(x | y));
        case Tok::Caret: return intValue(normInt(x ^ y));
        default:
            fail(loc, "unsupported integer operation at compile time");
        }
    }

    Value evalCall(CallExpr* call) {
        // A value-returning "#expand" macro runs its expanded body, which is
        // already type-checked in the caller's scope.
        if (call->inlineExpansion) return eval(call->inlineExpansion.get());
        if (call->isMacroCall) {
            if (!call->macroCode) fail(call->loc, "macro call was not expanded");
            return codeValue(cloneFragment(call->macroCode.get()));
        }
        if (call->isBake) {
            return call->bakeIsInt ? intValue(call->bakeInt)
                                   : floatValue(static_cast<double>(call->bakeFloat));
        }
        if (call->builtin == "print") return evalPrint(call);
        if (call->builtin == "tprint") return stringValue(formatText(call, 0));
        if (call->builtin == "print_to_builder") {
            Value& target = builderStorage(call->args[0].get());
            std::string text = formatText(call, 1);
            if (target.kind != Value::Kind::String) target = stringValue("");
            target.s += text;
            return boolValue(true);
        }
        auto isBuilderPtr = [](Type* t) {
            return t && t->kind == TypeKind::Pointer && t->elem &&
                   t->elem->kind == TypeKind::Struct &&
                   t->elem->name == "String_Builder";
        };
        // Calls inside a procedure body that sema has not checked yet have no
        // resolved target; fall back to the callee's source name.
        auto calleeName = [&]() -> std::string {
            if (call->target) return call->target->name;
            if (auto* ident = kindCast<IdentExpr>(call->callee.get()))
                return ident->name;
            // "Module.proc(...)" whose target Sema did not record.
            if (auto* member = kindCast<MemberExpr>(call->callee.get()))
                return member->name;
            return "";
        };
        // "Autorun.run_native(path, args)" in compile-time code: the module's
        // run-time body starts a process through the OS, which this evaluator
        // does not model. Start the program directly instead.
        if (calleeName() == "run_native" && call->target &&
            call->target->name == "run_native" && !call->args.empty() &&
            call->args.size() <= 2) {
            Value path = eval(call->args[0].get());
            std::vector<std::string> arguments;
            if (call->args.size() > 1) {
                Value values = eval(call->args[1].get());
                if (values.kind == Value::Kind::Array) {
                    for (int64_t i = 0; i < logicalCount(values); ++i) {
                        const Value* item = arrayElementAt(values, i);
                        if (item && item->kind == Value::Kind::String)
                            arguments.push_back(item->s);
                    }
                }

            }
            if (path.kind == Value::Kind::String) {
                runNativeAtCompileTime(path.s, arguments);
            }
            return voidValue();
        }
        // "Process.run_command(..args, ...)": build-time code (BuildCpp) drives
        // the host toolchain at compile time. The module's own implementation
        // goes through pipes and process handles this evaluator does not model,
        // so run the command here and answer its (result, out, err, timed) form.
        if (calleeName() == "run_command" && call->target &&
            call->target->name == "run_command") {
            std::vector<std::string> argv;
            std::string workingDirectory;
            bool capture = false;
            for (size_t a = 0; a < call->args.size(); ++a) {
                std::string name = a < call->argNames.size() ? call->argNames[a] : "";
                if (!name.empty()) {
                    if (name == "working_directory") {
                        Value v = eval(call->args[a].get());
                        if (v.kind == Value::Kind::String) workingDirectory = v.s;
                    } else if (name == "capture_and_return_output") {
                        capture = asCondition(eval(call->args[a].get()),
                                              call->args[a]->loc);
                    }
                    continue;
                }
                bool spread = a < call->argSpreads.size() && call->argSpreads[a];
                Value v = eval(call->args[a].get());
                if (spread && v.kind == Value::Kind::Array) {
                    for (auto& item : v.items) {
                        if (item.kind == Value::Kind::String) argv.push_back(item.s);
                    }
                } else if (v.kind == Value::Kind::String) {
                    argv.push_back(v.s);
                }
            }
            std::string command;
            for (auto& arg : argv) {
                if (!command.empty()) command.push_back(' ');
                command += quoteProcessArgument(arg);
            }
            std::string captured;
            int code = command.empty()
                           ? -1
                           : runProcessCommand(command, capture ? &captured : nullptr,
                                               workingDirectory);
            auto enumValueOf = [&](const char* member) -> int64_t {
                for (auto& decl : program_.enums) {
                    bool processResultEnum = false;
                    for (auto& m : decl->members) {
                        if (m.name == "FAILED_TO_LAUNCH") processResultEnum = true;
                    }
                    if (!processResultEnum) continue;
                    for (auto& m : decl->members) {
                        if (m.name == member) return m.value;
                    }
                }
                return 0;
            };
            Value processResult = makeStructValue("Process_Result");
            bool launched = code >= 0;
            setStructField(processResult, "type",
                           intValue(launched ? enumValueOf("EXITED")
                                             : enumValueOf("FAILED_TO_LAUNCH")));
            setStructField(processResult, "exit_code", intValue(launched ? code : -1));
            setStructField(processResult, "signal", intValue(0));
            Value result;
            result.kind = Value::Kind::Tuple;
            result.items.push_back(std::move(processResult));
            result.items.push_back(stringValue(captured));
            result.items.push_back(stringValue(""));
            result.items.push_back(boolValue(false));
            return result;
        }
        if ((calleeName() == "print" || calleeName() == "print_to_builder") &&
            call->args.size() >= 2) {
            // "print(*builder, ...)" is the user-defined overload for
            // String_Builders; at compile time it is plain text appending.
            Type* firstType = call->args[0]->type;
            if (!firstType && call->target && !call->target->params.empty()) {
                firstType = call->target->params[0].type;
            }
            if (isBuilderPtr(firstType)) {
                Value& target = builderStorage(call->args[0].get());
                std::string text = formatText(call, 1);
                if (target.kind != Value::Kind::String) target = stringValue("");
                target.s += text;
                // print_to_builder answers whether it wrote; a value-returning
                // use ("return Basic.print_to_builder(...)") needs the bool.
                return boolValue(true);
            }
        }
        // "print(res)" at compile time shows the value; the module's runtime
        // implementation builds and writes a buffer this evaluator does not
        // model.
        if (calleeName() == "print" && !call->args.empty()) {
            Type* firstType = call->args[0]->type;
            if (!firstType && call->target && !call->target->params.empty()) {
                firstType = call->target->params[0].type;
            }
            if (!isBuilderPtr(firstType)) {
                if (call->args.size() == 1) {
                    printValue(eval(call->args[0].get()), call->args[0]->type);
                } else {
                    std::string text = formatText(call, 0);
                    for (char c : text) emitChar(c);
                }
                return intValue(0);
            }
        }
        if ((calleeName() == "tprint" || calleeName() == "sprint") && !call->args.empty()) {
            // String-producing print, whether it arrives as the compiler
            // builtin or as the module's own procedure.
            return stringValue(formatText(call, 0));
        }
        if (calleeName() == "print_to_builder" && call->args.size() >= 2) {
            Type* firstType = call->args[0]->type;
            if (!firstType && call->target && !call->target->params.empty()) {
                firstType = call->target->params[0].type;
            }
            if (isBuilderPtr(firstType) || !firstType) {
                Value& target = builderStorage(call->args[0].get());
                if (target.kind != Value::Kind::String) target = stringValue("");
                target.s += formatText(call, 1);
                return boolValue(true);
            }
        }
        if (calleeName() == "init_string_builder" && !call->args.empty()) {
            Value& target = builderTarget(call->args[0].get());
            target = stringValue("");
            return voidValue();
        }
        if (calleeName() == "builder_reserve" && call->args.size() == 2) {
            // The compile-time builder is a string, so its byte buffer has no
            // address. Returning null makes the caller take its plain
            // "append" fallback, which the interpreter does model.
            Value nullPointer;
            nullPointer.kind = Value::Kind::Pointer;
            return nullPointer;
        }
        if (calleeName() == "append" && call->args.size() == 2) {
            Type* firstType = call->args[0]->type;
            if (!firstType && call->target && !call->target->params.empty()) {
                firstType = call->target->params[0].type;
            }
            if (isBuilderPtr(firstType) || !firstType) {
                // The compile-time String_Builder is just a growing string.
                Value& target = builderStorage(call->args[0].get());
                std::string text;
                appendValue(text, eval(call->args[1].get()), call->args[1]->type);
                if (target.kind != Value::Kind::String) target = stringValue("");
                target.s += text;
                return boolValue(true);
            }
        }
        if (calleeName() == "append" && call->args.size() >= 3) {
            Type* firstType = call->args[0]->type;
            if (!firstType && call->target && !call->target->params.empty()) {
                firstType = call->target->params[0].type;
            }
            if (isBuilderPtr(firstType)) {
                Value& target = builderStorage(call->args[0].get());
                Value source = eval(call->args[1].get());
                int64_t length = asInt(eval(call->args[2].get()));
                if (target.kind != Value::Kind::String) target = stringValue("");
                if (source.kind == Value::Kind::String) {
                    if (length < 0 ||
                        static_cast<size_t>(length) > source.s.size()) {
                        length = static_cast<int64_t>(source.s.size());
                    }
                    if (length > 0) target.s.append(source.s, 0, static_cast<size_t>(length));
                } else if (isHostPointer(source) && length > 0) {
                    size_t count = static_cast<size_t>(length);
                    size_t oldCount = target.s.size();
                    target.s.resize(oldCount + count, '\0');
                    if (hostRangeMapped(source.i, count)) {
                        std::memcpy(target.s.data() + oldCount,
                                    reinterpret_cast<void*>(source.i), count);
                    }
                } else if (source.kind == Value::Kind::Pointer && length > 0 &&
                           source.pointee && source.pointeeArray &&
                           source.pointee->kind == Value::Kind::Array) {
                    // Bytes read from a value-model array ("append(builder,
                    // text.data + start, n)" in the integer formatter).
                    int64_t at = source.pointeeIndex < 0 ? 0 : source.pointeeIndex;
                    for (int64_t i = 0; i < length; ++i) {
                        if (at + i < 0 ||
                            static_cast<size_t>(at + i) >= source.pointee->items.size()) {
                            break;
                        }
                        target.s.push_back(static_cast<char>(
                            asInt(source.pointee->items[static_cast<size_t>(at + i)]) & 0xff));
                    }
                }
                return voidValue();
            }
        }
        if ((calleeName() == "ensure_contiguous_space" ||
             calleeName() == "ensure_contiguous_space_and_return_available_range") &&
            call->args.size() >= 2) {
            Type* firstType = call->args[0]->type;
            if (!firstType && call->target && !call->target->params.empty()) {
                firstType = call->target->params[0].type;
            }
            if (isBuilderPtr(firstType) || !firstType) {
                // The compile-time builder is a string: hand out real host
                // memory holding its bytes and remember where the caller wrote.
                Value& storage = builderStorage(call->args[0].get());
                if (storage.kind != Value::Kind::String) storage = stringValue("");
                int64_t bytes = asInt(eval(call->args[1].get()));
                if (bytes < 0) bytes = 0;
                size_t oldCount = storage.s.size();
                size_t total = oldCount + static_cast<size_t>(bytes) + 1;
                void* memory = std::malloc(total);
                std::memcpy(memory, storage.s.data(), oldCount);
                int64_t base = reinterpret_cast<int64_t>(memory);
                hostBlocks_[static_cast<uint64_t>(base)] = total;
                int64_t at = base + static_cast<int64_t>(oldCount);
                pendingEnsures_.push_back(
                    PendingEnsure{&storage, at, static_cast<int64_t>(oldCount)});
                if (calleeName() == "ensure_contiguous_space_and_return_available_range") {
                    return hostArrayValue(at, types_.intType(8, false), bytes);
                }
                Value pointer;
                pointer.kind = Value::Kind::Pointer;
                pointer.i = at;
                pointer.pointerElem = types_.intType(8, false);
                return pointer;
            }
        }
        if (calleeName() == "advance_through_ensured_space" && call->args.size() >= 2) {
            Type* firstType = call->args[0]->type;
            if (!firstType && call->target && !call->target->params.empty()) {
                firstType = call->target->params[0].type;
            }
            if (isBuilderPtr(firstType) || !firstType) {
                Value& storage = builderStorage(call->args[0].get());
                if (storage.kind != Value::Kind::String) storage = stringValue("");
                int64_t used = asInt(eval(call->args[1].get()));
                if (used > 0) {
                    for (size_t i = pendingEnsures_.size(); i-- > 0;) {
                        PendingEnsure& pending = pendingEnsures_[i];
                        if (pending.place != &storage) continue;
                        std::vector<uint8_t> bytes(static_cast<size_t>(used), 0);
                        if (hostRangeMapped(pending.addr, static_cast<size_t>(used))) {
                            std::memcpy(bytes.data(),
                                        reinterpret_cast<void*>(pending.addr),
                                        static_cast<size_t>(used));
                        }
                        storage.s.resize(static_cast<size_t>(pending.oldCount));
                        storage.s.append(reinterpret_cast<const char*>(bytes.data()),
                                         static_cast<size_t>(used));
                        pendingEnsures_.erase(pendingEnsures_.begin() +
                                              static_cast<std::ptrdiff_t>(i));
                        break;
                    }
                }
                return voidValue();
            }
        }
        if (calleeName() == "builder_to_string" && !call->args.empty()) {
            Value& target = builderStorage(call->args[0].get());
            return target.kind == Value::Kind::String ? target : stringValue("");
        }
        if (calleeName() == "free_buffers" && !call->args.empty()) {
            Value& target = builderStorage(call->args[0].get());
            target = stringValue("");
            return voidValue();
        }
        if (calleeName() == "read_entire_file" && !call->args.empty()) {
            // Compile-time file reading, as Jai allows in build-time code. The
            // module procedure returns (string, bool), so a destructuring
            // "data, ok :=" has to receive both results. Named flags
            // ("log_errors = false") are accepted and only "zero_terminated"
            // changes the bytes.
            bool namedTail = true;
            for (size_t i = 1; i < call->args.size(); ++i) {
                if (i >= call->argNames.size() || call->argNames[i].empty()) {
                    namedTail = false;
                    break;
                }
            }
            if (namedTail) {
                Value path = eval(call->args[0].get());
                if (path.kind == Value::Kind::String) {
                    bool zeroTerminated = false;
                    for (size_t i = 1; i < call->args.size(); ++i) {
                        if (call->argNames[i] == "zero_terminated") {
                            zeroTerminated = asCondition(eval(call->args[i].get()),
                                                         call->args[i]->loc);
                        }
                    }
                    Value result;
                    result.kind = Value::Kind::Tuple;
                    // A file path built from "#filepath" inside a "#load"ed
                    // copy is virtual; read the shipped file it stands for.
                    std::ifstream in(mapVirtualSourcePath(path.s), std::ios::binary);
                    if (!in) {
                        // The module reports a missing file through its result
                        // instead of failing, so callers can fall back.
                        result.items.push_back(stringValue(""));
                        result.items.push_back(boolValue(false));
                        return result;
                    }
                    std::string bytes((std::istreambuf_iterator<char>(in)),
                                      std::istreambuf_iterator<char>());
                    if (zeroTerminated) bytes.push_back('\0');
                    result.items.push_back(stringValue(bytes));
                    result.items.push_back(boolValue(true));
                    return result;
                }
                if (call->args.size() == 1) {
                    fail(call->loc, "read_entire_file expects a string path at compile time");
                }
            }
        }
        if (calleeName() == "file_list" && !call->args.empty()) {
            // Compile-time directory listing for build-time code such as
            // "load_migrations": the module's own file_list walks the tree
            // through the OS find APIs, which the evaluator does not model.
            Value path = eval(call->args[0].get());
            if (path.kind == Value::Kind::String) {
                bool recursive = false;
                if (call->args.size() > 1) {
                    recursive = asCondition(eval(call->args[1].get()),
                                            call->args[1]->loc);
                }
                std::vector<std::string> files;
                std::error_code ec;
                std::filesystem::path base(mapVirtualSourcePath(path.s));
                if (recursive) {
                    for (std::filesystem::recursive_directory_iterator it(base, ec), end;
                         !ec && it != end; it.increment(ec)) {
                        std::error_code entryEc;
                        if (it->is_directory(entryEc)) continue;
                        files.push_back(it->path().generic_string());
                    }
                } else {
                    for (std::filesystem::directory_iterator it(base, ec), end;
                         !ec && it != end; it.increment(ec)) {
                        std::error_code entryEc;
                        if (it->is_directory(entryEc)) continue;
                        files.push_back(it->path().generic_string());
                    }
                }
                Value result;
                result.kind = Value::Kind::Array;
                for (auto& file : files) result.items.push_back(stringValue(file));
                return result;
            }
        }
        if (calleeName() == "write_entire_file" && call->args.size() >= 2) {
            // Compile-time writing for plugins ("Program_Print" writes
            // pp_<file>.txt for the build it inspects).
            Value path = eval(call->args[0].get());
            if (path.kind != Value::Kind::String) return boolValue(false);
            std::string bytes;
            Value data = eval(call->args[1].get());
            Type* dataType = call->args[1]->type;
            bool builderArg = dataType && dataType->kind == TypeKind::Pointer &&
                              dataType->elem && dataType->elem->kind == TypeKind::Struct &&
                              dataType->elem->name == "String_Builder";
            int64_t count = -1;
            if (builderArg) {
                Value& slot = builderStorage(call->args[1].get());
                Value* target = targetOf(slot);
                Value& builder = target ? *target : slot;
                if (builder.kind == Value::Kind::String) bytes = builder.s;
                builder = stringValue("");
            } else if (data.kind == Value::Kind::String) {
                bytes = data.s;
            } else if (data.kind == Value::Kind::Pointer && data.i != 0) {
                count = call->args.size() >= 3 ? asInt(eval(call->args[2].get())) : 0;
                if (count > 0) {
                    bytes.resize(static_cast<size_t>(count));
                    std::memcpy(bytes.data(), reinterpret_cast<void*>(data.i),
                                static_cast<size_t>(count));
                }
            } else if (data.kind == Value::Kind::Array) {
                for (auto& item : data.items) {
                    bytes.push_back(static_cast<char>(asInt(item) & 0xff));
                }
            }
            if (!builderArg && call->args.size() >= 3) {
                Value given = eval(call->args[2].get());
                if (given.kind == Value::Kind::Int || given.kind == Value::Kind::Bool) {
                    int64_t givenCount = asInt(given);
                    if (givenCount >= 0 &&
                        static_cast<int64_t>(bytes.size()) > givenCount) {
                        bytes.resize(static_cast<size_t>(givenCount));
                    }
                }
            }
            std::ofstream out(path.s, std::ios::binary | std::ios::trunc);
            if (!out) return boolValue(false);
            out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            return boolValue(out.good());
        }
        if (calleeName() == "file_delete" && !call->args.empty()) {
            Value path = eval(call->args[0].get());
            if (path.kind != Value::Kind::String) return boolValue(false);
            std::error_code ec;
            std::filesystem::remove(path.s, ec);
            return boolValue(!ec);
        }
        if (calleeName() == "file_exists" && !call->args.empty()) {
            Value path = eval(call->args[0].get());
            if (path.kind != Value::Kind::String) return boolValue(false);
            std::error_code ec;
            return boolValue(std::filesystem::exists(path.s, ec));
        }
        // "get_absolute_path(dir)" asks the OS for the full path; compile-time
        // code (BuildCpp) needs it before it can run its toolchain.
        if (calleeName() == "get_absolute_path" && !call->args.empty()) {
            Value path = eval(call->args[0].get());
            Value result;
            result.kind = Value::Kind::Tuple;
            if (path.kind == Value::Kind::String) {
                std::error_code ec;
                auto absolute =
                    std::filesystem::absolute(mapVirtualSourcePath(path.s), ec)
                        .lexically_normal();
                result.items.push_back(stringValue(absolute.generic_string()));
                result.items.push_back(boolValue(!ec));
            } else {
                result.items.push_back(stringValue(""));
                result.items.push_back(boolValue(false));
            }
            return result;
        }
        if (calleeName() == "make_directory_if_it_does_not_exist" && !call->args.empty()) {
            Value path = eval(call->args[0].get());
            if (path.kind != Value::Kind::String) return boolValue(false);
            std::error_code ec;
            std::filesystem::create_directories(path.s, ec);
            return boolValue(!ec);
        }
        if (calleeName() == "get_basename_and_path" && !call->args.empty()) {
            // Splits "src/lib/parser.jai" into ("parser", "src/lib/") for the
            // plugins that name their output files by the inspected unit.
            Value input = eval(call->args[0].get());
            if (input.kind == Value::Kind::String) {
                std::string name = input.s;
                size_t slash = name.find_last_of("/\\");
                std::string folder = slash == std::string::npos
                                         ? std::string()
                                         : name.substr(0, slash + 1);
                std::string base =
                    slash == std::string::npos ? name : name.substr(slash + 1);
                // Drop the extension; a leading dot is part of the name.
                size_t dot = base.rfind('.');
                if (dot != std::string::npos && dot >= 1) base.resize(dot);
                Value result;
                result.kind = Value::Kind::Tuple;
                result.items.push_back(stringValue(base));
                result.items.push_back(stringValue(folder));
                return result;
            }
        }
        if (call->target) {
            const std::string& name = call->target->name;
            if (name == "compiler_get_nodes") return evalCompilerGetNodes(call);
            if (name == "compiler_get_code") return evalCompilerGetCode(call);
            if (name == "print_expression") return evalPrintExpression(call);
            if (name == "code_to_string") {
                Value codeArg = firstValue(eval(call->args[0].get()));
                if (codeArg.kind == Value::Kind::Code && codeArg.code) {
                    return stringValue(nodeText(buildFragmentNode(codeArg.code).get()));
                }
                return stringValue("");
            }
        }
        if (call->builtin == "exit" || (call->target && call->target->name == "exit")) {
            fail(call->loc, "'exit' cannot be called at compile time");
        }
        // Foreign functions are runtime-only; at compile time they are no-ops
        // (the usual case is freeing compile-time scratch storage). They still
        // yield the zero value of their result type, so a pointer result is
        // null rather than an unusable void and can be tested ("if !state").
        if (call->target && call->target->isForeign && !call->target->hasBody) {
            std::string foreignName;
            if (!hostForeignName(call->target, foreignName)) return makeDefault(call->type);
        }
        // Compile-time storage needs no release.
        if (call->builtin.rfind("array_free", 0) == 0 ||
            (call->target && call->target->name.rfind("array_free", 0) == 0)) {
            return voidValue();
        }
        // Growth helpers only manage capacity, which a compile-time array value
        // does not track: "array_add" grows the item vector directly.
        if (call->builtin.rfind("array_reserve", 0) == 0 ||
            (call->target && call->target->name.rfind("array_reserve", 0) == 0) ||
            call->builtin.rfind("maybe_grow", 0) == 0 ||
            (call->target && call->target->name.rfind("maybe_grow", 0) == 0)) {
            return voidValue();
        }
        if (call->builtin.rfind("array_add", 0) == 0 ||
            (call->target && call->target->name == "array_add")) {
            // "array_add(*values, a, b)": a compile-time dynamic array is the
            // array value itself. The values are evaluated before the array is
            // located: evaluating them may add locals and reallocate the scope
            // storage that holds it.
            std::vector<Value> added;
            for (size_t a = 1; a < call->args.size(); ++a) {
                if (a < call->argSpreads.size() && call->argSpreads[a]) {
                    Value spread = eval(call->args[a].get());
                    if (spread.kind == Value::Kind::Array) {
                        for (auto& item : spread.items) added.push_back(item);
                    }
                    continue;
                }
                added.push_back(eval(call->args[a].get()));
                // "array_add(*list, *place)": the stored pointer keeps naming
                // the place, so a later element pointer can write back to it.
                if (auto* unary = kindCast<UnaryExpr>(call->args[a].get());
                    unary && unary->op == Tok::Star && unary->operand) {
                    if (Value* place = lvalueOrNull(unary->operand.get())) {
                        setProvenance(added.back(), place);
                    }
                }
            }
            Value fallback;
            Value* target = nullptr;
            try {
                target = &lvalue(call->args[0].get());
            } catch (const CompileError&) {
                target = nullptr;
            }
            if (!target || target->kind != Value::Kind::Array) {
                fallback = eval(call->args[0].get());
                target = &fallback;
            }
            if (!target || target->kind != Value::Kind::Array) {
                fail(call->loc, "compile-time 'array_add' needs a dynamic array");
            }
            // Growing a slice over fixed host memory detaches it; the bytes it
            // shared are copied into ordinary elements first. A view of a
            // compile-time array detaches the same way ("copy := source;
            // array_add(*copy, ...)").
            if (target->hostAddr != 0) materializeHostArray(*target);
            materializeArrayView(*target);
            // "pop" lowers the logical count while the storage keeps the removed
            // tail so it can be read through ".data[old_count]". An append goes
            // at the logical end, so the tail is dropped first; otherwise the
            // popped elements would come back as part of the count.
            if (target->countOverride >= 0) {
                if (static_cast<size_t>(target->countOverride) < target->items.size()) {
                    target->items.resize(static_cast<size_t>(target->countOverride));
                }
                target->countOverride = -1;
            }
            for (auto& item : added) {
                Type* elemType = nullptr;
                if (call->args[0]->type && call->args[0]->type->kind == TypeKind::Pointer &&
                    call->args[0]->type->elem &&
                    call->args[0]->type->elem->kind == TypeKind::DynArray) {
                    elemType = call->args[0]->type->elem->elem;
                }
                derefValueForType(item, elemType);
                target->items.push_back(item);
            }
            target->countOverride = -1;
            return voidValue();
        }
        // Stack helpers: "pop"/"peek"/"peek_pointer" only read or lower the last
        // element. Interpreting their bodies costs several nested calls that
        // each copy the whole slice, which dominates compile-time stack loops
        // (the regex DFA builder).
        std::string stackName;
        if (call->target) {
            stackName = call->target->name;
        } else if (auto* callee = kindCast<IdentExpr>(call->callee.get())) {
            stackName = callee->name;
        }
        if ((stackName == "pop" || stackName == "peek" || stackName == "peek_pointer") &&
            call->args.size() == 1) {
            if (Value* place = lvalueOrNull(call->args[0].get())) {
                Value* array = targetOf(*place);
                if (!array) array = place;
                if (array && array->kind == Value::Kind::Array) {
                    int64_t count = logicalCount(*array);
                    if (count <= 0) {
                        fail(call->loc, "'" + stackName + "' of an empty array at compile time");
                    }
                    Value result;
                    if (array->hostAddr != 0) {
                        result = hostArrayElement(*array, count - 1);
                    } else if (Value* last = arrayElementAt(*array, count - 1)) {
                        result = *last;
                    } else {
                        result = Value();
                    }
                    if (stackName == "pop") {
                        array->countOverride = count - 1;
                        return result;
                    }
                    if (stackName == "peek_pointer") return elementPointer(array, count - 1);
                    return result;
                }
            }
        }
        // Byte operations on host memory ("memset(memory, 0, n)" after a
        // compile-time allocation, "memcpy(entries.data, ...)").
        {
            const std::string byteOp = call->builtin.empty() ? calleeName() : call->builtin;
            if ((byteOp == "memcpy" || byteOp == "memcpy_value" || byteOp == "memset" ||
                 byteOp == "memmove") &&
                call->args.size() >= 3) {
                Value dest = eval(call->args[0].get());
                if (isHostPointer(dest)) {
                    int64_t count = asInt(eval(call->args[2].get()));
                    invalidateHostViews(dest.i, static_cast<size_t>(count > 0 ? count : 0),
                                        nullptr);
                    if (byteOp == "memset") {
                        int64_t byte = asInt(eval(call->args[1].get()));
                        if (count > 0) {
                            std::memset(reinterpret_cast<void*>(dest.i),
                                        static_cast<int>(byte & 0xff),
                                        static_cast<size_t>(count));
                        }
                    } else {
                        Value source = eval(call->args[1].get());
                        if (count > 0) {
                            if (isHostPointer(source)) {
                                if (byteOp == "memmove") {
                                    std::memmove(reinterpret_cast<void*>(dest.i),
                                                 reinterpret_cast<void*>(source.i),
                                                 static_cast<size_t>(count));
                                } else {
                                    std::memcpy(reinterpret_cast<void*>(dest.i),
                                                reinterpret_cast<void*>(source.i),
                                                static_cast<size_t>(count));
                                }
                            } else {
                                std::vector<uint8_t> bytes;
                                flattenValue(source, bytes);
                                if (static_cast<int64_t>(bytes.size()) < count) {
                                    if (debugStackEnabled()) {
                                        std::fprintf(stderr,
                                                     "[memcpy] short source kind=%d s=%zu items=%zu count=%lld\n",
                                                     static_cast<int>(source.kind),
                                                     source.s.size(), source.items.size(),
                                                     static_cast<long long>(count));
                                    }
                                    bytes.resize(static_cast<size_t>(count), 0);
                                }
                                std::memcpy(reinterpret_cast<void*>(dest.i), bytes.data(),
                                            static_cast<size_t>(count));
                            }
                        }
                    }
                    return voidValue();
                }
            }
        }
        if (call->builtin == "memcpy" || call->builtin == "memcpy_value") {
            if (call->args.size() >= 2) {
                Value src;
                Type* srcElemType = nullptr;
                auto* member = kindCast<MemberExpr>(call->args[1].get());
                if (member && member->name == "data") {
                    src = eval(member->base.get());
                    if (member->base->type &&
                        (member->base->type->kind == TypeKind::Array ||
                         member->base->type->kind == TypeKind::Slice ||
                         member->base->type->kind == TypeKind::DynArray)) {
                        srcElemType = member->base->type->elem;
                    }
                } else {
                    src = eval(call->args[1].get());
                }
                auto sourceBytes = [&](std::vector<uint8_t>& bytes) {
                    if (src.kind == Value::Kind::Array && src.hostAddr != 0 &&
                        src.hostStride > 0) {
                        size_t count = static_cast<size_t>(
                            std::max<int64_t>(0, logicalCount(src)) * src.hostStride);
                        bytes.resize(count);
                        std::memcpy(bytes.data(), reinterpret_cast<void*>(src.hostAddr),
                                    count);
                        return;
                    }
                    if (src.kind == Value::Kind::Array && srcElemType) {
                        bytes.clear();
                        for (auto& item : src.items) {
                            encodeValue(srcElemType, item, bytes);
                        }
                        return;
                    }
                    if (src.kind == Value::Kind::String) {
                        bytes.assign(src.s.begin(), src.s.end());
                        return;
                    }
                    bytes.clear();
                    flattenValue(src, bytes);
                };
                // Taken after evaluating the source, which may grow the locals.
                auto* destMember = kindCast<MemberExpr>(call->args[0].get());
                if (destMember && destMember->name == "data" &&
                    call->args.size() >= 2) {
                    // "memcpy(alloc_string_result.data, source.data, n)": the
                    // compile-time string keeps its bytes in the value itself.
                    Value* bytesOf = nullptr;
                    try {
                        bytesOf = &lvalue(destMember->base.get());
                    } catch (const CompileError&) {
                        bytesOf = nullptr;
                    }
                    if (bytesOf && bytesOf->kind == Value::Kind::String) {
                        std::vector<uint8_t> bytes;
                        sourceBytes(bytes);
                        int64_t count = static_cast<int64_t>(bytes.size());
                        if (call->args.size() >= 3) {
                            Value given = eval(call->args[2].get());
                            if (given.kind != Value::Kind::Void) count = asInt(given);
                        }
                        if (count < 0) count = 0;
                        if (count > static_cast<int64_t>(bytes.size()))
                            count = static_cast<int64_t>(bytes.size());
                        if (bytesOf->s.size() < static_cast<size_t>(count))
                            bytesOf->s.resize(static_cast<size_t>(count), '\0');
                        for (int64_t i = 0; i < count; ++i)
                            bytesOf->s[static_cast<size_t>(i)] = static_cast<char>(bytes[static_cast<size_t>(i)]);
                        return voidValue();
                    }
                }
                // "memcpy(bytes.data + offset, source, n)": write the source's
                // bytes into a compile-time byte array at that offset
                // ("memcpy(vendor.data + 4, *d, 4)" builds the vendor string).
                {
                    Expr* address = call->args[0].get();
                    int64_t offset = 0;
                    if (auto* add = kindCast<BinaryExpr>(address);
                        add && (add->op == Tok::Plus || add->op == Tok::Minus)) {
                        offset = asInt(eval(add->rhs.get()));
                        if (add->op == Tok::Minus) offset = -offset;
                        address = add->lhs.get();
                    }
                    Expr* storageExpr = nullptr;
                    if (auto* member = kindCast<MemberExpr>(address);
                        member && (member->isData || member->name == "data")) {
                        storageExpr = member->base.get();
                    }
                    Value* storage = nullptr;
                    Value* stringStorage = nullptr;
                    if (storageExpr && storageExpr->type) {
                        if (storageExpr->type->kind == TypeKind::Array &&
                            typeSize(storageExpr->type->elem) == 1) {
                            try {
                                Value& candidate = lvalue(storageExpr);
                                if (candidate.kind == Value::Kind::Array) storage = &candidate;
                            } catch (const CompileError&) {
                            }
                        } else if (storageExpr->type->kind == TypeKind::String) {
                            try {
                                Value& candidate = lvalue(storageExpr);
                                if (candidate.kind == Value::Kind::String) {
                                    stringStorage = &candidate;
                                }
                            } catch (const CompileError&) {
                            }
                        }
                    }
                    if (storage || stringStorage) {
                        std::vector<uint8_t> bytes;
                        sourceBytes(bytes);
                        int64_t count = static_cast<int64_t>(bytes.size());
                        if (call->args.size() >= 3) {
                            Value given = eval(call->args[2].get());
                            if (given.kind != Value::Kind::Void) count = asInt(given);
                        }
                        if (count < 0) count = 0;
                        if (count > static_cast<int64_t>(bytes.size()))
                            count = static_cast<int64_t>(bytes.size());
                        if (stringStorage) {
                            // "key.data + 1": write into the string's bytes.
                            size_t need = static_cast<size_t>(offset > 0 ? offset : 0) +
                                          static_cast<size_t>(count);
                            if (stringStorage->s.size() < need) {
                                stringStorage->s.resize(need, '\0');
                            }
                            for (int64_t i = 0; i < count; ++i) {
                                stringStorage->s[static_cast<size_t>(offset + i)] =
                                    static_cast<char>(bytes[static_cast<size_t>(i)]);
                            }
                            return voidValue();
                        }
                        for (int64_t i = 0; i < count; ++i) {
                            int64_t slot = offset + i;
                            if (slot < 0 || static_cast<size_t>(slot) >= storage->items.size())
                                break;
                            storage->items[static_cast<size_t>(slot)] =
                                intValue(bytes[static_cast<size_t>(i)]);
                        }
                        return voidValue();
                    }
                }
                Value* destPtr = lvalueOrNull(call->args[0].get());
                if (!destPtr) return voidValue();
                Value& dest = *destPtr;
                // "memcpy(ptr, source, n)" where "ptr" is a parameter holding
                // "s.data": the bytes fill that compile-time string.
                if (Value* owner = stringStorageOf(dest)) {
                    std::vector<uint8_t> bytes;
                    sourceBytes(bytes);
                    int64_t count = static_cast<int64_t>(bytes.size());
                    if (call->args.size() >= 3) {
                        Value given = eval(call->args[2].get());
                        if (given.kind != Value::Kind::Void) count = asInt(given);
                    }
                    if (count < 0) count = 0;
                    if (count > static_cast<int64_t>(bytes.size()))
                        count = static_cast<int64_t>(bytes.size());
                    int64_t at = stringStorageStart(dest);
                    if (count > 0) {
                        size_t need = static_cast<size_t>(at) + static_cast<size_t>(count);
                        if (owner->s.size() < need) owner->s.resize(need, '\0');
                        for (int64_t i = 0; i < count; ++i) {
                            owner->s[static_cast<size_t>(at + i)] =
                                static_cast<char>(bytes[static_cast<size_t>(i)]);
                        }
                    }
                    return voidValue();
                }
                if (dest.kind == Value::Kind::Array && src.kind == Value::Kind::Struct) {
                    std::vector<uint8_t> bytes;
                    flattenValue(src, bytes);
                    // Each destination element takes an equal share of the
                    // copied bytes ("memcpy(words.data, *mask, ...)" fills
                    // [2] u64 from a 16-byte mask).
                    size_t elemSize = dest.items.empty() ? 1 : bytes.size() / dest.items.size();
                    if (elemSize == 0) elemSize = 1;
                    size_t pos = 0;
                    for (auto& item : dest.items) {
                        if (pos >= bytes.size()) break;
                        item = intValue(readBytes(bytes, pos, elemSize));
                    }
                } else if (dest.kind == Value::Kind::Struct && src.kind == Value::Kind::Array) {
                    std::vector<uint8_t> bytes;
                    if (srcElemType) {
                        for (auto& item : src.items) encodeValue(srcElemType, item, bytes);
                    } else {
                        for (auto& item : src.items) {
                            bytes.push_back(static_cast<uint8_t>(asInt(item)));
                        }
                    }
                    size_t pos = 0;
                    restoreValue(dest, bytes, pos);
                } else if (dest.kind == Value::Kind::Struct && src.kind == Value::Kind::String) {
                    // "memcpy(*vector, text.data, ...)": the string's bytes fill
                    // the struct's fields ("load(u8x16, text)" in SIMD).
                    std::vector<uint8_t> bytes(src.s.begin(), src.s.end());
                    size_t pos = 0;
                    restoreValue(dest, bytes, pos);
                } else if (isHostPointer(src)) {
                    // "memcpy(*result, source, size_of(V))": host bytes fill the
                    // value's storage ("load(u8x16, group)" in SIMD).
                    int64_t count = call->args.size() >= 3
                                        ? asInt(eval(call->args[2].get()))
                                        : 0;
                    Type* destType = call->args[0]->type;
                    // "memcpy(*result, source, n)" passes the destination's
                    // address, so the bytes fill the pointed-to type.
                    if (destType && destType->kind == TypeKind::Pointer &&
                        dest.kind != Value::Kind::Pointer) {
                        destType = destType->elem;
                    }
                    if (count > 0) {
                        std::vector<uint8_t> bytes(static_cast<size_t>(count));
                        std::memcpy(bytes.data(), reinterpret_cast<void*>(src.i),
                                    static_cast<size_t>(count));
                        size_t pos = 0;
                        if (destType) {
                            hostDecodeAt(destType, bytes, 0, dest);
                        } else {
                            restoreValue(dest, bytes, pos);
                        }
                    }
                } else {
                    dest = src;
                }
            }
            return voidValue();
        }
        // "assert" is a macro: at compile time only its condition matters, and
        // a true condition does nothing ("#run align_forward(...)" asserts).
        {
            const std::string assertName = call->target ? call->target->name : "";
            auto* calleeIdent = kindCast<IdentExpr>(call->callee.get());
            bool isAssert = assertName == "assert" ||
                            (calleeIdent && calleeIdent->name == "assert");
            bool macroOrUnknown = !call->target ||
                                  (call->target->isMacro && !call->target->body);
            if (isAssert && macroOrUnknown && !call->args.empty()) {
                Value cond = eval(call->args[0].get());
                if (asInt(cond) == 0) fail(call->loc, "assert failed at compile time");
                return intValue(1);
            }
        }
        // The callee may only be known once its value is evaluated here. Keep
        // that choice local: writing it into the AST would leak a compile-time
        // procedure value (the default allocator's proc, say) into the code
        // generated for the same body later.
        ProcDecl* resolvedTarget = call->target;
        if (!call->target) {
            // "allocator.proc(...)": an indirect call through a procedure value
            // stored in a struct field. A bare identifier may also name a
            // procedure-typed global ("find_byte_table" before checkGlobals
            // declares it), so its current value decides the callee.
            auto* calleeIdent = kindCast<IdentExpr>(call->callee.get());
            Value fn;
            if (!calleeIdent || !calleeIdent->proc) {
                try {
                    fn = eval(call->callee.get());
                    if (fn.kind == Value::Kind::Proc && fn.proc) resolvedTarget = fn.proc;
                } catch (const CompileError&) {
                    // Leave the target unresolved; the diagnostic below names it.
                }
            }
        }
        std::vector<Value> args(call->args.size());
        // Named arguments reorder parameters; the reference shortcut below
        // only maps argument i to parameter i for positional calls.
        bool positionalCall = true;
        for (auto& name : call->argNames) {
            if (!name.empty()) {
                positionalCall = false;
                break;
            }
        }
        for (size_t i = 0; i < call->args.size(); ++i) {
            // A struct pointer parameter takes the caller's storage directly:
            // passing a copy (then copying it back) made every call on a large
            // struct copy the whole value, which dominated the regex DFA
            // builder. The parameter value names the place; member access
            // already follows it.
            if (positionalCall && call->target &&
                i < call->target->params.size()) {
                Type* paramType = call->target->params[i].type;
                // A String_Builder is modeled as a plain string once its
                // builder is initialized, so a view of it would stop resolving
                // (the kind no longer matches). Pass it by value: the callee's
                // copy comes back through the usual parameter copy-back.
                if (paramType && paramType->kind == TypeKind::Pointer &&
                    paramType->elem && paramType->elem->kind == TypeKind::Struct &&
                    !(paramType->elem->structDecl &&
                      paramType->elem->structDecl->name == "String_Builder")) {
                    Value* place = simplePlaceOf(call->args[i].get());
                    // "f(cast(*Base) derived)": a cast of a place names that
                    // same storage, so the callee must write through it too.
                    for (Expr* inner = call->args[i].get(); !place;) {
                        auto* castExpr = kindCast<CastExpr>(inner);
                        if (!castExpr) break;
                        inner = castExpr->value.get();
                        place = simplePlaceOf(inner);
                    }
                    if (place) {
                        Value* resolved = targetOf(*place);
                        if (!resolved) resolved = place;
                        if (resolved->kind == Value::Kind::Struct && resolved->structDecl &&
                            resolved->items.size() ==
                                resolved->structDecl->fields.size()) {
                            Value ref;
                            ref.kind = Value::Kind::Struct;
                            ref.structDecl = resolved->structDecl;
                            ref.pointee = resolved;
                            ref.pointeeIndex = -1;
                            ref.staticType = call->args[i]->type;
                            args[i] = std::move(ref);
                            continue;
                        }
                    }
                }
            }
            args[i] = eval(call->args[i].get());
            // "Any" carries the type of the payload it came from, so passing it
            // along ("f(arg)" where arg: Any) keeps the original type.
            if (call->args[i]->type && call->args[i]->type->kind != TypeKind::Any) {
                args[i].staticType = call->args[i]->type;
            }
        }
        // Compile-time "quick_sort"/"heap_sort": sorting the value's element
        // vector directly is both correct (the interpreted slice views of the
        // sort module alias their source array in ways the value model does not
        // reproduce) and much faster than walking the quicksort code.
        if (resolvedTarget &&
            (resolvedTarget->name == "quick_sort" ||
             resolvedTarget->name == "heap_sort") &&
            call->args.size() == 2 && args[1].kind == Value::Kind::Proc &&
            args[1].proc) {
            Value* place = lvalueOrNull(call->args[0].get());
            if (place) {
                Value* storage = place;
                int64_t start = 0;
                int64_t count = logicalCount(*place);
                if (place->kind == Value::Kind::Array && place->pointee &&
                    place->pointeeArray && place->pointee->kind == Value::Kind::Array) {
                    storage = place->pointee;
                    start = place->pointeeIndex < 0 ? 0 : place->pointeeIndex;
                }
                if (storage->kind == Value::Kind::Array && start >= 0) {
                    int64_t end = std::min<int64_t>(
                        start + std::max<int64_t>(count, 0),
                        static_cast<int64_t>(storage->items.size()));
                    if (end - start > 1) {
                        ProcDecl* compare = args[1].proc;
                        std::stable_sort(
                            storage->items.begin() + static_cast<std::ptrdiff_t>(start),
                            storage->items.begin() + static_cast<std::ptrdiff_t>(end),
                            [&](const Value& a, const Value& b) {
                                Value result = callProc(compare, {a, b});
                                return asInt(result) < 0;
                            });
                    }
                    Value sorted = *place;
                    return sorted;
                }
            }
        }
        // Compile-time "Initialize(pointer)": writing the default value through
        // the pointer directly avoids interpreting the polymorphic body
        // ("memory.* = T.{}") for every allocation.
        if (resolvedTarget && resolvedTarget->name == "Initialize" &&
            call->args.size() == 1) {
            Type* pointee = nullptr;
            if (call->args[0]->type && call->args[0]->type->kind == TypeKind::Pointer) {
                pointee = call->args[0]->type->elem;
            }
            if (pointee) {
                Value pointer = args[0];
                if (Value* target = targetOf(pointer)) {
                    *target = makeDefault(pointee);
                    return voidValue();
                }
                if (isHostPointer(pointer)) {
                    // The old bytes are about to be overwritten, so there is no
                    // reason to decode them into a view first (uninitialized
                    // "alloc" memory can hold arbitrary pointer fields).
                    size_t size = hostSize(pointee);
                    if (size > 0 && hostRangeMapped(pointer.i, size)) {
                        Value def = makeDefault(pointee);
                        std::vector<uint8_t> bytes(size, 0);
                        hostEncodeAt(pointee, def, bytes, 0);
                        std::memcpy(reinterpret_cast<void*>(pointer.i), bytes.data(), size);
                        invalidateHostViews(pointer.i, static_cast<size_t>(size), nullptr);
                        return voidValue();
                    }
                }
            }
        }
        // "assert_helper" is only reached when an assert's condition was false;
        // report the message instead of interpreting the handler (which wants a
        // run-time context this evaluator does not have).
        if (resolvedTarget && resolvedTarget->name == "assert_helper") {
            std::string message;
            for (size_t i = 0; i < args.size(); ++i) {
                bool namedMessage = i < call->argNames.size() && call->argNames[i] == "message";
                if ((i == 0 || namedMessage) && args[i].kind == Value::Kind::String) {
                    message = args[i].s;
                    break;
                }
            }
            std::string where;
            for (size_t k = procStack_.size(); k-- > 0 && k + 3 >= procStack_.size();) {
                where += " <- " + procStack_[k]->name;
            }
            fail(call->loc, message.empty()
                                ? "assert failed at compile time" + where
                                : "assert failed at compile time: " + message + where);
        }
        if (!resolvedTarget) {
            // "is_constant(x)" is evaluated from the checked argument.
            auto* callee = kindCast<IdentExpr>(call->callee.get());
            // "Vector(T, N)" in expression position denotes a Type value, exactly
            // like the bare type name does.
            if (callee && call->builtin == "type_value" && callee->isType && callee->typeValue) {
                if (call->type && call->type->kind == TypeKind::TypeInfo)
                    return typeValue(callee->typeValue);
                return stringValue(callee->typeNameText);
            }
            if (callee && callee->name == "array_free") {
                // Compile-time storage needs no release.
                return voidValue();
            }
            if (callee && callee->name == "is_constant" && call->args.size() == 1) {
                // A constant argument was baked into the body (a literal), or
                // arrived as a bound compile-time parameter; a run-time value
                // stays an ordinary identifier.
                Expr* arg = call->args[0].get();
                bool constant = false;
                if (auto* ident = kindCast<IdentExpr>(arg)) {
                    // A compound constant ("[6] u32") lives in static storage,
                    // but its declaration is still marked constant.
                    constant = ident->isConstant || (ident->var && ident->var->isConst);
                } else if (auto* member = kindCast<MemberExpr>(arg)) {
                    constant = member->isConstant ||
                               (member->moduleVar && member->moduleVar->isConst);
                } else if (arg) {
                    constant = kindCast<IntLitExpr>(arg) || kindCast<FloatLitExpr>(arg) ||
                               kindCast<StringLitExpr>(arg) ||
                               kindCast<BoolLitExpr>(arg) ||
                               kindCast<EnumValueExpr>(arg);
                }
                return intValue(constant ? 1 : 0);
            }
            // Foreign procedures have no body to interpret. The wall clock is
            // the one the standard library asks for at compile time
            // ("current_time_consensus" in Basic).
            if (callee && callee->name == "__dai_current_time_seconds") {
                return intValue(static_cast<int64_t>(std::time(nullptr)));
            }
            // A body that Sema could not fully check (for example one checked
            // speculatively and abandoned on error) leaves some call targets
            // unresolved; look the procedure up by name so compile-time
            // evaluation can still descend into it. Prefer the overload whose
            // parameters accept the evaluated arguments ("min" has both an
            // integer and a Vector template).
            auto accepts = [](Type* pt, const Value& v) -> bool {
                if (!pt) return true;
                if (pt->kind == TypeKind::Any) return true;
                switch (v.kind) {
                case Value::Kind::Int:
                    return pt->kind == TypeKind::Int || pt->kind == TypeKind::Float ||
                           pt->kind == TypeKind::Bool || pt->kind == TypeKind::Enum ||
                           pt->kind == TypeKind::TypeInfo || pt->kind == TypeKind::Pointer;
                case Value::Kind::Float: return pt->kind == TypeKind::Float;
                case Value::Kind::Bool:
                    return pt->kind == TypeKind::Bool || pt->kind == TypeKind::Int;
                case Value::Kind::String:
                    return pt->kind == TypeKind::String ||
                           (pt->kind == TypeKind::Struct && pt->structDecl &&
                            pt->structDecl->name == "string");
                case Value::Kind::Struct:
                    return pt->kind == TypeKind::Struct || pt->kind == TypeKind::Pointer;
                case Value::Kind::Array:
                    return pt->kind == TypeKind::Array || pt->kind == TypeKind::Slice ||
                           pt->kind == TypeKind::DynArray || pt->kind == TypeKind::Pointer;
                case Value::Kind::Pointer:
                    return pt->kind == TypeKind::Pointer || pt->kind == TypeKind::Struct;
                case Value::Kind::Proc: return pt->kind == TypeKind::Proc;
                default: return true;
                }
            };
            if (callee) {
                const std::string callFile = currentProcFile();
                const std::string callDir = fileDir(callFile);
                ProcDecl* chosen = nullptr;
                ProcDecl* sameDir = nullptr;
                for (auto& candidate : program_.procs) {
                    if (candidate->name != callee->name || !candidate->hasBody ||
                        candidate->isMacro) {
                        continue;
                    }
                    bool variadic = !candidate->params.empty() &&
                                    candidate->params.back().isVariadic;
                    size_t fixed = candidate->params.size() - (variadic ? 1 : 0);
                    bool fits = variadic ? args.size() >= fixed : args.size() == fixed;
                    for (size_t i = 0; fits && i < fixed && i < args.size(); ++i) {
                        fits = accepts(candidate->params[i].type, args[i]);
                        TypeExpr* pte = candidate->params[i].typeExpr.get();
                        // "a: Vector($T, $N)" only matches a struct instance,
                        // never an integer.
                        if (fits && pte && pte->kind == TypeExpr::Kind::Named &&
                            !pte->name.empty() && pte->name[0] != '$' && !pte->args.empty() &&
                            args[i].kind != Value::Kind::Struct) {
                            fits = false;
                        }
                    }
                    if (fits) {
                        // Different modules may declare the same name ("analyze"
                        // in Toml, Json and Args); the declaring file of the
                        // procedure being interpreted wins, then its directory.
                        if (!callFile.empty() && candidate->file == callFile) {
                            chosen = candidate.get();
                            break;
                        }
                        if (!sameDir && !callDir.empty() && fileDir(candidate->file) == callDir)
                            sameDir = candidate.get();
                        if (!chosen) chosen = candidate.get();
                    } else if (!chosen) {
                        chosen = candidate.get();
                    }
                }
                if (sameDir && chosen && chosen->file != callFile) chosen = sameDir;
                if (sameDir && !chosen) chosen = sameDir;
                resolvedTarget = chosen;
            }
            if (!resolvedTarget) {
                fail(call->loc, "call to '" + (callee ? callee->name : std::string("?")) +
                                    "' is not supported at compile time");
            }
        }

        ProcDecl* proc = resolvedTarget;
        {
            Value hostResult;
            if (evalHostAllocatorProc(proc, args, hostResult)) return hostResult;
            // Compiler-supplied procedures: the interpreter stands in even when
            // the declaration carries a body ("get_runtime_info" returns
            // "__runtime_info" at run time).
            if ((proc->isCompileTime || proc->isIntrinsic) &&
                evalCompilerHostProc(proc, args, hostResult, call)) {
                return hostResult;
            }
        }
        // The numeric intrinsics of the Math module have no Jai body; evaluate
        // them with the host library when they are called at compile time.
        if (proc->isIntrinsic && !args.empty() && args[0].kind == Value::Kind::Float) {
            static const std::unordered_map<std::string, double (*)(double)> hostMath = {
                {"floor", static_cast<double (*)(double)>(std::floor)},
                {"ceil", static_cast<double (*)(double)>(std::ceil)},
                {"sqrt", static_cast<double (*)(double)>(std::sqrt)},
                {"sin", static_cast<double (*)(double)>(std::sin)},
                {"cos", static_cast<double (*)(double)>(std::cos)},
                {"round", static_cast<double (*)(double)>(std::round)},
                {"trunc", static_cast<double (*)(double)>(std::trunc)},
            };
            auto it = hostMath.find(proc->name);
            if (it != hostMath.end()) return floatValue(it->second(args[0].f));
        }
        // "sign_mask(*bytes, width)": bit i set where byte i's high bit is. The
        // argument is the address of a lane, so read the bytes back from the
        // compile-time value it points into.
        if (proc->isIntrinsic && proc->name == "sign_mask" && args.size() == 2) {
            std::vector<uint8_t> bytes;
            Expr* sourceExpr = call->args[0].get();
            // Skip any "cast(...)" around the address.
            while (auto* castExpr = kindCast<CastExpr>(sourceExpr)) {
                sourceExpr = castExpr->value.get();
            }
            auto* addressOf = kindCast<UnaryExpr>(sourceExpr);
            Expr* place = addressOf && addressOf->op == Tok::Star ? addressOf->operand.get()
                                                                 : sourceExpr;
            int64_t start = 0;
            if (auto* index = kindCast<IndexExpr>(place)) {
                Value array = eval(index->base.get());
                if (index->index) start = asInt(eval(index->index.get()));
                // A lane of a mask is one element wide: append only the low
                // bytes of its integer value ("lanes: [16] u8" gives one byte
                // per lane, not the eight bytes of an int64).
                Type* laneType = index->base->type && index->base->type->kind == TypeKind::Array
                                     ? index->base->type->elem
                                     : nullptr;
                size_t laneSize = laneType ? typeSize(laneType) : 1;
                if (array.kind == Value::Kind::Array) {
                    for (size_t k = static_cast<size_t>(start > 0 ? start : 0);
                         k < array.items.size(); ++k) {
                        uint64_t bits = static_cast<uint64_t>(asInt(array.items[k]));
                        for (size_t b = 0; b < laneSize; ++b)
                            bytes.push_back(static_cast<uint8_t>(bits >> (b * 8)));
                    }
                }
            } else {
                flattenValue(eval(place), bytes);
            }
            int64_t width = asInt(args[1]);
            if (width > 64) width = 64;
            uint64_t bits = 0;
            for (int64_t i = 0; i < width && i < static_cast<int64_t>(bytes.size()); ++i) {
                bits |= static_cast<uint64_t>(bytes[static_cast<size_t>(i)] >> 7) << i;
            }
            return intValue(static_cast<int64_t>(bits));
        }
        // Compile-time atomics ("compare_and_swap(*global, 0, 1)"): the
        // interpreter runs on one thread, so an atomic operation is a plain
        // read or write of the compile-time place the pointer names.
        if (proc->isIntrinsic &&
            (proc->name == "compare_and_swap" || proc->name == "atomic_load" ||
             proc->name == "atomic_store" || proc->name == "atomic_exchange") &&
            !call->args.empty()) {
            Value& place = lvalue(call->args[0].get());
            if (proc->name == "atomic_load") return place;
            if (proc->name == "atomic_exchange") {
                Value old = place;
                if (call->args.size() >= 2) place = eval(call->args[1].get());
                return old;
            }
            if (proc->name == "atomic_store") {
                if (call->args.size() >= 2) place = eval(call->args[1].get());
                return voidValue();
            }
            if (call->args.size() >= 3) {
                Value expected = eval(call->args[1].get());
                Value desired = eval(call->args[2].get());
                bool success = asCondition(evalBinary(Tok::EqEq, place, expected, call->loc),
                                           call->loc);
                Value old = place;
                if (success) place = desired;
                Value result;
                result.kind = Value::Kind::Tuple;
                result.items.push_back(boolValue(success));
                result.items.push_back(old);
                return result;
            }
        }
        // A build script selects its working directory before adding files.
        // The compiler keeps its own directory while checking code, so the call
        // reports success without moving; the script joins absolute paths.
        if (proc->name == "set_working_directory") return boolValue(true);
        if (proc->name == "get_working_directory") {
            std::error_code ec;
            return stringValue(std::filesystem::current_path(ec).string());
        }
        // "compiler_report(...)" reports a compile-time problem. The default        // mode (.ERROR) fails the build; .WARNING and .INFO only print.
        if (proc->name == "compiler_report") {
            bool explicitLocation = args.size() >= 4 &&
                                    args[0].kind == Value::Kind::String &&
                                    args[3].kind == Value::Kind::String;
            std::string text;
            std::string file;
            SourceLoc loc = call->loc;
            if (explicitLocation) {
                file = args[0].s;
                loc.line = static_cast<int>(asInt(args[1]));
                loc.column = static_cast<int>(asInt(args[2]));
                text = args[3].s;
            } else if (!args.empty() && args[0].kind == Value::Kind::String) {
                text = args[0].s;
            }
            int64_t mode = 0;
            bool modeFound = false;
            for (size_t i = 0; i < call->argNames.size() && i < args.size(); ++i) {
                if (call->argNames[i] != "mode") continue;
                mode = asInt(args[i]);
                modeFound = true;
                break;
            }
            // Calls whose defaults Sema has not materialized still pass the
            // mode in the last position of their declared form.
            if (!modeFound) {
                size_t modeIndex = explicitLocation ? 4 : 2;
                if (args.size() > modeIndex) mode = asInt(args[modeIndex]);
            }
            if (mode != 0) {
                if (!text.empty()) {
                    std::fprintf(stderr, "[compiler_report] %s\n", text.c_str());
                }
                return voidValue();
            }
            if (text.empty()) return voidValue();
            if (file.empty() && !procStack_.empty()) file = procStack_.back()->file;
            if (!file.empty()) {
                throw CompileError(file, loc, text, "metaprogram-report");
            }
            throw CompileError(loc, text, "metaprogram-report");
        }
        // Compile-time strings are immutable values, so copying one can just
        // share it ("copy_string(value,, temp)" in the standard library).
        if ((proc->name == "copy_string" || proc->name == "copy_temporary_string") &&
            !args.empty() && args[0].kind == Value::Kind::String) {
            return args[0];
        }
        // Compile-time heap allocation: the run-time "context" allocator only
        // exists in JIT-compiled code, so interpreted code uses the process
        // heap directly instead ("alloc"/"free" in the Basic module).
        {
            if (proc->name == "alloc" || proc->name == "talloc") {
                int64_t bytes = args.empty() ? 0 : args[0].i;
                void* memory = std::malloc(static_cast<size_t>(bytes > 0 ? bytes : 1));
                if (memory) {
                    hostBlocks_[reinterpret_cast<uint64_t>(memory)] =
                        static_cast<size_t>(bytes > 0 ? bytes : 1);
                }
                if (traceHostEnabled()) {
                    std::fprintf(stderr, "[hostAlloc] addr=%llx size=%lld\n",
                                 static_cast<unsigned long long>(
                                     reinterpret_cast<uint64_t>(memory)),
                                 static_cast<long long>(bytes));
                }
                Value pointer;
                pointer.kind = Value::Kind::Pointer;
                pointer.i = reinterpret_cast<int64_t>(memory);
                return pointer;
            }
            if (proc->name == "free") {
                // Compile-time storage stays allocated: a value made from it
                // may still be reachable after the program frees it.
                return voidValue();
            }
        }
        std::vector<Value> ordered(proc->params.size());
        std::vector<bool> used(call->args.size(), false);
        // Which argument each parameter took, so pointer parameters can be
        // copied back into the caller's place after the call.
        std::vector<int> paramArg(proc->params.size(), -1);
        size_t positional = 0;
        for (size_t i = 0; i < proc->params.size(); ++i) {
            int chosen = -1;
            for (size_t a = 0; a < call->args.size(); ++a) {
                if (!used[a] && a < call->argNames.size() &&
                    call->argNames[a] == proc->params[i].name) {
                    chosen = static_cast<int>(a);
                    break;
                }
            }
            if (chosen < 0) {
                while (positional < call->args.size() && used[positional]) ++positional;
                if (positional < call->args.size() &&
                    (positional >= call->argNames.size() || call->argNames[positional].empty())) {
                    chosen = static_cast<int>(positional);
                    ++positional;
                }
            }
            if (proc->params[i].isVariadic) {
                // The checked call already carries the packed elements
                // ("f(..files, type = t)" packs only "files"); packing the raw
                // argument list here would swallow the named arguments that
                // belong to the parameters after the variadic one.
                if (call->variadicPack) {
                    ordered[i] = eval(call->variadicPack.get());
                    for (size_t a = 0; a < call->args.size(); ++a) {
                        if (used[a]) continue;
                        if (a < call->argNames.size() && !call->argNames[a].empty()) continue;
                        used[a] = true;
                        if (a < call->argSpreads.size() && call->argSpreads[a]) break;
                    }
                    continue;
                }
                Value packed;
                packed.kind = Value::Kind::Array;
                for (size_t a = 0; a < call->args.size(); ++a) {
                    if (used[a]) continue;
                    if (a < call->argNames.size() && !call->argNames[a].empty()) continue;
                    used[a] = true;
                    // "f(..items)" passes the array's elements, not the array
                    // itself wrapped in another level.
                    if (a < call->argSpreads.size() && call->argSpreads[a] &&
                        args[a].kind == Value::Kind::Array) {
                        for (auto& item : args[a].items) packed.items.push_back(item);
                        continue;
                    }
                    packed.items.push_back(args[a]);
                }
                ordered[i] = std::move(packed);
                continue;
            }
            if (chosen < 0) {
                if (proc->params[i].defaultValue) {
                    ordered[i] = eval(proc->params[i].defaultValue);
                    continue;
                }
                fail(call->loc, "missing argument '" + proc->params[i].name +
                                    "' at compile time");
            }
            used[static_cast<size_t>(chosen)] = true;
            paramArg[i] = chosen;
            ordered[i] = args[static_cast<size_t>(chosen)];
        }
        // A slice ("[] T") is a view of the caller's elements; remember the
        // caller's array so pointers made through it ("peek_pointer") still
        // name that storage after this call returns.
        for (size_t i = 0; i < proc->params.size() && i < ordered.size(); ++i) {
            Type* paramType = proc->params[i].type;
            if (!paramType || (paramType->kind != TypeKind::Slice &&
                               paramType->kind != TypeKind::DynArray)) {
                continue;
            }
            int argIndex = paramArg[i];
            if (argIndex < 0 || ordered[i].kind != Value::Kind::Array) continue;
            if (Value* place = lvalueOrNull(call->args[static_cast<size_t>(argIndex)].get());
                place && place->kind == Value::Kind::Array) {
                // A slice view already names its backing storage; taking the
                // caller's variable would hide writes made to that storage.
                if (!ordered[i].pointee) setProvenance(ordered[i], place);
            }
        }
        std::vector<Value> finalParams;
        Value sliced = callProc(proc, std::move(ordered), &finalParams);
        for (size_t i = 0; i < proc->params.size() && i < finalParams.size(); ++i) {
            Type* paramType = proc->params[i].type;
            bool byReference = proc->params[i].isModify ||
                               (paramType && paramType->kind == TypeKind::Pointer);
            if (!byReference) continue;
            // A value that names caller storage already wrote through it. A
            // slice keeps its backing array in the same provenance fields, but
            // its count (and the elements copied into it) are its own, so it
            // still has to be copied back.
            if (finalParams[i].pointee &&
                finalParams[i].kind != Value::Kind::Array) {
                continue;
            }
            int argIndex = paramArg[i];
            if (argIndex < 0) continue;
            // "arr.data"/"arr.count" are views of the array, not slots: the
            // callee wrote through the storage it was given, so there is
            // nothing to copy back (the place of ".data" is the array itself,
            // and writing the pointer there would replace the array).
            if (auto* member =
                    kindCast<MemberExpr>(call->args[static_cast<size_t>(argIndex)].get());
                member && (member->isData || member->isCount || member->isAllocated ||
                           member->isDynAllocator)) {
                continue;
            }
            try {
                Value& place = lvalue(call->args[static_cast<size_t>(argIndex)].get());
                // Another pointer argument may name storage inside this value
                // ("emit_free(*g, *g.out)"): those writes are already in
                // "place", and copying the whole struct back would overwrite
                // them with the copy taken when the call started.
                int aliasedField = -2;
                for (size_t j = 0; j < finalParams.size(); ++j) {
                    if (j == i) continue;
                    Value* target = pointerTarget(finalParams[j], &placeAlive_);
                    if (!target) continue;
                    if (&place == target) {
                        aliasedField = -1;
                        break;
                    }
                    for (size_t k = 0; k < place.items.size(); ++k) {
                        if (valueHolds(place.items[k], target)) {
                            aliasedField = static_cast<int>(k);
                            break;
                        }
                    }
                    if (aliasedField >= 0) break;
                }
                if (aliasedField == -1) {
                    // A pointer argument names this whole value: it already
                    // wrote the final state through it.
                    continue;
                }
                if (aliasedField >= 0 && place.kind == Value::Kind::Struct &&
                    finalParams[i].kind == Value::Kind::Struct &&
                    place.items.size() == finalParams[i].items.size()) {
                    for (size_t k = 0; k < place.items.size(); ++k) {
                        if (static_cast<int>(k) == aliasedField) continue;
                        place.items[k] = finalParams[i].items[k];
                    }
                    continue;
                }
                place = std::move(finalParams[i]);
            } catch (const CompileError&) {
                // "f(null)" and other non-places have nowhere to copy back to.
            }
        }
        return sliced;
    }

    Value callProc(ProcDecl* proc, std::vector<Value> args,
                   std::vector<Value>* finalParams = nullptr) {
        if (!proc->hasBody) {
            Value hostResult;
            if (evalCompilerHostProc(proc, args, hostResult)) return hostResult;
            if (evalHostForeignProc(proc, args, hostResult)) return hostResult;
            fail(proc->loc, "procedure '" + proc->name + "' has no body to interpret");
        }
        procStack_.push_back(proc);
        const ProcDecl* savedProfProc = g_profEnabled ? g_profProc.exchange(proc) : nullptr;
        if (traceCallsEnabled()) {
            std::fprintf(stderr, "[call] %s (%zu args)\n", proc->name.c_str(), args.size());
        }
        struct StackPop {
            std::vector<ProcDecl*>& stack;
            const ProcDecl* saved;
            ~StackPop() {
                stack.pop_back();
                if (g_profEnabled) g_profProc.store(saved);
            }
        } stackPop{procStack_, savedProfProc};
        if (ensureChecked_ && !proc->isChecked) ensureChecked_(proc);
        if (++depth_ > 256) fail(proc->loc, "compile-time call depth exceeded");

        pushScope();
        for (size_t i = 0; i < proc->params.size() && i < args.size(); ++i) {
            // A parameter declared by value takes the pointed-to element when
            // the argument is an element pointer ("f(data[i])" where sema
            // lowered the index to a pointer expression).
            Type* paramType = proc->params[i].type;
            if (paramType && paramType->kind != TypeKind::Pointer &&
                args[i].kind == Value::Kind::Pointer) {
                derefValueForType(args[i], paramType);
            }
            // Aggregates bind by move: the argument vector is not used again,
            // and copying a large struct into its parameter (then copying it
            // back) dominated calls like the regex DFA builder's.
            Value bound;
            if (!paramType || paramType->kind == TypeKind::Pointer ||
                paramType->kind == TypeKind::Struct ||
                paramType->kind == TypeKind::Array ||
                paramType->kind == TypeKind::Slice ||
                paramType->kind == TypeKind::DynArray ||
                paramType->kind == TypeKind::String ||
                paramType->kind == TypeKind::Any) {
                bound = std::move(args[i]);
            } else {
                bound = convert(args[i], paramType);
            }
            defineVar(proc->params[i].name, std::move(bound));
            // "using builder: *String_Builder" brings "builder"'s fields into
            // scope by their plain names.
            if (proc->params[i].isUsing) {
                if (usingScopes_.back().insert(proc->params[i].name).second) ++usingVarCount_;
            }
        }
        // Named results ("-> (a: u32, b: u32)") are locals the body assigns to;
        // returning with no values yields them.
        for (size_t i = 0; i < proc->returns.size(); ++i) {
            const std::string& name = proc->returns[i].name;
            if (name.empty()) continue;
            bool shadowed = false;
            for (auto& param : proc->params) {
                if (param.name == name) {
                    shadowed = true;
                    break;
                }
            }
            if (shadowed) continue;
            Value initial = proc->returns[i].defaultValue
                                ? eval(proc->returns[i].defaultValue)
                                : makeDefault(proc->returns[i].type);
            defineVar(name, convert(initial, proc->returns[i].type));
        }

        Value result;
        Value savedReturn = returnValue_;
        returnValue_ = voidValue();

        try {
            if (proc->exprBody) {
                result = eval(proc->exprBody.get());
            } else if (proc->body) {
                Flow flow = execStmt(proc->body.get());
                if (flow == Flow::Return) result = returnValue_;
            } else {
                fail(proc->loc, "procedure '" + proc->name + "' has no body to interpret");
            }
        } catch (...) {
            // A compile error thrown from the interpreted body (a failed
            // compile-time assert, for example) must still leave the evaluator
            // usable: the caller may catch it and continue.
            returnValue_ = savedReturn;
            popScope();
            --depth_;
            throw;
        }

        returnValue_ = savedReturn;
        if (!proc->returns.empty() && result.kind == Value::Kind::Void) {
            // A bare "return;" (or falling off the end) reports the named
            // results, zero-initialized where the body never assigned them.
            if (proc->returns.size() == 1) {
                result = makeDefault(proc->returns[0].type);
            } else {
                Value tuple;
                tuple.kind = Value::Kind::Tuple;
                for (auto& ret : proc->returns) tuple.items.push_back(makeDefault(ret.type));
                result = std::move(tuple);
            }
            for (size_t i = 0; i < proc->returns.size(); ++i) {
                const std::string& name = proc->returns[i].name;
                if (name.empty()) continue;
                bool shadowed = false;
                for (auto& param : proc->params) {
                    if (param.name == name) {
                        shadowed = true;
                        break;
                    }
                }
                Value* found = shadowed ? nullptr : findVar(name);
                if (!found) continue;
                if (proc->returns.size() == 1) result = *found;
                else result.items[i] = *found;
            }
        }
        if (finalParams) {
            // Compile-time pointers are the pointed-to value itself, so the
            // caller copies a pointer parameter back after the call. The slot
            // is moved out: the scope is popped right after.
            finalParams->clear();
            for (size_t i = 0; i < proc->params.size(); ++i) {
                Value* found = findVar(proc->params[i].name);
                finalParams->push_back(found ? std::move(*found) : voidValue());
            }
        }
        popScope();
        --depth_;
        if (!proc->returns.empty()) return convert(result, proc->returns[0].type);
        return voidValue();
    }

    void emitChar(char c) {
        if (output_) {
            *output_ += c;
            return;
        }
        std::fputc(c, stdout);
    }

    Value evalPrint(CallExpr* call) {
        auto* format = kindCast<StringLitExpr>(call->args[0].get());
        if (!format) fail(call->loc, "print needs a literal format string");

        size_t argIndex = 1;
        const std::string& text = format->value;
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] != '%') {
                emitChar(text[i]);
                continue;
            }
            if (i + 1 < text.size() && text[i + 1] == '%') {
                emitChar('%');
                ++i;
                continue;
            }
            if (i + 1 < text.size() && text.find("dsfvd", text[i + 1]) != std::string::npos) {
                ++i;
            }
            if (argIndex >= call->args.size()) continue;
            Expr* arg = call->args[argIndex++].get();
            printValue(eval(arg), arg->type);
        }
        return voidValue();
    }

    // "IDENT | OTHER" for a flags value, or the member name of a plain enum.
    static std::string enumText(const Value& value, Type* type) {
        int64_t v = asInt(value);
        EnumDecl* decl = type ? type->enumDecl : nullptr;
        if (!decl) return std::to_string(static_cast<long long>(v));
        if (decl->isFlags) {
            if (v == 0) return "0";
            std::string out;
            for (auto& member : decl->members) {
                if (member.value == 0 || (v & member.value) != member.value) continue;
                if (!out.empty()) out += " | ";
                out += member.name;
            }
            return out.empty() ? std::to_string(static_cast<long long>(v)) : out;
        }
        for (auto& member : decl->members) {
            if (member.value == v) return member.name;
        }
        return std::to_string(static_cast<long long>(v));
    }

    void printValue(const Value& value, Type* type) {
        std::string text;
        appendValue(text, value, type);
        emit(text);
    }

    // Compile-time output goes to a capture buffer when one is installed, so a
    // run that ends up needing run-time state does not print twice.
    void emit(const std::string& text) {
        if (output_) {
            *output_ += text;
            return;
        }
        std::fwrite(text.data(), 1, text.size(), stdout);
    }

    void appendValue(std::string& out, const Value& value, Type* type) {
        if (value.kind == Value::Kind::Type) {
            out += value.runtimeType ? typeName(value.runtimeType) : "?";
            return;
        }
        if (type && type->kind == TypeKind::Enum) {
            out += enumText(value, type);
            return;
        }
        if (type && type->kind == TypeKind::Bool) {
            out += value.b ? "true" : "false";
            return;
        }
        if (type && type->kind == TypeKind::String) {
            out += value.s;
            return;
        }
        if (type && type->kind == TypeKind::Float) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%g", asDouble(value));
            out += buf;
            return;
        }
        if (type && (type->kind == TypeKind::Pointer || type->kind == TypeKind::Proc)) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%p",
                          reinterpret_cast<const void*>(static_cast<uintptr_t>(value.i)));
            out += buf;
            return;
        }
        if (type && type->kind == TypeKind::Int && type->bits == 8) {
            // A byte prints as its character ("append(*builder, byte)").
            out.push_back(static_cast<char>(asInt(value)));
            return;
        }
        out += std::to_string(static_cast<long long>(asInt(value)));
    }

    // Formats a print-style argument list into a string.
    std::string formatText(CallExpr* call, size_t firstArg) {
        Expr* formatExpr = call->args[firstArg].get();
        std::string text;
        if (auto* format = kindCast<StringLitExpr>(formatExpr)) {
            text = format->value;
        } else {
            // A runtime format string is permitted; its content is known here
            // because the call runs at compile time.
            Value formatString = eval(formatExpr);
            if (formatString.kind != Value::Kind::String) {
                fail(call->loc, "the format string must be a string");
            }
            text = formatString.s;
        }
        std::string out;
        size_t argIndex = firstArg + 1;
        // "formatInt(x, base = 16, minimum_digits = 2)" wraps a value for
        // printing; at compile time the wrapper's Any is not rendered by the
        // module formatter, so format it here.
        auto formatIntArg = [&](Expr* argExpr, std::string& text_out) -> bool {
            auto* fc = kindCast<CallExpr>(argExpr);
            if (!fc || !fc->target || fc->target->name != "formatInt" ||
                fc->args.empty()) {
                return false;
            }
            Value v = eval(fc->args[0].get());
            int64_t base = 10;
            int64_t minimumDigits = 1;
            for (size_t k = 1; k < fc->args.size(); ++k) {
                const std::string& name =
                    k < fc->argNames.size() ? fc->argNames[k] : std::string();
                if (name == "base") base = asInt(eval(fc->args[k].get()));
                else if (name == "minimum_digits") minimumDigits = asInt(eval(fc->args[k].get()));
            }
            if (base < 2 || base > 36) base = 10;
            if (minimumDigits < 0) minimumDigits = 0;
            if (v.kind == Value::Kind::Bool) v = intValue(v.b ? 1 : 0);
            int64_t iv = asInt(v);
            Type* valueType = fc->args[0]->type;
            bool isSigned = !valueType || valueType->kind != TypeKind::Int ||
                            valueType->isSigned;
            static const char* digitChars = "0123456789abcdefghijklmnopqrstuvwxyz";
            bool negative = isSigned && iv < 0;
            uint64_t remaining = negative ? static_cast<uint64_t>(-(iv + 1)) + 1
                                          : static_cast<uint64_t>(iv);
            std::string digits;
            do {
                digits.push_back(digitChars[remaining % static_cast<uint64_t>(base)]);
                remaining /= static_cast<uint64_t>(base);
            } while (remaining != 0);
            while (static_cast<int64_t>(digits.size()) < minimumDigits) digits.push_back('0');
            if (negative) text_out.push_back('-');
            text_out.append(digits.rbegin(), digits.rend());
            return true;
        };
        // A multi-return argument expands into one print argument per result
        // ("sprint("pp_%.txt", get_basename_and_path(name))").
        std::vector<Value> pending;
        auto appendByKind = [&](const Value& v) {
            switch (v.kind) {
            case Value::Kind::String: out += v.s; return;
            case Value::Kind::Bool: out += v.b ? "true" : "false"; return;
            case Value::Kind::Float: {
                char buf[64];
                std::snprintf(buf, sizeof(buf), "%g", v.f);
                out += buf;
                return;
            }
            case Value::Kind::Int:
                out += std::to_string(static_cast<long long>(v.i));
                return;
            case Value::Kind::Void: return;
            default: appendValue(out, v, nullptr); return;
            }
        };
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] != '%') {
                out += text[i];
                continue;
            }
            // Jai's print grammar: every '%' is a substitution, so "%%" takes
            // two arguments (it is not a literal percent).
            if (i + 1 < text.size() && text.find("dsfvd", text[i + 1]) != std::string::npos) {
                ++i;
            }
            // "%1".."%9" select the substitution argument by index.
            if (i + 1 < text.size() && text[i + 1] >= '0' && text[i + 1] <= '9') {
                size_t chosen = firstArg + static_cast<size_t>(text[i + 1] - '0');
                ++i;
                if (chosen < call->args.size()) {
                    Expr* chosenArg = call->args[chosen].get();
                    if (!formatIntArg(chosenArg, out)) {
                        Value v = eval(chosenArg);
                        if (v.kind == Value::Kind::Tuple) {
                            for (auto& item : v.items) appendByKind(item);
                        } else {
                            appendValue(out, v, chosenArg->type);
                        }
                    }
                }
                continue;
            }
            if (!pending.empty()) {
                Value v = std::move(pending.front());
                pending.erase(pending.begin());
                appendByKind(v);
                continue;
            }
            if (argIndex >= call->args.size()) continue;
            Expr* arg = call->args[argIndex++].get();
            if (formatIntArg(arg, out)) continue;
            Value v = eval(arg);
            if (v.kind == Value::Kind::Tuple) {
                for (auto& item : v.items) pending.push_back(item);
                if (!pending.empty()) {
                    Value firstItem = std::move(pending.front());
                    pending.erase(pending.begin());
                    appendByKind(firstItem);
                }
                continue;
            }
            appendValue(out, v, arg->type);
        }
        return out;
    }

    // Returns the storage of "*builder" (a local String_Builder value).
    Value& builderTarget(Expr* expr) {
        if (auto* unary = kindCast<UnaryExpr>(expr)) {
            if (unary->op == Tok::Star) return lvalue(unary->operand.get());
        }
        return lvalue(expr);
    }

    // The String_Builder storage a "*String_Builder" parameter names.
    Value& builderStorage(Expr* expr) {
        Value& slot = builderTarget(expr);
        if (Value* target = targetOf(slot)) return *target;
        return slot;
    }

    Value eval(Expr* expr) {
        struct EvalDepth {
            Interpreter* self;
            explicit EvalDepth(Interpreter* s) : self(s) { ++self->evalDepth_; }
            ~EvalDepth() { --self->evalDepth_; }
        } evalDepthGuard(this);
        if (evalDepth_ > 12000) {
            std::string stackText;
            for (auto* p : procStack_) stackText += p->name + " <- ";
            std::fprintf(stderr, "[recursion] %s:%d text=%s stack=%s\n",
                         diagnosticFile().c_str(), expr ? expr->loc.line : 0,
                         expr ? exprText(expr).c_str() : "?", stackText.c_str());
            fail(expr ? expr->loc : SourceLoc(),
                 "compile-time evaluation recursion too deep");
        }
        if (!expr) return voidValue();
        if (traceEvalEnabled()) {
            std::fprintf(stderr, "[eval] %s:%d:%d %s\n", diagnosticFile().c_str(),
                         expr->loc.line, expr->loc.column, typeid(*expr).name());
        }

        if (auto* e = kindCast<IntLitExpr>(expr)) return intValue(e->value);
        if (auto* e = kindCast<FloatLitExpr>(expr)) return floatValue(e->value);
        if (auto* e = kindCast<StringLitExpr>(expr)) return stringValue(e->value);
        if (auto* e = kindCast<BoolLitExpr>(expr))
            return boolValue(e->compileTimeDirective ? true : e->value);
        if (auto* e = kindCast<ExistsExpr>(expr)) {
            if (!e->resolved) throw CompileError(e->loc, "'#exists' was not resolved");
            return boolValue(e->value);
        }
        if (kindCast<NullLitExpr>(expr)) return makeDefault(types_.pointerTo(types_.voidType()));
        if (auto* e = kindCast<RunExpr>(expr)) {
            return eval(e->expr.get());
        }
        // A slice over a program data block registered at compile time.
        if (auto* e = kindCast<DataRefExpr>(expr)) {
            if (e->block < 0 ||
                e->block >= static_cast<int64_t>(g_compilerSegments.size())) {
                return arrayValue({});
            }
            const CompilerDataSegmentInfo& segment =
                g_compilerSegments[static_cast<size_t>(e->block)];
            return hostArrayValue(segment.addr, types_.intType(8, false),
                                  segment.count);
        }

        if (auto* e = kindCast<BlockExpr>(expr)) {
            pushScope();
            defers_.emplace_back();
            Flow flow = Flow::Normal;
            for (auto& stmt : e->stmts) {
                flow = execStmt(stmt.get());
                if (flow != Flow::Normal) break;
            }
            Value result = flow == Flow::Return
                               ? returnValue_
                               : (e->value ? eval(e->value.get()) : voidValue());
            runDefers(defers_.size() - 1);
            defers_.pop_back();
            popScope();
            return result;
        }

        if (auto* e = kindCast<TupleExpr>(expr)) {
            Value tuple;
            tuple.kind = Value::Kind::Tuple;
            for (auto& value : e->values) tuple.items.push_back(eval(value.get()));
            return tuple;
        }

        if (auto* e = kindCast<IdentExpr>(expr)) {
            // A type parameter or type name used as a compile-time value.
            if (e->isType && e->typeValue) {
                if (e->type && e->type->kind == TypeKind::TypeInfo) {
                    return typeValue(e->typeValue);
                }
                return stringValue(e->typeNameText);
            }
            if (Value* found = findVarCached(e, e->name)) return *found;
            // A field of a "using" parameter ("if failed" in a proc that takes
            // "using builder: *String_Builder").
            if (Value* found = findUsingMember(e->name)) return *found;
            // A local whose initializer was already folded to a literal
            // ("FULL :: #run join_template(...)") still has a compile-time
            // value for the "#insert #run" statements that follow it.
            if (e->var && !e->var->isGlobal && e->var->init) {
                Expr* init = e->var->init.get();
                if (kindCast<StringLitExpr>(init) || kindCast<IntLitExpr>(init) ||
                    kindCast<FloatLitExpr>(init) || kindCast<BoolLitExpr>(init)) {
                    return eval(init);
                }
            }
            // A local Code constant keeps its fragment on the declaration, so
            // compile-time evaluation can use it from any interpreter instance.
            if (e->var && e->var->codeFragment) {
                return codeValue(cloneFragment(e->var->codeFragment.get()));
            }
            if (e->type && e->type->kind == TypeKind::Code) {
                // A "Code" constant keeps its fragment in the declaration.
                refreshDeclarationIndexes();
                auto constants = constantIndex_.find(e->name);
                if (constants != constantIndex_.end()) {
                    for (VarDecl* constant : constants->second) {
                        if (constant->init) return eval(constant->init.get());
                    }
                }
            }
            if (e->var && e->var->isGlobal) return globalVar(e->var);
            // A global declared by an "#insert #run" whose declaration was not
            // bound to this identifier yet ("find_byte_table" in an early
            // compile-time check).
            if (!e->var && !e->isConstant && !e->isType && !e->isEnumValue) {
                refreshDeclarationIndexes();
                auto globals = globalIndex_.find(e->name);
                if (globals != globalIndex_.end() && !globals->second.empty()) {
                    return globalVar(globals->second.front());
                }
            }
            // A procedure name used as a value ("Allocator.{ proc, null }").
            if (e->proc) {
                Value v;
                v.kind = Value::Kind::Proc;
                v.proc = e->proc;
                return v;
            }
            if (!e->isConstant && !e->isType) {
                refreshDeclarationIndexes();
                auto procs = procIndex_.find(e->name);
                if (procs != procIndex_.end() && !procs->second.empty()) {
                    Value v;
                    v.kind = Value::Kind::Proc;
                    v.proc = procs->second.front();
                    return v;
                }
            }
            if (e->isConstant) {
                // A string constant keeps its text; the int fields stay zero.
                if (e->constantIsString) return stringValue(e->constantString);
                if (e->type && e->type->kind == TypeKind::Bool) {
                    return boolValue(e->constantInt != 0);
                }
                return e->constantIsFloat ? floatValue(e->constantFloat)
                                          : intValue(e->constantInt);
            }
            if (e->isEnumValue) return intValue(e->enumValue);
            // A constant's initializer is evaluated from the raw AST ("R.KEY_EXECUTE"),
            // so an identifier that names another constant may not be folded yet
            // (a forward reference such as "KEY_EXECUTE :: KEY_READ;").
            refreshDeclarationIndexes();
            auto constants = constantIndex_.find(e->name);
            if (constants != constantIndex_.end()) {
                for (VarDecl* constant : constants->second) {
                    if (!constant->init) continue;
                    if (resolvingConstants_.count(constant)) continue;
                    resolvingConstants_.insert(constant);
                    try {
                        Value value = eval(constant->init.get());
                        resolvingConstants_.erase(constant);
                        return value;
                    } catch (const CompileError&) {
                        resolvingConstants_.erase(constant);
                    }
                }
            }
            fail(e->loc, "'" + e->name + "' has no compile-time value");
        }

        if (auto* e = kindCast<UnaryExpr>(expr)) {
            if (e->opOverload) {
                // "*obj[i]" through "operator *[]" passes the base and the
                // index, not the already-indexed element.
                if (e->op == Tok::Star) {
                    if (auto* index = kindCast<IndexExpr>(e->operand.get());
                        index && index->base->type &&
                        index->base->type->kind == TypeKind::Struct) {
                        Value base = eval(index->base.get());
                        Value slot = eval(index->index.get());
                        return callProc(e->opOverload, {std::move(base), std::move(slot)});
                    }
                }
                // A user-defined operator is just a procedure.
                return callProc(e->opOverload, {eval(e->operand.get())});
            }
            if (e->op == Tok::Star) {
                // "*s.field" is the field's address. A field stored in host
                // memory ("*entry.value" returning "**Value") must stay a place
                // pointer: collapsing it to the field's value would lose a
                // level of indirection.
                if (auto* member = kindCast<MemberExpr>(e->operand.get());
                    member && !member->isData && !member->isCount &&
                    !member->isAllocated && !member->isDynAllocator &&
                    !member->isReflection && !member->isConstant && !member->moduleVar &&
                    !member->moduleProc && !member->isEnumValue && !member->isType) {
                    if (Value* place = lvalueOrNull(member)) {
                        Value pointer;
                        pointer.kind = Value::Kind::Pointer;
                        pointer.pointee = place;
                        pointer.pointerElem =
                            e->type && e->type->kind == TypeKind::Pointer ? e->type->elem
                                                                         : nullptr;
                        // The address may have been a local of a scope that has
                        // since been popped; a struct field now lives there. A
                        // fresh generation both revives this place and keeps
                        // older pointers to a previous occupant of the address
                        // dead ("*c.shared" once the owning storage was reused).
                        pointer.pointeeGeneration = ++placeGeneration_;
                        placeAlive_[place] = pointer.pointeeGeneration;
                        return pointer;
                    }
                }
            }
            Value v = eval(e->operand.get());
            switch (e->op) {
            case Tok::Minus:
                if (v.kind == Value::Kind::Float) return floatValue(-v.f);
                return intValue(-asInt(v));
            case Tok::Plus:
                return v;
            case Tok::Bang:
                return boolValue(!asCondition(v, e->loc));
            case Tok::Tilde:
                return intValue(~asInt(v));
            case Tok::Star:
                // "*T" on a type value is the pointer-to type value; taking the
                // address of an element pointer yields that same pointer. Plain
                // address-of keeps the value model ("*local" arguments).
                if ((v.kind == Value::Kind::Type || v.kind == Value::Kind::String) &&
                    e->pointerType) {
                    return typeValue(e->pointerType);
                }
                if (isHostPointer(v)) {
                    Type* pointee = hostElemType(v, e->type);
                    if (pointee) return hostPlace(v.i, pointee, "star")->value;
                }
                // "*p" through a pointer into a compile-time string's bytes.
                if (v.kind == Value::Kind::String && e->type &&
                    e->type->kind == TypeKind::Int && e->type->bits > 0 &&
                    e->type->bits <= 64) {
                    return intValue(readStringPointer(v, derefWidth(e->type)));
                }
                // Sema lowers "data[i]" through a pointer to "*(data + i)"; in
                // value position that is the pointed-to value. Source "*x" is
                // the address and has a pointer type, so it stays the pointer.
                if (e->type && e->type->kind != TypeKind::Pointer) {
                    if (Value* target = targetOf(v)) return *target;
                }
                return v;
            case Tok::Shl:
                // "*T" on a type value (Type, or its type-name string) is the
                // pointer-to type value.
                if ((v.kind == Value::Kind::Type || v.kind == Value::Kind::String) &&
                    e->pointerType) {
                    return typeValue(e->pointerType);
                }
                // "(cast(*u64) text).*" loads a word from a compile-time
                // string's bytes ("hash_text", Json's "copy_bytes").
                if (v.kind == Value::Kind::String && e->type &&
                    e->type->kind == TypeKind::Int && e->type->bits > 0 &&
                    e->type->bits <= 64) {
                    return intValue(readStringPointer(v, derefWidth(e->type)));
                }
                // Dereference a pointer that names array storage.
                if (Value* target = targetOf(v)) return *target;
                if (isHostPointer(v)) {
                    Type* pointee = hostElemType(v, e->type);
                    if (pointee) return hostPlace(v.i, pointee, "shl")->value;
                }
                return v;
            default:
                fail(e->loc, "unary operator is not supported at compile time");
            }
        }

        if (auto* e = kindCast<BinaryExpr>(expr)) {
            if (e->opOverload) {
                // A user-defined operator is just a procedure; "#symmetric"
                // overloads were found with the operands swapped.
                Value a = eval(e->lhs.get());
                Value b = eval(e->rhs.get());
                if (e->opSwap) std::swap(a, b);
                return callProc(e->opOverload, {std::move(a), std::move(b)});
            }
            Value a = eval(e->lhs.get());
            // "&&"/"||" short-circuit on any falsy/truthy value, not just bools
            // ("last_positional && last_positional.kind" with a null pointer).
            if (e->op == Tok::AmpAmp && !asCondition(a, e->loc)) return boolValue(false);
            if (e->op == Tok::PipePipe && asCondition(a, e->loc)) return boolValue(true);
            Value b = eval(e->rhs.get());
            // Unsigned (u64) operands need unsigned division and shifts; the
            // compile-time value keeps the bits in an int64_t.
            Type* lhsType = e->lhs->type ? e->lhs->type : e->type;
            return evalBinary(e->op, a, b, e->loc, lhsType);
        }

        if (auto* e = kindCast<MultiAssignExpr>(expr)) {
            // "table[0], table[1] = 0, 1;" / "a, b = b, a;": every value is
            // evaluated before any target is written.
            std::vector<Value> values;
            for (auto& valueExpr : e->values) values.push_back(eval(valueExpr.get()));
            if (values.size() == 1 && values[0].kind == Value::Kind::Tuple &&
                e->targets.size() > 1) {
                // Move the tuple out before reusing the vector: assigning from
                // "values[0].items" would read inside the buffer that the
                // assignment is about to free.
                Value tuple = std::move(values[0]);
                values.clear();
                values = std::move(tuple.items);
            }
            Value result;
            for (size_t i = 0; i < e->targets.size(); ++i) {
                if (i >= values.size()) break;
                Value value = values[i];
                if (e->op == Tok::Eq) {
                    Value& target = lvalue(e->targets[i].get());
                    target = convert(value, e->targets[i]->type);
                    result = target;
                    continue;
                }
                Tok base = Tok::Plus;
                switch (e->op) {
                case Tok::PlusEq: base = Tok::Plus; break;
                case Tok::MinusEq: base = Tok::Minus; break;
                case Tok::StarEq: base = Tok::Star; break;
                case Tok::SlashEq: base = Tok::Slash; break;
                case Tok::PercentEq: base = Tok::Percent; break;
                case Tok::AmpEq: base = Tok::Amp; break;
                case Tok::PipeEq: base = Tok::Pipe; break;
                case Tok::CaretEq: base = Tok::Caret; break;
                case Tok::ShlEq: base = Tok::Shl; break;
                case Tok::ShrEq: base = Tok::Shr; break;
                default: fail(e->loc, "unsupported assignment at compile time");
                }
                Value& target = lvalue(e->targets[i].get());
                target = convert(evalBinary(base, target, value, e->loc, e->targets[i]->type),
                                 e->targets[i]->type);
                result = target;
            }
            hostCommit();
            return result;
        }

        if (auto* e = kindCast<AssignExpr>(expr)) {
            // "view: [] T; view.data = items.data; view.count = n" rebuilds a
            // slice from its parts: the array keeps the elements and the
            // provenance of the storage they came from.
            if (auto* member = kindCast<MemberExpr>(e->target.get());
                member && (member->isData || member->name == "data") &&
                e->op == Tok::Eq) {
                Value* basePtr = lvalueOrNull(member->base.get());
                // "*value.data" writes through a slice pointer parameter.
                if (basePtr) {
                    if (Value* target = targetOf(*basePtr)) {
                        basePtr = target;
                    } else if (isHostPointer(*basePtr)) {
                        if (Type* pointee = hostElemType(*basePtr, member->base->type)) {
                            basePtr = &hostPlace(basePtr->i, pointee, "assign-data")->value;
                        }
                    }
                }
                if (basePtr && basePtr->kind == Value::Kind::Array &&
                    basePtr->items.empty() && !basePtr->pointee) {
                    Value value = eval(e->value.get());
                    if (value.kind == Value::Kind::Pointer && value.pointee) {
                        Value* owner = value.pointee;
                        if (owner && owner->kind == Value::Kind::Array) {
                            int64_t start = value.pointeeIndex < 0 ? 0 : value.pointeeIndex;
                            if (start < static_cast<int64_t>(owner->items.size())) {
                                basePtr->items.assign(
                                    owner->items.begin() + static_cast<std::ptrdiff_t>(start),
                                    owner->items.end());
                            }
                        }
                        basePtr->pointee = value.pointee;
                        basePtr->pointeeIndex = value.pointeeIndex;
                        basePtr->pointeeArray = value.pointeeArray;
                        basePtr->pointeeGeneration = value.pointeeGeneration;
                    }
                    hostCommit();
                    return value;
                }
            }
            // "text.count -= 1" shortens a compile-time string or array.
            if (auto* member = kindCast<MemberExpr>(e->target.get());
                member && member->isCount) {
                Value& baseRef = lvalue(member->base.get());
                // "array.count = n" on a pointer parameter ("*[..] T" in
                // "array_resize") writes the pointed-to array's count.
                Value* resolvedBase = targetOf(baseRef);
                if (!resolvedBase && isHostPointer(baseRef)) {
                    if (Type* pointee = hostElemType(baseRef, member->base->type)) {
                        resolvedBase = &hostPlace(baseRef.i, pointee, "assign-count")->value;
                    }
                }
                Value& base = resolvedBase ? *resolvedBase : baseRef;
                int64_t amount = asInt(eval(e->value.get()));
                int64_t current = base.kind == Value::Kind::String
                                      ? static_cast<int64_t>(base.s.size())
                                  : base.kind == Value::Kind::Array
                                      ? logicalCount(base)
                                      : 0;
                int64_t next = current;
                switch (e->op) {
                case Tok::Eq: next = amount; break;
                case Tok::PlusEq: next = current + amount; break;
                case Tok::MinusEq: next = current - amount; break;
                default: fail(e->loc, "unsupported '.count' assignment at compile time");
                }
                if (next < 0) next = 0;
                if (base.kind == Value::Kind::String) {
                    if (static_cast<size_t>(next) < base.s.size())
                        base.s.resize(static_cast<size_t>(next));
                } else if (base.kind == Value::Kind::Array) {
                    // Lowering the count keeps the storage, so the removed slot
                    // can still be read through ".data[old_count]" during a
                    // swap-remove ("array_unordered_remove_by_index").
                    if (next > static_cast<int64_t>(base.items.size())) {
                        Type* elem = nullptr;
                        if (member->base->type && member->base->type->kind == TypeKind::Array) {
                            elem = member->base->type->elem;
                        }
                        base.items.resize(static_cast<size_t>(next),
                                          elem ? makeDefault(elem) : voidValue());
                    }
                    base.countOverride = static_cast<size_t>(next) == base.items.size() ? -1 : next;
                }
                hostCommit();
                return intValue(next);
            }
            // Evaluate the right-hand side before taking the destination: the
            // evaluation may add locals and reallocate the scope maps, which
            // would leave a reference into them dangling.
            // An untyped literal takes its type from the assignment target
            // ("array.* = .{}" clears a dynamic array).
            if (auto* lit = kindCast<StructLitExpr>(e->value.get());
                lit && !lit->structType && !lit->type && e->target->type) {
                lit->type = e->target->type;
            }
            // "d.trans = d.rows": a dynamic-array assignment copies the
            // descriptor, not the elements. When both sides are fields of the
            // same struct object, keep the target as a view of the source's
            // storage instead of deep-copying a large table on every
            // assignment; mutation materializes the view first.
            if (e->op == Tok::Eq && e->value->type && e->target->type &&
                (e->value->type->kind == TypeKind::DynArray ||
                 e->value->type->kind == TypeKind::Slice) &&
                (e->target->type->kind == TypeKind::DynArray ||
                 e->target->type->kind == TypeKind::Slice) &&
                e->value->type->elem == e->target->type->elem) {
                auto* targetMember = kindCast<MemberExpr>(e->target.get());
                auto* valueMember = kindCast<MemberExpr>(e->value.get());
                if (targetMember && valueMember) {
                    Value* targetBase = simplePlaceOf(targetMember->base.get());
                    Value* sourceBase = simplePlaceOf(valueMember->base.get());
                    if (targetBase) {
                        if (Value* resolved = targetOf(*targetBase)) targetBase = resolved;
                    }
                    if (sourceBase) {
                        if (Value* resolved = targetOf(*sourceBase)) sourceBase = resolved;
                    }
                    if (targetBase && targetBase == sourceBase &&
                        targetBase->kind == Value::Kind::Struct) {
                        Value* source = simplePlaceOf(e->value.get());
                        Value* target = simplePlaceOf(e->target.get());
                        if (source && target && target != source &&
                            source->kind == Value::Kind::Array &&
                            source->hostAddr == 0 &&
                            target->kind == Value::Kind::Array) {
                            if (target->pointee == source && target->pointeeArray) {
                                target->countOverride = logicalCount(*source);
                            } else {
                                Value view;
                                view.kind = Value::Kind::Array;
                                view.pointee = source;
                                view.pointeeArray = true;
                                view.pointeeIndex = 0;
                                view.countOverride = logicalCount(*source);
                                *target = std::move(view);
                            }
                            hostCommit();
                            return *target;
                        }
                    }
                }
            }
            Value value = firstValue(eval(e->value.get()));
            // "dest.* = v" / "*(cast(*u64) dest) = v" where the pointer names a
            // compile-time string's bytes: the store lands in that string
            // (Json's inline "copy_bytes" writes through ".data" pointers).
            if (e->op == Tok::Eq) {
                if (auto* deref = kindCast<UnaryExpr>(e->target.get());
                    deref && (deref->op == Tok::Star || deref->op == Tok::Shl ||
                              deref->valueDeref)) {
                    Expr* operand = deref->operand.get();
                    if (kindCast<IdentExpr>(operand) || kindCast<MemberExpr>(operand)) {
                        if (Value* place = lvalueOrNull(operand)) {
                            if (writeStringPointer(*place, asInt(value),
                                                   derefWidth(deref->type))) {
                                hostCommit();
                                return value;
                            }
                        }
                    } else if (kindCast<CastExpr>(operand)) {
                        Value pointerValue = eval(operand);
                        if (writeStringPointer(pointerValue, asInt(value),
                                               derefWidth(deref->type))) {
                            hostCommit();
                            return value;
                        }
                    }
                }
            }
            // "level = child.*" stores a new reference in a name bound by
            // "level := *place": the name follows the storage the right-hand
            // pointer names instead of overwriting the old place's value.
            if (e->op == Tok::Eq && e->value->type &&
                e->value->type->kind == TypeKind::Pointer) {
                if (auto* ident = kindCast<IdentExpr>(e->target.get())) {
                    if (Value** slot = aliasSlotFor(ident->name)) {
                        Value* place = nullptr;
                        if (value.kind == Value::Kind::Pointer) {
                            if (value.pointee) {
                                place = pointerTarget(value, &placeAlive_);
                            } else if (isHostPointer(value)) {
                                if (Type* pointee = hostElemType(value, e->value->type)) {
                                    place = &hostPlace(value.i, pointee, "rebind")->value;
                                }
                            } else if (value.i == 0) {
                                // A null reference has no storage; a stable
                                // null value keeps "if !level" false.
                                tempValues_.push_back(value);
                                place = &tempValues_.back();
                                placeAlive_[place] = ++placeGeneration_;
                            }
                        }
                        if (place) {
                            *slot = place;
                            return value;
                        }
                        if (value.kind == Value::Kind::Pointer) {
                            // A pointer the value model cannot follow (a dead
                            // place) leaves the old reference alone.
                            return value;
                        }
                    }
                }
            }
            // "d.mark_a[at] = value": a scalar element of a host-backed array is
            // stored straight into its bytes. The general path builds a typed
            // view for the element and writes it back at the next statement
            // boundary, which dominated compile-time table walks.
            if (e->op == Tok::Eq) {
                if (auto* index = kindCast<IndexExpr>(e->target.get());
                    index && !index->overload) {
                    if (Value* basePlace = simplePlaceOf(index->base.get())) {
                        Value* array = targetOf(*basePlace);
                        if (!array) array = basePlace;
                        if (array->kind == Value::Kind::Array && array->hostAddr != 0 &&
                            array->hostElem) {
                            int64_t at = asInt(eval(index->index.get()));
                            if (at >= 0 && at < logicalCount(*array)) {
                                Value stored = convert(value, index->type
                                                                  ? index->type
                                                                  : array->hostElem);
                                if (hostScalarWrite(*array, at, stored)) return value;
                            }
                        }
                    }
                }
            }
            if (auto* index = kindCast<IndexExpr>(e->target.get())) {
                Value* owner = nullptr;
                int64_t baseOffset = 0;
                if (auto* member = kindCast<MemberExpr>(index->base.get());
                    member && member->name == "data") {
                    owner = &lvalue(member->base.get());
                } else {
                    // "text[i] = byte" writes one byte of a compile-time
                    // string; a pointer into one ("p[i] = byte" where "p" is
                    // "s.data") writes the string the pointer names.
                    try {
                        Value& direct = lvalue(index->base.get());
                        if (Value* storage = stringStorageOf(direct)) {
                            owner = storage;
                            baseOffset = stringStorageStart(direct);
                        } else if (direct.kind == Value::Kind::String) {
                            owner = &direct;
                        }
                    } catch (const CompileError&) {
                    }
                }
                if (owner && owner->kind == Value::Kind::String) {
                    // "s.data[i] = byte" / "s[i] = byte" writes one byte, and
                    // "s[i] -= 32" updates it ("name[0] -= 32").
                    int64_t at = baseOffset + asInt(eval(index->index.get()));
                    Value byte =
                        index->type ? convert(value, index->type) : std::move(value);
                    int64_t code = byte.kind == Value::Kind::String
                                       ? (byte.s.empty()
                                              ? 0
                                              : static_cast<unsigned char>(byte.s[0]))
                                       : byte.i;
                    if (at >= 0 && static_cast<size_t>(at) < owner->s.size()) {
                        int64_t result = code;
                        if (e->op != Tok::Eq) {
                            int64_t current =
                                static_cast<unsigned char>(owner->s[static_cast<size_t>(at)]);
                            switch (e->op) {
                            case Tok::PlusEq: result = current + code; break;
                            case Tok::MinusEq: result = current - code; break;
                            case Tok::StarEq: result = current * code; break;
                            case Tok::SlashEq: result = code ? current / code : current; break;
                            case Tok::PercentEq:
                                result = code ? current % code : current;
                                break;
                            case Tok::AmpEq: result = current & code; break;
                            case Tok::PipeEq: result = current | code; break;
                            case Tok::CaretEq: result = current ^ code; break;
                            case Tok::ShlEq: result = current << code; break;
                            case Tok::ShrEq: result = current >> code; break;
                            default: break;
                            }
                        }
                        owner->s[static_cast<size_t>(at)] =
                            static_cast<char>(result & 0xff);
                        if (e->op != Tok::Eq) return intValue(result & 0xff);
                    }
                    return byte;
                }
            }
            Value* targetPlace = nullptr;
            try {
                targetPlace = &lvalue(e->target.get());
            } catch (const CompileError&) {
                // A write through a computed compile-time pointer
                // ("(cast(*u16) (bytes + 2)).* = word") names memory the value
                // model cannot expose as a place; the write is dropped while
                // reads still see the bytes the pointer window covers.
                return value;
            }
            Value& target = *targetPlace;
            if (e->op == Tok::Eq) {
                derefValueForType(value, e->target->type);
                target = convert(value, e->target->type);
            } else {
                Tok base = Tok::Plus;
                switch (e->op) {
                case Tok::PlusEq: base = Tok::Plus; break;
                case Tok::MinusEq: base = Tok::Minus; break;
                case Tok::StarEq: base = Tok::Star; break;
                case Tok::SlashEq: base = Tok::Slash; break;
                case Tok::PercentEq: base = Tok::Percent; break;
                case Tok::AmpEq: base = Tok::Amp; break;
                case Tok::PipeEq: base = Tok::Pipe; break;
                case Tok::AmpAmpEq: base = Tok::AmpAmp; break;
                case Tok::PipePipeEq: base = Tok::PipePipe; break;
                case Tok::CaretEq: base = Tok::Caret; break;
                case Tok::ShlEq: base = Tok::Shl; break;
                case Tok::ShrEq: base = Tok::Shr; break;
                default: fail(e->loc, "unsupported assignment at compile time");
                }
                target = convert(evalBinary(base, target, value, e->loc, e->target->type),
                                 e->target->type);
            }
            // A union member (or an "#overlay" member) shares its bytes with
            // the other members, so the write has to show in their slots too.
            if (auto* member = kindCast<MemberExpr>(e->target.get())) {
                try {
                    Value* container = &lvalue(member->base.get());
                    // A parameter bound as a view of the caller's struct
                    // ("*T" arguments) stores no fields itself; the overlay
                    // sharing applies to the struct the view names.
                    if (Value* resolved = targetOf(*container)) container = resolved;
                    int index = member->fieldIndex;
                    // "scope.Value" may sit in an anonymous "using" subobject
                    // ("SCOPE_ID"); fieldPath names the way there.
                    if (!member->fieldPath.empty()) {
                        bool walkable = true;
                        for (size_t k = 0; k + 1 < member->fieldPath.size(); ++k) {
                            int step = member->fieldPath[k];
                            if (!container || container->kind != Value::Kind::Struct ||
                                step < 0 || static_cast<size_t>(step) >= container->items.size()) {
                                walkable = false;
                                break;
                            }
                            container = &container->items[static_cast<size_t>(step)];
                        }
                        if (walkable) index = member->fieldPath.back();
                        else container = nullptr;
                    }
                    if (container && container->kind == Value::Kind::Struct) {
                        if (index < 0 || static_cast<size_t>(index) >= container->items.size()) {
                            index = fieldIndexByName(*container, member->name);
                        }
                        if (index >= 0) syncSharedMembers(*container, index);
                    }
                } catch (const CompileError&) {
                }
            }
            hostCommit();
            return target;
        }

        if (auto* e = kindCast<CallExpr>(expr)) return evalCall(e);

        if (auto* e = kindCast<MemberExpr>(expr)) {
            if (e->valueArray) return eval(e->valueArray.get());
            // "member.name" / "member.type" / "member.notes" from a loop
            // unrolled over "type_info(T).members".
            if (e->isNotesList) {
                Value list;
                list.kind = Value::Kind::Array;
                for (auto& note : e->notes) list.items.push_back(stringValue(note));
                return list;
            }
            if (e->isReflection && !(e->type && e->type->kind == TypeKind::Array)) {
                if (e->reflectionDynamic) {
                    // The check-time type was a 'Type' parameter: reflect the
                    // concrete type argument now ("T" or "cast(*Type_Info) T").
                    IdentExpr* ident = kindCast<IdentExpr>(e->base.get());
                    if (auto* castBase = kindCast<CastExpr>(e->base.get())) {
                        ident = kindCast<IdentExpr>(castBase->value.get());
                    }
                    if (ident) {
                        if (Value* bound = findVar(ident->name);
                            bound && bound->kind == Value::Kind::Type && bound->runtimeType) {
                            return reflectTypeMember(e, bound->runtimeType);
                        }
                    }
                    // The base may itself evaluate to a compile-time type value
                    // ("(cast(*Type_Info_Array) expr.members[0].type).element_type").
                    Value baseValue = eval(e->base.get());
                    if (baseValue.kind == Value::Kind::Type && baseValue.runtimeType) {
                        return reflectTypeMember(e, baseValue.runtimeType);
                    }
                }
                if (e->type && (e->type->kind == TypeKind::Slice ||
                                e->type->kind == TypeKind::DynArray)) {
                    // "type_info(E).names" written directly on a compile-time type.
                    if (auto* ti = kindCast<TypeInfoExpr>(e->base.get());
                        ti && ti->reflected) {
                        return reflectTypeMember(e, ti->reflected);
                    }
                }
                if (e->reflectionIsString) return stringValue(e->reflectionString);
                if (e->reflectionType) return typeValue(e->reflectionType);
                return intValue(e->reflectionInt);
            }
            // A type nested in another type used as a compile-time value
            // ("c.unsigned_long" passed to a "$t: Type" parameter).
            if (e->isType && e->typeValue) return typeValue(e->typeValue);
            // "Module.proc" used as a value, e.g. "#assert A.p == B.p".
            if (e->moduleProc) {
                Value v;
                v.kind = Value::Kind::Proc;
                v.proc = e->moduleProc;
                return v;
            }
            // "Struct.CONSTANT" in a compile-time condition.
            if (auto* baseIdent = kindCast<IdentExpr>(e->base.get())) {
                if (baseIdent->isType && baseIdent->typeValue &&
                    baseIdent->typeValue->kind == TypeKind::Struct) {
                    return reflectTypeMember(e, baseIdent->typeValue);
                }
            }
            if (e->isCount) {
                if (Value* place = simplePlaceOf(e->base.get())) {
                    // A slice view is itself the array the count belongs to; its
                    // "pointee" names the element storage, not a longer array.
                    Value* resolved =
                        place->kind == Value::Kind::Array ? place : targetOf(*place);
                    if (!resolved) resolved = place;
                    if (resolved->kind == Value::Kind::Array) {
                        return intValue(logicalCount(*resolved));
                    }
                }
                Value base = eval(e->base.get());
                // "pointer_to_struct.count" auto-dereferences, like any field
                // read ("(cast(*string) p).count").
                if (isHostPointer(base)) {
                    Type* pointee = hostElemType(base, e->base->type);
                    if (pointee) base = hostPlace(base.i, pointee, "count")->value;
                }
                if (Value* target = targetOf(base)) base = *target;
                if (base.kind == Value::Kind::Array) {
                    return intValue(logicalCount(base));
                }
                if (base.kind == Value::Kind::String) {
                    return intValue(static_cast<int64_t>(base.s.size()));
                }
                fail(e->loc, "'.count' needs an array at compile time");
            }
            // "Module.CONSTANT" where the base is a "#import" alias: imported
            // names live in the flat global namespace.
            if (auto* baseIdent = kindCast<IdentExpr>(e->base.get())) {
                for (auto& alias : program_.moduleAliases) {
                    if (alias != baseIdent->name) continue;
                    refreshDeclarationIndexes();
                    auto constants = constantIndex_.find(e->name);
                    if (constants != constantIndex_.end()) {
                        for (VarDecl* constant : constants->second) {
                            if (!constant->init) continue;
                            // "PI64 :: Impl.PI64;" names a constant of another
                            // module; the flat namespace also holds this alias
                            // itself, so skip the self-reference.
                            if (auto* init = kindCast<MemberExpr>(constant->init.get());
                                init && init->name == e->name) {
                                continue;
                            }
                            return eval(constant->init.get());
                        }
                    }
                    auto globals = globalIndex_.find(e->name);
                    if (globals != globalIndex_.end()) {
                        for (VarDecl* global : globals->second) {
                            if (global->init) return eval(global->init.get());
                        }
                    }
                    break;
                }
            }
            if (e->isEnumValue) return intValue(e->enumValue);
            // Reading one field copies only that field. Evaluating the base as
            // a value would copy every array the struct holds, which makes
            // compile-time table walks ("d.mark_a[at]") quadratic.
            if (!e->isCount && !e->isData && !e->isAllocated && !e->isDynAllocator &&
                !e->isReflection && !e->isType && !e->moduleProc && !e->isEnumValue &&
                !e->isNotesList && e->base->type &&
                e->base->type->kind != TypeKind::Any) {
                if (Value* place = simplePlaceOf(e->base.get())) {
                    Value* resolved = targetOf(*place);
                    if (!resolved) resolved = place;
                    if (Value* view = usingBaseView(*resolved, e->base->type)) resolved = view;
                    if (resolved->kind == Value::Kind::Struct) {
                        Value* current = resolved;
                        bool walkable = true;
                        if (!e->fieldPath.empty()) {
                            for (int step : e->fieldPath) {
                                if (!current || current->kind != Value::Kind::Struct ||
                                    step < 0 ||
                                    static_cast<size_t>(step) >= current->items.size()) {
                                    walkable = false;
                                    break;
                                }
                                current = &current->items[static_cast<size_t>(step)];
                            }
                        } else {
                            int index = e->fieldIndex;
                            if (index < 0 ||
                                static_cast<size_t>(index) >= current->items.size()) {
                                index = fieldIndexByName(*current, e->name);
                            }
                            if (index < 0 ||
                                static_cast<size_t>(index) >= current->items.size()) {
                                walkable = false;
                            } else {
                                current = &current->items[static_cast<size_t>(index)];
                            }
                        }
                        if (walkable) return *current;
                    }
                }
            }
            Value base = eval(e->base.get());
            // An "Any" value is its payload plus the type it came from. The
            // reflective fields read that type rather than a struct layout.
            if (e->base->type && e->base->type->kind == TypeKind::Any) {
                Type* payload = base.staticType;
                if (!payload) {
                    switch (base.kind) {
                    case Value::Kind::Int: payload = types_.intType(64, true); break;
                    case Value::Kind::Float: payload = types_.floatType(64); break;
                    case Value::Kind::Bool: payload = types_.boolType(); break;
                    case Value::Kind::String: payload = types_.stringType(); break;
                    case Value::Kind::Pointer:
                        payload = types_.pointerTo(types_.voidType());
                        break;
                    default: payload = types_.voidType(); break;
                    }
                }
                if (e->name == "type") {
                    if (traceHostEnabled()) {
                        std::fprintf(stderr, "[any] type=%s tag=%d size=%zu value_kind=%d\n",
                                     typeName(payload).c_str(), interpretTypeTag(payload),
                                     hostSize(payload), static_cast<int>(base.kind));
                    }
                    return typeValue(payload);
                }
                if (e->name == "value_pointer") {
                    tempValues_.push_back(base);
                    Value* slot = &tempValues_.back();
                    placeAlive_[slot] = ++placeGeneration_;
                    Value pointer;
                    pointer.kind = Value::Kind::Pointer;
                    pointer.pointee = slot;
                    pointer.pointerElem = payload;
                    return pointer;
                }
            }
            // "p.field" through a pointer into host memory: decode the pointee.
            if (isHostPointer(base)) {
                Type* pointee = hostElemType(base, e->base->type);
                if (pointee) {
                    if (traceHostEnabled()) {
                        std::string stackText;
                        for (auto* p : procStack_) stackText += p->name + " <- ";
                        std::fprintf(stderr,
                                     "[member-host] %s:%d name=%s addr=%llx pointee=%s stack=%s\n",
                                     diagnosticFile().c_str(), e->loc.line, e->name.c_str(),
                                     static_cast<unsigned long long>(base.i),
                                     typeName(pointee).c_str(), stackText.c_str());
                    }
                    base = hostPlace(base.i, pointee, "member")->value;
                }
            }
            if (Value* view = usingBaseView(base, e->base->type)) base = *view;

            if (base.kind == Value::Kind::Node && base.node) {
                return nodeField(base.node.get(), e->name);
            }
            if (base.kind == Value::Kind::Type) {
                return reflectTypeMember(e, base.runtimeType);
            }
            // ".data" of an array pointer is that same storage pointer.
            if (base.kind == Value::Kind::Pointer && base.pointee && base.pointeeArray &&
                e->name == "data") {
                return base;
            }
            // A pointer into an array's storage answers the array's count.
            if (base.kind == Value::Kind::Pointer && base.pointee && base.pointeeArray &&
                (e->name == "count" || e->name == "allocated")) {
                return intValue(static_cast<int64_t>(base.pointee->items.size()));
            }
            // "." dereferences a pointer into an array ("bucket.data" where
            // "bucket" came from an array of *My_Bucket).
            if (Value* target = targetOf(base)) {
                base = *target;
                if (Value* view = usingBaseView(base, e->base->type)) base = *view;
            }
            // ".data" of an addressable array is a pointer into its storage, so
            // "arr.data + i" keeps naming the element. This also answers for a
            // pointer parameter ("*[] T" in "array_resize").
            if ((base.kind == Value::Kind::Array || base.kind == Value::Kind::ConstantStorage) &&
                e->name == "data") {
                if (base.kind == Value::Kind::Array) {
                    if (Value* storage = lvalueOrNull(e->base.get())) {
                        // A slice view's data is where its storage starts, so
                        // pointer arithmetic and writes reach the source array.
                        if (storage->kind == Value::Kind::Array && storage->pointee &&
                            storage->pointeeArray && storage->pointee->kind == Value::Kind::Array) {
                            int64_t start = storage->pointeeIndex < 0 ? 0 : storage->pointeeIndex;
                            return elementPointer(storage->pointee, start);
                        }
                        if (Value* target = targetOf(*storage)) storage = target;
                        if (storage->kind == Value::Kind::Array) {
                            return elementPointer(storage, 0);
                        }
                    }
                }
                return base;
            }
            // A compile-time string's "data" is the byte sequence itself, at its
            // place in the text it was sliced from. An addressable string keeps
            // the place, so "p.* = v"/"p[i] = v" write through to its bytes.
            if (base.kind == Value::Kind::String && e->name == "data") {
                if (Value* place = lvalueOrNull(e->base.get());
                    place && place->kind == Value::Kind::String) {
                    base.pointee = place;
                    base.pointeeIndex = 0;
                }
                if (!base.sourceText) {
                    base.sourceText = std::make_shared<const std::string>(base.s);
                    base.sourceOffset = 0;
                }
                return base;
            }
            if ((base.kind == Value::Kind::Array ||
                 base.kind == Value::Kind::ConstantStorage) && e->name == "count") {
                return intValue(logicalCount(base));
            }            if (base.kind == Value::Kind::Array && e->name == "allocated") {
                return intValue(static_cast<int64_t>(base.items.size()));
            }
            if (base.kind != Value::Kind::Struct) {
                fail(e->loc, std::string("field access needs a struct at compile time [.") +
                                 e->name + " kind=" +
                                 std::to_string(static_cast<int>(base.kind)) + " type=" +
                                 (e->base->type ? typeName(e->base->type) : "?") + "]");
            }
            if (!e->fieldPath.empty()) {
                // The field lives behind "using" subobjects ("context.logger"
                // through "base"), so walk the recorded path.
                Value* current = &base;
                bool walkable = true;
                for (int step : e->fieldPath) {
                    if (!current || current->kind != Value::Kind::Struct || step < 0 ||
                        static_cast<size_t>(step) >= current->items.size()) {
                        walkable = false;
                        break;
                    }
                    current = &current->items[static_cast<size_t>(step)];
                }
                if (walkable) return *current;
                // The path was recorded for another type of the same expression
                // (a shared node); fall back to the value's own layout.
            }
            int index = e->fieldIndex;
            if (index < 0 || static_cast<size_t>(index) >= base.items.size()) {
                index = fieldIndexByName(base, e->name);
            }
            if (index < 0 || static_cast<size_t>(index) >= base.items.size()) {
                if (Expr* constant = structBodyConstant(base.structDecl, e->name)) {
                    return eval(constant);
                }
                fail(e->loc, "unknown field '" + e->name + "' in '" +
                                 (base.structDecl ? base.structDecl->name
                                                  : std::string("<no type>")) + "'");
            }
            return base.items[static_cast<size_t>(index)];
        }

        if (auto* e = kindCast<IndexExpr>(expr)) {
            // "obj[i]" through "operator *[]": the operator returns the
            // element's address; the value is the element behind it.
            if (e->overload) {
                Value base = eval(e->base.get());
                Value slot = eval(e->index.get());
                Value result = callProc(e->overload, {std::move(base), std::move(slot)});
                if (e->pointerIndex) {
                    if (Value* target = targetOf(result)) return *target;
                }
                return result;
            }
            // Reading one element of an array place copies only that element;
            // evaluating the whole array would copy every element per access.
            if (Value* place = simplePlaceOf(e->base.get())) {
                Value* resolved = targetOf(*place);
                if (!resolved) resolved = place;
                if (resolved->kind == Value::Kind::Array) {
                    int64_t index = asInt(eval(e->index.get()));
                    if (resolved->hostAddr != 0 && resolved->hostStride > 0) {
                        if (index < 0 || index >= logicalCount(*resolved)) {
                            fail(e->loc, "array index out of bounds at compile time");
                        }
                        Value fast;
                        if (hostScalarRead(*resolved, index, fast)) return fast;
                        return hostArrayElement(*resolved, index);
                    }
                    if (index < 0 ||
                        static_cast<size_t>(index) >= resolved->items.size()) {
                        fail(e->loc, "array index out of bounds at compile time");
                    }
                    {
                        return resolved->items[static_cast<size_t>(index)];
                    }
                }
                // Same for one byte of a string place: "DATA[i]" on a large
                // global would otherwise copy the whole string per access.
                if (resolved->kind == Value::Kind::String) {
                    int64_t index = asInt(eval(e->index.get()));
                    if (Value* owner = stringStorageOf(*resolved)) {
                        int64_t at = stringStorageStart(*resolved) + index;
                        if (at < 0 || static_cast<size_t>(at) >= owner->s.size()) {
                            fail(e->loc, "string index out of bounds at compile time");
                        }
                        return intValue(
                            static_cast<uint8_t>(owner->s[static_cast<size_t>(at)]));
                    }
                    if (index < 0 || static_cast<size_t>(index) >= resolved->s.size()) {
                        fail(e->loc, "string index out of bounds at compile time");
                    }
                    return intValue(
                        static_cast<uint8_t>(resolved->s[static_cast<size_t>(index)]));
                }
            }
            Value base = eval(e->base.get());
            // "p[i]" where "p" points into host memory.
            if (isHostPointer(base)) {
                Type* elem = hostElemType(base, e->base->type);
                if (!elem) fail(e->loc, "cannot index an untyped pointer at compile time");
                int64_t offset = asInt(eval(e->index.get()));
                return hostPlace(base.i + offset * static_cast<int64_t>(alignUp(hostSize(elem), hostAlign(elem))), elem, "index")
                    ->value;
            }
            // Indexing an array that lives in host memory.
            if (base.kind == Value::Kind::Array && base.hostAddr != 0 &&
                base.hostStride > 0) {
                int64_t index = asInt(eval(e->index.get()));
                if (index < 0 || index >= logicalCount(base)) {
                    fail(e->loc, "array index out of bounds at compile time");
                }
                Value fast;
                if (hostScalarRead(base, index, fast)) return fast;
                return hostArrayElement(base, index);
            }
            // "p[i]" where "p" is a pointer into array storage.
            if (base.kind == Value::Kind::Pointer && base.pointee && base.pointeeArray) {
                int64_t offset = asInt(eval(e->index.get()));
                int64_t at = (base.pointeeIndex < 0 ? 0 : base.pointeeIndex) + offset;
                if (at < 0 || static_cast<size_t>(at) >= base.pointee->items.size()) {
                    fail(e->loc, "array index out of bounds at compile time");
                }
                return base.pointee->items[static_cast<size_t>(at)];
            }
            // A slice view ("view(data, count)") reads the storage it was made
            // from, so writes through the view and the array stay consistent.
            if (base.kind == Value::Kind::Array && base.pointee && base.pointeeArray &&
                base.pointee->kind == Value::Kind::Array) {
                int64_t offset = asInt(eval(e->index.get()));
                int64_t at = (base.pointeeIndex < 0 ? 0 : base.pointeeIndex) + offset;
                if (at < 0 || static_cast<size_t>(at) >= base.pointee->items.size()) {
                    fail(e->loc, "array index out of bounds at compile time");
                }
                return base.pointee->items[static_cast<size_t>(at)];
            }
            if (Value* target = targetOf(base);
                target && target->kind == Value::Kind::Array) {
                base = *target;
            }
            if (base.kind == Value::Kind::String) {
                int64_t index = asInt(eval(e->index.get()));
                if (Value* owner = stringStorageOf(base)) {
                    int64_t at = stringStorageStart(base) + index;
                    if (at < 0 || static_cast<size_t>(at) >= owner->s.size()) {
                        fail(e->loc, "string index out of bounds at compile time");
                    }
                    return intValue(static_cast<uint8_t>(owner->s[static_cast<size_t>(at)]));
                }
                if (index < 0 || static_cast<size_t>(index) >= base.s.size()) {
                    fail(e->loc, "string index out of bounds at compile time");
                }
                return intValue(static_cast<uint8_t>(base.s[static_cast<size_t>(index)]));
            }
            if (base.kind != Value::Kind::Array &&
                base.kind != Value::Kind::ConstantStorage) {
                fail(e->loc, std::string("compile-time indexing needs an array [kind=") +
                                 std::to_string(static_cast<int>(base.kind)) + " type=" +
                                 (e->base->type ? typeName(e->base->type) : "?") + "]");
            }
            int64_t index = asInt(eval(e->index.get()));
            if (index < 0 || static_cast<size_t>(index) >= base.items.size()) {
                fail(e->loc, "array index out of bounds at compile time");
            }
            return base.items[static_cast<size_t>(index)];
        }

        if (auto* e = kindCast<SliceExpr>(expr)) {
            Value base = eval(e->base.get());
            if (base.kind != Value::Kind::Array) {
                fail(e->loc, "compile-time slicing needs an array");
            }
            int64_t count = logicalCount(base);
            int64_t start = e->start ? asInt(eval(e->start.get())) : 0;
            int64_t end = e->end ? asInt(eval(e->end.get())) : count - 1;
            if (start < 0 || end >= count || start > end) {
                fail(e->loc, "slice bounds are invalid at compile time");
            }
            if (base.hostAddr != 0 && base.hostStride > 0) {
                return hostArrayValue(base.hostAddr + start * base.hostStride,
                                      base.hostElem, end - start + 1);
            }
            Value result;
            result.kind = Value::Kind::Array;
            result.items.assign(base.items.begin() + start, base.items.begin() + end + 1);
            return result;
        }

        if (auto* e = kindCast<CastExpr>(expr)) {
            // "cast(*Type_Info...) T" exposes the type at compile time.
            if (e->typeValueCast && e->typeValue) return typeValue(e->typeValue);
            Value cast = firstValue(eval(e->value.get()));
            if (cast.kind == Value::Kind::Type) return cast;
            // A pointer cast keeps the host address and records the element
            // type ("cast(*table.Entry) memory").
            if (e->target && e->target->kind == TypeKind::Pointer) {
                if (cast.kind == Value::Kind::Int) {
                    Value pointer;
                    pointer.kind = Value::Kind::Pointer;
                    pointer.i = cast.i;
                    pointer.pointerElem = e->target->elem;
                    return pointer;
                }
                if (cast.kind == Value::Kind::Pointer) {
                    cast.pointerElem = e->target->elem;
                    return cast;
                }
            }
            // A cast to a narrower integer keeps the low bits and sign-extends
            // a signed result: "cast(s32) 0x8004667e" is negative at compile
            // time exactly as it is at run time.
            if (e->target && e->target->kind == TypeKind::Int && e->target->bits > 0 &&
                e->target->bits < 64 && cast.kind == Value::Kind::Int) {
                int bits = e->target->bits;
                uint64_t mask = (1ull << bits) - 1;
                uint64_t raw = static_cast<uint64_t>(cast.i) & mask;
                if (e->target->isSigned && ((raw >> (bits - 1)) & 1)) {
                    raw |= ~mask;
                }
                return intValue(static_cast<int64_t>(raw));
            }
            return convert(cast, e->target);
        }

        if (auto* e = kindCast<StructLitExpr>(expr)) return evalStructLiteral(e);

        if (auto* e = kindCast<ArrayLitExpr>(expr)) {
            Value result;
            result.kind = Value::Kind::Array;
            for (auto& element : e->elements) {
                Value value = eval(element.get());
                if (element->type && element->type->kind != TypeKind::Any) {
                    value.staticType = element->type;
                }
                value = convert(std::move(value), e->elemType);
                // "*place" stored in an array keeps the place, so a later
                // element pointer writes back to the original object.
                if (auto* unary = kindCast<UnaryExpr>(element.get());
                    unary && unary->op == Tok::Star && unary->operand) {
                    if (Value* place = lvalueOrNull(unary->operand.get())) {
                        setProvenance(value, place);
                    }
                }
                result.items.push_back(std::move(value));
            }
            return result;
        }

        if (auto* e = kindCast<EnumValueExpr>(expr)) {
            Type* type = e->type;
            if (!type || type->kind != TypeKind::Enum) {
                fail(e->loc, "unknown enum value at compile time");
            }
            for (auto& member : type->enumDecl->members) {
                if (member.name == e->member) return intValue(member.value);
            }
            fail(e->loc, "unknown enum member '" + e->member + "'");
        }

        if (auto* e = kindCast<IfxExpr>(expr)) {
            Value cond = eval(e->cond.get());
            Expr* chosen = asCondition(cond, e->loc)
                               ? (e->thenExpr ? e->thenExpr.get() : e->implicitThen)
                               : e->elseExpr.get();
            if (!chosen) return intValue(0);
            return eval(chosen);
        }

        if (auto* e = kindCast<SizeOfExpr>(expr)) {
            if (!e->target) fail(e->loc, "size_of needs a resolved type");
            // A "#run" constant may run before the structs are laid out ("4096 -
            // size_of(String_Builder.Buffer)"); lay the type out first, or the
            // answer is a zero size.
            if (e->target->kind == TypeKind::Struct && e->target->structDecl)
                ensureStructLayout(e->target->structDecl);
            return intValue(e->isAlign ? alignOfType(e->target) : sizeOfType(e->target));
        }

        if (auto* e = kindCast<TypeInfoExpr>(expr)) {
            // "type_info(T)" where T is a runtime Type value ("(T: Type)").
            if (e->runtimeTypeValue && e->target) {
                return firstValue(eval(e->target.get()));
            }
            if (!e->reflected) fail(e->loc, "type_info needs a resolved type at compile time");
            return typeValue(e->reflected);
        }

        if (auto* e = kindCast<TypeOfExpr>(expr)) {
            // A type value ("IsScalar([] int)") keeps its type; "type_of(x)"
            // in a string context is a compile-time string naming the type.
            if (e->resolvedType && e->type && e->type->kind == TypeKind::TypeInfo) {
                return typeValue(e->resolvedType);
            }
            if (!e->typeNameText.empty()) return stringValue(e->typeNameText);
            return stringValue("unknown");
        }

        if (auto* e = kindCast<CodeExpr>(expr)) {
            if (e->fragment) return codeValue(cloneFragment(e->fragment.get()));
            if (!e->source.empty()) {
                auto fragment = std::make_shared<CodeFragment>();
                fragment->stmts = Parser::parseCodeStatements(e->source, "<#code>");
                return codeValue(fragment);
            }
            if (e->parsed) {
                auto fragment = std::make_shared<CodeFragment>();
                AstCloner cloner;
                auto stmt = std::make_unique<ExprStmt>();
                stmt->loc = e->loc;
                stmt->expr = cloner.expr(e->parsed.get());
                fragment->stmts.push_back(std::move(stmt));
                return codeValue(fragment);
            }
            return codeValue(std::make_shared<CodeFragment>());
        }

        // "---": an uninitialized (zeroed) value of the declared type.
        if (auto* uninit = kindCast<UninitExpr>(expr)) {
            Type* type = uninit->type ? uninit->type : expr->type;
            return type ? makeDefault(type) : intValue(0);
        }

        // A lambda used as a value ("quick_sort(a, (x, y) => x - y)"): the
        // compile-time call passes it on as a procedure value.
        if (auto* anon = kindCast<AnonProcExpr>(expr)) {
            Value fn;
            fn.kind = Value::Kind::Proc;
            fn.proc = anon->resolved ? anon->resolved : anon->proc.get();
            return fn;
        }

        fail(expr->loc, "expression is not supported at compile time");
    }

    Value evalStructLiteral(StructLitExpr* e) {
        Type* litType = e->structType ? e->structType : e->type;
        // An enum_flags literal is only ever ".{}", the zero flag set.
        if (litType && litType->kind == TypeKind::Enum) return intValue(0);
        // ".{}" assigned to an array clears it ("array.* = .{}"). A slice
        // rebuilt from its parts ("type_of(s).{ count, allocated, data }")
        // takes the first "count" elements of "data".
        if (litType && (litType->kind == TypeKind::Array || litType->kind == TypeKind::Slice ||
                        litType->kind == TypeKind::DynArray)) {
            if (e->fields.empty()) return arrayValue({});
            if (litType->kind == TypeKind::Slice || litType->kind == TypeKind::DynArray) {
                int64_t count = -1;
                Value data;
                bool hasData = false;
                size_t fieldIndex = 0;
                for (auto& init : e->fields) {
                    // "slice.{ count, data }" may name the fields or pass them
                    // positionally ("view: [] T = .{ items.count, items.data }").
                    const bool isCount = init.name == "count" ||
                                         (init.name.empty() && fieldIndex == 0);
                    const bool isData = init.name == "data" ||
                                        (init.name.empty() && fieldIndex == 1);
                    ++fieldIndex;
                    if (isCount) count = asInt(eval(init.value.get()));
                    else if (isData) {
                        data = eval(init.value.get());
                        hasData = true;
                    }
                }
                if (hasData) {
                    // "data = storage.data + start" yields a pointer into the
                    // array's storage; the slice covers the elements from that
                    // index on, and writes through it reach the source array.
                    int64_t start = 0;
                    Value* sourceStorage = nullptr;
                    if (data.kind == Value::Kind::Pointer && data.pointee && data.pointeeArray) {
                        sourceStorage = data.pointee;
                        start = data.pointeeIndex < 0 ? 0 : data.pointeeIndex;
                        data = *data.pointee;
                    }
                    // "slice.{ count, cast(*T) memory }": the elements live in
                    // host memory and writes go back there.
                    if (data.kind == Value::Kind::Pointer && data.i != 0 &&
                        !data.pointee && count >= 0) {
                        Type* elem = data.pointerElem;
                        if (!elem && litType) elem = litType->elem;
                        return hostArrayValue(data.i, elem, count);
                    }
                    if (data.kind != Value::Kind::Array) return arrayValue({});
                    if (sourceStorage || start > 0) {
                        int64_t limit = count >= 0 ? count
                                                   : static_cast<int64_t>(data.items.size()) - start;
                        int64_t stop = std::min<int64_t>(
                            start + std::max<int64_t>(limit, 0),
                            static_cast<int64_t>(data.items.size()));
                        if (start < 0) start = 0;
                        if (stop < start) stop = start;
                        Value slice;
                        slice.kind = Value::Kind::Array;
                        slice.items.assign(data.items.begin() + start,
                                           data.items.begin() + stop);
                        if (sourceStorage) {
                            slice.pointee = sourceStorage;
                            slice.pointeeIndex = start;
                            slice.pointeeArray = true;
                            auto alive = placeAlive_.find(sourceStorage);
                            slice.pointeeGeneration =
                                alive == placeAlive_.end() ? 0 : alive->second;
                        }
                        if (count >= 0) slice.countOverride = count;
                        return slice;
                    }
                    if (count >= 0 && count < static_cast<int64_t>(data.items.size())) {
                        data.items.resize(static_cast<size_t>(count));
                        data.countOverride = count;
                    }
                    return data;
                }
            }
            return arrayValue({});
        }
        Value value;
        value.kind = Value::Kind::Struct;
        value.structDecl = litType ? litType->structDecl : nullptr;
        if (!value.structDecl && e->type && e->type->kind == TypeKind::Struct) {
            // A literal typed by its context ("return .{...}" in a procedure
            // returning a struct) only records the type on the expression.
            value.structDecl = e->type->structDecl;
        }
        if (!value.structDecl && !e->typeName.empty()) {
            // The literal may be evaluated before semantic analysis has run on
            // the enclosing procedure ("#run" calls); resolve the name here,
            // preferring the declaring procedure's own module.
            value.structDecl = findAnyStructDecl(e->typeName);
        }
        if (!value.structDecl && litType && litType->kind == TypeKind::String &&
            e->fields.size() == 2) {
            // "string.{ count, data }": a byte count and the first byte (or a
            // longer string to cut to that count).
            int64_t count = asInt(eval(e->fields[0].value.get()));
            Value data = eval(e->fields[1].value.get());
            // "data" of an array is a pointer into its storage now.
            int64_t dataStart = 0;
            if (data.kind == Value::Kind::Pointer && data.pointee && data.pointeeArray) {
                dataStart = data.pointeeIndex < 0 ? 0 : data.pointeeIndex;
                data = *data.pointee;
            }
            if (data.kind == Value::Kind::String) {
                return stringFromData(data, count);
            }
            if (data.kind == Value::Kind::Array && count >= 0) {
                // "string.{ 12, bytes.data }" over a byte array in a local.
                std::string text;
                for (int64_t i = dataStart;
                     i < static_cast<int64_t>(data.items.size()) &&
                     static_cast<int64_t>(text.size()) < count;
                     ++i) {
                    text.push_back(static_cast<char>(asInt(data.items[static_cast<size_t>(i)])));
                }
                return stringValue(text);
            }
            // "string.{ 1, *c }": the bytes are the pointed-to value itself
            // (the compile-time pointer model keeps the pointee, not an address).
            if (data.kind == Value::Kind::Pointer && data.pointee && count > 0) {
                if (Value* at = targetOf(data)) {
                    std::string text;
                    if (at->kind == Value::Kind::String) {
                        text = at->s.substr(
                            0, std::min<size_t>(at->s.size(), static_cast<size_t>(count)));
                    } else if (at->kind == Value::Kind::Array) {
                        for (auto& item : at->items) {
                            if (static_cast<int64_t>(text.size()) >= count) break;
                            text.push_back(static_cast<char>(asInt(item)));
                        }
                    } else if (at->kind == Value::Kind::Int ||
                               at->kind == Value::Kind::Bool) {
                        text.push_back(static_cast<char>(asInt(*at) & 0xff));
                    }
                    if (!text.empty()) return stringValue(text);
                }
            }
            if (count <= 0) return stringValue("");
            if (data.kind == Value::Kind::Int && count == 1)
                return stringValue(std::string(1, static_cast<char>(data.i)));
        }
        if (!value.structDecl) {
            // "string" is a count/data pair: an untyped literal with a byte
            // count and a data value ("return .{ count, data }") is a string.
            if (e->fields.size() == 2) {
                Value count = eval(e->fields[0].value.get());
                Value data = eval(e->fields[1].value.get());
                if (data.kind == Value::Kind::Pointer && data.pointee && data.pointeeArray) {
                    data = *data.pointee;
                }
                if ((count.kind == Value::Kind::Int || count.kind == Value::Kind::Bool) &&
                    data.kind == Value::Kind::String) {
                    return stringFromData(data, asInt(count));
                }
                if ((count.kind == Value::Kind::Int || count.kind == Value::Kind::Bool) &&
                    data.kind == Value::Kind::Array) {
                    std::string text;
                    int64_t bytes = asInt(count);
                    for (auto& item : data.items) {
                        if (static_cast<int64_t>(text.size()) >= bytes) break;
                        text.push_back(static_cast<char>(asInt(item)));
                    }
                    return stringValue(text);
                }
                // "string.{ count, *place }": the bytes are the pointed-to value.
                if ((count.kind == Value::Kind::Int || count.kind == Value::Kind::Bool) &&
                    data.kind == Value::Kind::Pointer && data.pointee) {
                    int64_t bytes = asInt(count);
                    if (bytes > 0) {
                        if (Value* at = targetOf(data)) {
                            std::string text;
                            if (at->kind == Value::Kind::String) {
                                text = at->s.substr(
                                    0, std::min<size_t>(at->s.size(),
                                                        static_cast<size_t>(bytes)));
                            } else if (at->kind == Value::Kind::Array) {
                                for (auto& item : at->items) {
                                    if (static_cast<int64_t>(text.size()) >= bytes) break;
                                    text.push_back(static_cast<char>(asInt(item)));
                                }
                            } else if (at->kind == Value::Kind::Int ||
                                       at->kind == Value::Kind::Bool) {
                                text.push_back(static_cast<char>(asInt(*at) & 0xff));
                            }
                            if (!text.empty()) return stringValue(text);
                        }
                    }
                }
                // "string.{ count, data }" over freshly allocated bytes: the
                // bytes are written afterwards ("alloc_string" then "memcpy"),
                // so start them cleared and keep the block for pointer use.
                if ((count.kind == Value::Kind::Int || count.kind == Value::Kind::Bool) &&
                    data.kind == Value::Kind::Pointer) {
                    int64_t bytes = asInt(count);
                    if (bytes < 0) bytes = 0;
                    std::string text;
                    // The bytes are already in host storage when the literal is
                    // built from a buffer filled earlier ("proto_schema_format":
                    // alloc(n), fill it, then return "string.{ n, out }").
                    if (data.i != 0 && bytes > 0 &&
                        hostRangeMapped(data.i, static_cast<size_t>(bytes))) {
                        text.resize(static_cast<size_t>(bytes));
                        std::memcpy(text.data(), reinterpret_cast<void*>(data.i),
                                    static_cast<size_t>(bytes));
                    } else {
                        text.assign(static_cast<size_t>(bytes), '\0');
                    }
                    Value result = stringValue(std::move(text));
                    result.i = data.i;
                    return result;
                }
            }
            fail(e->loc, "struct literal has no type at compile time");
        }
        for (auto& field : value.structDecl->fields) {
            value.items.push_back(makeFieldValue(field));
        }
        size_t positional = 0;
        for (auto& init : e->fields) {
            int index = -1;
            if (init.name.empty()) {
                index = static_cast<int>(positional++);
            } else {
                for (size_t i = 0; i < value.structDecl->fields.size(); ++i) {
                    if (value.structDecl->fields[i].name == init.name) {
                        index = static_cast<int>(i);
                        break;
                    }
                }
            }
            if (index < 0 || static_cast<size_t>(index) >= value.items.size()) {
                fail(e->loc, "unknown struct field in literal");
            }
            Type* fieldType = value.structDecl->fields[static_cast<size_t>(index)].type;
            value.items[static_cast<size_t>(index)] =
                convert(eval(init.value.get()), fieldType);
            // A union literal writes one member's bytes; the other members read
            // the same storage.
            if (value.structDecl->isUnion) syncUnionMember(value, index);
        }
        return value;
    }
};

} // namespace

void setInterpreterEnsureChecked(std::function<void(ProcDecl*)> fn) {
    globalEnsureChecked() = std::move(fn);
}

void setInterpreterEnsureStructResolved(std::function<void(StructDecl*)> fn) {
    globalEnsureStructResolved() = std::move(fn);
}

void interpretCompileTimeProc(Program& program, TypeContext& types, ProcDecl* proc) {
    Interpreter interpreter(program, types);
    interpreter.run(proc);
}

void interpretRunStatement(Program& program, TypeContext& types, Expr* expr,
                           const std::unordered_map<std::string, RunSeed>& seeds,
                           const std::function<void(ProcDecl*)>& ensureChecked) {
    std::string captured;
    Interpreter interpreter(program, types);
    if (ensureChecked) interpreter.setEnsureChecked(ensureChecked);
    interpreter.setOutput(&captured);
    interpreter.seedScope(seeds);
    interpreter.evalTop(expr);
    // Only reached when the whole expression ran; flush once.
    std::fwrite(captured.data(), 1, captured.size(), stdout);
}

CompileTimeConstant evaluateConstant(Program& program, TypeContext& types, Expr* expr,
                                     const std::function<void(ProcDecl*)>& ensureChecked) {
    CompileTimeConstant result;
    Interpreter interpreter(program, types);
    if (ensureChecked) interpreter.setEnsureChecked(ensureChecked);
    Value value = interpreter.evalTop(expr);
    switch (value.kind) {
    case Value::Kind::Int:
    case Value::Kind::Bool:
        result.ok = true;
        result.isInt = true;
        result.i = value.kind == Value::Kind::Bool ? (value.b ? 1 : 0) : value.i;
        return result;
    case Value::Kind::Float:
        result.ok = true;
        result.isInt = false;
        result.f = value.f;
        return result;
    default:
        return result;
    }
}

std::shared_ptr<CodeFragment> interpretMacro(Program& program, TypeContext& types,
                                             ProcDecl* body,
                                             const std::function<void(ProcDecl*)>& ensureChecked) {
    Interpreter interpreter(program, types);
    if (ensureChecked) interpreter.setEnsureChecked(ensureChecked);
    return interpreter.runForCode(body);
}

std::string interpretStringProc(Program& program, TypeContext& types, ProcDecl* body,
                                const std::function<void(ProcDecl*)>& ensureChecked) {
    Interpreter interpreter(program, types);
    if (ensureChecked) interpreter.setEnsureChecked(ensureChecked);
    return interpreter.runForString(body);
}

std::string evaluateString(Program& program, TypeContext& types, Expr* expr,
                           const std::function<void(ProcDecl*)>& ensureChecked) {
    Interpreter interpreter(program, types);
    if (ensureChecked) interpreter.setEnsureChecked(ensureChecked);
    return interpreter.evalString(expr);
}

Type* evaluateType(Program& program, TypeContext& types, Expr* expr,
                   const std::function<void(ProcDecl*)>& ensureChecked) {
    Interpreter interpreter(program, types);
    if (ensureChecked) interpreter.setEnsureChecked(ensureChecked);
    Value value = firstValue(interpreter.evalTop(expr));
    if (value.kind != Value::Kind::Type) return nullptr;
    return value.runtimeType;
}

namespace {

// Converts a compile-time value back into an equivalent literal expression.
ExprPtr literalFromValue(const Value& v) {
    switch (v.kind) {
    case Value::Kind::Int: {
        auto e = std::make_unique<IntLitExpr>();
        e->value = v.i;
        return e;
    }
    case Value::Kind::Float: {
        auto e = std::make_unique<FloatLitExpr>();
        e->value = v.f;
        return e;
    }
    case Value::Kind::Bool: {
        auto e = std::make_unique<BoolLitExpr>();
        e->value = v.b;
        return e;
    }
    case Value::Kind::String: {
        auto e = std::make_unique<StringLitExpr>();
        e->value = v.s;
        return e;
    }
    case Value::Kind::Array: {
        // A slice over a data block registered by "add_global_data" is emitted
        // as a reference to that block, not as a copy of its bytes.
        if (v.hostAddr != 0) {
            int block = compilerDataSegmentIndexFor(v.hostAddr);
            if (block >= 0) {
                if (debugStackEnabled()) {
                    std::fprintf(stderr, "[literal] dataRef block=%d\n", block);
                }
                auto e = std::make_unique<DataRefExpr>();
                e->block = block;
                return e;
            }
        }
        auto e = std::make_unique<ArrayLitExpr>();
        // Read through the value (an alias view holds no elements of its own).
        for (int64_t i = 0; i < logicalCount(v); ++i) {
            const Value* item = arrayElementAt(v, i);
            if (!item) return nullptr;
            ExprPtr element = literalFromValue(*item);
            if (!element) return nullptr;
            e->elements.push_back(std::move(element));
        }
        return e;
    }
    case Value::Kind::Struct: {
        auto e = std::make_unique<StructLitExpr>();
        if (!v.structDecl) return nullptr;
        e->typeName = v.structDecl->name;
        for (size_t i = 0; i < v.items.size() && i < v.structDecl->fields.size(); ++i) {
            ExprPtr field = literalFromValue(v.items[i]);
            if (!field) return nullptr;
            FieldInit init;
            init.name = v.structDecl->fields[i].name;
            init.value = std::move(field);
            e->fields.push_back(std::move(init));
        }
        return e;
    }
    default:
        return nullptr;
    }
}

} // namespace

ExprPtr evaluateLiteralExpr(Program& program, TypeContext& types, Expr* expr) {
    Interpreter interpreter(program, types);
    Value value = interpreter.evalTop(expr);
    return literalFromValue(firstValue(value));
}

ExprPtr evaluateProcLiteral(Program& program, TypeContext& types, ProcDecl* proc,
                            const std::function<void(ProcDecl*)>& ensureChecked) {
    Interpreter interpreter(program, types);
    interpreter.setEnsureChecked(ensureChecked);
    return literalFromValue(interpreter.runForValue(proc));
}

void evaluateRunConstant(Program& program, TypeContext& types, Expr* expr,
                         CompileTimeConstant& folded, ExprPtr& literal,
                         const std::function<void(ProcDecl*)>& ensureChecked,
                         int tupleIndex) {
    Interpreter interpreter(program, types);
    if (ensureChecked) interpreter.setEnsureChecked(ensureChecked);
    Value value = interpreter.evalTop(expr);
    if (debugStackEnabled()) {
        std::fprintf(stderr, "[runConst] tupleIndex=%d kind=%d items=%zu\n", tupleIndex,
                     static_cast<int>(value.kind), value.items.size());
    }
    if (tupleIndex >= 0 && value.kind == Value::Kind::Tuple) {
        value = tupleIndex < static_cast<int>(value.items.size())
                    ? value.items[static_cast<size_t>(tupleIndex)]
                    : Value();
    } else {
        value = firstValue(value);
    }
    folded = CompileTimeConstant();
    switch (value.kind) {
    case Value::Kind::Int:
    case Value::Kind::Bool:
    case Value::Kind::Pointer:
        folded.ok = true;
        folded.isInt = true;
        folded.i = value.kind == Value::Kind::Bool ? (value.b ? 1 : 0) : value.i;
        return;
    case Value::Kind::Float:
        folded.ok = true;
        folded.isInt = false;
        folded.f = value.f;
        return;
    default:
        literal = literalFromValue(value);
        return;
    }
}

std::shared_ptr<CodeFragment> evaluateCode(Program& program, TypeContext& types, Expr* expr,
                                           const std::function<void(ProcDecl*)>& ensureChecked) {
    if (auto* call = kindCast<CallExpr>(expr)) {
        if (call->isMacroCall && call->macroCode) return cloneFragment(call->macroCode.get());
    }
    Interpreter interpreter(program, types);
    if (ensureChecked) interpreter.setEnsureChecked(ensureChecked);
    Value value = interpreter.evalTop(expr);
    if (value.kind != Value::Kind::Code || !value.code) {
        throw CompileError(expr->loc, "expression does not produce a compile-time Code value");
    }
    return value.code;
}

} // namespace dai
