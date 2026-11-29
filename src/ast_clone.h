#pragma once

#include "ast.h"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dai {

// Deep-copies AST nodes. Used for polymorphic instantiations, macro expansion
// (parameter substitution) and hygienic renaming.
struct AstCloner {
    // Cloned declarations that are referenced from cloned statements. They must
    // outlive the cloner, so Sema points this at Program::clonedProcs.
    static inline std::vector<std::unique_ptr<ProcDecl>>* sink = nullptr;
    std::vector<std::unique_ptr<ProcDecl>> localProcs;
    // Compile-time integer parameters are substituted as literals while cloning.
    std::unordered_map<std::string, int64_t> ints;
    // Compile-time boolean parameters, likewise substituted as literals.
    std::unordered_map<std::string, bool> bools;
    // Macro parameters: identifiers are replaced by the argument expression.
    std::unordered_map<std::string, const Expr*> substitutes;
    // Compile-time type parameters ("$T") are replaced by the concrete type
    // the argument carries, in type positions ("result: T").
    std::unordered_map<std::string, Type*> typeSubstitutes;
    // Code bound by "#insert (name = code)"; a bare "name;" statement in the
    // cloned body expands to it (a for_expansion's "remove").
    std::unordered_map<std::string, std::shared_ptr<CodeFragment>> codeBindings;
    // "variable.member" reflection values used by "for_fields".
    std::unordered_map<std::string, const Expr*> memberSubstitutes;
    // Assembly operands are plain names; macro parameters used inside "#asm"
    // are replaced by these (hygienic) locals.
    std::unordered_map<std::string, std::string> asmRenames;
    // Registers an "#asm" block declares in the cloned body ("name:"); hygiene
    // renames those that collide with a caller variable.
    std::unordered_set<std::string> asmDeclNames;
    // When enabled, declarations inside the cloned code get unique names.
    bool hygienize = false;
    // A for_expansion's "`it"/"`it_index" are caller-scope names but still
    // belong to that one expansion; rename them along with their references.
    bool renameCallerScopeNames = false;
    // When enabled, expressions cloned after Sema checking (for example a
    // variadic pack) keep the types Sema inferred for every subexpression.
    bool copyTypes = false;
    // When non-empty, only declarations with these names are renamed.
    std::unordered_set<std::string> onlyNames;
    // Collects every identifier cloned, so a caller can tell which names an
    // argument expression uses.
    std::unordered_set<std::string>* recordNames = nullptr;
    // While cloning a macro call argument: every identifier that already
    // carries its resolved variable keeps that binding when the expansion is
    // checked in the macro body's file scope.
    bool callerScopeArgument = false;
    int uniqueCounter = 0;

    TypeExprPtr type(const TypeExpr* t);
    ExprPtr expr(const Expr* e);
    std::unique_ptr<VarDecl> var(const VarDecl* v);
    StmtPtr stmt(const Stmt* s);
    std::unique_ptr<ProcDecl> proc(const ProcDecl* p);

private:
    ExprPtr exprInner(const Expr* e);
    std::vector<std::unordered_map<std::string, std::string>> renameScopes_;
    std::vector<std::unordered_set<std::string>> shadowScopes_;

    void pushScope();
    void popScope();
    std::string lookupRename(const std::string& name) const;
    bool isShadowed(const std::string& name) const;
    void declareRename(const std::string& original, const std::string& renamed);
};

} // namespace dai
