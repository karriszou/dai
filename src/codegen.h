#pragma once

#include "ast.h"
#include "types.h"

#include <llvm-c/Core.h>
#include <llvm-c/ExecutionEngine.h>
#include <llvm-c/TargetMachine.h>

#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dai {

// Lowers a type-checked program to LLVM IR and runs it through MCJIT.
class Codegen {
public:
    Codegen(Program& program, TypeContext& types);
    ~Codegen();

    Codegen(const Codegen&) = delete;
    Codegen& operator=(const Codegen&) = delete;

    // Builds every function body plus the module-level global storage.
    // "entry" names the procedure invoked by the JIT entry wrapper (normally
    // "main"; build scripts use "build").
    void generate(const std::string& entry = "main", bool executable = false);

    // Builds the module with a C "main" wrapper so it can be linked into an
    // executable. The JIT path keeps using "generate".
    void generateForExecutable(const std::string& entry = "main");

    // Writes the generated module to a native object file.
    void emitObjectFile(const std::string& path);

    // Splits the module across "shards" objects that are written in parallel
    // (each shard runs the back end on its own thread and LLVMContext). The
    // objects keep a common set of globals in the first one, so they link into
    // the same program. Returns the object paths in shard order; with "shards"
    // <= 1 it falls back to the single-object path.
    std::vector<std::string> emitObjectFilesSharded(const std::string& path, int shards);

    // Writes the generated module as target assembly (output_type ASSEMBLY).
    void emitAssemblyFile(const std::string& path);

    // 0 = none, 1 = less, 2 = default, 3 = aggressive (Jai's Optimization_Level).
    void setOptimizationLevel(int level) { optimizationLevel_ = level; }

    // JIT-compiles the module and invokes the entry procedure. Throws on failure.
    int run();

    std::string dumpIR();

    // Libraries named by "#foreign" declarations ("imgui", "./win/dll/imgui"),
    // so the executable path can feed them to the linker.
    std::vector<std::string> foreignLibraries() const;

    // True when a referenced "#foreign" procedure belongs to a library declared
    // "#library,no_dll". Such symbols only the linker can resolve, so the
    // program must be built as an executable instead of JIT-compiled.
    static bool needsStaticLink(const Program& program);

private:
    // Shared implementation of emitObjectFile / emitAssemblyFile.
    void emitToFile(const std::string& path, LLVMCodeGenFileType fileType);

    struct LoopInfo {
        LLVMBasicBlockRef breakBlock = nullptr;
        LLVMBasicBlockRef continueBlock = nullptr;
        size_t deferDepth = 0;
        std::string label; // "while cond := ..." or "for i:" names
    };

    struct DeferScope {
        std::vector<DeferStmt*> defers;
        // Saved contexts of "push_context, defer_pop x;" in this scope, restored
        // after the scope's deferred statements run.
        std::vector<LLVMValueRef> contextRestores;
    };

    // State needed by "remove it;" inside a for loop over an array.
    struct RemoveTarget {
        LLVMValueRef headerAddr = nullptr;
        LLVMValueRef indexSlot = nullptr;
        int64_t elementSize = 1;
    };

    struct FunctionState {
        ProcDecl* proc = nullptr;
        LLVMValueRef fn = nullptr;
        LLVMBasicBlockRef entry = nullptr;
        LLVMBasicBlockRef returnBlock = nullptr;
        std::vector<LLVMValueRef> outParams;
        std::unordered_map<VarDecl*, LLVMValueRef> vars;
        std::vector<DeferScope> deferScopes;
        std::vector<LoopInfo> loops;
        bool terminated = false;
        // Storage for inline-assembly registers, visible across the "#asm"
        // blocks of one procedure.
        std::unordered_map<std::string, LLVMValueRef> asmSlots;
        // This call's "Stack_Trace_Node" when the frame is recorded.
        LLVMValueRef stackTraceSlot = nullptr;
    };

    // --- module setup -------------------------------------------------------
    void createStructTypes();
    void declareGlobal(VarDecl* var);
    void declareFunctions();
    void buildFunction(ProcDecl* proc);
    // Defines the C runtime helpers the backend lowers calls to.
    void defineRuntimeHelpers();
    // Host functions (runtime helpers and "#foreign" procedures) are reached
    // through a global pointer slot: the JIT does not resolve external calls
    // itself, but the compiler fills the slot after the module is compiled.
    void defineImportThunk(LLVMValueRef fn);
    void prepareImports();
    void bindImports();
    // Whether a procedure's body should be emitted at all.
    bool shouldBuildProc(ProcDecl* proc) const;
    // Emits the function of "proc" on first reference, so only the procedures
    // reachable from the entry point (and the compile-time/global initializers)
    // are generated.
    void ensureFunction(ProcDecl* proc);
    // The LLVM function of "proc", emitting its body if it is reachable.
    LLVMValueRef functionFor(ProcDecl* proc);
    // The function a procedure value names, declaring and emitting it when the
    // procedure was created after the declaration pass ("Json_Any(Ping).run").
    LLVMValueRef procValueFunction(ProcDecl* proc);
    // Declares a "..Type" procedure on first runtime use. Such procedures are
    // normally compile-time only, but a "#run" constant kept in a struct's
    // constant_storage ("case_infos") is lowered to a real call, where a Type
    // travels as its descriptor address.
    LLVMValueRef declareVariadicTypesProc(ProcDecl* proc);
    // Emits the C-ABI thunk of a "#c_call" procedure ("fn.__c_abi").
    void buildCCallWrapper(ProcDecl* proc, LLVMValueRef wrapper);
    // The procedure as a value: a thunk with the ABI its type spells when a
    // "using" struct parameter travels by reference internally.
    LLVMValueRef ensureValueWrapper(ProcDecl* proc);
    void buildValueWrapper(ProcDecl* proc, LLVMValueRef wrapper);
    void buildGlobalsInit();
    // Descriptor stores also run once at startup; they go into chunk functions
    // of their own so no single function grows large enough to hold up a shard.
    LLVMValueRef startDescriptorChunk();
    LLVMValueRef globalsWrapper_ = nullptr;
    LLVMValueRef descriptorChunk_ = nullptr;
    size_t descriptorChunkCount_ = 0;
    // Returns false when the program has no entry procedure but is a valid
    // library-only program (it declares "#program_export" symbols).
    bool buildEntryWrapper(const std::string& entry);
    void buildCMain();
    // Prefixes program-defined symbols so they cannot collide with C runtime
    // names such as "exit" when linking a standalone executable.
    void mangleProgramSymbols();

    // --- types --------------------------------------------------------------
    LLVMTypeRef llvmType(Type* type);
    LLVMTypeRef llvmReturnType(ProcDecl* proc);
    LLVMTypeRef llvmProcFnType(ProcDecl* proc);
    // The same signature with "using" struct parameters passed by value, which
    // is what a procedure type spells.
    LLVMTypeRef llvmProcFnTypeByValue(ProcDecl* proc);
    LLVMTypeRef llvmForeignFnType(ProcDecl* proc);
    // C ABI signature of a "#c_call" procedure *type*: values of such a type
    // are C function pointers, so calls through them use the C ABI.
    LLVMTypeRef llvmProcTypeCCall(Type* type);
    void applyCAbiCallAttrs(LLVMValueRef call, Type* type);
    // C ABI signature of a "#c_call" procedure: same parameters, direct return.
    LLVMTypeRef llvmCCallFnType(ProcDecl* proc);
    // Windows x64 passes aggregates of other sizes than 1/2/4/8 bytes by
    // reference and returns them through a hidden out-pointer.
    bool cAbiIndirect(Type* type);
    bool cAbiIndirectType(LLVMTypeRef type) const;
    uint64_t cAbiAggregateSize(Type* type);
    // A 1/2/4/8-byte aggregate as the integer it travels in; null for anything
    // else.
    LLVMTypeRef cAbiScalarShape(Type* type);
    void applyCAbiAttrs(LLVMValueRef fn, ProcDecl* proc);
    LLVMTypeRef llvmProcPointerType(const std::vector<Type*>& params,
                                    const std::vector<Type*>& returns);
    LLVMValueRef zeroValue(Type* type);

    // --- helpers ------------------------------------------------------------
    LLVMValueRef entryAlloca(LLVMTypeRef type, const char* name);
    LLVMValueRef varAddr(VarDecl* var);
    LLVMValueRef constInt(Type* type, int64_t value);
    LLVMValueRef convert(LLVMValueRef value, Type* from, Type* to);
    LLVMValueRef boxAny(LLVMValueRef value, Type* from);
    LLVMValueRef genArgValue(Expr* arg, Type* paramType);
    // One call argument, honoring "using" struct parameters that travel by
    // reference.
    LLVMValueRef genParamArg(Param& param, Expr* arg);
    // A by-value aggregate this large crosses a call boundary as a pointer:
    // the back end would otherwise copy it element by element at every call.
    bool largeAggregate(Type* type) const;
    LLVMValueRef largeAggregateArgAddr(Expr* arg, Type* type);
    LLVMValueRef truthy(LLVMValueRef value, Type* type);
    LLVMValueRef runtimeFn(const char* name, LLVMTypeRef result,
                           const std::vector<LLVMTypeRef>& params, void* address);
    LLVMValueRef stringConstant(const std::string& text);
    // Static run-time descriptor of a type, emitted on first use.
    LLVMValueRef typeDescriptor(Type* type);
    // Fills in every descriptor requested so far (called from globals init).
    void emitTypeInfoDescriptors();
    void flushTypeInfoDescriptors();
    // Defines the "__runtime_info" global the Compiler workspace reads at run
    // time (type table plus global data layout).
    void defineRuntimeInfo();
    // The private global that holds a compile-time data block's bytes.
    LLVMValueRef dataSegmentGlobal(int64_t block);
    // The LLVM function generated for the "#entry_point" declaration.
    LLVMValueRef entryPointFn_ = nullptr;
    // Calls the "#run" blocks that Sema could not interpret.
    void buildCompileTime();
    // Runtime type information: builds the member table of a reflected struct
    // and writes Type_Info descriptors into the given storage.
    StructDecl* findStructDecl(const std::string& name);
    int64_t fieldOffset(StructDecl* decl, const char* name);
    int64_t runtimeSizeOf(Type* type);
    LLVMValueRef memberTable(StructDecl* owner);
    void emitDefers(size_t fromDepth);
    LLVMValueRef emitPrint(CallExpr* call);
    LLVMValueRef emitDynamicPrint(CallExpr* call);
    LLVMValueRef emitTPrint(CallExpr* call);
    // Wraps the bytes captured for a "tprint" result in a string value, in
    // temporary storage like the standard library's "tprint".
    LLVMValueRef finishTPrintCapture(LLVMValueRef data, LLVMValueRef length);
    LLVMValueRef emitFormatStruct(CallExpr* call);
    // "free(x)" releases a string's characters or a heap pointer; "deinit(x)"
    // releases the dynamic storage a value owns (a table's entry array).
    LLVMValueRef emitFree(CallExpr* call);
    LLVMValueRef emitDeinit(CallExpr* call);
    LLVMValueRef emitPrintToBuilder(CallExpr* call);
    // Appends bytes to a String_Builder through the runtime mirror, passing the
    // layout sizes and the context allocator the module's own builder code uses.
    void emitBuilderAppend(LLVMValueRef builder, LLVMValueRef data, LLVMValueRef length,
                           Type* builderArgType);
    // Boxes the arguments starting at firstValueIndex into an (Any data, count)
    // pair, expanding a spread argument as needed.
    std::pair<LLVMValueRef, LLVMValueRef> boxFormatArgs(CallExpr* call, size_t firstValueIndex);
    LLVMValueRef emitPrintItemToBuilder(CallExpr* call);
    void emitPrintFormat(CallExpr* call, size_t firstArg = 0);
    void emitPrintValue(Expr* arg);
    // "inside" selects aggregate-member formatting (quoted strings).
    void emitPrintTyped(LLVMValueRef value, Type* type, SourceLoc loc, bool inside = false);
    // Prints an integer following context.print_style.default_format_int.
    void emitPrintStyledInteger(LLVMValueRef value, bool isSigned);
    LLVMValueRef emitAllocatorCall(LLVMValueRef size, LLVMValueRef alignment,
                                   LLVMValueRef oldMemory, LLVMValueRef oldSize);
    void emitAllocatorFree(LLVMValueRef memory);
    // Emits the zero-filled allocation of "NewArray(count, T)" and returns the
    // element count. dataOut receives the allocation's data pointer.
    LLVMValueRef emitNewArray(CallExpr* expr, LLVMValueRef* dataOut);
    LLVMValueRef contextGlobal();
    // Records this call in "context.stack_trace" and puts it back on return,
    // so allocations and assertions see the live frames.
    void emitStackTracePush(ProcDecl* proc);
    void emitStackTracePop();
    // Records the current line in this frame's trace node, so two allocations
    // at different statements of one procedure get distinct traces.
    void emitStackTraceLine(const SourceLoc& loc);
    LLVMValueRef stackTraceSlotPtr();
    LLVMValueRef stackTraceInfo(ProcDecl* proc);
    // "callee(args,, expr)": installs the expression as the context allocator for
    // the length of the call. Returns the saved context (null when there is
    // nothing to override), to pass to endContextOverride.
    LLVMValueRef beginContextOverride(CallExpr* expr);
    void endContextOverride(LLVMValueRef saved);

    // --- expressions --------------------------------------------------------
    LLVMValueRef genExpr(Expr* expr);
    LLVMValueRef genAddr(Expr* expr);
    LLVMValueRef genCall(CallExpr* expr);
    // Emits a backend-implemented "#intrinsic". "slots" receives the results
    // (the Jai out-pointer convention); with no slots a single result is
    // returned through "value". Returns false when the name is not handled.
    bool emitIntrinsicCall(CallExpr* expr, const std::vector<LLVMValueRef>& slots,
                           LLVMValueRef* value);
    LLVMValueRef genForeignCall(CallExpr* expr);
    LLVMValueRef genBinary(BinaryExpr* expr);
    // Stores into a place, applying a compound assignment operator if needed.
    LLVMValueRef genStoreWithOp(Expr* target, Tok op, Expr* value);
    LLVMValueRef genCompoundAssign(AssignExpr* expr);
    LLVMValueRef genOperatorCall(BinaryExpr* expr);
    LLVMValueRef genOperatorCall(UnaryExpr* expr);
    LLVMValueRef genUnary(UnaryExpr* expr);
    LLVMValueRef genMember(MemberExpr* expr);
    LLVMValueRef genIndex(IndexExpr* expr);
    LLVMValueRef genIndexCall(ProcDecl* proc, IndexExpr* index, Expr* third);
    LLVMValueRef genSoaIndex(IndexExpr* expr);
    LLVMValueRef soaFieldAddr(IndexExpr* index, size_t fieldIndex);
    LLVMValueRef soaFieldAddrFrom(StructDecl* layout, size_t fieldIndex,
                                  LLVMValueRef baseAddr, LLVMValueRef idx);
    LLVMValueRef genSlice(SliceExpr* expr);
    LLVMValueRef genStructLiteral(StructLitExpr* expr);
    // Writes a struct literal's fields into the storage at "slot".
    void fillStructLiteral(StructLitExpr* expr, LLVMValueRef slot);
    // Builds a struct value with its declared field defaults applied.
    // "dest" writes the defaults straight into that storage instead of
    // returning a value (needed for very large structs).
    LLVMValueRef defaultStructValue(Type* type, LLVMValueRef dest = nullptr);
    // Builds the default value for a type (structs with declared defaults and
    // arrays of them); returns null when a plain zero fill is enough.
    LLVMValueRef defaultValue(Type* type);
    // Applies container "#insert #run" default assignments to a struct slot.
    void applyStructInsertAssignments(StructDecl* decl, LLVMValueRef slot);
    // True when the struct (or a directly nested struct field) declares a
    // field default, so a plain zero fill is not enough.
    bool hasStructDefaults(Type* type);
    LLVMValueRef genArrayLiteral(ArrayLitExpr* expr);
    LLVMValueRef genCast(CastExpr* expr);
    LLVMValueRef genIdent(IdentExpr* expr);

    // --- statements ---------------------------------------------------------
    void genStmt(Stmt* stmt);
    void genBlock(BlockStmt* block);
    // "push_context x { ... }": installs "x" as the program context while the
    // block runs, then restores the previous context.
    void genPushContext(PushContextStmt* stmt);
    void genReflectionGroup(BlockStmt* block);
    void genDecl(DeclStmt* decl);
    void genIf(IfStmt* stmt);
    void genIfCase(IfCaseStmt* stmt);
    void genWhile(WhileStmt* stmt);
    void genFor(ForStmt* stmt);
    void genReturn(ReturnStmt* stmt);
    void genLocalProc(ProcDecl* proc);
    // Lowers a Jai-style "#asm { ... }" block to LLVM IR.
    void genAsm(AsmStmt* stmt);
    // Emits "#bytes { ... }" as raw machine code.
    void genBytes(BytesStmt* stmt);

    void genCallInto(CallExpr* expr, const std::vector<LLVMValueRef>& slots);
    void branchIfOpen(LLVMBasicBlockRef target);
    bool blockTerminated() const;

    int structFieldIndex(Type* type, const std::string& name);

    Program& program_;
    TypeContext& types_;

    LLVMContextRef context_ = nullptr;
    LLVMModuleRef module_ = nullptr;
    LLVMBuilderRef builder_ = nullptr;
    bool generated_ = false;
    int optimizationLevel_ = 0;

    std::unordered_map<Type*, LLVMTypeRef> typeCache_;
    std::unordered_map<StructDecl*, LLVMTypeRef> structTypes_;
    std::unordered_map<ProcDecl*, LLVMValueRef> procFunctions_;
    std::unordered_set<ProcDecl*> builtFunctions_;
    // Guards against a struct-body constant whose initializer refers to itself
    // while it is being rebuilt at a use site.
    std::unordered_set<VarDecl*> staticConstInlining_;
    // Distinct suffixes for nested procedures, whose names may repeat.
    size_t localProcCounter_ = 0;
    bool executable_ = false;
    // Windows x64 (MSVC) target: C aggregate arguments/returns follow the
    // indirect convention described at "cAbiIndirect".
    bool win64CAbi_ = false;
    size_t emittedDescriptors_ = 0;
    // C-ABI thunks of "#c_call" procedures, used when one is used as a value.
    std::unordered_map<ProcDecl*, LLVMValueRef> ccallWrappers_;
    // By-value thunks of procedures with "using" struct parameters, used when
    // one is taken as a value or called through a procedure-typed variable.
    std::unordered_map<ProcDecl*, LLVMValueRef> valueWrappers_;
    std::unordered_map<VarDecl*, LLVMValueRef> globals_;
    // One storage block per string literal text, so two references to the same
    // constant ("NAME :: "...";") share their ".data" pointer.
    std::unordered_map<std::string, LLVMValueRef> stringGlobals_;
    // "context.stack_trace" and the per-procedure trace descriptors.
    // Byte offset of "context.stack_trace" (-1 when the program has no such
    // field). The address itself is computed per use: "context" is
    // thread-local, so it is not a link-time constant.
    int64_t stackTraceFieldOffset_ = -1;
    bool stackTraceFieldTried_ = false;
    std::unordered_map<ProcDecl*, LLVMValueRef> stackTraceInfoGlobals_;
    std::unordered_map<std::string, LLVMValueRef> runtimeFns_;
    std::unordered_map<StructDecl*, LLVMValueRef> memberTables_;
    std::unordered_map<Type*, LLVMValueRef> typeDescriptors_;
    // Descriptors that still need their contents filled in at startup.
    std::vector<std::pair<LLVMValueRef, Type*>> pendingDescriptors_;
    // Program data globals emitted for compile-time "add_global_data" blocks.
    std::unordered_map<int64_t, LLVMValueRef> dataSegmentGlobals_;
    std::vector<std::pair<LLVMValueRef, void*>> runtimeBindings_;
    // Declarations whose import slot gets the resolved host address.
    std::vector<std::pair<LLVMValueRef, void*>> importAddresses_;

    // External C functions declared with "#foreign".
    struct ForeignRef {
        LLVMValueRef fn;
        std::string library;
        std::string symbol;
        // The library was declared "#library,no_dll", so the symbol comes from
        // a static archive that only the linker can resolve.
        bool noDll = false;
    };
    std::vector<ForeignRef> foreignFns_;

    FunctionState* fn_ = nullptr;
    std::vector<RemoveTarget> removeTargets_;
    LLVMExecutionEngineRef engine_ = nullptr;
};

} // namespace dai
