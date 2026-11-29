#pragma once

#include "ast.h"
#include "types.h"

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dai {

struct ConstantValue {
    Type* type = nullptr;
    bool isInt = true;
    int64_t i = 0;
    double f = 0.0;
    bool isString = false;
    std::string s;
};

class Sema {
public:
    Sema(Program& program, TypeContext& types);

    void analyze();

    const std::unordered_map<std::string, ConstantValue>& constants() const {
        return constants_;
    }

    Type* lookupType(const std::string& name) const;
    // Records a type under the file that declared it (and bumps the version
    // that invalidates the per-module lookup caches).
    void registerFileType(const std::string& file, const std::string& name, Type* type);
    // True when "type" was declared in the same file, or in the same module
    // directory, as "file".
    static bool sameSourceScope(Type* type, const std::string& file);

    // "A.B.C" whose first segment is a module alias or a type name: the type
    // it names ("Input.Event.Modifier_Flags"), or null for an ordinary member
    // access on a value.
    Type* typeFromMemberChain(const Expr* expr);

    // "Json_Any(Ping)": the type an instantiated struct template names in
    // expression position, or null when the call is not a type.
    Type* typeFromStructCallExpr(CallExpr* call, Expr* calleeExpr);

    // Folds "offset_of(Type.field)" / "offset_of(Type, \"field\")" to a constant.
    bool computeOffsetOf(CallExpr* call, int64_t& out);

    // The procedure behind "name", when "name" is a constant that aliases one
    // ("formatFloat :: Impl.formatFloat;").
    ProcDecl* procBehindConstant(const std::string& name);

    // "#run f(...)" interprets "f" directly; type-check its body first so the
    // calls inside it have resolved targets for the interpreter.
    void ensureRunBodyChecked(Expr* expr);

    // Parses one "#load" file into a program. The driver installs this so the
    // file is only parsed after the top-level "#if" branches that contain it
    // have been resolved. "loaderFile" is the file containing the directive, so
    // the driver can apply that module's "#module_parameters" values.
    std::function<Program(const std::string& path, const SourceLoc& loc,
                          const std::string& loaderFile)>
        loadFile;

    // Loads one "#import"ed module into the given program. Installed by the
    // driver so imports inside a selected top-level "#if" branch are resolved
    // only when that branch is chosen.
    std::function<void(Program& target, const std::string& name)> importModule;

private:
    struct Symbol {
        enum class Kind { Variable, Procedure, TypeName, Constant };

        Kind kind = Kind::Variable;
        VarDecl* var = nullptr;
        std::vector<ProcDecl*> procs;
        Type* type = nullptr;
        ConstantValue constant;
    };

    void declareBuiltinTypes();
    void declareTypes();
    // True when every named type in "t" is already declared.
    bool typeExprResolvable(const TypeExpr* t) const;
    // Resolves the aliases that declareTypes() had to defer. The final call
    // reports the ones that are still unresolved.
    void resolveDeferredAliases(bool finalize = true);
    std::vector<VarDecl*> deferredRunConstants_;
    // "NAME :: #insert #run f(...);" values, settled after the procedure
    // signatures and bodies are available.
    std::vector<VarDecl*> deferredInsertConstants_;
    // Constants whose declared type was not known until "#load"ed files merged.
    std::vector<VarDecl*> deferredTypedConstants_;
    void resolveTypedConstants(bool finalize = true);
    // "Name :: Mod.Type;" constants whose module came from a "#load"ed file.
    std::vector<VarDecl*> deferredLateConstants_;
    void resolveLateConstants(bool finalize = true);
    // Type aliases among constants merged by a "#load"ed file. The scan is
    // incremental, so only constants merged since the last call are examined.
    void resolveConstantTypeAliases();
    size_t typeAliasScanCount_ = 0;
    size_t typeAliasAttemptVersion_ = 0;
    std::vector<VarDecl*> pendingTypeAliasConstants_;
    // A "type_of(...)" alias settles by checking the member chain, which may
    // ask for these aliases again before the pending one is registered; the
    // nested call returns at once instead of recursing without end.
    bool resolvingConstantTypeAliases_ = false;
    // "Name :: type_of(expr);" constants, which name a type like an alias.
    std::vector<VarDecl*> deferredTypeOfAliasConstants_;
    // Constants in a "#load"ed file that name something not declared yet (a
    // "#module_parameters" override, for instance); retried after the merge.
    std::vector<VarDecl*> deferredMergeConstants_;
    void resolveDeferredMergeConstants(bool finalize = true);
    // True while mergeTopLevelLoads() is merging a batch of "#load"ed files.
    bool loadsInProgress_ = false;
    // One global per struct-body constant, so "instance.CONST" is addressable.
    // Module instances parse the same struct again, so the declaration's file
    // is part of the key.
    std::unordered_map<std::string, VarDecl*> staticStructConstants_;
    VarDecl* structConstantGlobal(const std::string& owner, const std::string& ownerFile,
                                  const std::string& name,
                                  const std::shared_ptr<Expr>& init, Type* instanceType);
    // Member procedures of "type", including those of "using" embedded structs.
    void collectMemberProcs(Type* type, const std::string& name,
                            std::vector<ProcDecl*>& out, int depth = 0);
    // Directory of the module an alias names. Aliases declared by generated
    // ("#insert"ed) code are parsed after the imports were loaded and only have
    // their path text recorded, so fall back to the imported module's
    // directory by the path's last component.
    std::string moduleDirForAlias(const std::string& alias) const;
    // "alias :: some_proc;" can only be resolved once procedure signatures exist.
    std::vector<VarDecl*> deferredProcAliases_;
    void resolveConstants();
    void resolveProcAliases(bool finalize = true);
    // "#run" constants need procedure signatures, so they are evaluated after
    // declareProcSignatures().
    void resolveRunConstants();
    // Number of resolveRunConstants() passes; the first one runs before
    // "#insert #run" declarations exist, so its failures are retried.
    int runConstantPass_ = 0;
    // "NAME :: #insert #run f(...);": the generated text is parsed as an
    // expression once procedure bodies can be interpreted.
    void resolveInsertConstants();
    void resolveStructs();
    void checkTopLevelAsserts();
    // Evaluates top-level "#insert #run ..." directives and splices the
    // declarations they generate into the program.
    void resolveTopLevelInserts();
    void resolveStruct(StructDecl* decl);
    // Declares a parametric struct instance's compile-time parameters
    // ("value_types", "N") as ordinary names in the current scope.
    void registerPolyParamBindings(StructDecl* decl);
    // True when the type expression names a parametric struct template, with or
    // without a pointer ("*Tagged_Union").
    bool typeExprNamesPolyTemplate(const TypeExpr* expr);
    // Collects the parametric struct templates named by a signature type
    // expression ("*Map", "[] Trait") so a receiver instance can be matched.
    void collectSignatureTemplates(const TypeExpr* expr,
                                   std::unordered_set<StructDecl*>& out);
    void resolveEnum(EnumDecl* decl);
    // Evaluates "#insert" entries of an enum body into its member list.
    void resolveEnumInserts(EnumDecl* decl);
    void resolveTopLevelConditionals();
    void mergeConditionalProgram(Program&& body);
    // Resolves the "#import"s recorded by one selected conditional branch.
    void loadConditionalImports(Program& body);
    // Evaluates an enum member initializer: an earlier member name or any
    // compile-time integer expression.
    bool evalEnumMemberValue(Expr* expr,
                             const std::unordered_map<std::string, int64_t>& members,
                             int64_t& out);
    Type* resolveType(TypeExpr* expr);
    // The type a type-alias name denotes. "#type,distinct"/"#type,isa" names
    // (also usable as casts) denote a distinct type rather than their
    // underlying type.
    Type* publicAliasType(TypeAliasDecl& alias);
    // Instantiates "Vec(float, 3)" against a polymorphic struct template.
    Type* instantiatePolyStruct(StructDecl* tmpl, TypeExpr* use);
    // Evaluates a struct body's deferred "#if <template parameter>" guard for
    // one polymorphic instantiation. An unknown condition keeps the member.
    bool evalStructBodyCondition(
        const Expr* cond, StructDecl* tmpl,
        const std::unordered_map<std::string, Type*>& typeBindings,
        const std::unordered_map<std::string, int64_t>& intBindings,
        const std::unordered_map<std::string, const Expr*>& procBindings,
        const std::unordered_map<std::string, std::string>& stringBindings);
    // Applies a struct template's "#insert -> string" block to one instance.
    // Deferred while alias scanning runs, since the generated text calls
    // procedures whose signatures are not declared yet.
    void applyStructBodyInsert(
        StructDecl* instance, StructDecl* tmpl,
        const std::unordered_map<std::string, Type*>& bindings,
        const std::unordered_map<std::string, int64_t>& intBindings,
        const std::unordered_map<std::string, std::string>& stringValues,
        const std::unordered_map<std::string, std::vector<std::string>>& stringArrays,
        const std::unordered_map<std::string, std::vector<Type*>>& typeArrays);
    // Fills the reflection tables of an instantiated struct: declared parameter
    // defaults and the values this use site supplies.
    void fillStructParamReflection(
        StructDecl* instance, StructDecl* tmpl,
        const std::unordered_map<std::string, Type*>& bindings,
        const std::unordered_map<std::string, int64_t>& intBindings,
        const std::unordered_map<std::string, std::string>& stringBindings,
        const std::unordered_map<std::string, std::vector<std::string>>& stringArrays,
        const std::unordered_map<std::string, std::vector<Type*>>& typeArrays,
        const std::unordered_map<std::string, const Expr*>& valueSubstitutes);
    // "TwoDb(N = 2)": instantiates a template whose earlier parameters were
    // fixed by "#bake_arguments TwoD(M = 5)".
    Type* instantiateBakedStruct(StructDecl* tmpl, const BakedArgsDecl* baked,
                                 TypeExpr* use);
    // Interprets one type argument of a polymorphic type use.
    Type* resolveTypeArgument(Expr* arg);
    // Builds "[count]elem"; an SOA element produces a synthetic struct-of-arrays.
    Type* arrayType(Type* elem, int64_t count);
    void declareProcSignatures();
    void resolveBakedArguments();
    // ".MEMBER" / "Enum.MEMBER" in a "#bake_arguments" value.
    bool lookupEnumMemberValue(const std::string& path, int64_t& value);
    void resolveProcSignature(ProcDecl* proc);
    void checkGlobals();
    void checkProc(ProcDecl* proc);
    void checkStmt(Stmt* stmt, ProcDecl* proc);
    void checkAsmStmt(AsmStmt* stmt);
    void checkBlock(BlockStmt* block, ProcDecl* proc);
    // L5: "#insert", "#expand" macros and "for_expansion".
    std::shared_ptr<CodeFragment> fragmentOf(Expr* expr);
    void expandMacroCall(CallExpr* call, ProcDecl* macro, bool inlineBody = false);
    // Builds the "..T" pack of a macro call that was never checked ("return
    // macro(...)" splices the body without resolving the call first).
    Expr* macroVariadicPack(CallExpr* call, ProcDecl* macro, size_t paramIndex,
                            std::vector<ExprPtr>& owned);
    // Binds a "..Type"-style compile-time parameter to an array of the
    // remaining call arguments.
    Expr* variadicSubstitute(ProcDecl* macro, size_t paramIndex, CallExpr* call,
                             int firstArg);
    // Inlines a value-returning "#expand" macro at the call site.
    Type* expandValueMacro(CallExpr* call, ProcDecl* macro, Type* expected = nullptr);
    void expandInsert(InsertStmt* insert, std::vector<StmtPtr>& out);
    void expandInsertRun(InsertRunStmt* stmt, std::vector<StmtPtr>& out);
    void expandForExpansion(ForExpansionStmt* stmt, std::vector<StmtPtr>& out);
    void expandForFields(ForFieldsStmt* stmt, std::vector<StmtPtr>& out);
    // "for m: ti.members { ... }" unrolled once per struct field.
    bool expandReflectionMembers(ForStmt* stmt, std::vector<StmtPtr>& out);
    // "for :macro coll { ... }" / "for coll { ... }" through for_expansion.
    void expandForMacroDispatch(ForStmt* stmt, std::vector<StmtPtr>& out);
    bool shouldDispatchFor(ForStmt* stmt);
    // Makes a macro's "Code" parameters visible as #insert sources while the
    // expanded statements are checked.
    void declareMacroCodeParams(CallExpr* call, ProcDecl* macro);
    // Returns -1 when the statement was not expanded, otherwise the number of
    // statements inserted in its place.
    int expandStmtAt(std::vector<StmtPtr>& list, size_t index, ProcDecl* proc);

    Type* checkExpr(Expr* expr, Type* expected = nullptr);
    Type* checkBinary(BinaryExpr* expr, Type* expected);
    Type* checkUnary(UnaryExpr* expr, Type* expected);
    Type* checkCall(CallExpr* expr, Type* expected = nullptr);
    Type* checkIndirectCall(CallExpr* expr, Type* calleeType);
    Type* checkMember(MemberExpr* expr, Type* expected = nullptr);
    Type* checkIndex(IndexExpr* expr);
    Type* checkSlice(SliceExpr* expr);
    Type* checkStructLiteral(StructLitExpr* expr, Type* expected);
    Type* checkArrayLiteral(ArrayLitExpr* expr, Type* expected);
    Type* checkIfx(IfxExpr* expr, Type* expected);
    // Value used by "ifx cond" without a then-value.
    Expr* implicitIfxValue(Expr* cond);

    ProcDecl* resolveOverload(CallExpr* call, const std::vector<ProcDecl*>& candidates);
    ProcDecl* resolvePolyCall(CallExpr* call, const std::vector<ProcDecl*>& candidates);
    ProcDecl* instantiatePolyProc(ProcDecl* tmpl,
                                  const std::unordered_map<std::string, Type*>& bindings,
                                  const std::unordered_map<std::string, int64_t>& intBindings = {},
                                  const std::unordered_map<std::string, const Expr*>& valueSubstitutes = {},
                                  bool checkBody = true,
                                  const std::string& valueKey = std::string(),
                                  const std::unordered_set<std::string>* dropParams = nullptr);
    std::vector<int> mapCallArgs(ProcDecl* proc, CallExpr* call) const;
    // Evaluates a procedure's "#modify (...)" predicate (or block) for one
    // instantiation; the block may rebind type parameters.
    bool constraintHolds(ProcDecl* proc,
                         std::unordered_map<std::string, Type*>& bindings,
                         std::unordered_map<std::string, int64_t>& intBindings);
    // Runs a struct template's "#modify { ... }" block against one set of
    // arguments. Returns false when the constraint rejects the instantiation;
    // "message" receives an optional explanation from a two-value return.
    bool structModifyHolds(StructDecl* tmpl,
                           const std::unordered_map<std::string, Type*>& bindings,
                           std::unordered_map<std::string, int64_t>& intBindings,
                           std::string& message);
    // Runs a struct template's "#insert -> string { ... }" block for one set of
    // arguments and parses the generated text into extra member declarations.
    std::vector<StructFieldDecl> evaluateStructInsert(
        StructDecl* tmpl,
        const std::unordered_map<std::string, Type*>& bindings,
        const std::unordered_map<std::string, int64_t>& intBindings,
        const std::unordered_map<std::string, std::string>& stringValues = {},
        const std::unordered_map<std::string, std::vector<std::string>>& stringArrays = {},
        const std::unordered_map<std::string, std::vector<Type*>>& typeArrays = {},
        StructDecl* constantsOut = nullptr);
    // Runs a container "#insert #run proc(...)" and parses its text into
    // default-value assignments ("items[0] = 1;").
    std::vector<StructFieldAssignment> evaluateStructInsertExpr(StructDecl* tmpl, Expr* expr);
    // Runs the same "#run" call but returns the raw generated text, so callers
    // can decide whether it holds assignments or member declarations.
    std::string evaluateStructInsertText(StructDecl* tmpl, Expr* expr);
    // Rewrites "type_of(T.field)" / "type_of(types[0].field)" in generated text
    // to the concrete type name.
    void substituteTypeOfFields(
        std::string& text, const std::unordered_map<std::string, Type*>& bindings,
        const std::unordered_map<std::string, std::vector<Type*>>& typeArrays = {});
    std::vector<StructFieldAssignment> parseStructInsertAssignments(const std::string& text);
    void resolveStructAssignments(StructDecl* decl);
    // Creates the specialized instances of "name :: #bake_constants target(...)"
    // declarations in a struct body.
    void resolveBakedMemberProcs(StructDecl* decl);
    // "u.fields" / "Tag.fields": turns a compile-time array parameter member
    // into an array literal.
    bool instantiateParamArray(MemberExpr* expr, StructDecl* decl);
    ProcDecl* resolveOperator(Tok op, Type* lhs, Type* rhs, bool* swapped = nullptr);
    ProcDecl* resolveUnaryOperator(Tok op, Type* operand);
    // "operator []", "operator []=" (3 params) and "operator *[]".
    ProcDecl* resolveIndexOperator(Tok op, Type* base, Type* index);
    bool acceptsArg(Expr* arg, Type* paramType, int& score);
    void coerceLiteral(Expr* arg, Type* paramType);

    bool canAssign(Type* from, Type* to) const;
    bool canExplicitCast(Type* from, Type* to) const;
    bool isLValue(Expr* expr) const;
    bool isTruthyType(Type* type) const;
    void requireBoolish(Expr* expr, const char* context);

    bool evalConst(Expr* expr, ConstantValue& out);
    bool lookupConstant(const std::string& name, ConstantValue& out) const;
    // "#exists(NAME)": true when NAME names a known symbol.
    bool symbolExists(const std::string& name);

    void pushScope();
    void popScope();
    // Resolves "name" as a field of a "using" variable in scope, the way
    // "using mod_var: Some_Struct;" promotes its members.
    bool resolveUsingField(IdentExpr* ident);
    Symbol* lookup(const std::string& name);
    const Symbol* lookup(const std::string& name) const;
    // Resolves "name" from the scopes a "#import" alias can be shadowed in:
    // local scopes and the current file's (or its module's) declarations. The
    // shared global scope of unrelated modules is not consulted.
    Symbol* lookupNearby(const std::string& name);
    // Procedures of the current file's scope that the symbol tables do not
    // hold yet: a struct's "#insert" block runs before top-level declarations
    // are registered and still calls its own file's procedures.
    std::vector<ProcDecl*> unregisteredProcsInScope(const std::string& name) const;
    void declare(const std::string& name, Symbol symbol, const Token* at = nullptr);
    // Records the current global symbol "var" under its declaring file.
    void recordFileSymbol(const VarDecl* var, const Symbol& sym);
    // Publishes a compile-time constant. A "#scope_file" constant is recorded
    // only under its own file, so it cannot shadow a same-named declaration
    // from another file in the shared scope.
    void declareConstant(VarDecl* var, const ConstantValue& value, Symbol sym);

    Type* resolveEnumMemberType(Expr* expr, Type* expected);
    // Registers "MyVectors :: .[Vector2, ...]" as a named set of types.
    bool registerTypeSet(VarDecl* var);
    // A member of a "using EnumName :: enum ..." declaration, visible
    // unqualified in the enum's module; null when no enum declares it.
    std::pair<EnumDecl*, EnumMember*> findUsingEnumMember(const std::string& name);

    Program& program_;
    TypeContext& types_;
    std::unordered_map<std::string, Type*> namedTypes_;
    // Named sets of types ("MyVectors :: .[Vector2, Vector3];"), usable as a
    // "$T/MyVectors" constraint.
    std::unordered_map<std::string, std::vector<Type*>> typeSets_;
    // Index of the innermost procedure's scope in scopes_; "using" fields only
    // yield to locals declared at or above it.
    size_t procScopeBase_ = 0;
    // Struct types declared by each file; a file's own declarations shadow
    // same-named types of the modules it imports.
    std::unordered_map<std::string, std::unordered_map<std::string, Type*>> fileTypes_;
    // Types declared by a top-level module directory ("modules/Windows/...").
    // When a shared "internal" file and a public module both declare a name
    // ("SYSTEM_INFO"), the public module's type is the intended one.
    std::unordered_map<std::string, Type*> publicTypes_;
    // Every candidate behind a name that several modules declare ("Report").
    std::unordered_map<std::string, std::vector<Type*>> publicTypeCandidates_;
    // A same-named public type that does have the requested member, used when
    // the flat namespace picked a declaration from another module.
    Type* alternativePublicType(Type* baseType, const std::string& member);
    mutable std::unordered_map<std::string, std::unordered_map<std::string, Type*>>
        moduleFileTypes_;
    mutable size_t moduleFileTypesStamp_ = 0;
    // Incremented by registerFileType() so the module views rebuild when a
    // type is declared after they were first used.
    mutable size_t typeRegistrationVersion_ = 0;
    // Aliases whose target type was not known when declareTypes() ran.
    // Indices into program_.aliases: the vector is appended to when "#load"ed
    // files merge, which would invalidate element pointers.
    std::vector<size_t> deferredAliases_;
    // Alias names currently being resolved on demand, to break cycles.
    std::unordered_set<std::string> resolvingAliases_;
    // Constants and globals declared by each file. A file's own declarations
    // shadow same-named ones from other modules, the way Jai's module scope
    // works.
    std::unordered_map<std::string,
                       std::unordered_map<std::string, Symbol>> fileSymbols_;
    // Symbols declared by the other files of a module, merged lazily: Jai's
    // module scope makes a sibling file's declaration win over an unrelated
    // global of the same name ("next_id" in Json/generate.jai vs another
    // module's "next_id: s32").
    mutable std::unordered_map<
        std::string, std::unordered_map<std::string, Symbol>> moduleFileSymbols_;
    mutable size_t fileSymbolsVersion_ = 0;
    mutable size_t moduleFileSymbolsStamp_ = 0;
    const std::unordered_map<std::string, Symbol>& moduleSymbolsOf(
        const std::string& file) const;
    // The scope a file belongs to: the module that "#load"ed it, else its
    // module directory, "internal" area or program directory.
    std::string fileScopeKey(const std::string& file) const;
    // Whether a declaration in "file" is visible from the file being checked:
    // "#scope_file" names stay in their file and "#scope_module" names in
    // their module.
    bool declarationVisibleFrom(const std::string& file, bool fileScoped,
                                bool moduleScoped) const;
    // Whether any declaration named "name" is visible here. Names that are not
    // top-level declarations (builtins) always count as visible.
    bool globalNameVisible(const std::string& name) const;
    // Whether "moduleDir" exports a member named "name": a declaration of it
    // exists in the module and is visible from the file being checked.
    bool moduleExportsMember(const std::string& moduleDir, const std::string& name) const;
    // True when the module declares "name" as "#scope_file"/"#scope_module"
    // (private to it), so an importer may not name it at all. "fileScopedOnly"
    // limits the answer to "#scope_file" declarations: a "#scope_module"
    // procedure is still reachable through the module alias, as the library's
    // own tests do ("Pg.make_error").
    bool moduleDeclaresPrivate(const std::string& moduleDir, const std::string& name,
                               bool fileScopedOnly = false) const;
    void applyDirImportScopes();
    // Files whose scope differs from their location ("#load" keeps the loading
    // module's scope).
    std::unordered_map<std::string, std::string> fileScopes_;
    // The file currently being checked (for per-file type lookup).
    std::string currentFile_;
    // Changes currentFile_ and mirrors it into the diagnostic context, so an
    // error raised without an explicit file names the file being checked.
    void setCurrentFile(std::string file);
    std::unordered_map<std::string, ConstantValue> constants_;
    // Names a module re-exports from a non-scoped "Name :: Impl.name;"
    // declaration: the procedure itself may be module-private in the internal
    // module it comes from, but the re-export publishes the name.
    std::unordered_set<std::string> exportedProcNames_;
    // "Name :: Impl.name;" declared in a "#scope_file"/"#scope_module" region:
    // the name stays private to that module. Key: fileScopeKey(alias file) +
    // "|" + name.
    std::unordered_set<std::string> modulePrivateProcAliases_;
    // "Name :: Impl.name;" declared under "#scope_module": private to the
    // module, but "Module.name" still reaches it like a "#scope_module"
    // procedure. Key as above.
    std::unordered_set<std::string> moduleScopedPrivateProcAliases_;
    std::unordered_map<std::string, std::vector<ProcDecl*>> procs_;
    // Procedures declared in a "#scope_file" region, visible only in their file.
    std::unordered_map<std::string,
                       std::unordered_map<std::string, std::vector<ProcDecl*>>> fileProcs_;
    // "Name :: Impl.name;" in a module file re-exports the procedures of that
    // target module; "Module.name" picks them over same-named overloads from
    // other modules. Key: fileScopeKey(alias file) + "|" + name, value: the
    // target module's directory (resolved lazily at the call site).
    std::unordered_map<std::string, std::string> moduleProcExportPaths_;
    // Statements spliced in from an "#expand" macro body resolve names in the
    // macro's file, not in the caller's.
    std::unordered_map<const Stmt*, std::string> stmtFiles_;
    std::unordered_map<std::string, VarDecl*> globals_;

    // Polymorphic (compile-time parameter) procedures. Templates are never
    // checked or code generated; each distinct binding set produces a
    // monomorphic instance that is appended to program_.procs.
    std::unordered_map<std::string, std::vector<ProcDecl*>> polyProcs_;
    std::unordered_map<std::string, ProcDecl*> polyInstances_;
    std::unordered_map<std::string, Type*> polyStructInstances_;
    int polyStructCounter_ = 0;
    // Struct instances whose "#insert -> string" body could not run during the
    // alias scan (procedure signatures were not declared yet). Replayed in
    // resolveStructs(), before any struct layout sees them.
    struct DeferredStructInsert {
        StructDecl* instance = nullptr;
        StructDecl* tmpl = nullptr;
        std::unordered_map<std::string, Type*> typeBindings;
        std::unordered_map<std::string, int64_t> intBindings;
        std::unordered_map<std::string, std::vector<std::string>> stringArrays;
        std::unordered_map<std::string, std::vector<Type*>> typeArrays;
    };
    std::vector<DeferredStructInsert> deferredStructInserts_;
    std::unordered_set<StructDecl*> pendingStructInserts_;
    // Structs whose layout waits on a field type that is itself still pending
    // (a "#insert -> string" instance, or another deferred layout). Laying them
    // out early would freeze the pending field as size 0; resolveStructs() runs
    // another pass once the dependency has been laid out.
    std::unordered_set<StructDecl*> pendingStructLayout_;
    // Nested type instances (a template's "Entry" struct) that were deferred
    // the same way. They are not in program_.structs, so resolveStructs()
    // retries them from this list, with the bindings they were created under.
    std::vector<StructDecl*> pendingNestedLayouts_;
    // Type aliases of the form "Name :: Poly_Struct(args)" register their name
    // before any layout runs, so mutually recursive types still resolve.
    bool deferStructLayout_ = false;
    // Guards the "#symmetric" retry so a failed swapped call cannot recurse.
    bool symmetricSwapRetry_ = false;
    // "#bake_arguments StructTemplate(...)" aliases: the template plus the
    // declarations that fix part of its parameters.
    std::unordered_map<std::string, std::pair<StructDecl*, const BakedArgsDecl*>>
        bakedStructAliases_;
    std::unordered_map<std::string, Type*> activeTypeBindings_;
    // Type parameter names of the polymorphic declaration being resolved; a
    // bare "T" must not bind to an unrelated global type of the same name.
    std::unordered_set<std::string> polyParamNames_;
    // Nested types of the poly struct being instantiated, by their short name.
    std::unordered_map<std::string, Type*> activeNestedTypes_;
    // Compile-time integer bindings inferred from "[$N] T" parameters.
    std::unordered_map<std::string, int64_t> activeIntBindings_;
    // Compile-time *value* bindings of the polymorphic procedure being
    // instantiated ("$handler: $H"), by the name the body uses. Inserted code
    // ("#insert #run generate_call(H)") still names the parameter, so the
    // generated statements are cloned with these substitutions.
    std::unordered_map<std::string, const Expr*> activeValueBindings_;
    // The polymorphic struct instance whose fields or member procedures are
    // being resolved; a bare template name then means this instance.
    StructDecl* activeStructInstance_ = nullptr;

    // User-defined operator overloads, keyed by the operator token.
    std::unordered_map<int, std::vector<ProcDecl*>> operators_;

    // Cache for array-of-SOA layout types: (element type, count) -> struct type.
    std::map<std::pair<Type*, int64_t>, Type*> soaArrays_;

    std::vector<std::unordered_map<std::string, Symbol>> scopes_;
    // Hosts for synthetic declarations created by macro expansions.
    std::vector<std::unique_ptr<VarDecl>> syntheticVars_;
    // "using" bindings per scope: struct expression plus whether it is a pointer.
    struct UsingEntry {
        Expr* expr = nullptr;
        Type* structType = nullptr;
        bool isPointer = false;
    };
    std::vector<std::vector<UsingEntry>> usingScopes_;
    // "using EnumName;" brings the enum's members into scope.
    std::vector<std::vector<Type*>> usingEnumScopes_;
    std::vector<ExprPtr> usingBaseExprs_;
    std::vector<StructDecl*> structStack_;
    // Type of the struct currently being laid out ("#this" in type position).
    Type* selfStructType_ = nullptr;
    ProcDecl* currentProc_ = nullptr;
    // The struct body the call being resolved is written in: an overload that
    // belongs to it wins ties against a same-named member procedure of another
    // struct ("Unary_open" called inside "Echo.Unary_call").
    StructDecl* preferredOwner_ = nullptr;
    // Types declared in the bodies of the procedures being checked, innermost
    // last. A nested procedure ("thunk") resolves its enclosing body's local
    // types through this stack; each instantiation has its own copies.
    std::vector<std::unordered_map<std::string, Type*>*> localTypeScopes_;
    // Type aliases introduced in the block being checked, innermost last. A
    // "#insert" expands straight-line code with per-expansion names ("CT_9_0"),
    // so an alias belongs to its own block only: two expansions in one
    // procedure may reuse a name for different types.
    std::vector<std::unordered_map<std::string, Type*>> blockTypeScopes_;
    int loopDepth_ = 0;
    int hygieneCounter_ = 0;
    int macroDepth_ = 0;
    // Synthesized substitution expressions (variadic compile-time packs).
    std::vector<ExprPtr> substituteExprs_;
    // Procedures whose signature names a type a module "#insert" declares;
    // retried once the generated declarations exist.
    std::vector<ProcDecl*> pendingSignatureProcs_;
    // Unique names for macro parameters referenced by "#asm" blocks.
    int asmParamCounter_ = 0;
};

} // namespace dai
