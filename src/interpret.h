#pragma once

#include "ast.h"
#include "types.h"

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace dai {

// One block of program data produced at compile time by the Compiler module's
// "add_global_data". Code generation emits it as a global with the recorded
// alignment and segment tag; "bytes" is the snapshot taken when the block was
// registered (compile-time writes afterwards must not change the program).
struct CompilerDataSegmentInfo {
    std::string name;
    int alignment = 16;
    int tag = 1; // Global_Data_Segment_Info.segment_tag: BSS 0, DATA 1, RDATA 2, NO_RESET 3, USER 5
    bool readOnly = false;
    bool zeroed = false;
    int64_t addr = 0; // compile-time host address of the bytes
    int64_t count = 0;
    std::vector<uint8_t> bytes;
};

// The data segments registered so far by the compilation in progress.
const std::vector<CompilerDataSegmentInfo>& compilerDataSegments();
// Index of the segment whose compile-time address is "addr", or -1.
int compilerDataSegmentIndexFor(int64_t addr);
// Forgets every registered segment (a new program starts).
void resetCompilerDataSegments();

// A constant produced by compiling time execution.
struct CompileTimeConstant {
    bool ok = false;
    bool isInt = true;
    int64_t i = 0;
    double f = 0.0;
};

// Interprets a type-checked "#run" block during semantic analysis.
void interpretCompileTimeProc(Program& program, TypeContext& types, ProcDecl* proc);

// Maps a virtual module-instance or load-copy path to the real file it stands
// for, so compile-time file reads see the shipped file.
std::string mapVirtualSourcePath(const std::string& path);

// Installs the type-checker used by every compile-time interpreter from now on.
// A callee whose body has not been checked yet is checked before it runs, which
// fills in the member indices and inferred enum types interpretation relies on.
void setInterpreterEnsureChecked(std::function<void(ProcDecl*)> fn);

// Installs the layout pass used when compile-time reflection reads the members
// of a struct that has not been laid out yet (a "#run" constant is evaluated
// before the structs are resolved). Sema resolves the declaration in place.
void setInterpreterEnsureStructResolved(std::function<void(StructDecl*)> fn);

// Evaluates a type-checked expression during semantic analysis (used by bake).
CompileTimeConstant evaluateConstant(Program& program, TypeContext& types, Expr* expr,
                                     const std::function<void(ProcDecl*)>& ensureChecked = {});

// Executes an "#expand" macro body (parameters already substituted) and
// returns the Code fragment it produced.
std::shared_ptr<CodeFragment> interpretMacro(Program& program, TypeContext& types,
                                             ProcDecl* body,
                                             const std::function<void(ProcDecl*)>& ensureChecked = {});

// Executes a compile-time block that returns a string (used by
// "#insert -> string { ... }"). "ensureChecked" is invoked before a callee
// body runs, so the callees it calls are type-checked first.
std::string interpretStringProc(Program& program, TypeContext& types, ProcDecl* body,
                                const std::function<void(ProcDecl*)>& ensureChecked = {});

// Runs an expression at compile time and returns the string it produced.
std::string evaluateString(Program& program, TypeContext& types, Expr* expr,
                           const std::function<void(ProcDecl*)>& ensureChecked = {});

// Runs a "#run" expression that yields a Type and returns that type.
Type* evaluateType(Program& program, TypeContext& types, Expr* expr,
                   const std::function<void(ProcDecl*)>& ensureChecked = {});

// Evaluates a type-checked expression at compile time and returns an equivalent
// literal expression (scalar, array or struct), or null when the value has no
// literal form. Used to materialize "#run" constants as globals.
ExprPtr evaluateLiteralExpr(Program& program, TypeContext& types, Expr* expr);

// Executes a type-checked procedure at compile time and returns its result as
// an equivalent literal expression (used by "#run -> Type { ... }").
// "ensureChecked" is invoked before a callee body runs, so a procedure whose
// body has not been type-checked yet still has its local types resolved.
ExprPtr evaluateProcLiteral(Program& program, TypeContext& types, ProcDecl* proc,
                            const std::function<void(ProcDecl*)>& ensureChecked = {});

// Evaluates a "#run" expression once: scalars fill 'folded', aggregates fill
// 'literal'. "tupleIndex" selects one result of a multiple-result call for a
// "a, b :: #run f();" declaration.
void evaluateRunConstant(Program& program, TypeContext& types, Expr* expr,
                         CompileTimeConstant& folded, ExprPtr& literal,
                         const std::function<void(ProcDecl*)>& ensureChecked = {},
                         int tupleIndex = -1);

// Evaluates a type-checked expression to a compile-time Code value.
std::shared_ptr<CodeFragment> evaluateCode(Program& program, TypeContext& types, Expr* expr,
                                           const std::function<void(ProcDecl*)>& ensureChecked = {});

// A compile-time constant made visible to a statement-level "#run" expression
// written inside a procedure body.
struct RunSeed {
    bool isString = false;
    bool isFloat = false;
    bool isBool = false;
    int64_t i = 0;
    double f = 0.0;
    std::string s;
};

// Executes a statement-level "#run expr;" inside a procedure at compile time.
// Throws CompileError when the expression needs run-time state.
void interpretRunStatement(Program& program, TypeContext& types, Expr* expr,
                           const std::unordered_map<std::string, RunSeed>& seeds,
                           const std::function<void(ProcDecl*)>& ensureChecked = {});

} // namespace dai
