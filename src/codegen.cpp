#include "codegen.h"

#include "interpret.h"
#include "runtime.h"

#include <llvm-c/Analysis.h>
#include <llvm-c/BitReader.h>
#include <llvm-c/BitWriter.h>
#include <llvm-c/ExecutionEngine.h>
#include <llvm-c/Support.h>
#include <llvm-c/Target.h>
#include <llvm-c/TargetMachine.h>

#include <cstring>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <stdexcept>
#include <thread>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

// Stack switching for "Extensions/Io": the runtime owns the platform fibers.
extern "C" void __dai_fiber_init(void* context, void* stack, int64_t size, void* entry,
                                 void* data);
extern "C" void __dai_fiber_switch(void* from, void* to, void* contextPointer,
                                   int64_t contextSize);
extern "C" void __dai_fiber_free(void* context);

// Compiler workspace API implemented by the driver (main.cpp) for build
// scripts that use the Jai "Compiler" module.
extern "C" int64_t __dai_compiler_create_workspace(int64_t count, const char* data);
extern "C" void __dai_compiler_destroy_workspace(int64_t workspace);
extern "C" void __dai_compiler_begin_intercept(int64_t workspace);
extern "C" void __dai_compiler_end_intercept(int64_t workspace);
extern "C" void __dai_compiler_set_output(int64_t workspace, int64_t outputType,
                                          int64_t count, const char* data);
extern "C" void __dai_compiler_set_paths(int64_t workspace, int64_t outputCount,
                                         const char* outputData, int64_t intermediateCount,
                                         const char* intermediateData);
extern "C" void __dai_compiler_clear_import_paths(int64_t workspace);
extern "C" void __dai_compiler_add_import_path(int64_t workspace, int64_t count,
                                               const char* data);
extern "C" void __dai_compiler_remap_import(int64_t workspace, int64_t libraryCount,
                                           const char* libraryData, int64_t fromCount,
                                           const char* fromData, int64_t toCount,
                                           const char* toData);
extern "C" void __dai_compiler_add_build_file(int64_t workspace, int64_t count,
                                              const char* data);
extern "C" void __dai_compiler_add_build_string(int64_t workspace, int64_t count,
                                                const char* data);
extern "C" void __dai_compiler_set_entry_point(int64_t workspace, int64_t count,
                                               const char* data);
extern "C" void __dai_compiler_set_optimization(int64_t workspace, int64_t optimize,
                                                int64_t runtimeChecks);
extern "C" int64_t __dai_compiler_wait_message(int64_t* kind, int64_t* workspace,
                                               int64_t* errorCode, int64_t* phase,
                                               int64_t* extra, const char** text,
                                               int64_t* textCount, const char** text2,
                                               int64_t* text2Count);

namespace dai {

namespace {

// A library name that looks like a path ("lib/raylib") is relative to the file
// that declares the "#foreign" procedure; plain names ("user32") are DLL names
// resolved by the loader.
std::string resolveLibraryPath(const std::string& library, const std::string& file) {
    if (library.empty() || file.empty()) return library;
    if (library.find('/') == std::string::npos && library.find('\\') == std::string::npos) {
        return library;
    }
    std::filesystem::path path(library);
    if (path.is_absolute()) return library;
    std::filesystem::path base = std::filesystem::path(file).parent_path();
    if (base.empty()) return library;
    return std::filesystem::absolute(base / path).lexically_normal().string();
}

// The library recorded for one "#foreign" procedure. The "#library" constant
// holds either a path (relative to the declaring file) or a DLL name, and may
// have been declared with ",no_dll".
struct ForeignLibrary {
    std::string path;
    bool noDll = false;
};

ForeignLibrary resolveProcLibrary(const Program& program, const ProcDecl* proc) {
    ForeignLibrary result;
    std::string library = proc->foreignLibrary;
    if (!library.empty() && library[0] == '@') {
        // "#foreign crt;" names a constant that holds the DLL name.
        std::string constName = library.substr(1);
        library.clear();
        for (const auto& candidate : program.constants) {
            if (candidate->name != constName) continue;
            if (auto* literal = dynamic_cast<StringLitExpr*>(candidate->init.get())) {
                library = literal->value;
                result.noDll = literal->noDll;
            }
            break;
        }
    } else if (!library.empty()) {
        // "#foreign imgui" refers to the "#foreign_library ..." constant
        // "imgui" holding the library path.
        for (const auto& candidate : program.constants) {
            if (candidate->name != library) continue;
            auto* literal = dynamic_cast<StringLitExpr*>(candidate->init.get());
            if (literal && literal->libraryPath) {
                library = literal->value;
                result.noDll = literal->noDll;
            }
            break;
        }
    }
    result.path = resolveLibraryPath(library, proc->file);
    return result;
}

// Directory holding the running dai executable: the "libs" folder beside it
// and the one in its parent directory hold prebuilt native libraries.
std::string executableDir() {
#ifdef _WIN32
    char buffer[MAX_PATH];
    DWORD length = GetModuleFileNameA(nullptr, buffer, MAX_PATH);
    if (length > 0) {
        return std::filesystem::path(std::string(buffer, length)).parent_path().string();
    }
#else
    char buffer[4096];
    ssize_t length = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
    if (length > 0) {
        buffer[length] = '\0';
        return std::filesystem::path(std::string(buffer, static_cast<size_t>(length)))
            .parent_path()
            .string();
    }
#endif
    return {};
}

// Directories holding prebuilt native libraries, in the Jai toolchain's
// convention: JAIC_NATIVE_LIBS is a list separated by ';' on Windows and ':' on
// other systems. "libs" beside the compiler and in its parent directory are
// always searched too.
std::vector<std::string> nativeLibDirs() {
    std::vector<std::string> dirs;
    const char* value = std::getenv("JAIC_NATIVE_LIBS");
    if (value && *value) {
#ifdef _WIN32
        const char separator = ';';
#else
        const char separator = ':';
#endif
        std::string text = value;
        size_t start = 0;
        while (start <= text.size()) {
            size_t end = text.find(separator, start);
            if (end == std::string::npos) end = text.size();
            std::string item = text.substr(start, end - start);
            if (!item.empty()) {
                std::error_code ec;
                if (std::filesystem::is_directory(item, ec)) dirs.push_back(item);
            }
            if (end == text.size()) break;
            start = end + 1;
        }
    }
    std::string exeDir = executableDir();
    if (!exeDir.empty()) {
        std::filesystem::path base(exeDir);
        for (const std::filesystem::path& candidate :
             {base / "libs", base.parent_path() / "libs"}) {
            std::error_code ec;
            if (!std::filesystem::is_directory(candidate, ec)) continue;
            std::string text = candidate.string();
            if (std::find(dirs.begin(), dirs.end(), text) == dirs.end()) dirs.push_back(text);
        }
    }
    return dirs;
}

// Resolves a C symbol for "#foreign" declarations on Windows using the Win32
// loader, and on POSIX using dlopen/dlsym.
void* findForeignAddress(const std::string& library, const std::string& symbol) {
#ifdef _WIN32
    auto lookup = [&](HMODULE module) -> void* {
        return module ? reinterpret_cast<void*>(GetProcAddress(module, symbol.c_str()))
                      : nullptr;
    };
    if (!library.empty()) {
        std::string dll = library;
        // Common aliases for the C runtime.
        if (dll == "libc" || dll == "c" || dll == "m") dll = "ucrtbase.dll";
        HMODULE module = LoadLibraryA(dll.c_str());
        // "LoadLibrary" appends ".dll" only when the path has no extension and
        // is not a path with a trailing component that contains a dot.
        if (!module) module = LoadLibraryA((dll + ".dll").c_str());
        if (void* address = lookup(module)) return address;
        // "SDL2" or "crash-native/platform_io_windows_crash" may only exist as
        // a file shipped in JAIC_NATIVE_LIBS.
        std::string file = std::filesystem::path(dll).filename().string();
        for (const std::string& dir : nativeLibDirs()) {
            std::string base = (std::filesystem::path(dir) / file).string();
            HMODULE candidate = LoadLibraryA(base.c_str());
            if (!candidate) candidate = LoadLibraryA((base + ".dll").c_str());
            if (void* address = lookup(candidate)) return address;
        }
        // Jai names a Windows library without the POSIX "lib" prefix
        // ("libwgpu_native" -> wgpu_native.dll).
        if (file.rfind("lib", 0) == 0 && file.size() > 3) {
            std::string stripped = file.substr(3);
            for (const std::string& dir : nativeLibDirs()) {
                std::string base = (std::filesystem::path(dir) / stripped).string();
                HMODULE candidate = LoadLibraryA((base + ".dll").c_str());
                if (void* address = lookup(candidate)) return address;
            }
        }
    }
    if (void* address = lookup(GetModuleHandleA(nullptr))) return address;
    const char* fallbacks[] = {"ucrtbase.dll", "msvcrt.dll", "kernel32.dll", "user32.dll"};
    for (const char* name : fallbacks) {
        HMODULE module = GetModuleHandleA(name);
        if (!module) module = LoadLibraryA(name);
        if (void* address = lookup(module)) return address;
    }
#else
    auto lookup = [&](void* handle) -> void* {
        return handle ? dlsym(handle, symbol.c_str()) : nullptr;
    };
    if (!library.empty()) {
        std::string name = library;
        // Aliases for the C runtime and math library.
        if (name == "libc" || name == "c") name = "libc.so.6";
        else if (name == "m") name = "libm.so.6";
        else if (name == "pthread") name = "libpthread.so.0";
        else if (name == "dl") name = "libdl.so.2";
        void* handle = dlopen(name.c_str(), RTLD_LAZY | RTLD_GLOBAL);
        // A bare library name gets the platform suffix ("raylib" -> "raylib.so").
        if (!handle && name.find('.') == std::string::npos) {
            handle = dlopen((name + ".so").c_str(), RTLD_LAZY | RTLD_GLOBAL);
            if (!handle && name.compare(0, 3, "lib") != 0) {
                handle = dlopen(("lib" + name + ".so").c_str(), RTLD_LAZY | RTLD_GLOBAL);
            }
        }
        if (void* address = lookup(handle)) return address;
        // A library shipped in JAIC_NATIVE_LIBS.
        std::string file = std::filesystem::path(name).filename().string();
        for (const std::string& dir : nativeLibDirs()) {
            for (const std::string& candidate :
                 {file, file + ".so", "lib" + file + ".so"}) {
                std::string path = (std::filesystem::path(dir) / candidate).string();
                if (void* address = lookup(dlopen(path.c_str(), RTLD_LAZY | RTLD_GLOBAL))) {
                    return address;
                }
            }
        }
    }
    // Symbols already loaded into the process (the main executable, libc, ...).
    if (void* address = dlsym(RTLD_DEFAULT, symbol.c_str())) return address;
    const char* fallbacks[] = {"libm.so.6", "libc.so.6", "libpthread.so.0", "libdl.so.2"};
    for (const char* name : fallbacks) {
        if (void* address = lookup(dlopen(name, RTLD_LAZY | RTLD_GLOBAL))) return address;
    }
#endif
    return nullptr;
}

bool isAggregateType(Type* t) {
    return t && (t->kind == TypeKind::Struct || t->kind == TypeKind::Array);
}

// "#caller_location" default arguments report the call site.
void applyCallerLocation(Expr* expr, SourceLoc loc) {
    auto* lit = dynamic_cast<StructLitExpr*>(expr);
    if (!lit || !lit->callerLocation) return;
    for (auto& field : lit->fields) {
        if (field.name != "line_number" && field.name != "character_number") continue;
        if (auto* value = dynamic_cast<IntLitExpr*>(field.value.get())) {
            value->value = field.name == "line_number" ? loc.line : loc.column;
        }
    }
}

bool isPointerValue(Type* t) {
    return t && (t->kind == TypeKind::Pointer || t->kind == TypeKind::Proc);
}

// A compile-time parameter that holds source text ("$$name: string",
// "$c: Code") is still an ordinary runtime value in the emitted function.
// Only value parameters (integers, booleans, types) need a per-call instance.
bool needsCompileTimeInstance(const ProcDecl* proc) {
    if (!proc->hasCompileTimeParams()) return false;
    for (const auto& param : proc->params) {
        if (!param.isCompileTime) continue;
        bool textual = param.type && (param.type->kind == TypeKind::String ||
                                      param.type->kind == TypeKind::Code);
        if (!textual) return true;
    }
    return false;
}

// A procedure whose variadic parameter is a list of types ("..Type") is
// compile-time only: a Type has no runtime representation to pass.
bool takesVariadicTypes(const ProcDecl* proc) {
    if (!proc) return false;
    for (const auto& param : proc->params) {
        if (!param.isVariadic || !param.type) continue;
        Type* elem = param.type->elem ? param.type->elem : param.type;
        if (elem && elem->kind == TypeKind::TypeInfo) return true;
    }
    return false;
}

// "[] *Type_Info" tables ("case_infos") are compile-time metadata whose "#run"
// initializers are ordinary calls when they reach runtime code.
bool isAddressable(Expr* e) {
    if (auto* ident = dynamic_cast<IdentExpr*>(e)) return !ident->isConstant;
    if (auto* index = dynamic_cast<IndexExpr*>(e)) {
        // "operator []" returns a fresh value, so "a[i].field" needs a
        // temporary; "operator *[]" already yields a real address.
        if (index->overload && !index->pointerIndex) return false;
        return true;
    }
    // A member that folds to a constant ("Mod.CONST.count") has no storage of
    // its own; the caller materializes a temporary instead.
    if (auto* member = dynamic_cast<MemberExpr*>(e)) {
        return !(member->isConstant || member->isEnumValue || member->isType);
    }
    if (auto* unary = dynamic_cast<UnaryExpr*>(e)) {
        return unary->op == Tok::Shl;
    }
    return false;
}

} // namespace

Codegen::Codegen(Program& program, TypeContext& types) : program_(program), types_(types) {
    context_ = LLVMContextCreate();
    module_ = LLVMModuleCreateWithNameInContext("dai", context_);
    builder_ = LLVMCreateBuilderInContext(context_);
    // The target is not known to the module until emission, but signatures are
    // built while generating, so the C ABI choice is made here.
    char* triple = LLVMGetDefaultTargetTriple();
    win64CAbi_ = triple && std::strstr(triple, "windows") != nullptr &&
                 (std::strstr(triple, "x86_64") != nullptr ||
                  std::strstr(triple, "amd64") != nullptr);
    // The C ABI classification of a by-value aggregate needs real type sizes,
    // and signatures are built before emission, so install the target data
    // layout up front.
    LLVMInitializeNativeTarget();
    LLVMTargetRef nativeTarget = nullptr;
    char* targetError = nullptr;
    if (triple && !LLVMGetTargetFromTriple(triple, &nativeTarget, &targetError)) {
        LLVMTargetMachineRef machine = LLVMCreateTargetMachine(
            nativeTarget, triple, "generic", "", LLVMCodeGenLevelNone, LLVMRelocDefault,
            LLVMCodeModelDefault);
        if (machine) {
            LLVMSetTarget(module_, triple);
            LLVMSetModuleDataLayout(module_, LLVMCreateTargetDataLayout(machine));
            LLVMDisposeTargetMachine(machine);
        }
    }
    LLVMDisposeMessage(targetError);
    LLVMDisposeMessage(triple);
    createStructTypes();
}

Codegen::~Codegen() {
    if (engine_) {
        LLVMDisposeExecutionEngine(engine_);
        engine_ = nullptr;
    } else if (module_) {
        LLVMDisposeModule(module_);
        module_ = nullptr;
    }
    if (builder_) {
        LLVMDisposeBuilder(builder_);
        builder_ = nullptr;
    }
    if (context_) {
        LLVMContextDispose(context_);
        context_ = nullptr;
    }
}

// ---------------------------------------------------------------------------
// Types
// ---------------------------------------------------------------------------

void Codegen::createStructTypes() {
    int counter = 0;
    auto addStruct = [&](StructDecl* decl) {
        std::string name = "dai." + decl->name + "." + std::to_string(counter++);
        LLVMTypeRef named = LLVMStructCreateNamed(context_, name.c_str());
        int64_t size = decl->size > 0 ? decl->size : 1;
        LLVMTypeRef bytes = LLVMArrayType2(LLVMInt8TypeInContext(context_),
                                           static_cast<uint64_t>(size));
        LLVMStructSetBody(named, &bytes, 1, 0);
        structTypes_[decl] = named;
    };
    for (auto& decl : program_.structs) {
        if (decl->isPolyTemplate) continue; // emitted per instantiation
        addStruct(decl.get());
    }
    // Array-of-SOA layout structs synthesized by Sema.
    for (auto& decl : program_.syntheticStructs) addStruct(decl.get());
}

LLVMTypeRef Codegen::llvmType(Type* type) {
    if (!type) return LLVMInt64TypeInContext(context_);

    auto it = typeCache_.find(type);
    if (it != typeCache_.end()) return it->second;

    LLVMTypeRef result = nullptr;
    switch (type->kind) {
    case TypeKind::Void:
        result = LLVMVoidTypeInContext(context_);
        break;
    case TypeKind::Bool:
        result = LLVMInt8TypeInContext(context_);
        break;
    case TypeKind::Int: {
        unsigned bits = type->bits > 0 ? static_cast<unsigned>(type->bits) : 64u;
        result = LLVMIntTypeInContext(context_, bits);
        break;
    }
    case TypeKind::Float:
        result = type->bits == 32 ? LLVMFloatTypeInContext(context_)
                                  : LLVMDoubleTypeInContext(context_);
        break;
    case TypeKind::String:
    case TypeKind::Slice: {
        LLVMTypeRef fields[2] = {LLVMInt64TypeInContext(context_),
                                 LLVMPointerTypeInContext(context_, 0)};
        result = LLVMStructTypeInContext(context_, fields, 2, 0);
        break;
    }
    case TypeKind::DynArray: {
        // Mirrors the prelude's "Resizable_Array": count, data, allocated and
        // the Allocator (proc, data) that owns the storage.
        LLVMTypeRef allocator[2] = {LLVMPointerTypeInContext(context_, 0),
                                    LLVMPointerTypeInContext(context_, 0)};
        LLVMTypeRef fields[4] = {LLVMInt64TypeInContext(context_),
                                 LLVMPointerTypeInContext(context_, 0),
                                 LLVMInt64TypeInContext(context_),
                                 LLVMStructTypeInContext(context_, allocator, 2, 0)};
        result = LLVMStructTypeInContext(context_, fields, 4, 0);
        break;
    }
    case TypeKind::Pointer:
    case TypeKind::Proc:
        result = LLVMPointerTypeInContext(context_, 0);
        break;
    case TypeKind::Array:
        result = LLVMArrayType2(llvmType(type->elem),
                                static_cast<uint64_t>(type->count > 0 ? type->count : 0));
        break;
    case TypeKind::Enum:
        result = type->enumDecl && type->enumDecl->underlyingType
                     ? llvmType(type->enumDecl->underlyingType)
                     : LLVMInt64TypeInContext(context_);
        break;
    case TypeKind::Struct: {
        auto st = structTypes_.find(type->structDecl);
        if (st != structTypes_.end()) {
            result = st->second;
        } else {
            LLVMTypeRef bytes = LLVMArrayType2(LLVMInt8TypeInContext(context_), 1);
            result = LLVMStructTypeInContext(context_, &bytes, 1, 0);
        }
        break;
    }
    case TypeKind::Any: {
        // { tag, value pointer } pair; the payload is heap allocated.
        LLVMTypeRef fields[2] = {LLVMInt64TypeInContext(context_),
                                 LLVMPointerTypeInContext(context_, 0)};
        result = LLVMStructTypeInContext(context_, fields, 2, 0);
        break;
    }
    default:
        result = LLVMInt64TypeInContext(context_);
        break;
    }

    typeCache_[type] = result;
    return result;
}

LLVMTypeRef Codegen::llvmReturnType(ProcDecl* proc) {
    if (proc->returns.empty()) return LLVMVoidTypeInContext(context_);
    return llvmType(proc->returns[0].type);
}

// The internal procedure ABI: a single result is returned in registers exactly
// like C (so a C function pointer can be cast to a procedure type and called),
// while several results travel through hidden out-pointers appended to the
// parameter list. A single huge aggregate result instead travels through an
// out-pointer in front of the parameters; see largeAggregate.
LLVMTypeRef Codegen::llvmProcFnType(ProcDecl* proc) {
    std::vector<LLVMTypeRef> params;
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    // A single huge aggregate result travels through a hidden out-pointer.
    bool sret = proc->returns.size() == 1 && largeAggregate(proc->returns[0].type);
    if (sret) params.push_back(ptrTy);
    for (auto& p : proc->params) {
        // A "using" struct parameter is a reference (see Param::isUsingByRef);
        // a huge aggregate is passed by address for the same reason.
        bool byRef = p.isUsingByRef || largeAggregate(p.type);
        // A "void" value (e.g. a Table with a void value type) occupies no
        // storage but must still be a first-class LLVM type.
        if (!byRef && p.type && p.type->kind == TypeKind::Void) {
            params.push_back(LLVMInt8TypeInContext(context_));
            continue;
        }
        params.push_back(byRef ? ptrTy : llvmType(p.type));
    }
    LLVMTypeRef result = LLVMVoidTypeInContext(context_);
    if (!sret) {
        if (proc->returns.size() == 1) {
            result = llvmType(proc->returns[0].type);
        } else {
            for (size_t i = 0; i < proc->returns.size(); ++i) params.push_back(ptrTy);
        }
    }
    return LLVMFunctionType(result, params.data(),
                            static_cast<unsigned>(params.size()), 0);
}

// The signature a procedure type spells: "using" struct parameters are values
// here, while llvmProcFnType passes them by reference.
LLVMTypeRef Codegen::llvmProcFnTypeByValue(ProcDecl* proc) {
    std::vector<LLVMTypeRef> params;
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    bool sret = proc->returns.size() == 1 && largeAggregate(proc->returns[0].type);
    if (sret) params.push_back(ptrTy);
    for (auto& p : proc->params) {
        bool byRef = largeAggregate(p.type);
        if (!byRef && p.type && p.type->kind == TypeKind::Void) {
            params.push_back(LLVMInt8TypeInContext(context_));
            continue;
        }
        params.push_back(byRef ? ptrTy : llvmType(p.type));
    }
    LLVMTypeRef result = LLVMVoidTypeInContext(context_);
    if (!sret) {
        if (proc->returns.size() == 1) {
            result = llvmType(proc->returns[0].type);
        } else {
            for (size_t i = 0; i < proc->returns.size(); ++i) params.push_back(ptrTy);
        }
    }
    return LLVMFunctionType(result, params.data(),
                            static_cast<unsigned>(params.size()), 0);
}

// C ABI signature used by "#foreign" procedures: values are passed and
// returned directly (no trailing out-pointer). On Windows x64 an aggregate
// that does not fit a register travels through a hidden pointer instead.
LLVMTypeRef Codegen::llvmForeignFnType(ProcDecl* proc) {
    std::vector<LLVMTypeRef> params;
    bool variadic = proc->isCVarargs;
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    bool sret = proc->returns.size() == 1 && cAbiIndirect(proc->returns[0].type);
    if (sret) params.push_back(ptrTy);
    for (auto& p : proc->params) {
        // "args: ..T" on a C function is its variadic tail, not a real
        // parameter, so it must not occupy a fixed slot in the C signature.
        if (p.isVariadic) {
            variadic = true;
            continue;
        }
        // C functions take a "string" as a plain char pointer.
        if (p.type && p.type->kind == TypeKind::String) {
            params.push_back(ptrTy);
            continue;
        }
        if (LLVMTypeRef scalar = cAbiScalarShape(p.type)) {
            params.push_back(scalar);
            continue;
        }
        if (cAbiIndirect(p.type)) {
            params.push_back(ptrTy);
            continue;
        }
        params.push_back(llvmType(p.type));
    }
    LLVMTypeRef result = LLVMVoidTypeInContext(context_);
    if (!sret && !proc->returns.empty()) {
        Type* ret = proc->returns[0].type;
        LLVMTypeRef scalar = cAbiScalarShape(ret);
        result = scalar ? scalar : llvmType(ret);
    }
    return LLVMFunctionType(result, params.data(), static_cast<unsigned>(params.size()),
                            variadic ? 1 : 0);
}

// The C ABI signature of a procedure type declared "#c_call". Entities of
// such a type hold C function pointers (Win32 "CreateIoRing" and friends), so
// a call through one must pass aggregates the way the C compiler does.
LLVMTypeRef Codegen::llvmProcTypeCCall(Type* type) {
    std::vector<LLVMTypeRef> params;
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    bool sret = type->returns.size() == 1 && cAbiIndirect(type->returns[0]);
    if (sret) params.push_back(ptrTy);
    for (Type* p : type->params) {
        if (LLVMTypeRef scalar = cAbiScalarShape(p)) {
            params.push_back(scalar);
            continue;
        }
        if (cAbiIndirect(p)) {
            params.push_back(ptrTy);
            continue;
        }
        if (p && p->kind == TypeKind::Void) {
            params.push_back(LLVMInt8TypeInContext(context_));
            continue;
        }
        params.push_back(llvmType(p));
    }
    LLVMTypeRef result = LLVMVoidTypeInContext(context_);
    if (!sret && !type->returns.empty()) {
        Type* ret = type->returns[0];
        LLVMTypeRef scalar = cAbiScalarShape(ret);
        result = scalar ? scalar : llvmType(ret);
    }
    return LLVMFunctionType(result, params.data(), static_cast<unsigned>(params.size()),
                            type->variadic ? 1 : 0);
}

// Marks the by-reference aggregates of an indirect C-ABI call site the same way
// applyCAbiAttrs does for declarations.
void Codegen::applyCAbiCallAttrs(LLVMValueRef call, Type* type) {
    if (!win64CAbi_ || !call || !type) return;
    auto typeAttr = [&](const char* name, LLVMTypeRef attrType) {
        unsigned kind = LLVMGetEnumAttributeKindForName(name, std::strlen(name));
        return LLVMCreateTypeAttribute(context_, kind, attrType);
    };
    auto alignAttr = [&]() {
        unsigned kind = LLVMGetEnumAttributeKindForName("align", 5);
        return LLVMCreateEnumAttribute(context_, kind, 8);
    };
    LLVMAttributeIndex index = 1;
    if (type->returns.size() == 1 && cAbiIndirect(type->returns[0])) {
        LLVMAddCallSiteAttribute(call, index,
                                 typeAttr("sret", llvmType(type->returns[0])));
        LLVMAddCallSiteAttribute(call, index, alignAttr());
        ++index;
    }
    for (Type* p : type->params) {
        if (cAbiIndirect(p)) {
            LLVMAddCallSiteAttribute(call, index, typeAttr("byval", llvmType(p)));
            LLVMAddCallSiteAttribute(call, index, alignAttr());
        }
        ++index;
    }
}

LLVMTypeRef Codegen::llvmCCallFnType(ProcDecl* proc) {
    std::vector<LLVMTypeRef> params;
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    bool sret = proc->returns.size() == 1 && cAbiIndirect(proc->returns[0].type);
    if (sret) params.push_back(ptrTy);
    for (auto& p : proc->params) {
        if (p.isVariadic) continue;
        if (LLVMTypeRef scalar = cAbiScalarShape(p.type)) {
            params.push_back(scalar);
            continue;
        }
        params.push_back(cAbiIndirect(p.type) ? ptrTy : llvmType(p.type));
    }
    LLVMTypeRef result = LLVMVoidTypeInContext(context_);
    if (!sret && !proc->returns.empty()) {
        Type* ret = proc->returns[0].type;
        LLVMTypeRef scalar = cAbiScalarShape(ret);
        result = scalar ? scalar : llvmType(ret);
    }
    return LLVMFunctionType(result, params.data(), static_cast<unsigned>(params.size()), 0);
}

bool Codegen::cAbiIndirectType(LLVMTypeRef type) const {
    if (!win64CAbi_ || !type) return false;
    LLVMTypeKind kind = LLVMGetTypeKind(type);
    if (kind != LLVMStructTypeKind && kind != LLVMArrayTypeKind) return false;
    uint64_t size = LLVMABISizeOfType(LLVMGetModuleDataLayout(module_), type);
    return size != 0 && size != 1 && size != 2 && size != 4 && size != 8;
}

bool Codegen::cAbiIndirect(Type* type) {
    if (!win64CAbi_ || !type) return false;
    if (type->kind != TypeKind::Struct && type->kind != TypeKind::Array) return false;
    return cAbiIndirectType(llvmType(type));
}

uint64_t Codegen::cAbiAggregateSize(Type* type) {
    if (!win64CAbi_ || !type) return 0;
    if (type->kind != TypeKind::Struct && type->kind != TypeKind::Array) return 0;
    return LLVMABISizeOfType(LLVMGetModuleDataLayout(module_), llvmType(type));
}

// Windows x64 hands over an aggregate of exactly 1, 2, 4 or 8 bytes in one
// general register. Structs are stored as "{ [N x i8] }", and the back end
// expands such a byte array element by element (and returns 8-byte ones through
// a hidden pointer), so the signature uses an integer of the same size and the
// call site reinterprets the value through memory.
LLVMTypeRef Codegen::cAbiScalarShape(Type* type) {
    uint64_t size = cAbiAggregateSize(type);
    if (size == 1 || size == 2 || size == 4 || size == 8) {
        return LLVMIntTypeInContext(context_, static_cast<unsigned>(size * 8));
    }
    return nullptr;
}

// Marks the by-value aggregates that Windows x64 actually passes indirectly,
// both on a declaration and on a call site.
void Codegen::applyCAbiAttrs(LLVMValueRef fn, ProcDecl* proc) {
    if (!win64CAbi_ || !fn) return;
    auto typeAttr = [&](const char* name, LLVMTypeRef type) {
        unsigned kind = LLVMGetEnumAttributeKindForName(name, std::strlen(name));
        return LLVMCreateTypeAttribute(context_, kind, type);
    };
    auto alignAttr = [&]() {
        unsigned kind = LLVMGetEnumAttributeKindForName("align", 5);
        return LLVMCreateEnumAttribute(context_, kind, 8);
    };
    unsigned index = 1;
    if (proc->returns.size() == 1 && cAbiIndirect(proc->returns[0].type)) {
        LLVMTypeRef retTy = llvmType(proc->returns[0].type);
        LLVMAddAttributeAtIndex(fn, index, typeAttr("sret", retTy));
        LLVMAddAttributeAtIndex(fn, index, alignAttr());
        ++index;
    }
    for (auto& p : proc->params) {
        if (p.isVariadic) continue;
        if (cAbiIndirect(p.type)) {
            LLVMAddAttributeAtIndex(fn, index, typeAttr("byval", llvmType(p.type)));
            LLVMAddAttributeAtIndex(fn, index, alignAttr());
        }
        ++index;
    }
}

LLVMTypeRef Codegen::llvmProcPointerType(const std::vector<Type*>& params,
                                         const std::vector<Type*>& returns) {
    std::vector<LLVMTypeRef> llvmParams;
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    bool sret = returns.size() == 1 && largeAggregate(returns[0]);
    if (sret) llvmParams.push_back(ptrTy);
    for (Type* p : params) {
        llvmParams.push_back(largeAggregate(p) ? ptrTy : llvmType(p));
    }
    LLVMTypeRef result = LLVMVoidTypeInContext(context_);
    if (!sret) {
        if (returns.size() == 1) {
            result = llvmType(returns[0]);
        } else {
            for (size_t i = 0; i < returns.size(); ++i) llvmParams.push_back(ptrTy);
        }
    }
    return LLVMFunctionType(result, llvmParams.data(),
                            static_cast<unsigned>(llvmParams.size()), 0);
}

// The back end copies a by-value aggregate at every call boundary one field at
// a time. Beyond a few kilobytes that dominates compilation time (a 12 KB
// struct costs seconds per call), so such values travel as pointers instead.
bool Codegen::largeAggregate(Type* type) const {
    if (!type) return false;
    if (type->kind != TypeKind::Struct && type->kind != TypeKind::Array) return false;
    return sizeOfType(type) >= 4096;
}

LLVMValueRef Codegen::zeroValue(Type* type) {
    return LLVMConstNull(llvmType(type));
}

LLVMValueRef Codegen::constInt(Type* type, int64_t value) {
    LLVMTypeRef llvmTy = llvmType(type);
    if (LLVMGetTypeKind(llvmTy) == LLVMPointerTypeKind) {
        // A placeholder for a pointer or procedure value.
        return LLVMConstPointerNull(llvmTy);
    }
    unsigned bits = LLVMGetIntTypeWidth(llvmTy);
    if (bits <= 64) {
        return LLVMConstInt(llvmTy, static_cast<uint64_t>(value), 1);
    }
    uint64_t words[2] = {static_cast<uint64_t>(value), value < 0 ? ~0ull : 0ull};
    return LLVMConstIntOfArbitraryPrecision(llvmTy, 2, words);
}

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

LLVMValueRef Codegen::entryAlloca(LLVMTypeRef type, const char* name) {
    LLVMBasicBlockRef current = LLVMGetInsertBlock(builder_);
    LLVMBasicBlockRef target = (fn_ && fn_->entry) ? fn_->entry : current;
    if (!target) return LLVMBuildAlloca(builder_, type, name);

    if (LLVMValueRef terminator = LLVMGetBasicBlockTerminator(target)) {
        LLVMPositionBuilderBefore(builder_, terminator);
    } else {
        LLVMPositionBuilderAtEnd(builder_, target);
    }
    LLVMValueRef alloca = LLVMBuildAlloca(builder_, type, name);
    if (current) LLVMPositionBuilderAtEnd(builder_, current);
    return alloca;
}

LLVMValueRef Codegen::varAddr(VarDecl* var) {
    auto global = globals_.find(var);
    if (global != globals_.end()) return global->second;
    if (fn_) {
        auto local = fn_->vars.find(var);
        if (local != fn_->vars.end()) return local->second;
        // Variables introduced by Sema (inline-assembly registers) have no
        // declaration statement of their own.
        if (var->type) {
            LLVMTypeRef type = llvmType(var->type);
            LLVMValueRef slot = entryAlloca(type, var->name.c_str());
            LLVMBuildStore(builder_, LLVMConstNull(type), slot);
            fn_->vars[var] = slot;
            return slot;
        }
    }
    throw CompileError(var->loc, "internal: variable '" + var->name + "' has no storage");
}

bool Codegen::blockTerminated() const {
    LLVMBasicBlockRef block = LLVMGetInsertBlock(builder_);
    return block && LLVMGetBasicBlockTerminator(block);
}

void Codegen::branchIfOpen(LLVMBasicBlockRef target) {
    if (!blockTerminated()) LLVMBuildBr(builder_, target);
}

LLVMValueRef Codegen::runtimeFn(const char* name, LLVMTypeRef result,
                                const std::vector<LLVMTypeRef>& params, void* address) {
    auto it = runtimeFns_.find(name);
    if (it != runtimeFns_.end()) return it->second;
    std::vector<LLVMTypeRef> copy = params;
    LLVMTypeRef fnType = LLVMFunctionType(result, copy.data(),
                                          static_cast<unsigned>(copy.size()), 0);
    // The prelude declares several runtime entry points as "#foreign". Reuse
    // such a declaration when its type matches: adding a second function with
    // the same name makes LLVM rename it ("__dai_exit.1"), and only the JIT
    // could bind that name — an object-file link would fail.
    LLVMValueRef fn = LLVMGetNamedFunction(module_, name);
    if (fn && LLVMGlobalGetValueType(fn) == fnType) {
        runtimeBindings_.emplace_back(fn, address);
        runtimeFns_[name] = fn;
        return fn;
    }
    fn = LLVMAddFunction(module_, name, fnType);
    runtimeBindings_.emplace_back(fn, address);
    runtimeFns_[name] = fn;
    return fn;
}

LLVMValueRef Codegen::stringConstant(const std::string& text) {
    LLVMValueRef data = nullptr;
    auto cached = stringGlobals_.find(text);
    if (text.empty()) {
        // The empty string is "count = 0, data = null", so "if s.data" and
        // "free(s.data)" treat it as absent ("deinit" assigns "" after freeing).
        data = LLVMConstPointerNull(LLVMPointerTypeInContext(context_, 0));
    } else if (cached != stringGlobals_.end()) {
        // The same text reached through another reference (a module constant
        // named in two places) keeps one ".data" pointer.
        data = cached->second;
    } else if (text.find('\0') != std::string::npos) {
        // LLVMBuildGlobalStringPtr stops at the first NUL, but a string may
        // hold NUL bytes ("\x00" as a CSV/unaligned separator). Define the
        // bytes with their explicit length.
        LLVMValueRef literal = LLVMConstStringInContext(
            context_, text.data(), static_cast<unsigned>(text.size()), 0);
        LLVMValueRef global = LLVMAddGlobal(module_, LLVMTypeOf(literal), ".str");
        LLVMSetInitializer(global, literal);
        LLVMSetGlobalConstant(global, 1);
        LLVMSetUnnamedAddress(global, LLVMGlobalUnnamedAddr);
        data = global;
        stringGlobals_[text] = data;
    } else {
        data = LLVMBuildGlobalStringPtr(builder_, text.c_str(), ".str");
        LLVMSetUnnamedAddress(data, LLVMGlobalUnnamedAddr);
        stringGlobals_[text] = data;
    }
    LLVMValueRef fields[2] = {
        LLVMConstInt(LLVMInt64TypeInContext(context_),
                     static_cast<uint64_t>(text.size()), 0),
        data,
    };
    return LLVMConstNamedStruct(llvmType(types_.stringType()), fields, 2);
}

StructDecl* Codegen::findStructDecl(const std::string& name) {
    for (auto& decl : program_.structs) {
        if (decl->name == name) return decl.get();
    }
    for (auto& decl : program_.syntheticStructs) {
        if (decl->name == name) return decl.get();
    }
    return nullptr;
}

int64_t Codegen::fieldOffset(StructDecl* decl, const char* name) {
    if (!decl) return -1;
    for (auto& field : decl->fields) {
        if (field.name == name) return field.offset;
    }
    return -1;
}

int64_t Codegen::runtimeSizeOf(Type* type) {
    if (!type) return 0;
    switch (type->kind) {
    case TypeKind::Void: return 0;
    case TypeKind::Bool: return 1;
    case TypeKind::Int:
    case TypeKind::Float: return type->bits > 0 ? type->bits / 8 : 8;
    case TypeKind::String: return 16;
    case TypeKind::Pointer:
    case TypeKind::Proc: return 8;
    case TypeKind::Enum: return type->bits > 0 ? type->bits / 8 : 4;
    case TypeKind::Slice: return 16;
    case TypeKind::DynArray: return 40;
    case TypeKind::Array:
        return runtimeSizeOf(type->elem) * (type->count > 0 ? type->count : 0);
    case TypeKind::Struct:
        return type->structDecl ? type->structDecl->size : 0;
    default: return 8;
    }
}

LLVMValueRef Codegen::memberTable(StructDecl* owner) {
    LLVMTypeRef i32Ty = LLVMInt32TypeInContext(context_);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    LLVMValueRef nullPtr = LLVMConstNull(ptrTy);

    auto cached = memberTables_.find(owner);
    if (cached != memberTables_.end()) return cached->second;
    if (owner->fields.empty()) return nullPtr;

    // Records follow the prelude's "Type_Info_Struct_Member" layout. They are
    // emitted as constants so the table is usable no matter where the first
    // lookup happens.
    LLVMTypeRef partTypes[9] = {i64Ty, ptrTy, ptrTy, i64Ty, i32Ty,
                                i32Ty, i64Ty, ptrTy, i64Ty};
    LLVMTypeRef recordTy = LLVMStructTypeInContext(context_, partTypes, 9, 0);
    std::vector<LLVMValueRef> records;
    records.reserve(owner->fields.size());
    for (const StructFieldDecl& field : owner->fields) {
        LLVMValueRef nameData =
            LLVMBuildGlobalStringPtr(builder_, field.name.c_str(), ".str");
        LLVMValueRef parts[9] = {
            LLVMConstInt(i64Ty, static_cast<uint64_t>(field.name.size()), 0),
            nameData,
            // "type" points at the member's descriptor.
            typeDescriptor(field.type),
            LLVMConstInt(i64Ty, static_cast<uint64_t>(field.offset), 1),
            LLVMConstInt(i32Ty, 0, 0),
            LLVMConstInt(i32Ty, 0, 0),
            LLVMConstInt(i64Ty, 0, 0),
            nullPtr,
            LLVMConstInt(i64Ty, static_cast<uint64_t>(-1), 1),
        };
        records.push_back(LLVMConstStructInContext(context_, parts, 9, 0));
    }
    LLVMTypeRef arrayTy =
        LLVMArrayType2(recordTy, static_cast<uint64_t>(records.size()));
    std::string tableName = ".type_info_members." + std::to_string(memberTables_.size());
    LLVMValueRef table = LLVMAddGlobal(module_, arrayTy, tableName.c_str());
    LLVMSetLinkage(table, LLVMInternalLinkage);
    LLVMSetInitializer(table, LLVMConstArray(recordTy, records.data(),
                                             static_cast<unsigned>(records.size())));
    LLVMSetAlignment(table, 8);
    LLVMValueRef address = LLVMBuildBitCast(builder_, table,
                                            LLVMPointerTypeInContext(context_, 0), "");
    memberTables_[owner] = address;
    return address;
}

LLVMValueRef Codegen::typeDescriptor(Type* type) {
    if (!type) type = types_.voidType();
    auto it = typeDescriptors_.find(type);
    if (it != typeDescriptors_.end()) return it->second;

    // All descriptor kinds fit in the 160 bytes of the widest one
    // (Type_Info_Struct in the prelude).
    LLVMTypeRef storage = LLVMArrayType2(LLVMInt8TypeInContext(context_), 160);
    std::string name = ".type_info." + std::to_string(typeDescriptors_.size());
    LLVMValueRef global = LLVMAddGlobal(module_, storage, name.c_str());
    LLVMSetLinkage(global, LLVMInternalLinkage);
    LLVMSetInitializer(global, LLVMConstNull(storage));
    LLVMSetAlignment(global, 8);
    LLVMValueRef address = global;

    typeDescriptors_[type] = address;
    pendingDescriptors_.emplace_back(address, type);
    return address;
}

// Layout of "Type_Info_Struct_Member" as emitted by Sema.
namespace {
constexpr int64_t kMemberRecordSize = 64;
constexpr int64_t kMemberNameOffset = 0;

// Name recorded in a runtime descriptor; matches how Jai spells the type.
std::string descriptorTypeName(Type* type) {
    if (!type) return "unknown";
    if (!type->name.empty()) {
        // Nested declarations are registered with a "Outer.Inner" name; the
        // runtime descriptor spells only the declaration's own name.
        if ((type->kind == TypeKind::Enum || type->kind == TypeKind::Struct) &&
            type->name.find('.') != std::string::npos) {
            return type->name.substr(type->name.rfind('.') + 1);
        }
        return type->name;
    }
    switch (type->kind) {
    case TypeKind::Void: return "void";
    case TypeKind::Bool: return "bool";
    case TypeKind::Int:
        return std::string(type->isSigned ? "s" : "u") + std::to_string(type->bits);
    case TypeKind::Float: return "float" + std::to_string(type->bits);
    case TypeKind::String: return "string";
    case TypeKind::Any: return "Any";
    case TypeKind::Code: return "Code";
    case TypeKind::TypeInfo: return "Type_Info";
    case TypeKind::Pointer: return "*" + descriptorTypeName(type->elem);
    case TypeKind::Array:
        return "[" + std::to_string(type->count) + "] " + descriptorTypeName(type->elem);
    case TypeKind::Slice: return "[] " + descriptorTypeName(type->elem);
    case TypeKind::DynArray: return "[..] " + descriptorTypeName(type->elem);
    case TypeKind::Proc: return "procedure";
    default: return "unknown";
    }
}
} // namespace

void Codegen::emitTypeInfoDescriptors() {
    LLVMTypeRef i8Ty = LLVMInt8TypeInContext(context_);
    LLVMTypeRef i32Ty = LLVMInt32TypeInContext(context_);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);

    auto bytePtr = [&](LLVMValueRef base, int64_t offset) {
        LLVMValueRef index[1] = {LLVMConstInt(i64Ty, static_cast<uint64_t>(offset), 0)};
        return LLVMBuildGEP2(builder_, i8Ty, base, index, 1, "");
    };

    int tableCounter = 0;
    int stringCounter = 0;
    // Descriptors can reference member types, which request more descriptors,
    // so walk the list by index while it grows.
    for (size_t i = emittedDescriptors_; i < pendingDescriptors_.size(); ++i) {
        LLVMValueRef descriptor = pendingDescriptors_[i].first;
        Type* type = pendingDescriptors_[i].second;

        int32_t tag = 10; // ANY
        // A distinct declaration ("#type,isa"/"#type,distinct") reflects as a
        // Type_Info_Variant naming the declaration and its base type.
        if (type->variantOf) tag = 18;
        else switch (type->kind) {
        case TypeKind::Void: tag = 6; break;
        case TypeKind::Bool: tag = 2; break;
        case TypeKind::Int: tag = 0; break;
        case TypeKind::Float: tag = 1; break;
        case TypeKind::String: tag = 3; break;
        case TypeKind::Pointer: tag = 4; break;
        case TypeKind::Proc: tag = 5; break;
        case TypeKind::Struct: tag = 7; break;
        case TypeKind::Array:
        case TypeKind::Slice:
        case TypeKind::DynArray: tag = 8; break;
        case TypeKind::Enum: tag = 11; break;
        case TypeKind::TypeInfo: tag = 13; break;
        default: break;
        }

        // Fields of a "using" field are reported as members of the outer
        // struct, which is how Jai exposes anonymous unions and structs.
        struct MemberInfo {
            std::string name;
            Type* type;
            int64_t offset;
            uint32_t flags;
            std::vector<std::string> notes;
            // Byte offset of a body constant in constant_storage, or -1.
            int64_t constantOffset = -1;
        };
        std::vector<MemberInfo> members;
        std::function<void(StructDecl*, int64_t)> collect = [&](StructDecl* decl,
                                                                int64_t base) {
            if (!decl) return;
            for (auto& field : decl->fields) {
                int64_t offset = base + field.offset;
                // "using #as x: T" keeps a single member (with the AS flag) that
                // reports T, instead of exposing T's fields.
                if (field.isAsUsing) {
                    members.push_back({field.name, field.type, offset, 16, field.notes});
                    continue;
                }
                if (field.isUsing && field.type &&
                    field.type->kind == TypeKind::Struct && field.type->structDecl) {
                    collect(field.type->structDecl, offset);
                    continue;
                }
                // Prelude Type_Info_Struct_Member.Flags: USING 0x4, AS 0x10.
                uint32_t flags = 0;
                if (field.isUsing) flags |= 4;
                if (field.isAsUsing) flags |= 16;
                members.push_back({field.name, field.type, offset, flags, field.notes});
            }
        };
        if (type->kind == TypeKind::Struct && type->structDecl) {
            collect(type->structDecl, 0);
        }

        // Body constants ("case_names :: #run ...") live in constant_storage.
        // A Variant's runtime printing walks them, so they must be in the
        // descriptor's member list with the CONSTANT flag and an offset.
        struct ConstantSlot {
            std::string name;
            Type* type;
            LLVMValueRef value; // literal, or null when loaded from a global
            VarDecl* source;
            int64_t offset;
        };
        std::vector<ConstantSlot> constantSlots;
        std::vector<LLVMValueRef> storageChunks;
        int64_t constantBytes = 0;
        StructDecl* structDecl = type->kind == TypeKind::Struct ? type->structDecl : nullptr;
        if (structDecl) {
            int64_t constantFlags = 1; // Type_Info_Struct_Member.Flags.CONSTANT
            for (auto& constant : structDecl->constants) {
                VarDecl* source = nullptr;
                const std::string globalName =
                    "__static_" + structDecl->name + "_" + constant.first;
                for (auto& candidate : program_.globals) {
                    if (candidate && candidate->name == globalName) {
                        source = candidate.get();
                        break;
                    }
                }
                Type* constantType =
                    source ? source->type
                           : (constant.second ? constant.second->type : nullptr);
                LLVMValueRef value = nullptr;
                if (!source && constant.second && constantType) {
                    if (auto* lit = dynamic_cast<IntLitExpr*>(constant.second.get())) {
                        value = constInt(constantType, lit->value);
                    } else if (auto* lit =
                                   dynamic_cast<FloatLitExpr*>(constant.second.get())) {
                        value = LLVMConstReal(llvmType(constantType), lit->value);
                    } else if (auto* lit =
                                   dynamic_cast<StringLitExpr*>(constant.second.get())) {
                        LLVMTypeRef sliceTy = llvmType(constantType);
                        value = LLVMGetUndef(sliceTy);
                        value = LLVMBuildInsertValue(
                            builder_, value,
                            LLVMConstInt(i64Ty,
                                         static_cast<uint64_t>(lit->value.size()), 0),
                            0, "");
                        value = LLVMBuildInsertValue(
                            builder_, value,
                            LLVMBuildGlobalStringPtr(builder_, lit->value.c_str(), ".str"),
                            1, "");
                    } else if (auto* member =
                                   dynamic_cast<MemberExpr*>(constant.second.get());
                               member && member->isEnumValue) {
                        value = constInt(constantType, member->enumValue);
                    }
                }
                if (!constantType || (!source && !value)) {
                    members.push_back({constant.first, constantType, 0,
                                       static_cast<uint32_t>(constantFlags), {}, -1});
                    continue;
                }
                int64_t alignment = std::max<int64_t>(1, alignOfType(constantType));
                int64_t offset = (constantBytes + alignment - 1) / alignment * alignment;
                constantBytes = offset + std::max<int64_t>(0, sizeOfType(constantType));
                constantSlots.push_back(
                    {constant.first, constantType, value, source, offset});
                members.push_back({constant.first, constantType, 0,
                                   static_cast<uint32_t>(constantFlags), {}, offset});
            }
        }

        LLVMValueRef table = LLVMConstNull(ptrTy);
        int64_t memberCount = 0;
        if (!members.empty()) {
            memberCount = static_cast<int64_t>(members.size());
            LLVMTypeRef tableTy = LLVMArrayType2(
                i8Ty, static_cast<uint64_t>(kMemberRecordSize * memberCount));
            std::string tableName = ".type_info_members." + std::to_string(tableCounter++);
            LLVMValueRef tableGlobal = LLVMAddGlobal(module_, tableTy, tableName.c_str());
            LLVMSetLinkage(tableGlobal, LLVMInternalLinkage);
            LLVMSetInitializer(tableGlobal, LLVMConstNull(tableTy));
            LLVMSetAlignment(tableGlobal, 8);
            table = tableGlobal;

            for (size_t m = 0; m < members.size(); ++m) {
                MemberInfo& member = members[m];
                LLVMValueRef record =
                    bytePtr(tableGlobal, static_cast<int64_t>(m) * kMemberRecordSize);

                // name: string { count, data }
                LLVMValueRef nameData =
                    LLVMBuildGlobalStringPtr(builder_, member.name.c_str(), ".str");
                LLVMBuildStore(builder_, LLVMConstInt(i64Ty, member.name.size(), 0),
                               bytePtr(record, 0));
                LLVMBuildStore(builder_, nameData, bytePtr(record, 8));
                // type: *Type_Info (null for a constant)
                LLVMBuildStore(builder_,
                               member.type ? typeDescriptor(member.type)
                                           : LLVMConstNull(ptrTy),
                               bytePtr(record, 16));
                // offset_in_bytes
                LLVMBuildStore(builder_, LLVMConstInt(i64Ty, static_cast<uint64_t>(member.offset), 1),
                               bytePtr(record, 24));
                // flags
                LLVMBuildStore(builder_, LLVMConstInt(i32Ty, member.flags, 0),
                               bytePtr(record, 32));
                // notes: [] string { count, data }
                LLVMValueRef notesData = LLVMConstNull(ptrTy);
                if (!member.notes.empty()) {
                    LLVMTypeRef notesTy = LLVMArrayType2(
                        i8Ty, static_cast<uint64_t>(16 * member.notes.size()));
                    std::string notesName = ".type_info_notes." + std::to_string(stringCounter++);
                    LLVMValueRef notesGlobal = LLVMAddGlobal(module_, notesTy, notesName.c_str());
                    LLVMSetLinkage(notesGlobal, LLVMInternalLinkage);
                    LLVMSetInitializer(notesGlobal, LLVMConstNull(notesTy));
                    LLVMSetAlignment(notesGlobal, 8);
                    for (size_t n = 0; n < member.notes.size(); ++n) {
                        LLVMValueRef slot = bytePtr(notesGlobal, static_cast<int64_t>(n) * 16);
                        LLVMBuildStore(builder_,
                                       LLVMConstInt(i64Ty, member.notes[n].size(), 0),
                                       bytePtr(slot, 0));
                        LLVMValueRef text = LLVMBuildGlobalStringPtr(
                            builder_, member.notes[n].c_str(), ".str");
                        LLVMBuildStore(builder_, text, bytePtr(slot, 8));
                    }
                    notesData = notesGlobal;
                }
                LLVMBuildStore(builder_, LLVMConstInt(i64Ty,
                                                      static_cast<uint64_t>(member.notes.size()), 0),
                               bytePtr(record, 40));
                LLVMBuildStore(builder_, notesData, bytePtr(record, 48));
                // offset_into_constant_storage
                LLVMBuildStore(builder_,
                               LLVMConstInt(i64Ty,
                                            static_cast<uint64_t>(member.constantOffset), 1),
                               bytePtr(record, 56));
            }
        }

        // Header shared by every descriptor kind: Type_Info { type, runtime_size }.
        LLVMBuildStore(builder_, LLVMConstInt(i32Ty, static_cast<uint64_t>(tag), 0),
                       bytePtr(descriptor, 0));
        LLVMBuildStore(builder_,
                       LLVMConstInt(i64Ty, static_cast<uint64_t>(runtimeSizeOf(type)), 1),
                       bytePtr(descriptor, 8));

        // The tail matches the prelude's Type_Info_* structs so that Jai code
        // can read a descriptor through "cast(*Type_Info_Struct) info".
        LLVMTypeRef i16Ty = LLVMInt16TypeInContext(context_);
        std::string descriptorName = descriptorTypeName(type);
        LLVMValueRef tablePtr =
            LLVMIsConstant(table) ? table : LLVMBuildPointerCast(builder_, table, ptrTy, "");
        if (type->variantOf) {
            // Type_Info_Variant { info, name, variant_of, variant_flags }
            LLVMBuildStore(builder_, LLVMConstInt(i64Ty, descriptorName.size(), 0),
                           bytePtr(descriptor, 16));
            LLVMBuildStore(builder_,
                           LLVMBuildGlobalStringPtr(builder_, descriptorName.c_str(), ".str"),
                           bytePtr(descriptor, 24));
            LLVMBuildStore(builder_, typeDescriptor(type->variantOf), bytePtr(descriptor, 32));
            LLVMBuildStore(builder_,
                           LLVMConstInt(i32Ty, static_cast<uint64_t>(type->variantFlags), 0),
                           bytePtr(descriptor, 40));
        } else
        switch (type->kind) {
        case TypeKind::Int:
            // Type_Info_Integer { info, signed }
            LLVMBuildStore(builder_, LLVMConstInt(i8Ty, type->isSigned ? 1 : 0, 0),
                           bytePtr(descriptor, 16));
            break;
        case TypeKind::Pointer:
            // Type_Info_Pointer { info, pointer_to }
            LLVMBuildStore(builder_, typeDescriptor(type->elem), bytePtr(descriptor, 16));
            break;
        case TypeKind::Array:
        case TypeKind::Slice:
        case TypeKind::DynArray: {
            // Type_Info_Array { info, element_type, array_type, array_count }
            LLVMBuildStore(builder_, typeDescriptor(type->elem), bytePtr(descriptor, 16));
            int64_t arrayKind = 0; // FIXED
            if (type->kind == TypeKind::Slice) arrayKind = 1;         // VIEW
            else if (type->kind == TypeKind::DynArray) arrayKind = 2; // RESIZABLE
            LLVMBuildStore(builder_, LLVMConstInt(i16Ty, static_cast<uint64_t>(arrayKind), 0),
                           bytePtr(descriptor, 24));
            int64_t arrayCount =
                type->kind == TypeKind::Array ? (type->count > 0 ? type->count : 0) : -1;
            LLVMBuildStore(builder_, LLVMConstInt(i64Ty, static_cast<uint64_t>(arrayCount), 1),
                           bytePtr(descriptor, 32));
            break;
        }
        case TypeKind::Proc:
            // Type_Info_Procedure { info, argument_types, return_types, flags }
            LLVMBuildStore(builder_, LLVMConstNull(ptrTy), bytePtr(descriptor, 16));
            LLVMBuildStore(builder_, LLVMConstNull(ptrTy), bytePtr(descriptor, 32));
            LLVMBuildStore(builder_, LLVMConstInt(i32Ty, 0, 0), bytePtr(descriptor, 48));
            break;
        case TypeKind::Struct: {
            // Type_Info_Struct: name, parameters, specified_parameters, members,
            // tagged_union_bindings, flags, alignment, initialization storage.
            StructDecl* decl = type->structDecl;
            std::string shownName =
                decl && !decl->polyTemplateName.empty() ? decl->polyTemplateName
                                                        : descriptorName;
            LLVMBuildStore(builder_, LLVMConstInt(i64Ty, shownName.size(), 0),
                           bytePtr(descriptor, 16));
            LLVMBuildStore(builder_,
                           LLVMBuildGlobalStringPtr(builder_, shownName.c_str(), ".str"),
                           bytePtr(descriptor, 24));

            // Template parameters: Basic formats use-site parameters against
            // their per-instantiation defaults, so both tables and the values
            // they point into are emitted together.
            LLVMValueRef parametersCount = LLVMConstInt(i64Ty, 0, 0);
            LLVMValueRef parametersData = LLVMConstNull(ptrTy);
            LLVMValueRef specifiedCount = LLVMConstInt(i64Ty, 0, 0);
            LLVMValueRef specifiedData = LLVMConstNull(ptrTy);
            LLVMValueRef storageCount = LLVMConstInt(i64Ty, 0, 0);
            LLVMValueRef storageData = LLVMConstNull(ptrTy);
            if (decl && (!decl->specifiedParams.empty() ||
                         !decl->declaredParams.empty())) {
                // Parameter values follow the body constants in constant_storage.
                int64_t paramBase = (constantBytes + 7) / 8 * 8;
                auto pointerBits = [&](LLVMValueRef pointer) {
                    return LLVMConstPtrToInt(pointer, i64Ty);
                };
                auto valueOffset = [&](const StructParamInfo& param) -> int64_t {
                    if (!param.hasValue) return -1;
                    int64_t offset =
                        paramBase + static_cast<int64_t>(storageChunks.size()) * 8;
                    if (param.isType) {
                        if (!param.typeValue) return -1;
                        storageChunks.push_back(pointerBits(typeDescriptor(param.typeValue)));
                    } else if (!param.typeArray.empty()) {
                        std::vector<LLVMValueRef> values;
                        for (Type* element : param.typeArray)
                            values.push_back(pointerBits(typeDescriptor(element)));
                        LLVMTypeRef arrayTy = LLVMArrayType2(
                            i64Ty, static_cast<uint64_t>(values.size()));
                        LLVMValueRef table = LLVMAddGlobal(
                            module_, arrayTy, ".type_param_types");
                        LLVMSetLinkage(table, LLVMInternalLinkage);
                        LLVMSetInitializer(table, LLVMConstArray(
                            i64Ty, values.data(), static_cast<unsigned>(values.size())));
                        LLVMSetAlignment(table, 8);
                        storageChunks.push_back(LLVMConstInt(
                            i64Ty, static_cast<uint64_t>(values.size()), 0));
                        storageChunks.push_back(pointerBits(table));
                    } else if (!param.stringArray.empty()) {
                        std::vector<LLVMValueRef> values;
                        for (const std::string& text : param.stringArray) {
                            values.push_back(LLVMConstInt(i64Ty, text.size(), 0));
                            values.push_back(pointerBits(LLVMBuildGlobalStringPtr(
                                builder_, text.c_str(), ".str")));
                        }
                        LLVMTypeRef arrayTy = LLVMArrayType2(
                            i64Ty, static_cast<uint64_t>(values.size()));
                        LLVMValueRef table = LLVMAddGlobal(
                            module_, arrayTy, ".type_param_strings");
                        LLVMSetLinkage(table, LLVMInternalLinkage);
                        LLVMSetInitializer(table, LLVMConstArray(
                            i64Ty, values.data(), static_cast<unsigned>(values.size())));
                        LLVMSetAlignment(table, 8);
                        storageChunks.push_back(LLVMConstInt(
                            i64Ty, static_cast<uint64_t>(param.stringArray.size()), 0));
                        storageChunks.push_back(pointerBits(table));
                    } else if (param.stringValue.size() > 0 ||
                               param.type == types_.stringType()) {
                        storageChunks.push_back(LLVMConstInt(
                            i64Ty, static_cast<uint64_t>(param.stringValue.size()), 0));
                        storageChunks.push_back(pointerBits(LLVMBuildGlobalStringPtr(
                            builder_, param.stringValue.c_str(), ".str")));
                    } else {
                        storageChunks.push_back(LLVMConstInt(
                            i64Ty, static_cast<uint64_t>(param.intValue), 1));
                    }
                    return offset;
                };

                LLVMTypeRef partTypes[9] = {i64Ty, ptrTy, ptrTy, i64Ty, i32Ty,
                                            i32Ty, i64Ty, ptrTy, i64Ty};
                LLVMTypeRef recordTy =
                    LLVMStructTypeInContext(context_, partTypes, 9, 0);
                auto recordFor = [&](const StructParamInfo& param,
                                     int64_t offset) {
                    LLVMValueRef parts[9] = {
                        LLVMConstInt(i64Ty, param.name.size(), 0),
                        LLVMBuildGlobalStringPtr(builder_, param.name.c_str(), ".str"),
                        typeDescriptor(param.type ? param.type
                                                  : types_.typeInfoType()),
                        LLVMConstInt(i64Ty, 0, 1),
                        LLVMConstInt(i32Ty, 0, 0),
                        LLVMConstInt(i32Ty, 0, 0),
                        LLVMConstInt(i64Ty, 0, 0),
                        LLVMConstNull(ptrTy),
                        LLVMConstInt(i64Ty, static_cast<uint64_t>(offset), 1),
                    };
                    return LLVMConstStructInContext(context_, parts, 9, 0);
                };

                std::vector<LLVMValueRef> declaredRecords;
                for (const StructParamInfo& param : decl->declaredParams) {
                    // A parameter without a default keeps offset -1, which is
                    // how the formatter knows it must always be shown.
                    int64_t offset = param.hasValue ? valueOffset(param) : -1;
                    declaredRecords.push_back(recordFor(param, offset));
                }
                std::vector<LLVMValueRef> specifiedRecords;
                for (const StructParamInfo& param : decl->specifiedParams) {
                    int64_t offset = valueOffset(param);
                    specifiedRecords.push_back(recordFor(param, offset));
                }

                auto tableFor = [&](std::vector<LLVMValueRef>& records,
                                    const char* name) -> std::pair<LLVMValueRef, LLVMValueRef> {
                    if (records.empty()) return {LLVMConstInt(i64Ty, 0, 0),
                                                 LLVMConstNull(ptrTy)};
                    LLVMTypeRef arrayTy = LLVMArrayType2(
                        recordTy, static_cast<uint64_t>(records.size()));
                    LLVMValueRef table =
                        LLVMAddGlobal(module_, arrayTy, name);
                    LLVMSetLinkage(table, LLVMInternalLinkage);
                    LLVMSetInitializer(table, LLVMConstArray(
                        recordTy, records.data(), static_cast<unsigned>(records.size())));
                    LLVMSetAlignment(table, 8);
                    return {LLVMConstInt(i64Ty, static_cast<uint64_t>(records.size()), 0),
                            table};
                };
                auto declaredTable = tableFor(declaredRecords, ".type_parameters");
                auto specifiedTable = tableFor(specifiedRecords, ".type_specified_parameters");
                parametersCount = declaredTable.first;
                parametersData = declaredTable.second;
                specifiedCount = specifiedTable.first;
                specifiedData = specifiedTable.second;
            }

            // constant_storage: body constants first, then the parameter values
            // whose offsets the records above point at.
            int64_t paramBase = (constantBytes + 7) / 8 * 8;
            int64_t storageBytes =
                paramBase + static_cast<int64_t>(storageChunks.size()) * 8;
            if (storageBytes > 0) {
                LLVMTypeRef blobTy =
                    LLVMArrayType2(i8Ty, static_cast<uint64_t>(storageBytes));
                LLVMValueRef blob =
                    LLVMAddGlobal(module_, blobTy, ".type_constant_storage");
                LLVMSetLinkage(blob, LLVMInternalLinkage);
                LLVMSetInitializer(blob, LLVMConstNull(blobTy));
                LLVMSetAlignment(blob, 8);
                for (size_t w = 0; w < storageChunks.size(); ++w) {
                    LLVMValueRef store =
                        LLVMBuildStore(builder_, storageChunks[w],
                                       bytePtr(blob, paramBase +
                                                         static_cast<int64_t>(w) * 8));
                    LLVMSetAlignment(store, 8);
                }
                for (auto& slot : constantSlots) {
                    LLVMValueRef value = slot.value;
                    if (!value) {
                        auto global = globals_.find(slot.source);
                        if (global == globals_.end()) continue;
                        value = LLVMBuildLoad2(builder_, llvmType(slot.type),
                                               global->second, "");
                    }
                    LLVMValueRef place = bytePtr(blob, slot.offset);
                    LLVMValueRef store = LLVMBuildStore(builder_, value, place);
                    LLVMSetAlignment(store, static_cast<unsigned>(
                                                std::max<int64_t>(1, alignOfType(slot.type))));
                }
                storageCount = LLVMConstInt(i64Ty, static_cast<uint64_t>(storageBytes), 0);
                storageData = blob;
            }
            LLVMBuildStore(builder_, parametersCount, bytePtr(descriptor, 32));
            LLVMBuildStore(builder_, parametersData, bytePtr(descriptor, 40));
            LLVMBuildStore(builder_, specifiedCount, bytePtr(descriptor, 48));
            LLVMBuildStore(builder_, specifiedData, bytePtr(descriptor, 56));
            LLVMBuildStore(builder_,
                           LLVMConstInt(i64Ty, static_cast<uint64_t>(memberCount), 0),
                           bytePtr(descriptor, 64));
            LLVMBuildStore(builder_, tablePtr, bytePtr(descriptor, 72));
            LLVMBuildStore(builder_, LLVMConstNull(ptrTy), bytePtr(descriptor, 80));
            LLVMBuildStore(builder_, LLVMConstNull(ptrTy), bytePtr(descriptor, 88));
            LLVMBuildStore(builder_, LLVMConstInt(i32Ty, 0, 0), bytePtr(descriptor, 96));
            LLVMBuildStore(builder_, LLVMConstInt(i32Ty, 0, 0), bytePtr(descriptor, 100));
            LLVMBuildStore(builder_, LLVMConstInt(i32Ty, 0, 0), bytePtr(descriptor, 104));
            LLVMBuildStore(builder_,
                           LLVMConstInt(i32Ty, static_cast<uint64_t>(alignOfType(type)), 0),
                           bytePtr(descriptor, 108));
            // A polymorphic instance points at the generic struct's descriptor,
            // which carries the declared parameter defaults.
            LLVMValueRef sourcePtr = LLVMConstNull(ptrTy);
            if (decl && decl->polySource && decl->polySource != decl &&
                decl->polySource->type) {
                sourcePtr = typeDescriptor(decl->polySource->type);
            }
            LLVMBuildStore(builder_, sourcePtr, bytePtr(descriptor, 112));
            LLVMBuildStore(builder_, LLVMConstNull(ptrTy), bytePtr(descriptor, 120));
            LLVMBuildStore(builder_, storageCount, bytePtr(descriptor, 128));
            LLVMBuildStore(builder_, storageData, bytePtr(descriptor, 136));
            LLVMBuildStore(builder_, LLVMConstInt(i64Ty, 0, 0), bytePtr(descriptor, 144));
            LLVMBuildStore(builder_, LLVMConstNull(ptrTy), bytePtr(descriptor, 152));
            break;
        }
        default:
            break;
        }

        // Type_Info_Enum { info, name, internal_type, names, values, flags }.
        if (type->kind == TypeKind::Enum && type->enumDecl) {
            std::vector<std::string> enumNames;
            std::vector<int64_t> enumValues;
            for (auto& member : type->enumDecl->members) {
                enumNames.push_back(member.name);
                enumValues.push_back(member.value);
            }
            int64_t enumCount = static_cast<int64_t>(enumNames.size());

            LLVMBuildStore(builder_, LLVMConstInt(i64Ty, descriptorName.size(), 0),
                           bytePtr(descriptor, 16));
            LLVMBuildStore(builder_,
                           LLVMBuildGlobalStringPtr(builder_, descriptorName.c_str(), ".str"),
                           bytePtr(descriptor, 24));
            Type* underlying = type->enumDecl->underlyingType
                                   ? type->enumDecl->underlyingType
                                   : types_.intType(64, true);
            LLVMBuildStore(builder_, typeDescriptor(underlying), bytePtr(descriptor, 32));

            if (enumCount > 0) {
                // names: [] string { count, data }
                LLVMTypeRef nameTableTy =
                    LLVMArrayType2(i8Ty, static_cast<uint64_t>(16 * enumCount));
                std::string nameTableName =
                    ".type_info_enum_names." + std::to_string(stringCounter++);
                LLVMValueRef nameTable =
                    LLVMAddGlobal(module_, nameTableTy, nameTableName.c_str());
                LLVMSetLinkage(nameTable, LLVMInternalLinkage);
                LLVMSetInitializer(nameTable, LLVMConstNull(nameTableTy));
                LLVMSetAlignment(nameTable, 8);
                // values: [] s64 { count, data }
                LLVMTypeRef valueTableTy =
                    LLVMArrayType2(i8Ty, static_cast<uint64_t>(8 * enumCount));
                std::string valueTableName =
                    ".type_info_enum_values." + std::to_string(stringCounter++);
                LLVMValueRef valueTable =
                    LLVMAddGlobal(module_, valueTableTy, valueTableName.c_str());
                LLVMSetLinkage(valueTable, LLVMInternalLinkage);
                LLVMSetInitializer(valueTable, LLVMConstNull(valueTableTy));
                LLVMSetAlignment(valueTable, 8);

                for (int64_t m = 0; m < enumCount; ++m) {
                    LLVMValueRef nameSlot = bytePtr(nameTable, m * 16);
                    LLVMBuildStore(builder_, LLVMConstInt(i64Ty, enumNames[m].size(), 0),
                                   bytePtr(nameSlot, 0));
                    LLVMBuildStore(builder_,
                                   LLVMBuildGlobalStringPtr(builder_, enumNames[m].c_str(), ".str"),
                                   bytePtr(nameSlot, 8));
                    LLVMBuildStore(builder_,
                                   LLVMConstInt(i64Ty, static_cast<uint64_t>(enumValues[m]), 1),
                                   bytePtr(valueTable, m * 8));
                }

                LLVMBuildStore(builder_, LLVMConstInt(i64Ty, static_cast<uint64_t>(enumCount), 0),
                               bytePtr(descriptor, 40));
                LLVMBuildStore(builder_, LLVMBuildPointerCast(builder_, nameTable, ptrTy, ""),
                               bytePtr(descriptor, 48));
                LLVMBuildStore(builder_, LLVMConstInt(i64Ty, static_cast<uint64_t>(enumCount), 0),
                               bytePtr(descriptor, 56));
                LLVMBuildStore(builder_, LLVMBuildPointerCast(builder_, valueTable, ptrTy, ""),
                               bytePtr(descriptor, 64));
            } else {
                LLVMBuildStore(builder_, LLVMConstInt(i64Ty, 0, 0), bytePtr(descriptor, 40));
                LLVMBuildStore(builder_, LLVMConstNull(ptrTy), bytePtr(descriptor, 48));
                LLVMBuildStore(builder_, LLVMConstInt(i64Ty, 0, 0), bytePtr(descriptor, 56));
                LLVMBuildStore(builder_, LLVMConstNull(ptrTy), bytePtr(descriptor, 64));
            }
            // status_flags: 0 (complete); enum_type_flags: FLAGS or COMPLETE.
            LLVMBuildStore(builder_, LLVMConstInt(i16Ty, 0, 0), bytePtr(descriptor, 72));
            uint64_t typeFlags = type->enumDecl->isFlags ? 1 : 2;
            LLVMBuildStore(builder_, LLVMConstInt(i16Ty, typeFlags, 0), bytePtr(descriptor, 74));
        }
    }
    emittedDescriptors_ = pendingDescriptors_.size();
}

// Appends the descriptors that bodies built after "__dai_globals_init" asked
// for. Their storage is only ever written by that initializer, so the new
// stores are appended to it.
void Codegen::flushTypeInfoDescriptors() {
    if (pendingDescriptors_.size() <= emittedDescriptors_) return;
    if (!globalsWrapper_) globalsWrapper_ = LLVMGetNamedFunction(module_, "__dai_globals_init");
    if (!globalsWrapper_ || LLVMCountBasicBlocks(globalsWrapper_) == 0) return;
    if (!descriptorChunk_) {
        descriptorChunk_ = startDescriptorChunk();
        if (!descriptorChunk_) return;
    }
    LLVMBasicBlockRef block = LLVMGetLastBasicBlock(descriptorChunk_);
    if (LLVMValueRef terminator = LLVMGetBasicBlockTerminator(block)) {
        LLVMInstructionEraseFromParent(terminator);
    }
    LLVMBuilderRef callerBuilder = builder_;
    builder_ = LLVMCreateBuilderInContext(context_);
    LLVMPositionBuilderAtEnd(builder_, block);
    emitTypeInfoDescriptors();
    LLVMBuildRetVoid(builder_);
    LLVMDisposeBuilder(builder_);
    builder_ = callerBuilder;
    // Descriptor stores are like the global initializers: a few huge tables can
    // make one function far more expensive than the rest of a shard.
    size_t count = 0;
    for (LLVMValueRef inst = LLVMGetFirstInstruction(block); inst;
         inst = LLVMGetNextInstruction(inst)) {
        ++count;
    }
    if (count >= 1200) descriptorChunk_ = nullptr;
}

// The private global holding a compile-time data block ("add_global_data").
LLVMValueRef Codegen::dataSegmentGlobal(int64_t block) {
    auto found = dataSegmentGlobals_.find(block);
    if (found != dataSegmentGlobals_.end()) return found->second;
    const auto& segments = compilerDataSegments();
    if (block < 0 || block >= static_cast<int64_t>(segments.size())) return nullptr;
    const CompilerDataSegmentInfo& segment = segments[static_cast<size_t>(block)];
    uint64_t count = segment.bytes.empty() ? 1 : segment.bytes.size();
    LLVMTypeRef arrayTy = LLVMArrayType2(LLVMInt8TypeInContext(context_), count);
    std::string name = ".dai_data_" + std::to_string(block);
    LLVMValueRef global = LLVMAddGlobal(module_, arrayTy, name.c_str());
    LLVMSetLinkage(global, LLVMInternalLinkage);
    if (segment.zeroed || segment.bytes.empty()) {
        LLVMSetInitializer(global, LLVMConstNull(arrayTy));
    } else {
        LLVMSetInitializer(global,
                           LLVMConstStringInContext(
                               context_, reinterpret_cast<const char*>(segment.bytes.data()),
                               static_cast<unsigned>(segment.bytes.size()),
                               /*DontNullTerminate=*/1));
    }
    if (segment.alignment > 0) LLVMSetAlignment(global, static_cast<unsigned>(segment.alignment));
    if (segment.readOnly) LLVMSetGlobalConstant(global, 1);
    dataSegmentGlobals_[block] = global;
    return global;
}

// "__runtime_info" is how the Compiler workspace reads a program's type table
// at run time. The table of descriptor addresses is a constant global; the
// Runtime_Info value itself is filled in by the globals initializer because its
// LLVM type may be an opaque byte blob.
void Codegen::defineRuntimeInfo() {
    // Only modules that import the Compiler workspace declare the global; a
    // build without that import must not define a stray external symbol.
    LLVMValueRef info = LLVMGetNamedGlobal(module_, "__runtime_info");
    if (!info) return;
    LLVMTypeRef i8ptr = LLVMPointerTypeInContext(context_, 0);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    // The table lists the program's declared types in declaration order, so
    // tools see a stable order no matter which spelling was processed first.
    std::vector<LLVMValueRef> elements;
    std::unordered_set<LLVMValueRef> listed;
    auto addType = [&](Type* type) {
        if (!type) return;
        LLVMValueRef descriptor = typeDescriptor(type);
        if (listed.insert(descriptor).second) elements.push_back(descriptor);
    };
    for (auto& decl : program_.structs) {
        if (!decl || decl->isPolyTemplate || !decl->isResolved) continue;
        addType(decl->type);
    }
    for (auto& decl : program_.enums) {
        if (!decl || !decl->isResolved) continue;
        addType(decl->type);
    }
    // Fill the descriptors these requests added, then append the remaining
    // (derived) descriptors in discovery order.
    flushTypeInfoDescriptors();
    for (auto& entry : pendingDescriptors_) {
        if (listed.insert(entry.first).second) elements.push_back(entry.first);
    }
    size_t count = elements.size();
    LLVMTypeRef tableTy =
        LLVMArrayType2(i8ptr, static_cast<uint64_t>(count == 0 ? 1 : count));
    LLVMValueRef table = LLVMAddGlobal(module_, tableTy, ".dai_runtime_type_table");
    LLVMSetLinkage(table, LLVMInternalLinkage);
    LLVMSetInitializer(table, LLVMConstArray2(i8ptr, elements.data(),
                                             static_cast<unsigned>(elements.size())));
    LLVMSetAlignment(table, 8);

    LLVMSetInitializer(info, LLVMConstNull(LLVMGlobalGetValueType(info)));
    LLVMSetLinkage(info, LLVMExternalLinkage);
    LLVMSetAlignment(info, 8);

    // Program data registered at compile time: one global per block plus a
    // Global_Data_Info that lists them. The program's ordinary globals are part
    // of the same list: they are roots for memory scanners (the leak report
    // marks what a global points at as reachable).
    const auto& dataSegments = compilerDataSegments();
    std::vector<LLVMValueRef> segmentGlobals;
    std::vector<int64_t> segmentCounts;
    std::vector<int64_t> segmentTags;
    LLVMValueRef segmentArray = nullptr;
    LLVMValueRef dataInfo = nullptr;
    for (size_t i = 0; i < dataSegments.size(); ++i) {
        segmentGlobals.push_back(dataSegmentGlobal(static_cast<int64_t>(i)));
        segmentCounts.push_back(dataSegments[i].count);
        segmentTags.push_back(dataSegments[i].tag);
    }
    LLVMTargetDataRef targetData = LLVMGetModuleDataLayout(module_);
    for (auto& var : program_.globals) {
        if (!var || var->isExtern) continue;
        if (var->name == "context") continue; // thread-local, not program data
        auto found = globals_.find(var.get());
        if (found == globals_.end() || !found->second) continue;
        int64_t size = static_cast<int64_t>(
            LLVMABISizeOfType(targetData, LLVMGlobalGetValueType(found->second)));
        if (size <= 0) continue;
        segmentGlobals.push_back(found->second);
        segmentCounts.push_back(size);
        // BSS for a global the initializer leaves zeroed; DATA otherwise.
        segmentTags.push_back(var->init ? 1 : 0);
    }
    if (!segmentGlobals.empty()) {
        LLVMTypeRef entryArrayTy = LLVMArrayType2(
            LLVMInt8TypeInContext(context_), 24 * segmentGlobals.size());
        segmentArray = LLVMAddGlobal(module_, entryArrayTy, ".dai_global_data_segments");
        LLVMSetLinkage(segmentArray, LLVMInternalLinkage);
        LLVMSetInitializer(segmentArray, LLVMConstNull(entryArrayTy));
        LLVMSetAlignment(segmentArray, 8);
        LLVMTypeRef dataInfoTy = LLVMArrayType2(LLVMInt8TypeInContext(context_), 24);
        dataInfo = LLVMAddGlobal(module_, dataInfoTy, ".dai_global_data_info");
        LLVMSetLinkage(dataInfo, LLVMInternalLinkage);
        LLVMSetInitializer(dataInfo, LLVMConstNull(dataInfoTy));
        LLVMSetAlignment(dataInfo, 8);
    }

    // type_table = { data, count }, global_data_info = pointer (or null).
    if (!globalsWrapper_) globalsWrapper_ = LLVMGetNamedFunction(module_, "__dai_globals_init");
    if (!globalsWrapper_ || LLVMCountBasicBlocks(globalsWrapper_) == 0) return;
    if (!descriptorChunk_) {
        descriptorChunk_ = startDescriptorChunk();
        if (!descriptorChunk_) return;
    }
    LLVMBasicBlockRef block = LLVMGetLastBasicBlock(descriptorChunk_);
    if (LLVMValueRef terminator = LLVMGetBasicBlockTerminator(block)) {
        LLVMInstructionEraseFromParent(terminator);
    }
    LLVMBuilderRef callerBuilder = builder_;
    builder_ = LLVMCreateBuilderInContext(context_);
    LLVMPositionBuilderAtEnd(builder_, block);
    auto at = [&](LLVMValueRef base, int64_t offset) {
        LLVMValueRef index = LLVMConstInt(i64Ty, static_cast<uint64_t>(offset), 0);
        return LLVMBuildGEP2(builder_, LLVMInt8TypeInContext(context_), base, &index, 1, "");
    };
    LLVMBuildStore(builder_, LLVMConstInt(i64Ty, static_cast<uint64_t>(count), 0),
                   at(info, 0));
    LLVMBuildStore(builder_, LLVMBuildPtrToInt(builder_, table, i64Ty, ""), at(info, 8));
    if (segmentArray && dataInfo) {
        for (size_t i = 0; i < segmentGlobals.size(); ++i) {
            LLVMValueRef entry = at(segmentArray, static_cast<int64_t>(i) * 24);
            LLVMBuildStore(builder_,
                           LLVMConstInt(i64Ty,
                                        static_cast<uint64_t>(segmentTags[i]), 0),
                           at(entry, 0));
            LLVMBuildStore(builder_,
                           LLVMConstInt(i64Ty,
                                        static_cast<uint64_t>(segmentCounts[i]), 0),
                           at(entry, 8));
            LLVMBuildStore(builder_, LLVMConstBitCast(segmentGlobals[i], i8ptr),
                           at(entry, 16));
        }
        LLVMBuildStore(builder_, LLVMConstInt(i64Ty, 1, 0), at(dataInfo, 0));
        LLVMBuildStore(builder_,
                       LLVMConstInt(i64Ty,
                                    static_cast<uint64_t>(segmentGlobals.size()), 0),
                       at(dataInfo, 8));
        LLVMBuildStore(builder_, LLVMConstBitCast(segmentArray, i8ptr),
                       at(dataInfo, 16));
        LLVMBuildStore(builder_, LLVMBuildPtrToInt(builder_, dataInfo, i64Ty, ""),
                       at(info, 16));
    } else {
        LLVMBuildStore(builder_, LLVMConstNull(i64Ty), at(info, 16));
    }
    LLVMBuildRetVoid(builder_);
    LLVMDisposeBuilder(builder_);
    builder_ = callerBuilder;
}

LLVMValueRef Codegen::startDescriptorChunk() {
    if (!globalsWrapper_) return nullptr;
    LLVMTypeRef voidTy = LLVMVoidTypeInContext(context_);
    LLVMTypeRef initTy = LLVMFunctionType(voidTy, nullptr, 0, 0);
    LLVMAttributeRef optNone = LLVMCreateEnumAttribute(
        context_, LLVMGetEnumAttributeKindForName("optnone", 7), 0);
    LLVMAttributeRef noInline = LLVMCreateEnumAttribute(
        context_, LLVMGetEnumAttributeKindForName("noinline", 8), 0);
    std::string name = "__dai_globals_init.d" + std::to_string(descriptorChunkCount_++);
    LLVMValueRef chunk = LLVMAddFunction(module_, name.c_str(), initTy);
    LLVMAddAttributeAtIndex(chunk, LLVMAttributeFunctionIndex, optNone);
    LLVMAddAttributeAtIndex(chunk, LLVMAttributeFunctionIndex, noInline);
    LLVMAppendBasicBlockInContext(context_, chunk, "entry");

    // The initializer calls the chunk after the global ones, in creation order.
    LLVMBasicBlockRef block = LLVMGetLastBasicBlock(globalsWrapper_);
    if (LLVMValueRef terminator = LLVMGetBasicBlockTerminator(block)) {
        LLVMInstructionEraseFromParent(terminator);
    }
    LLVMBuilderRef callerBuilder = builder_;
    builder_ = LLVMCreateBuilderInContext(context_);
    LLVMPositionBuilderAtEnd(builder_, block);
    LLVMBuildCall2(builder_, initTy, chunk, nullptr, 0, "");
    LLVMBuildRetVoid(builder_);
    LLVMDisposeBuilder(builder_);
    builder_ = callerBuilder;
    return chunk;
}

LLVMValueRef Codegen::truthy(LLVMValueRef value, Type* type) {
    if (!value || !type) return LLVMConstInt(LLVMInt1TypeInContext(context_), 0, 0);
    LLVMTypeRef i1 = LLVMInt1TypeInContext(context_);
    switch (type->kind) {
    case TypeKind::Bool:
        return LLVMBuildTrunc(builder_, value, i1, "tobool");
    case TypeKind::Int:
    case TypeKind::Enum: {
        LLVMValueRef zero = LLVMConstNull(llvmType(type));
        return LLVMBuildICmp(builder_, LLVMIntNE, value, zero, "tobool");
    }
    case TypeKind::Float: {
        LLVMValueRef zero = LLVMConstReal(llvmType(type), 0.0);
        // NaN is true: an unordered "!=" is the IEEE-correct zero test.
        return LLVMBuildFCmp(builder_, LLVMRealUNE, value, zero, "tobool");
    }
    case TypeKind::Pointer:
    case TypeKind::Proc:
        return LLVMBuildICmp(builder_, LLVMIntNE, value,
                             LLVMConstPointerNull(llvmType(type)), "tobool");
    case TypeKind::String:
    case TypeKind::Slice:
    case TypeKind::DynArray: {
        LLVMValueRef count = LLVMBuildExtractValue(builder_, value, 0, "count");
        return LLVMBuildICmp(builder_, LLVMIntSGT, count,
                             LLVMConstInt(LLVMInt64TypeInContext(context_), 0, 0),
                             "tobool");
    }
    default:
        return LLVMConstInt(i1, 1, 0);
    }
}

LLVMValueRef Codegen::convert(LLVMValueRef value, Type* from, Type* to) {
    if (!value || !from || !to || from == to) return value;
    if (from->kind == TypeKind::Void || to->kind == TypeKind::Void) return value;
    if (to->kind == TypeKind::Any) return boxAny(value, from);
    // A Type value is its descriptor's address; a "*Type_Info" slot holds the
    // same address as a pointer ("collect_infos(..Type)" stores them).
    if (from->kind == TypeKind::TypeInfo && to->kind == TypeKind::Pointer) {
        return LLVMBuildIntToPtr(builder_, value, llvmType(to), "type.as_pointer");
    }
    if (from->kind == TypeKind::Pointer && to->kind == TypeKind::TypeInfo) {
        return LLVMBuildPtrToInt(builder_, value, llvmType(to), "pointer.as_type");
    }

    // "cast,no_check" reinterprets the bits; aggregates (a small struct or
    // array) and scalars of the same size round-trip through a stack slot.
    {
        bool fromAggregate = from->kind == TypeKind::Struct || from->kind == TypeKind::Array;
        bool toAggregate = to->kind == TypeKind::Struct || to->kind == TypeKind::Array;
        bool fromScalar = from->kind == TypeKind::Int || from->kind == TypeKind::Float ||
                          from->kind == TypeKind::Pointer;
        bool toScalar = to->kind == TypeKind::Int || to->kind == TypeKind::Float ||
                        to->kind == TypeKind::Pointer;
        int64_t fromSize = sizeOfType(from);
        int64_t toSize = sizeOfType(to);
        if (fromAggregate && toScalar && fromSize >= toSize && toSize > 0) {
            // Read the first bytes of the aggregate as the scalar.
            LLVMTypeRef toTy = llvmType(to);
            LLVMValueRef slot = entryAlloca(llvmType(from), ".cast.bits");
            LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(from)));
            LLVMBuildStore(builder_, value, slot);
            return LLVMBuildLoad2(
                builder_, toTy,
                LLVMBuildBitCast(builder_, slot, LLVMPointerType(toTy, 0), ""), "");
        }
        if (fromScalar && toAggregate && toSize >= fromSize && fromSize > 0) {
            // Place the scalar in an aggregate-sized slot zeroed first.
            LLVMTypeRef fromTy = llvmType(from);
            LLVMTypeRef toTy = llvmType(to);
            LLVMValueRef slot = entryAlloca(toTy, ".cast.bits");
            LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(to)));
            LLVMBuildStore(builder_, LLVMConstNull(toTy), slot);
            LLVMBuildStore(builder_, value,
                           LLVMBuildBitCast(builder_, slot, LLVMPointerType(fromTy, 0), ""));
            return LLVMBuildLoad2(builder_, toTy, slot, "");
        }
    }

    // A descriptor view ("Type_Info_Value" and friends) viewed as "*Type_Info"
    // is the address of the descriptor value itself.
    if (from->kind == TypeKind::Struct && from->structDecl &&
        from->structDecl->name.rfind("Type_Info", 0) == 0 &&
        to->kind == TypeKind::Pointer && to->elem &&
        to->elem->kind == TypeKind::TypeInfo) {
        LLVMValueRef slot = entryAlloca(llvmType(from), ".type_info_view");
        LLVMBuildStore(builder_, value, slot);
        return slot;
    }

    // A string viewed as "*u8" is its data pointer.
    if (from->kind == TypeKind::String && to->kind == TypeKind::Pointer && to->elem &&
        to->elem->kind == TypeKind::Int && to->elem->bits == 8 && !to->elem->isSigned) {
        return LLVMBuildExtractValue(builder_, value, 1, "cstr");
    }

    if (to->kind == TypeKind::Bool) {
        if (from->kind == TypeKind::Bool) return value;
        LLVMValueRef bit = truthy(value, from);
        return LLVMBuildZExt(builder_, bit, LLVMInt8TypeInContext(context_), "");
    }
    if (to->kind == TypeKind::Enum) {
        Type* underlying = (to->enumDecl && to->enumDecl->underlyingType)
                               ? to->enumDecl->underlyingType
                               : types_.intType(32, true);
        return convert(value, from, underlying);
    }
    if (from->kind == TypeKind::Enum) {
        Type* underlying = (from->enumDecl && from->enumDecl->underlyingType)
                               ? from->enumDecl->underlyingType
                               : types_.intType(32, true);
        return convert(value, underlying, to);
    }
    // Procedure values and pointers are the same machine address.
    if (from->kind == TypeKind::Proc && to->kind == TypeKind::Pointer) return value;
    // Booleans are eight-bit integers for conversion purposes.
    auto intBits = [](Type* t) -> int {
        if (!t) return 0;
        if (t->kind == TypeKind::Bool) return 8;
        if (t->kind == TypeKind::Int) return t->bits;
        return 0;
    };
    if (from->kind == TypeKind::Bool && isFloat(to)) {
        LLVMValueRef widened =
            LLVMBuildZExt(builder_, value, LLVMInt32TypeInContext(context_), "");
        return LLVMBuildUIToFP(builder_, widened, llvmType(to), "");
    }
    if ((from->kind == TypeKind::Pointer || from->kind == TypeKind::Proc) &&
        isInteger(to)) {
        return LLVMBuildPtrToInt(builder_, value, llvmType(to), "");
    }
    if ((isInteger(from) || from->kind == TypeKind::TypeInfo) &&
        (to->kind == TypeKind::Pointer || to->kind == TypeKind::Proc)) {
        return LLVMBuildIntToPtr(builder_, value, llvmType(to), "");
    }
    if ((from->kind == TypeKind::Pointer || from->kind == TypeKind::Proc) &&
        to->kind == TypeKind::TypeInfo) {
        // The descriptor address behind a Type_Info value.
        return LLVMBuildPtrToInt(builder_, value, llvmType(to), "");
    }

    if (intBits(from) > 0 && intBits(to) > 0) {
        if (intBits(from) == intBits(to)) return value;
        if (intBits(from) > intBits(to)) {
            return LLVMBuildTrunc(builder_, value, llvmType(to), "");
        }
        bool fromSigned = from->kind == TypeKind::Int && from->isSigned;
        return fromSigned ? LLVMBuildSExt(builder_, value, llvmType(to), "")
                          : LLVMBuildZExt(builder_, value, llvmType(to), "");
    }
    if (isInteger(from) && isFloat(to)) {
        return from->isSigned ? LLVMBuildSIToFP(builder_, value, llvmType(to), "")
                              : LLVMBuildUIToFP(builder_, value, llvmType(to), "");
    }
    if (isFloat(from) && isInteger(to)) {
        return to->isSigned ? LLVMBuildFPToSI(builder_, value, llvmType(to), "")
                            : LLVMBuildFPToUI(builder_, value, llvmType(to), "");
    }
    if (isFloat(from) && isFloat(to)) {
        if (from->bits == 32 && to->bits == 64) {
            return LLVMBuildFPExt(builder_, value, llvmType(to), "");
        }
        if (from->bits == 64 && to->bits == 32) {
            return LLVMBuildFPTrunc(builder_, value, llvmType(to), "");
        }
        return value;
    }
    // Addressable storage for an array value viewed through a slice or string.
    // Constant data (bitmap fonts, tables, and array literals such as
    // `.["a", "b"]` whose view outlives the function) lives in a private global.
    // The stack slot it used to use died with the function that made the view,
    // and putting big data in the one-shot global initializer overflowed the
    // main thread's stack. The global is mutable, so a write through the view
    // still only changes this private copy.
    auto viewStorage = [&](LLVMValueRef arrayValue, Type* arrayType,
                           const char* label) -> LLVMValueRef {
        LLVMTypeRef arrayTy = llvmType(arrayType);
        if (LLVMIsConstant(arrayValue)) {
            std::string name = std::string(label) + ".data";
            LLVMValueRef global = LLVMAddGlobal(module_, arrayTy, name.c_str());
            LLVMSetLinkage(global, LLVMPrivateLinkage);
            LLVMSetInitializer(global, arrayValue);
            LLVMSetAlignment(global, static_cast<unsigned>(alignOfType(arrayType)));
            return global;
        }
        LLVMValueRef slot = entryAlloca(arrayTy, label);
        LLVMBuildStore(builder_, arrayValue, slot);
        return slot;
    };
    if (from->kind == TypeKind::Array && to->kind == TypeKind::Slice &&
        from->elem == to->elem) {
        // A fixed array becomes a view over its (addressable) storage.
        LLVMValueRef slot = viewStorage(value, from, ".arr2slice");
        LLVMValueRef result = LLVMGetUndef(llvmType(to));
        result = LLVMBuildInsertValue(
            builder_, result,
            LLVMConstInt(LLVMInt64TypeInContext(context_),
                         static_cast<uint64_t>(from->count), 0),
            0, "");
        result = LLVMBuildInsertValue(builder_, result, slot, 1, "");
        return result;
    }
    if (from->kind == TypeKind::Array && to->kind == TypeKind::String && from->elem &&
        from->elem->kind == TypeKind::Int && from->elem->bits == 8) {
        // "[60] u8" viewed as a string over the array's bytes.
        LLVMValueRef slot = viewStorage(value, from, ".arr2str");
        LLVMValueRef result = LLVMGetUndef(llvmType(to));
        result = LLVMBuildInsertValue(
            builder_, result,
            LLVMConstInt(LLVMInt64TypeInContext(context_),
                         static_cast<uint64_t>(from->count), 0),
            0, "");
        result = LLVMBuildInsertValue(builder_, result, slot, 1, "");
        return result;
    }
    if (from->kind == TypeKind::DynArray &&
        (to->kind == TypeKind::Slice || to->kind == TypeKind::String)) {
        LLVMValueRef result = LLVMGetUndef(llvmType(to));
        LLVMValueRef count = LLVMBuildExtractValue(builder_, value, 0, "count");
        LLVMValueRef data = LLVMBuildExtractValue(builder_, value, 1, "data");
        result = LLVMBuildInsertValue(builder_, result, count, 0, "");
        result = LLVMBuildInsertValue(builder_, result, data, 1, "");
        return result;
    }
    if (from->kind == TypeKind::Pointer && to->kind == TypeKind::Pointer &&
        from->elem && to->elem && from->elem != to->elem) {
        // A "using #as" field makes the embedded struct and its container
        // interchangeable through pointers; the address shifts by the offset.
        auto asOffset = [](Type* container, Type* embedded) -> int64_t {
            if (!container || container->kind != TypeKind::Struct ||
                !container->structDecl || !embedded) {
                return -1;
            }
            for (auto& field : container->structDecl->fields) {
                if (!field.isAsUsing || !field.type) continue;
                Type* fieldType = field.type;
                bool same = fieldType == embedded;
                if (!same && fieldType->kind == TypeKind::Struct &&
                    embedded->kind == TypeKind::Struct && fieldType->structDecl &&
                    embedded->structDecl && fieldType->structDecl->polySource &&
                    fieldType->structDecl->polySource == embedded->structDecl->polySource) {
                    same = true;
                }
                if (same) return field.offset;
            }
            return -1;
        };
        int64_t shift = asOffset(from->elem, to->elem);
        if (shift < 0) {
            int64_t reverse = asOffset(to->elem, from->elem);
            shift = reverse < 0 ? 0 : -reverse;
        }
        if (shift != 0) {
            LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
            LLVMValueRef base = LLVMBuildBitCast(builder_, value, ptrTy, "");
            LLVMValueRef index = LLVMConstInt(LLVMInt64TypeInContext(context_),
                                              static_cast<uint64_t>(shift), 0);
            base = LLVMBuildGEP2(builder_, LLVMInt8TypeInContext(context_), base, &index, 1,
                                 ".asptr");
            LLVMTypeRef toTy = llvmType(to);
            return LLVMTypeOf(base) == toTy ? base : LLVMBuildBitCast(builder_, base, toTy, "");
        }
    }
    if (from->kind == TypeKind::Struct && from->structDecl) {
        // Extract a "using" field, which embeds another value in the struct.
        for (auto& field : from->structDecl->fields) {
            if (!field.isUsing || !field.type) continue;
            Type* fieldType = field.type;
            bool matches = fieldType == to;
            if (!matches && (fieldType->kind != TypeKind::Struct &&
                             !(isNumeric(fieldType) && isNumeric(to)))) {
                continue;
            }
            LLVMValueRef slot = entryAlloca(llvmType(from), ".usingval");
            LLVMBuildStore(builder_, value, slot);
            LLVMValueRef offset = LLVMConstInt(LLVMInt64TypeInContext(context_),
                                               static_cast<uint64_t>(field.offset), 0);
            LLVMValueRef addr =
                LLVMBuildGEP2(builder_, LLVMInt8TypeInContext(context_),
                              LLVMBuildBitCast(builder_, slot,
                                               LLVMPointerTypeInContext(context_, 0), ""),
                              &offset, 1, "usingfield");
            LLVMValueRef extracted = LLVMBuildLoad2(
                builder_, llvmType(fieldType),
                LLVMBuildBitCast(builder_, addr, LLVMPointerTypeInContext(context_, 0), ""),
                "");
            return convert(extracted, fieldType, to);
        }
    }
    return value;
}

// Wraps a value into the { tag, pointer } representation used by "Any".
// Scalars are normalized to 64-bit payloads so the dynamic printer only
// needs a small set of runtime entry points.
LLVMValueRef Codegen::boxAny(LLVMValueRef value, Type* from) {
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    Type* payload = from;
    if (isInteger(from)) {
        payload = types_.intType(64, from->isSigned);
        value = convert(value, from, payload);
    } else if (from->kind == TypeKind::Bool) {
        payload = types_.intType(64, true);
        value = LLVMBuildZExt(builder_, value, i64Ty, "");
    }
    LLVMValueRef memory = emitAllocatorCall(
        LLVMConstInt(i64Ty, static_cast<uint64_t>(sizeOfType(payload)), 0),
        LLVMConstInt(i64Ty, static_cast<uint64_t>(alignOfType(payload)), 0),
        LLVMConstPointerNull(ptrTy), LLVMConstInt(i64Ty, 0, 0));
    LLVMBuildStore(builder_, value, memory);
    LLVMValueRef result = LLVMGetUndef(llvmType(types_.anyType()));
    // Field 0 is the address of the value's type descriptor ("a.type").
    result = LLVMBuildInsertValue(builder_, result,
                                  LLVMConstPtrToInt(typeDescriptor(from), i64Ty), 0, "");
    result = LLVMBuildInsertValue(builder_, result, memory, 1, "");
    return result;
}

// Evaluates a call argument, materializing arrays passed to slice parameters.
LLVMValueRef Codegen::genParamArg(Param& param, Expr* arg) {
    if (param.isUsingByRef && arg) {
        // The callee works on the caller's object, so hand it the address.
        if (isAddressable(arg)) return genAddr(arg);
        LLVMValueRef slot = entryAlloca(llvmType(arg->type), ".usingarg");
        LLVMBuildStore(builder_, genExpr(arg), slot);
        return slot;
    }
    // An lvalue passed to an "Any" parameter is referenced, not copied, so a
    // reflective procedure can write through "any.value_pointer".
    if (arg && param.type && param.type->kind == TypeKind::Any && arg->type &&
        arg->type->kind != TypeKind::Any && isAddressable(arg)) {
        LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
        LLVMValueRef result = LLVMGetUndef(llvmType(types_.anyType()));
        result = LLVMBuildInsertValue(
            builder_, result, LLVMConstPtrToInt(typeDescriptor(arg->type), i64Ty), 0, "");
        result = LLVMBuildInsertValue(builder_, result, genAddr(arg), 1, "");
        return result;
    }
    if (arg && largeAggregate(param.type)) {
        return largeAggregateArgAddr(arg, param.type);
    }
    return genArgValue(arg, param.type);
}

// The address of a huge aggregate argument. The callee copies it into its own
// parameter slot, so an lvalue can be passed in place.
LLVMValueRef Codegen::largeAggregateArgAddr(Expr* arg, Type* type) {
    if (isAddressable(arg)) return genAddr(arg);
    LLVMValueRef slot = entryAlloca(llvmType(type), ".largearg");
    LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(type)));
    LLVMValueRef value = genExpr(arg);
    if (value) {
        value = convert(value, arg->type, type);
        LLVMBuildStore(builder_, value, slot);
    }
    return slot;
}

LLVMValueRef Codegen::genArgValue(Expr* arg, Type* paramType) {
    // A "void" parameter carries no value; keep any side effects of the
    // argument but pass the placeholder i8 the signature declares.
    if (paramType && paramType->kind == TypeKind::Void) {
        if (arg) genExpr(arg);
        return LLVMConstInt(LLVMInt8TypeInContext(context_), 0, 0);
    }
    // A type argument ("splat(Vector(u8, 16), 0)") feeds a "Type" parameter:
    // it is the type's runtime descriptor, even if the expression was typed as
    // a name string during overload resolution.
    if (paramType && paramType->kind == TypeKind::TypeInfo) {
        Type* named = nullptr;
        if (auto* id = dynamic_cast<IdentExpr*>(arg)) {
            if (id->isType) named = id->typeValue;
        } else if (auto* call = dynamic_cast<CallExpr*>(arg)) {
            if (call->builtin == "type_value") {
                if (auto* id = dynamic_cast<IdentExpr*>(call->callee.get())) {
                    if (id->isType) named = id->typeValue;
                } else if (auto* member = dynamic_cast<MemberExpr*>(call->callee.get())) {
                    // "Pg.Nullable(s32)" names a module-qualified template.
                    if (member->isType) named = member->typeValue;
                    else if (member->reflectionType) named = member->reflectionType;
                }
            }
        } else if (auto* member = dynamic_cast<MemberExpr*>(arg)) {
            // "A0.T": a type parameter read from an instantiated struct's type
            // value ("extract_path(request, p, A0.NAME, A0.T)").
            if (member->isType) named = member->typeValue;
            else if (member->reflectionType) named = member->reflectionType;
        } else if (auto* toe = dynamic_cast<TypeOfExpr*>(arg)) {
            // "Pg.Nullable(s32)": a type expression checked as a name string
            // during overload resolution still stands for its descriptor.
            named = toe->resolvedType;
        }
        if (named) {
            return LLVMConstPtrToInt(typeDescriptor(named), llvmType(paramType));
        }
    }
    // Strings may be passed to "*u8" C parameters; use the data pointer.
    if (paramType && paramType->kind == TypeKind::Pointer && paramType->elem &&
        paramType->elem->kind == TypeKind::Int && paramType->elem->bits == 8 &&
        !paramType->elem->isSigned && arg->type &&
        arg->type->kind == TypeKind::String) {
        LLVMValueRef str = genExpr(arg);
        return LLVMBuildExtractValue(builder_, str, 1, "cstr");
    }
    if (arg->type && paramType && arg->type->kind == TypeKind::Array &&
        paramType->kind == TypeKind::Slice && arg->type->elem == paramType->elem) {
        LLVMValueRef data = nullptr;
        if (isAddressable(arg)) {
            data = genAddr(arg);
        } else {
            LLVMValueRef slot = entryAlloca(llvmType(arg->type), ".arrarg");
            LLVMBuildStore(builder_, genExpr(arg), slot);
            data = slot;
        }
        LLVMValueRef result = LLVMGetUndef(llvmType(paramType));
        result = LLVMBuildInsertValue(
            builder_, result,
            LLVMConstInt(LLVMInt64TypeInContext(context_),
                         static_cast<uint64_t>(arg->type->count), 0),
            0, "");
        result = LLVMBuildInsertValue(builder_, result, data, 1, "");
        return result;
    }
    // An array passed to a pointer parameter decays to its first element.
    if (arg->type && paramType && arg->type->kind == TypeKind::Array &&
        paramType->kind == TypeKind::Pointer && arg->type->elem == paramType->elem) {
        if (isAddressable(arg)) return genAddr(arg);
        LLVMValueRef slot = entryAlloca(llvmType(arg->type), ".arrdecay");
        LLVMBuildStore(builder_, genExpr(arg), slot);
        return slot;
    }
    // A struct or array value passed to a "*void" parameter keeps its address:
    // materialize the value and hand over the temporary's address.
    if (arg->type && paramType && paramType->kind == TypeKind::Pointer && paramType->elem &&
        paramType->elem->kind == TypeKind::Void &&
        (arg->type->kind == TypeKind::Struct || arg->type->kind == TypeKind::Array)) {
        LLVMValueRef slot = entryAlloca(llvmType(arg->type), ".voidarg");
        LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(arg->type)));
        LLVMBuildStore(builder_, genExpr(arg), slot);
        return slot;
    }
    // The same struct declared in two scopes ("Options" per module) gives two
    // LLVM types; a value of one passes to the other through memory.
    if (arg->type && paramType && arg->type != paramType &&
        (arg->type->kind == TypeKind::Struct || arg->type->kind == TypeKind::Array) &&
        paramType->kind == arg->type->kind) {
        LLVMTypeRef fromTy = llvmType(arg->type);
        LLVMTypeRef toTy = llvmType(paramType);
        if (fromTy != toTy &&
            LLVMABISizeOfType(LLVMGetModuleDataLayout(module_), fromTy) ==
                LLVMABISizeOfType(LLVMGetModuleDataLayout(module_), toTy)) {
            LLVMValueRef slot = entryAlloca(fromTy, ".reinterpret");
            LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(arg->type)));
            LLVMBuildStore(builder_, genExpr(arg), slot);
            return LLVMBuildLoad2(builder_, toTy, slot, "");
        }
    }
    // A "Type" parameter receives the runtime type value (descriptor address).
    LLVMValueRef value = convert(genExpr(arg), arg->type, paramType);
    // The same struct reached through two type objects (a per-file copy of the
    // declaration) has two LLVM types with the same layout; pass the value
    // through memory as the parameter's type. The argument's static type can
    // also be missing on a cloned expression, so compare the emitted value.
    if (value && paramType) {
        LLVMTypeRef wantTy = llvmType(paramType);
        LLVMTypeRef haveTy = LLVMTypeOf(value);
        if (wantTy != haveTy && haveTy != LLVMVoidTypeInContext(context_) &&
            LLVMABISizeOfType(LLVMGetModuleDataLayout(module_), wantTy) ==
                LLVMABISizeOfType(LLVMGetModuleDataLayout(module_), haveTy)) {
            LLVMValueRef slot = entryAlloca(haveTy, ".argcoerce");
            LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(paramType)));
            LLVMBuildStore(builder_, value, slot);
            return LLVMBuildLoad2(builder_, wantTy, slot, "");
        }
    }
    return value;
}

// ---------------------------------------------------------------------------
// Globals and functions
// ---------------------------------------------------------------------------

void Codegen::declareGlobal(VarDecl* var) {
    LLVMTypeRef ty = llvmType(var->type);
    const std::string& symbol = var->externSymbol.empty() ? var->name : var->externSymbol;
    LLVMValueRef global = LLVMAddGlobal(module_, ty, symbol.c_str());
    // Jai's implicit context is independent in each thread.
    if (var->name == "context") LLVMSetThreadLocal(global, true);
    if (var->isExtern) {
        // The definition lives in another library; only a declaration is
        // emitted so references bind to that symbol.
        globals_[var] = global;
        return;
    }
    LLVMSetInitializer(global, LLVMConstNull(ty));
    LLVMSetAlignment(global, static_cast<unsigned>(
                                 var->explicitAlign > 0 ? var->explicitAlign
                                                        : alignOfType(var->type)));
    globals_[var] = global;
}

void Codegen::declareFunctions() {
    // Foreign declarations use the C symbol name directly, so they are created
    // first: a Dai procedure may share a name with them (for example a
    // "TraceLog" wrapper around "#foreign raylib "TraceLog""), and the two must
    // remain distinct LLVM functions with different signatures.
    std::unordered_set<std::string> foreignSymbols;
    for (auto& proc : program_.procs) {
        if (!proc->isForeign) continue;
        if (proc->isPolyTemplate || (needsCompileTimeInstance(proc.get()) && !proc->isPolyInstance)) continue;
        if (proc->ownerStruct && proc->ownerStruct->isPolyTemplate && !proc->isPolyInstance) continue;
        // "collect_infos(..types)" only exists at compile time.
        if (takesVariadicTypes(proc.get())) continue;
        std::string symbol = proc->foreignName.empty() ? proc->name : proc->foreignName;
        LLVMValueRef fn = LLVMGetNamedFunction(module_, symbol.c_str());
        if (!fn) {
            fn = LLVMAddFunction(module_, symbol.c_str(), llvmForeignFnType(proc.get()));
            applyCAbiAttrs(fn, proc.get());
        }
        procFunctions_[proc.get()] = fn;
        foreignSymbols.insert(symbol);
        ForeignLibrary library = resolveProcLibrary(program_, proc.get());
        foreignFns_.push_back({fn, library.path, symbol, library.noDll});
    }

    // Overloads that share a name are distinguished by a numeric suffix; a
    // procedure that also exists as a "#foreign" symbol keeps its suffix too.
    std::unordered_map<std::string, int> totals;
    for (auto& proc : program_.procs) {
        if (proc->isPolyTemplate || (needsCompileTimeInstance(proc.get()) && !proc->isPolyInstance)) continue;
        if (proc->ownerStruct && proc->ownerStruct->isPolyTemplate && !proc->isPolyInstance) continue;
        // "collect_infos(..types)" only exists at compile time.
        if (takesVariadicTypes(proc.get())) continue;
        if (proc->isForeign) continue;
        totals[proc->name]++;
    }

    // A module imported through more than one path contributes the same
    // declaration twice; both copies must share one LLVM function. The result
    // types are part of the identity ("parse(..string) -> A" is not
    // "parse(..string) -> B"), and a procedure local to a function body is
    // private to it.
    auto signatureKey = [](ProcDecl* p) {
        // The owner struct is part of the identity: two structs in one file may
        // declare member procedures with the same name and signature
        // ("Echo.Unary_call" and "Immediate.Unary_call"), and each has its own
        // body.
        std::string key = p->file + "|";
        if (p->ownerStruct) key += p->ownerStruct->name + ".";
        key += p->name + "(";
        for (auto& param : p->params) {
            key += param.type ? typeName(param.type) : "?";
            if (param.isVariadic) key += "..";
            key += ",";
        }
        key += ")->" + std::to_string(p->returns.size()) + "[";
        for (auto& result : p->returns) {
            key += result.type ? typeName(result.type) : "?";
            key += ",";
        }
        key += "]";
        if (!p->isGlobal) {
            key += "@" + std::to_string(p->loc.line) + ":" +
                   std::to_string(p->loc.column);
        }
        return key;
    };

    std::unordered_map<std::string, int> seen;
    std::unordered_map<std::string, LLVMValueRef> keyedFunctions;
    for (auto& proc : program_.procs) {
        if (proc->isPolyTemplate || (needsCompileTimeInstance(proc.get()) && !proc->isPolyInstance)) continue;
        if (proc->ownerStruct && proc->ownerStruct->isPolyTemplate && !proc->isPolyInstance) continue;
        // "collect_infos(..types)" only exists at compile time.
        if (takesVariadicTypes(proc.get())) continue;
        if (proc->isForeign) continue;
        if (procFunctions_.count(proc.get())) continue;
        // Only literal duplicates of one declaration may share a function.
        // Two instantiations can spell the same parameter types while differing
        // in compile-time arguments ("load($T)"), so they stay apart.
        std::string key = proc->isPolyInstance ? std::string() : signatureKey(proc.get());
        if (!key.empty()) {
            if (auto existing = keyedFunctions.find(key); existing != keyedFunctions.end()) {
                procFunctions_[proc.get()] = existing->second;
                continue;
            }
        }
        std::string llvmName = proc->name;
        if (totals[proc->name] > 1 || foreignSymbols.count(llvmName) != 0) {
            llvmName += "." + std::to_string(seen[proc->name]++);
        }
        LLVMValueRef fn = LLVMGetNamedFunction(module_, llvmName.c_str());
        if (!fn) fn = LLVMAddFunction(module_, llvmName.c_str(), llvmProcFnType(proc.get()));
        procFunctions_[proc.get()] = fn;
        if (!key.empty()) keyedFunctions[key] = fn;
        if (proc->isCCall) {
            // The Jai-ABI body stays the entry point for Jai callers; a thunk
            // with the C ABI is what a C library receives as a callback.
            std::string thunkName = llvmName + ".__c_abi";
            LLVMValueRef thunk = LLVMGetNamedFunction(module_, thunkName.c_str());
            if (!thunk) {
                thunk = LLVMAddFunction(module_, thunkName.c_str(),
                                        llvmCCallFnType(proc.get()));
                applyCAbiAttrs(thunk, proc.get());
            }
            ccallWrappers_[proc.get()] = thunk;
        }
    }
}

bool Codegen::shouldBuildProc(ProcDecl* proc) const {
    if (proc->isPolyTemplate) return false;
    // A template's member procedures are only emitted per instantiation.
    if (proc->ownerStruct && proc->ownerStruct->isPolyTemplate && !proc->isPolyInstance) {
        return false;
    }
    if (needsCompileTimeInstance(proc) && !proc->isPolyInstance) return false; // per specialization
    if (proc->isCompileTime && !proc->deferToRuntime) return false; // executed by Sema
    if (proc->isMacro) return false; // expanded at the call site by Sema
    // A call-site specialization is emitted like any other procedure: the
    // call refers to the instance's own function.
    if (needsCompileTimeInstance(proc) && proc->returns.empty() && !proc->isPolyInstance) {
        return false; // expanded in place
    }
    // The Compiler module's workspace API only exists inside a running
    // compiler. Procedures merely marked "#compiler" but written in Dai
    // ("write_string", ...) do have bodies and must still be emitted.
    if (executable_ && (proc->isIntrinsic || proc->name.rfind("compiler_", 0) == 0) &&
        !proc->body && !proc->exprBody) {
        return false;
    }
    return proc->body != nullptr || proc->exprBody != nullptr;
}

void Codegen::ensureFunction(ProcDecl* proc) {
    if (!proc || builtFunctions_.count(proc) != 0) return;
    if (!shouldBuildProc(proc)) return;
    if (procFunctions_.find(proc) == procFunctions_.end()) return;
    buildFunction(proc);
}

LLVMValueRef Codegen::functionFor(ProcDecl* proc) {
    auto it = procFunctions_.find(proc);
    if (it == procFunctions_.end() || !it->second) {
        return nullptr;
    }
    ensureFunction(proc);
    return it->second;
}

LLVMValueRef Codegen::procValueFunction(ProcDecl* proc) {
    if (LLVMValueRef fn = functionFor(proc)) return fn;
    if (!proc || !shouldBuildProc(proc)) return nullptr;
    LLVMTypeRef fnType = llvmProcFnType(proc);
    std::string name = proc->name;
    LLVMValueRef fn = LLVMGetNamedFunction(module_, name.c_str());
    int suffix = 0;
    while (fn && LLVMGlobalGetValueType(fn) != fnType) {
        name = proc->name + ".pv" + std::to_string(suffix++);
        fn = LLVMGetNamedFunction(module_, name.c_str());
    }
    if (!fn) fn = LLVMAddFunction(module_, name.c_str(), fnType);
    procFunctions_[proc] = fn;
    buildFunction(proc);
    return fn;
}

LLVMValueRef Codegen::declareVariadicTypesProc(ProcDecl* proc) {
    auto it = procFunctions_.find(proc);
    if (it != procFunctions_.end() && it->second) return it->second;
    LLVMTypeRef fnType = llvmProcFnType(proc);
    std::string name = proc->name;
    LLVMValueRef fn = LLVMGetNamedFunction(module_, name.c_str());
    int suffix = 0;
    while (fn && LLVMGlobalGetValueType(fn) != fnType) {
        name = proc->name + ".vtypes" + std::to_string(suffix++);
        fn = LLVMGetNamedFunction(module_, name.c_str());
    }
    if (!fn) {
        // A "..Type" argument travels as its descriptor address, so the call
        // has an ordinary runtime ABI.
        fn = LLVMAddFunction(module_, name.c_str(), fnType);
    }
    procFunctions_[proc] = fn;
    return fn;
}

void Codegen::buildFunction(ProcDecl* proc) {
    builtFunctions_.insert(proc);
    FunctionState state;
    state.proc = proc;
    state.fn = procFunctions_[proc];
    state.entry = LLVMAppendBasicBlockInContext(context_, state.fn, "entry");
    state.returnBlock = LLVMAppendBasicBlockInContext(context_, state.fn, "return");

    // A callee may be emitted on first reference, inside another function's body.
    FunctionState* caller = fn_;
    LLVMBasicBlockRef callerBlock = LLVMGetInsertBlock(builder_);
    auto callerTables = std::move(memberTables_);
    memberTables_.clear();

    fn_ = &state;
    LLVMPositionBuilderAtEnd(builder_, state.entry);

    // Record this frame in "context.stack_trace" for leak reports, assertion
    // traces and "pack_stack_trace()".
    emitStackTracePush(proc);

    unsigned paramIndex = 0;
    // A single huge aggregate result is written straight into the caller's
    // storage instead of being built in a local and returned in registers.
    bool largeSret = proc->returns.size() == 1 && largeAggregate(proc->returns[0].type);
    LLVMValueRef sretSlot = nullptr;
    if (largeSret) {
        sretSlot = LLVMGetParam(state.fn, paramIndex++);
        LLVMTypeRef i8Ty = LLVMInt8TypeInContext(context_);
        LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
        LLVMBuildMemSet(builder_, sretSlot, LLVMConstInt(i8Ty, 0, 0),
                        LLVMConstInt(i64Ty,
                                     static_cast<unsigned long long>(
                                         sizeOfType(proc->returns[0].type)),
                                     0),
                        1);
    }
    for (auto& paramVar : proc->paramVars) {
        // A "void" parameter has no storage; it only occupies the i8 slot the
        // signature keeps for it.
        if (!paramVar->isUsingByRef && paramVar->type &&
            paramVar->type->kind == TypeKind::Void) {
            ++paramIndex;
            continue;
        }
        // A "using" struct parameter already points at the caller's storage.
        if (paramVar->isUsingByRef) {
            state.vars[paramVar.get()] = LLVMGetParam(state.fn, paramIndex++);
            continue;
        }
        // A huge aggregate arrives as a pointer; copy it into a local slot so
        // the callee still owns a private value.
        if (largeAggregate(paramVar->type)) {
            LLVMTypeRef ty = llvmType(paramVar->type);
            unsigned align = static_cast<unsigned>(alignOfType(paramVar->type));
            LLVMValueRef slot = LLVMBuildAlloca(builder_, ty, paramVar->name.c_str());
            LLVMSetAlignment(slot, align);
            LLVMValueRef incoming = LLVMGetParam(state.fn, paramIndex++);
            LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
            LLVMBuildMemCpy(builder_, slot, align, incoming, align,
                            LLVMConstInt(i64Ty,
                                         static_cast<unsigned long long>(
                                             sizeOfType(paramVar->type)),
                                         0));
            state.vars[paramVar.get()] = slot;
            continue;
        }
        LLVMValueRef slot = LLVMBuildAlloca(builder_, llvmType(paramVar->type),
                                            paramVar->name.c_str());
        LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(paramVar->type)));
        state.vars[paramVar.get()] = slot;
        LLVMBuildStore(builder_, LLVMGetParam(state.fn, paramIndex++), slot);
    }
    for (size_t i = 0; i < proc->returnVars.size(); ++i) {
        VarDecl* returnVar = proc->returnVars[i].get();
        if (largeSret && i == 0) {
            state.vars[returnVar] = sretSlot;
            continue;
        }
        LLVMValueRef slot = LLVMBuildAlloca(builder_, llvmType(returnVar->type),
                                            (returnVar->name + ".out").c_str());
        LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(returnVar->type)));
        state.vars[returnVar] = slot;
        Expr* defaultExpr = i < proc->returns.size() ? proc->returns[i].defaultValue : nullptr;
        if (defaultExpr) {
            LLVMValueRef value = genExpr(defaultExpr);
            value = convert(value, defaultExpr->type, returnVar->type);
            LLVMBuildStore(builder_, value, slot);
        } else {
            LLVMBuildStore(builder_, LLVMConstNull(llvmType(returnVar->type)), slot);
        }
    }
    // Only multiple results use hidden out-pointers; a single result is
    // returned in registers (see llvmProcFnType).
    if (proc->returns.size() > 1) {
        for (size_t i = 0; i < proc->returnVars.size(); ++i) {
            state.outParams.push_back(
                LLVMGetParam(state.fn, paramIndex + static_cast<unsigned>(i)));
        }
    }

    LLVMBasicBlockRef body = LLVMAppendBasicBlockInContext(context_, state.fn, "body");
    LLVMBuildBr(builder_, body);
    LLVMPositionBuilderAtEnd(builder_, body);

    if (proc->body) {
        genStmt(proc->body.get());
    } else if (proc->exprBody) {
        LLVMValueRef value = genExpr(proc->exprBody.get());
        if (!proc->returnVars.empty()) {
            value = convert(value, proc->exprBody->type, proc->returns[0].type);
            LLVMBuildStore(builder_, value, state.vars[proc->returnVars[0].get()]);
        }
    }

    branchIfOpen(state.returnBlock);

    LLVMPositionBuilderAtEnd(builder_, state.returnBlock);
    emitStackTracePop();
    for (size_t i = 0; i < proc->returnVars.size(); ++i) {
        if (largeSret && i == 0) continue; // already written through the pointer
        LLVMValueRef value =
            LLVMBuildLoad2(builder_, llvmType(proc->returns[i].type),
                           state.vars[proc->returnVars[i].get()], "");
        if (proc->returns.size() == 1) {
            LLVMBuildRet(builder_, value);
        } else {
            LLVMBuildStore(builder_, value, state.outParams[i]);
        }
    }
    if (largeSret || proc->returns.size() != 1) LLVMBuildRetVoid(builder_);

    memberTables_ = std::move(callerTables);
    fn_ = caller;
    if (callerBlock) LLVMPositionBuilderAtEnd(builder_, callerBlock);
}

void Codegen::buildCCallWrapper(ProcDecl* proc, LLVMValueRef wrapper) {
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(context_, wrapper, "entry");
    LLVMPositionBuilderAtEnd(builder_, entry);

    bool sret = proc->returns.size() == 1 && cAbiIndirect(proc->returns[0].type);
    unsigned paramIndex = 0;
    LLVMValueRef sretSlot = nullptr;
    if (sret) sretSlot = LLVMGetParam(wrapper, paramIndex++);
    std::vector<LLVMValueRef> args;
    for (size_t i = 0; i < proc->params.size(); ++i) {
        LLVMValueRef value = LLVMGetParam(wrapper, paramIndex++);
        // A "using" struct parameter travels as a pointer to the object.
        if (proc->params[i].isUsingByRef) {
            LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
            if (LLVMTypeOf(value) != ptrTy) {
                LLVMValueRef slot = LLVMBuildAlloca(builder_, LLVMTypeOf(value), ".c_ref");
                LLVMBuildStore(builder_, value, slot);
                value = slot;
            }
            args.push_back(value);
            continue;
        }
        // Windows x64 hands over an aggregate as a pointer to a copy.
        if (cAbiIndirect(proc->params[i].type)) {
            value = LLVMBuildLoad2(builder_, llvmType(proc->params[i].type), value, ".c_arg");
        } else if (LLVMTypeRef scalar = cAbiScalarShape(proc->params[i].type)) {
            // A 1/2/4/8-byte aggregate arrives in a register as an integer.
            LLVMValueRef slot = LLVMBuildAlloca(builder_, scalar, ".c_arg");
            LLVMBuildStore(builder_, value, slot);
            value = LLVMBuildLoad2(builder_, llvmType(proc->params[i].type), slot, "");
        }
        args.push_back(value);
    }
    std::vector<LLVMValueRef> slots;
    if (proc->returns.size() > 1) {
        for (size_t i = 0; i < proc->returns.size(); ++i) {
            LLVMValueRef slot =
                LLVMBuildAlloca(builder_, llvmType(proc->returns[i].type), ".c_ret");
            slots.push_back(slot);
            args.push_back(slot);
        }
    }
    LLVMValueRef call = LLVMBuildCall2(builder_, llvmProcFnType(proc), functionFor(proc),
                                       args.data(), static_cast<unsigned>(args.size()), "");
    if (proc->returns.empty()) {
        LLVMBuildRetVoid(builder_);
    } else if (sret) {
        LLVMBuildStore(builder_, call, sretSlot);
        LLVMBuildRetVoid(builder_);
    } else if (proc->returns.size() == 1) {
        LLVMValueRef value = call;
        // The wrapper returns what the C ABI puts in a register: for a small
        // aggregate that is an integer of the same size.
        LLVMTypeRef want = LLVMGetReturnType(llvmCCallFnType(proc));
        if (want != LLVMTypeOf(value)) {
            LLVMValueRef slot = LLVMBuildAlloca(builder_, LLVMTypeOf(value), ".c_ret");
            LLVMBuildStore(builder_, value, slot);
            value = LLVMBuildLoad2(builder_, want, slot, "");
        }
        LLVMBuildRet(builder_, value);
    } else {
        LLVMValueRef value = LLVMBuildLoad2(builder_, llvmType(proc->returns[0].type),
                                           slots[0], "");
        LLVMBuildRet(builder_, value);
    }
}

void Codegen::buildValueWrapper(ProcDecl* proc, LLVMValueRef wrapper) {
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(context_, wrapper, "entry");
    LLVMPositionBuilderAtEnd(builder_, entry);

    bool sret = proc->returns.size() == 1 && largeAggregate(proc->returns[0].type);
    unsigned paramIndex = 0;
    std::vector<LLVMValueRef> args;
    if (sret) args.push_back(LLVMGetParam(wrapper, paramIndex++));
    for (size_t i = 0; i < proc->params.size(); ++i) {
        LLVMValueRef value = LLVMGetParam(wrapper, paramIndex++);
        // The value ABI hands over a "using" struct by value; the callee works
        // on the caller's object, so give it the address of the copy.
        if (proc->params[i].isUsingByRef &&
            LLVMTypeOf(value) != LLVMPointerTypeInContext(context_, 0)) {
            LLVMValueRef slot = LLVMBuildAlloca(builder_, LLVMTypeOf(value), ".v_ref");
            LLVMBuildStore(builder_, value, slot);
            value = slot;
        }
        args.push_back(value);
    }
    if (proc->returns.size() > 1) {
        for (size_t i = 0; i < proc->returns.size(); ++i) {
            args.push_back(LLVMGetParam(wrapper, paramIndex++));
        }
    }

    LLVMValueRef call =
        LLVMBuildCall2(builder_, llvmProcFnType(proc), functionFor(proc), args.data(),
                       static_cast<unsigned>(args.size()), "");
    if (proc->returns.size() == 1 && !sret) {
        LLVMBuildRet(builder_, call);
    } else {
        LLVMBuildRetVoid(builder_);
    }
}

LLVMValueRef Codegen::ensureValueWrapper(ProcDecl* proc) {
    if (!proc || proc->isCCall) return nullptr;
    bool usesByRef = false;
    for (auto& param : proc->params) {
        if (param.isUsingByRef) {
            usesByRef = true;
            break;
        }
    }
    if (!usesByRef) return nullptr;
    auto found = valueWrappers_.find(proc);
    if (found != valueWrappers_.end()) return found->second;
    LLVMValueRef fn = functionFor(proc);
    if (!fn) return nullptr;
    std::string name = std::string(LLVMGetValueName(fn)) + ".__value_abi";
    LLVMValueRef thunk = LLVMGetNamedFunction(module_, name.c_str());
    if (!thunk) thunk = LLVMAddFunction(module_, name.c_str(), llvmProcFnTypeByValue(proc));
    valueWrappers_[proc] = thunk;
    // Emit the thunk now; the caller keeps building its own function afterwards.
    FunctionState* caller = fn_;
    LLVMBasicBlockRef callerBlock = fn_ ? LLVMGetInsertBlock(builder_) : nullptr;
    buildValueWrapper(proc, thunk);
    fn_ = caller;
    if (callerBlock) LLVMPositionBuilderAtEnd(builder_, callerBlock);
    return thunk;
}

void Codegen::buildGlobalsInit() {
    LLVMTypeRef voidTy = LLVMVoidTypeInContext(context_);
    LLVMTypeRef initTy = LLVMFunctionType(voidTy, nullptr, 0, 0);
    // Large global initializers (big constant tables) expand to one store per
    // element, so this work can reach tens of thousands of instructions.
    // Running the optimizer over it is very slow for no gain: it executes once
    // at startup.
    LLVMAttributeRef optNone = LLVMCreateEnumAttribute(
        context_, LLVMGetEnumAttributeKindForName("optnone", 7), 0);
    LLVMAttributeRef noInline = LLVMCreateEnumAttribute(
        context_, LLVMGetEnumAttributeKindForName("noinline", 8), 0);

    // The stores are split over chunk functions that the real initializer calls
    // in order. A single function holding them all is the slowest thing the
    // back end has to compile, and it cannot be spread over shards.
    std::vector<LLVMValueRef> chunks;
    FunctionState state;
    auto beginChunk = [&]() {
        std::string name = "__dai_globals_init." + std::to_string(chunks.size());
        LLVMValueRef chunk = LLVMAddFunction(module_, name.c_str(), initTy);
        LLVMAddAttributeAtIndex(chunk, LLVMAttributeFunctionIndex, optNone);
        LLVMAddAttributeAtIndex(chunk, LLVMAttributeFunctionIndex, noInline);
        LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(context_, chunk, "entry");
        state.fn = chunk;
        state.entry = entry;
        fn_ = &state;
        LLVMPositionBuilderAtEnd(builder_, entry);
        chunks.push_back(chunk);
    };
    auto chunkInstructions = [&]() {
        LLVMTargetDataRef layout = LLVMGetModuleDataLayout(module_);
        size_t cost = 0;
        for (LLVMValueRef inst = LLVMGetFirstInstruction(state.entry); inst;
             inst = LLVMGetNextInstruction(inst)) {
            ++cost;
            // A store of a large constant aggregate costs one instruction here
            // but expands to one move per element in the back end, so it has to
            // count towards the chunk size or one function swallows a whole
            // shard's work.
            if (LLVMGetInstructionOpcode(inst) != LLVMStore) continue;
            LLVMValueRef value = LLVMGetOperand(inst, 0);
            if (!value || !LLVMIsConstant(value)) continue;
            LLVMTypeRef valueTy = LLVMTypeOf(value);
            LLVMTypeKind kind = LLVMGetTypeKind(valueTy);
            if (kind != LLVMArrayTypeKind && kind != LLVMStructTypeKind &&
                kind != LLVMVectorTypeKind) {
                continue;
            }
            cost += LLVMABISizeOfType(layout, valueTy) / 8;
        }
        return cost;
    };
    beginChunk();

    for (auto& var : program_.globals) {
        if (var->isExtern) continue;
        // "context" is installed by the entry point ("push_context ctx.*" in
        // Runtime_Support's "runtime_entry"), so zeroing it here would discard
        // the runtime's allocator and temporary storage.
        if (var->name == "context") continue;
        // Reflection metadata ("case_infos") has no ordinary literal
        // initializer, but its "#run" call lowers to runtime code like any
        // other: the Variant module reads the table back when printing.
        if (!var->init) {
            // "game: struct { grid_size := 11; ... }" takes its declared field
            // defaults even without an explicit initializer.
            if (var->type && var->type->kind == TypeKind::Struct &&
                hasStructDefaults(var->type)) {
                // A very large struct (a big vertex array, for example) is
                // filled in place: loading and storing it as one aggregate
                // value swamps the back end.
                bool large = var->type->structDecl && var->type->structDecl->size > 4096;
                if (large) {
                    defaultStructValue(var->type, globals_[var.get()]);
                } else {
                    LLVMBuildStore(builder_, defaultStructValue(var->type), globals_[var.get()]);
                }
            }
            if (chunkInstructions() >= 1200) {
                LLVMBuildRetVoid(builder_);
                beginChunk();
            }
            continue;
        }
        // A large struct literal initializes its storage field by field; a
        // single aggregate load/store of that size swamps the back end.
        if (auto* literal = dynamic_cast<StructLitExpr*>(var->init.get());
            literal && var->type && var->type->kind == TypeKind::Struct &&
            var->type->structDecl && var->type->structDecl->size > 4096 &&
            literal->structType == var->type) {
            fillStructLiteral(literal, globals_[var.get()]);
        } else {
            LLVMValueRef value = genExpr(var->init.get());
            value = convert(value, var->init->type, var->type);
            LLVMBuildStore(builder_, value, globals_[var.get()]);
        }
        if (chunkInstructions() >= 1200) {
            LLVMBuildRetVoid(builder_);
            beginChunk();
        }
    }
    LLVMBuildRetVoid(builder_);
    fn_ = nullptr;

    LLVMValueRef fn = LLVMAddFunction(module_, "__dai_globals_init", initTy);
    LLVMAddAttributeAtIndex(fn, LLVMAttributeFunctionIndex, optNone);
    LLVMAddAttributeAtIndex(fn, LLVMAttributeFunctionIndex, noInline);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(context_, fn, "entry");
    FunctionState wrapper;
    wrapper.fn = fn;
    wrapper.entry = entry;
    fn_ = &wrapper;
    LLVMPositionBuilderAtEnd(builder_, entry);
    for (LLVMValueRef chunk : chunks) {
        LLVMBuildCall2(builder_, initTy, chunk, nullptr, 0, "");
    }
    LLVMBuildRetVoid(builder_);

    fn_ = nullptr;
    globalsWrapper_ = fn;
    // Descriptors of every reflected type, filled in before the program runs.
    flushTypeInfoDescriptors();
}

bool Codegen::buildEntryWrapper(const std::string& entry) {
    ProcDecl* mainProc = nullptr;
    for (auto& proc : program_.procs) {
        if (proc->name == entry) {
            mainProc = proc.get();
            break;
        }
    }

    LLVMTypeRef voidTy = LLVMVoidTypeInContext(context_);
    LLVMTypeRef i32Ty = LLVMInt32TypeInContext(context_);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef i8Ty = LLVMInt8TypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);

    // Runtime_Support declares "program_entry :: () -> s32 #entry_point;" and
    // its "runtime_entry" (exported as "main") calls it once
    // "__jai_runtime_init" installed the context. The declaration carries no
    // body, so it is generated here: global initialization, then the program's
    // own entry procedure.
    LLVMValueRef fn = nullptr;
    // The entry declaration may have been given a disambiguated name (".0")
    // when a module is imported through more than one path.
    for (auto& proc : program_.procs) {
        if (!proc->isEntryPointDecl) continue;
        auto it = procFunctions_.find(proc.get());
        if (it != procFunctions_.end()) {
            fn = it->second;
            break;
        }
    }
    if (!fn) fn = LLVMGetNamedFunction(module_, "program_entry");
    if (!fn) {
        fn = LLVMAddFunction(module_, "program_entry",
                             LLVMFunctionType(i32Ty, nullptr, 0, 0));
    }
    entryPointFn_ = fn;
    LLVMBasicBlockRef entryBlock = LLVMAppendBasicBlockInContext(context_, fn, "entry");

    FunctionState state;
    state.fn = fn;
    state.entry = entryBlock;
    fn_ = &state;
    LLVMPositionBuilderAtEnd(builder_, entryBlock);

    auto callVoid = [&](const char* name) {
        LLVMValueRef target = LLVMGetNamedFunction(module_, name);
        if (!target) return;
        LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, nullptr, 0, 0), target, nullptr, 0,
                       "");
    };
    callVoid("__dai_globals_init");

    // A standalone executable gets its context from Runtime_Support's
    // "runtime_entry", which pushes "__jai_runtime_init"'s result. The JIT path
    // never runs that entry, and "__dai_globals_init" skips "context" so it can
    // preserve an installed one. Give the JIT's context the struct's declared
    // defaults (logger, assertion handler, allocator) before the runtime
    // allocator pointers below overwrite the allocator slots.
    if (!executable_) {
        for (auto& var : program_.globals) {
            if (var->name != "context" || !var->type) continue;
            if (LLVMValueRef defaults =
                    defaultStructValue(var->type, /*dest=*/nullptr)) {
                LLVMBuildStore(builder_, defaults, contextGlobal());
            }
            break;
        }
    }

    // The allocator in the installed context and the "temp" global can still
    // hold their compile-time procedure constants, which are zero in the object
    // file. Fill in only the missing ones: a context installed by
    // "__jai_runtime_init" already carries the program's own allocator, and
    // replacing it would break allocator identity checks.
    LLVMValueRef ctxPtr = contextGlobal();
    LLVMValueRef allocProc = runtimeFn(
        "__dai_default_allocator_proc", ptrTy, {i64Ty, i64Ty, i64Ty, ptrTy, ptrTy},
        reinterpret_cast<void*>(&__dai_default_allocator_proc));
    LLVMValueRef offset16 = LLVMConstInt(i64Ty, 16, 0);
    LLVMValueRef allocSlot = LLVMBuildGEP2(builder_, i8Ty, ctxPtr, &offset16, 1, "");
    LLVMValueRef installedAlloc = LLVMBuildLoad2(builder_, ptrTy, allocSlot, ".ctx_allocator");
    LLVMBuildStore(builder_,
                   LLVMBuildSelect(builder_, LLVMBuildIsNull(builder_, installedAlloc, ""),
                                   allocProc, installedAlloc, ""),
                   allocSlot);
    LLVMValueRef offset24 = LLVMConstInt(i64Ty, 24, 0);
    LLVMValueRef allocDataSlot = LLVMBuildGEP2(builder_, i8Ty, ctxPtr, &offset24, 1, "");
    LLVMValueRef installedData = LLVMBuildLoad2(builder_, ptrTy, allocDataSlot, ".ctx_allocator_data");
    LLVMBuildStore(builder_,
                   LLVMBuildSelect(builder_, LLVMBuildIsNull(builder_, installedAlloc, ""),
                                   LLVMConstPointerNull(ptrTy), installedData, ""),
                   allocDataSlot);
    for (auto& var : program_.globals) {
        if (var->name != "temp") continue;
        auto slot = globals_.find(var.get());
        if (slot == globals_.end()) continue;
        LLVMValueRef tempFn = runtimeFn("__dai_temp_allocator_proc", ptrTy,
                                        {i64Ty, i64Ty, i64Ty, ptrTy, ptrTy},
                                        reinterpret_cast<void*>(&__dai_temp_allocator_proc));
        LLVMValueRef current = LLVMBuildLoad2(builder_, ptrTy, slot->second, ".temp_allocator");
        LLVMBuildStore(builder_,
                       LLVMBuildSelect(builder_, LLVMBuildIsNull(builder_, current, ""),
                                       tempFn, current, ""),
                       slot->second);
        break;
    }

    // Runtime_Support's initialization stores the command line in the prelude's
    // "__command_line_arguments"; "get_command_line_arguments" reads the
    // runtime's copy, so forward it.
    for (auto& var : program_.globals) {
        if (var->name != "__command_line_arguments") continue;
        auto slot = globals_.find(var.get());
        if (slot == globals_.end()) continue;
        LLVMValueRef count = LLVMBuildLoad2(builder_, i64Ty, slot->second, "");
        LLVMValueRef count32 = LLVMBuildTrunc(builder_, count, i32Ty, "");
        LLVMValueRef offset8 = LLVMConstInt(i64Ty, 8, 0);
        LLVMValueRef dataSlot = LLVMBuildGEP2(builder_, i8Ty, slot->second, &offset8, 1, "");
        LLVMValueRef data = LLVMBuildLoad2(builder_, ptrTy, dataSlot, "");
        LLVMValueRef setArgs = runtimeFn(
            "__dai_set_command_line_arguments", voidTy, {i32Ty, ptrTy},
            reinterpret_cast<void*>(&__dai_set_command_line_arguments));
        LLVMValueRef argArgs[2] = {count32, data};
        LLVMTypeRef argParamTypes[2] = {i32Ty, ptrTy};
        LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, argParamTypes, 2, 0), setArgs,
                       argArgs, 2, "");
        break;
    }

    callVoid("__dai_compile_time");

    if (mainProc) {
        if (!mainProc->params.empty()) {
            throw CompileError(mainProc->loc, "'" + entry + "' must not take parameters");
        }
        std::vector<LLVMValueRef> callArgs;
        if (mainProc->returns.size() > 1) {
            for (auto& ret : mainProc->returns) {
                LLVMValueRef slot = LLVMBuildAlloca(builder_, llvmType(ret.type), ".mainret");
                callArgs.push_back(slot);
            }
        }
        LLVMBuildCall2(builder_, llvmProcFnType(mainProc), functionFor(mainProc),
                       callArgs.data(), static_cast<unsigned>(callArgs.size()), "");
    }

    LLVMBuildRet(builder_, LLVMConstInt(i32Ty, 0, 0));
    fn_ = nullptr;

    // "__dai_entry" is the void wrapper older callers use; it now runs the same
    // initialization by forwarding to "program_entry".
    LLVMValueRef wrapper = LLVMGetNamedFunction(module_, "__dai_entry");
    if (!wrapper) {
        wrapper = LLVMAddFunction(module_, "__dai_entry",
                                  LLVMFunctionType(voidTy, nullptr, 0, 0));
    }
    LLVMBasicBlockRef wrapperBlock =
        LLVMAppendBasicBlockInContext(context_, wrapper, "entry");
    FunctionState wrapperState;
    wrapperState.fn = wrapper;
    wrapperState.entry = wrapperBlock;
    fn_ = &wrapperState;
    LLVMPositionBuilderAtEnd(builder_, wrapperBlock);
    LLVMBuildCall2(builder_, LLVMFunctionType(i32Ty, nullptr, 0, 0), fn, nullptr, 0, "");
    LLVMBuildRetVoid(builder_);
    fn_ = nullptr;

    // A library-only program has no entry procedure; "program_entry" still
    // exists so the module's system entry point links.
    return mainProc != nullptr;
}

void Codegen::buildCMain() {
    // Runtime_Support exports "runtime_entry" as "main" when its
    // DEFINE_SYSTEM_ENTRY_POINT parameter is set. That entry performs the
    // runtime initialization itself, so no C entry point is generated.
    if (LLVMGetNamedFunction(module_, "main")) return;

    LLVMTypeRef voidTy = LLVMVoidTypeInContext(context_);
    LLVMTypeRef i32Ty = LLVMInt32TypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);

    LLVMTypeRef paramTypes[2] = {i32Ty, ptrTy};
    LLVMValueRef fn = LLVMAddFunction(
        module_, "main", LLVMFunctionType(i32Ty, paramTypes, 2, 0));
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(context_, fn, "entry");

    FunctionState state;
    state.fn = fn;
    state.entry = entry;
    fn_ = &state;
    LLVMPositionBuilderAtEnd(builder_, entry);

    // Make argv available through the runtime before any program code runs.
    LLVMValueRef setArgs =
        runtimeFn("__dai_set_command_line_arguments", voidTy, {i32Ty, ptrTy},
                  reinterpret_cast<void*>(&__dai_set_command_line_arguments));
    LLVMValueRef argArgs[2] = {LLVMGetParam(fn, 0), LLVMGetParam(fn, 1)};
    LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, paramTypes, 2, 0), setArgs, argArgs,
                   2, "");

    // "program_entry" runs global initialization, wires the runtime allocators
    // and calls the program's entry procedure.
    LLVMValueRef programEntry = entryPointFn_
                                    ? entryPointFn_
                                    : LLVMGetNamedFunction(module_, "program_entry");
    if (programEntry) {
        LLVMBuildCall2(builder_, LLVMFunctionType(i32Ty, nullptr, 0, 0), programEntry,
                       nullptr, 0, "");
    }

    LLVMBuildRet(builder_, LLVMConstInt(i32Ty, 0, 0));
    fn_ = nullptr;
}

void Codegen::buildCompileTime() {
    std::vector<ProcDecl*> deferred;
    for (auto& proc : program_.procs) {
        if (proc->isCompileTime && proc->deferToRuntime && !proc->isPolyTemplate &&
            proc->params.empty()) {
            deferred.push_back(proc.get());
        }
    }
    if (deferred.empty()) return;

    LLVMTypeRef voidTy = LLVMVoidTypeInContext(context_);
    LLVMValueRef fn = LLVMAddFunction(
        module_, "__dai_compile_time", LLVMFunctionType(voidTy, nullptr, 0, 0));
    LLVMBasicBlockRef entryBlock = LLVMAppendBasicBlockInContext(context_, fn, "entry");

    FunctionState state;
    state.fn = fn;
    state.entry = entryBlock;
    fn_ = &state;
    LLVMPositionBuilderAtEnd(builder_, entryBlock);
    for (ProcDecl* proc : deferred) {
        ensureFunction(proc);
        auto it = procFunctions_.find(proc);
        if (it == procFunctions_.end()) continue;
        LLVMBuildCall2(builder_, llvmProcFnType(proc), it->second, nullptr, 0, "");
    }
    LLVMBuildRetVoid(builder_);
    fn_ = nullptr;
}

void Codegen::generate(const std::string& entry, bool executable) {
    executable_ = executable;
    auto debugMark = [](const char* what) {
        if (std::getenv("DAI_DEBUG_STACK")) std::fprintf(stderr, "[codegen] %s\n", what);
    };
    debugMark("declareGlobals");
    for (auto& var : program_.globals) declareGlobal(var.get());
    debugMark("declareFunctions");
    declareFunctions();
    // Bodies are emitted on first reference, starting from the global and
    // compile-time initializers and the entry point. Module code that nothing
    // reaches stays unemitted, which also keeps procedures using features this
    // back end does not lower from breaking the build.
    buildGlobalsInit();
    debugMark("globalsInit");
    for (auto& proc : program_.procs) {
        if (proc->isCompileTime && proc->deferToRuntime) ensureFunction(proc.get());
        if (proc->isProgramExport) ensureFunction(proc.get());
    }
    buildCompileTime();
    buildEntryWrapper(entry);
    for (auto& wrapper : ccallWrappers_) buildCCallWrapper(wrapper.first, wrapper.second);
    if (executable) {
        // Prefix program symbols (including the user's "main") before adding
        // the C entry point, so both can coexist in one object file.
        mangleProgramSymbols();
        buildCMain();
    }

    // Bodies emitted above may have requested type descriptors after the
    // globals initializer filled the earlier ones; fill the rest now.
    flushTypeInfoDescriptors();
    debugMark("runtimeInfo");
    defineRuntimeInfo();
    debugMark("verify");

    char* message = nullptr;
    if (LLVMVerifyModule(module_, LLVMReturnStatusAction, &message)) {
        std::string text = message ? message : "unknown verification error";
        LLVMDisposeMessage(message);
        // Name the offending function(s): the module-level message does not.
        for (LLVMValueRef fn = LLVMGetFirstFunction(module_); fn;
             fn = LLVMGetNextFunction(fn)) {
            if (LLVMVerifyFunction(fn, LLVMReturnStatusAction)) {
                text += "\nin '" + std::string(LLVMGetValueName(fn)) + "'";
            }
        }
        throw CompileError(SourceLoc{}, "LLVM verification failed:\n" + text);
    }
    generated_ = true;
}

void Codegen::generateForExecutable(const std::string& entry) {
    generate(entry, true);
}

void Codegen::mangleProgramSymbols() {
    auto rename = [](LLVMValueRef value) {
        const char* current = LLVMGetValueName(value);
        if (!current) return;
        std::string name(current);
        if (name.empty()) return;
        if (name.compare(0, 5, "__dai") == 0) return;
        std::string mangled = "__dai_user_" + name;
        LLVMSetValueName2(value, mangled.c_str(), mangled.size());
    };

    for (LLVMValueRef fn = LLVMGetFirstFunction(module_); fn; fn = LLVMGetNextFunction(fn)) {
        if (LLVMCountBasicBlocks(fn) == 0) continue; // external declaration
        rename(fn);
    }
    for (LLVMValueRef global = LLVMGetFirstGlobal(module_); global;
         global = LLVMGetNextGlobal(global)) {
        if (LLVMIsDeclaration(global)) continue;
        rename(global);
    }

    // "#program_export" declarations keep their public symbol name.
    for (auto& proc : program_.procs) {
        if (!proc->isProgramExport) continue;
        auto it = procFunctions_.find(proc.get());
        if (it == procFunctions_.end()) continue;
        LLVMValueRef fn = it->second;
        if (LLVMCountBasicBlocks(fn) == 0) continue;
        std::string name = proc->exportName.empty() ? proc->name : proc->exportName;
        LLVMSetValueName2(fn, name.c_str(), name.size());
        LLVMSetLinkage(fn, LLVMExternalLinkage);
    }
}

void Codegen::emitObjectFile(const std::string& path) {
    emitToFile(path, LLVMObjectFile);
}

void Codegen::emitAssemblyFile(const std::string& path) {
    emitToFile(path, LLVMAssemblyFile);
}

void Codegen::emitToFile(const std::string& path, LLVMCodeGenFileType fileType) {
    if (!generated_) generateForExecutable();

    LLVMInitializeNativeTarget();
    LLVMInitializeNativeAsmPrinter();

    char* triple = LLVMGetDefaultTargetTriple();
    LLVMTargetRef target = nullptr;
    char* error = nullptr;
    if (LLVMGetTargetFromTriple(triple, &target, &error)) {
        std::string message = error ? error : "unknown target error";
        LLVMDisposeMessage(error);
        LLVMDisposeMessage(triple);
        throw CompileError(SourceLoc{}, "cannot initialize the native target: " + message);
    }

    LLVMCodeGenOptLevel codeGenLevel = LLVMCodeGenLevelDefault;
    if (optimizationLevel_ <= 0) codeGenLevel = LLVMCodeGenLevelNone;
    else if (optimizationLevel_ == 1) codeGenLevel = LLVMCodeGenLevelLess;
    else if (optimizationLevel_ >= 3) codeGenLevel = LLVMCodeGenLevelAggressive;

    LLVMTargetMachineRef targetMachine =
        LLVMCreateTargetMachine(target, triple, "generic", "",
                                codeGenLevel, LLVMRelocDefault,
                                LLVMCodeModelDefault);
    if (!targetMachine) {
        LLVMDisposeMessage(triple);
        throw CompileError(SourceLoc{}, "cannot create a target machine");
    }

    LLVMSetTarget(module_, triple);
    win64CAbi_ = std::strstr(triple, "windows") != nullptr &&
                 (std::strstr(triple, "x86_64") != nullptr ||
                  std::strstr(triple, "amd64") != nullptr);
    LLVMSetModuleDataLayout(module_, LLVMCreateTargetDataLayout(targetMachine));

    std::vector<char> fileName(path.begin(), path.end());
    fileName.push_back('\0');
    error = nullptr;
    if (LLVMTargetMachineEmitToFile(targetMachine, module_, fileName.data(), fileType,
                                    &error)) {
        std::string message = error ? error : "unknown code generation error";
        LLVMDisposeMessage(error);
        LLVMDisposeTargetMachine(targetMachine);
        LLVMDisposeMessage(triple);
        throw CompileError(SourceLoc{}, "cannot write '" + path + "': " + message);
    }
    LLVMDisposeTargetMachine(targetMachine);
    LLVMDisposeMessage(triple);
}

std::vector<std::string> Codegen::emitObjectFilesSharded(const std::string& path, int shards) {
    if (shards <= 1) {
        emitObjectFile(path);
        return {path};
    }
    if (!generated_) generateForExecutable();

    LLVMInitializeNativeTarget();
    LLVMInitializeNativeAsmPrinter();

    char* tripleText = LLVMGetDefaultTargetTriple();
    LLVMTargetRef target = nullptr;
    char* message = nullptr;
    if (LLVMGetTargetFromTriple(tripleText, &target, &message)) {
        std::string text = message ? message : "unknown target error";
        LLVMDisposeMessage(message);
        LLVMDisposeMessage(tripleText);
        throw CompileError(SourceLoc{}, "cannot initialize the native target: " + text);
    }
    std::string triple(tripleText);
    LLVMDisposeMessage(tripleText);

    LLVMCodeGenOptLevel codeGenLevel = LLVMCodeGenLevelDefault;
    if (optimizationLevel_ <= 0) codeGenLevel = LLVMCodeGenLevelNone;
    else if (optimizationLevel_ == 1) codeGenLevel = LLVMCodeGenLevelLess;
    else if (optimizationLevel_ >= 3) codeGenLevel = LLVMCodeGenLevelAggressive;

    // The shards inherit the triple and data layout from this module.
    LLVMTargetMachineRef layoutMachine =
        LLVMCreateTargetMachine(target, triple.c_str(), "generic", "", codeGenLevel,
                                LLVMRelocDefault, LLVMCodeModelDefault);
    if (!layoutMachine) throw CompileError(SourceLoc{}, "cannot create a target machine");
    LLVMSetTarget(module_, triple.c_str());
    LLVMSetModuleDataLayout(module_, LLVMCreateTargetDataLayout(layoutMachine));
    LLVMTargetDataRef layout = LLVMCreateTargetDataLayout(layoutMachine);
    LLVMDisposeTargetMachine(layoutMachine);

    // Every definition is emitted by exactly one shard, so the symbols another
    // shard refers to have to survive as link-visible externals.
    for (LLVMValueRef fn = LLVMGetFirstFunction(module_); fn; fn = LLVMGetNextFunction(fn)) {
        if (LLVMCountBasicBlocks(fn) > 0) LLVMSetLinkage(fn, LLVMExternalLinkage);
    }
    for (LLVMValueRef global = LLVMGetFirstGlobal(module_); global;
         global = LLVMGetNextGlobal(global)) {
        if (!LLVMIsDeclaration(global)) LLVMSetLinkage(global, LLVMExternalLinkage);
    }

    // Largest functions first, each onto the least loaded shard.
    struct Candidate {
        std::string name;
        uint64_t weight = 0;
    };
    std::vector<Candidate> candidates;
    for (LLVMValueRef fn = LLVMGetFirstFunction(module_); fn; fn = LLVMGetNextFunction(fn)) {
        if (LLVMCountBasicBlocks(fn) == 0) continue;
        const char* name = LLVMGetValueName(fn);
        if (!name || !*name) continue;
        uint64_t weight = 0;
        for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(fn); bb;
             bb = LLVMGetNextBasicBlock(bb)) {
            for (LLVMValueRef inst = LLVMGetFirstInstruction(bb); inst;
                 inst = LLVMGetNextInstruction(inst)) {
                ++weight;
                // A store of a large constant aggregate costs one instruction
                // here but expands to one move per element in the back end.
                if (LLVMGetInstructionOpcode(inst) != LLVMStore) continue;
                LLVMValueRef value = LLVMGetOperand(inst, 0);
                if (!value || !LLVMIsConstant(value)) continue;
                LLVMTypeRef valueTy = LLVMTypeOf(value);
                LLVMTypeKind kind = LLVMGetTypeKind(valueTy);
                if (kind != LLVMArrayTypeKind && kind != LLVMStructTypeKind &&
                    kind != LLVMVectorTypeKind) {
                    continue;
                }
                weight += LLVMABISizeOfType(layout, valueTy) / 8;
            }
        }
        candidates.push_back({name, weight ? weight : 1});
    }
    LLVMDisposeTargetData(layout);
    if (static_cast<int>(candidates.size()) < shards) {
        shards = static_cast<int>(candidates.size());
    }
    if (shards <= 1) {
        emitObjectFile(path);
        return {path};
    }
    std::sort(candidates.begin(), candidates.end(),
              [](const Candidate& a, const Candidate& b) { return a.weight > b.weight; });
    std::unordered_map<std::string, unsigned> owners;
    std::unordered_map<std::string, uint64_t> weights;
    std::vector<uint64_t> loads(static_cast<size_t>(shards), 0);
    for (const Candidate& candidate : candidates) {
        unsigned best = 0;
        for (unsigned i = 1; i < static_cast<unsigned>(shards); ++i) {
            if (loads[i] < loads[best]) best = i;
        }
        owners[candidate.name] = best;
        weights[candidate.name] = candidate.weight;
        loads[best] += candidate.weight;
    }

    // Each shard needs its own LLVMContext (type and constant uniquing is not
    // thread-safe), so the module travels through bitcode instead of a clone:
    // LLVMCloneModule shares the context it was cloned from.
    LLVMMemoryBufferRef bitcode = LLVMWriteBitcodeToMemoryBuffer(module_);
    if (!bitcode) {
        throw CompileError(SourceLoc{}, "cannot serialize the module for parallel code generation");
    }
    std::string bytes(LLVMGetBufferStart(bitcode), LLVMGetBufferSize(bitcode));
    LLVMDisposeMemoryBuffer(bitcode);

    std::vector<std::string> paths(static_cast<size_t>(shards));
    std::vector<std::string> errors(static_cast<size_t>(shards));
    std::vector<std::thread> threads;
    for (unsigned index = 0; index < static_cast<unsigned>(shards); ++index) {
        paths[index] = path + "." + std::to_string(index);
        threads.emplace_back([&, index]() {
            std::string& error = errors[index];
            LLVMContextRef context = LLVMContextCreate();
            LLVMMemoryBufferRef buffer =
                LLVMCreateMemoryBufferWithMemoryRangeCopy(bytes.data(), bytes.size(), "dai-shard");
            LLVMModuleRef module = nullptr;
            char* bufferError = nullptr;
            if (LLVMParseBitcodeInContext2(context, buffer, &module)) {
                error = bufferError ? bufferError : "cannot read the module back";
                if (bufferError) LLVMDisposeMessage(bufferError);
                LLVMContextDispose(context);
                return;
            }
            if (bufferError) LLVMDisposeMessage(bufferError);

            // Functions and globals of other shards stay in the module for
            // reference, but never end up in this object (the shard that owns
            // them defines them). At -O0 "available_externally" is all that is
            // needed, because the back end skips those bodies. An optimizing
            // shard would run the whole pipeline over every foreign body too,
            // once per shard, so only small bodies (the ones worth inlining
            // across shards) stay as imports; the rest become declarations.
            bool optimizing = optimizationLevel_ > 0;
            constexpr uint64_t kImportBudget = 120;
            std::vector<LLVMValueRef> droppedBodies;
            for (LLVMValueRef fn = LLVMGetFirstFunction(module); fn;
                 fn = LLVMGetNextFunction(fn)) {
                if (LLVMCountBasicBlocks(fn) == 0) continue;
                const char* name = LLVMGetValueName(fn);
                auto owner = name ? owners.find(name) : owners.end();
                bool mine = owner != owners.end() && owner->second == index;
                if (mine) {
                    LLVMSetLinkage(fn, LLVMExternalLinkage);
                    continue;
                }
                auto weight = name ? weights.find(name) : weights.end();
                if (!optimizing || (weight != weights.end() && weight->second <= kImportBudget)) {
                    LLVMSetLinkage(fn, LLVMAvailableExternallyLinkage);
                    continue;
                }
                droppedBodies.push_back(fn);
            }
            for (LLVMValueRef fn : droppedBodies) {
                std::string name = LLVMGetValueName(fn);
                LLVMTypeRef fnTy = LLVMGlobalGetValueType(fn);
                // Free the name first: LLVMAddFunction renames the declaration
                // when a global with the same name is still in the module.
                LLVMSetValueName2(fn, "", 0);
                LLVMValueRef decl = LLVMAddFunction(module, name.c_str(), fnTy);
                LLVMReplaceAllUsesWith(fn, decl);
                LLVMDeleteFunction(fn);
            }
            for (LLVMValueRef global = LLVMGetFirstGlobal(module); global;
                 global = LLVMGetNextGlobal(global)) {
                if (LLVMIsDeclaration(global)) continue;
                LLVMSetLinkage(global, index == 0 ? LLVMExternalLinkage
                                                  : LLVMAvailableExternallyLinkage);
            }

            LLVMTargetRef threadTarget = nullptr;
            char* targetError = nullptr;
            if (LLVMGetTargetFromTriple(triple.c_str(), &threadTarget, &targetError)) {
                error = targetError ? targetError : "cannot initialize the native target";
                if (targetError) LLVMDisposeMessage(targetError);
            } else {
                LLVMTargetMachineRef machine = LLVMCreateTargetMachine(
                    threadTarget, triple.c_str(), "generic", "", codeGenLevel,
                    LLVMRelocDefault, LLVMCodeModelDefault);
                if (!machine) {
                    error = "cannot create a target machine";
                } else {
                    std::vector<char> fileName(paths[index].begin(), paths[index].end());
                    fileName.push_back('\0');
                    char* emitError = nullptr;
                    if (LLVMTargetMachineEmitToFile(machine, module, fileName.data(),
                                                    LLVMObjectFile, &emitError)) {
                        error = emitError ? emitError : "cannot write the object file";
                    }
                    if (emitError) LLVMDisposeMessage(emitError);
                    LLVMDisposeTargetMachine(machine);
                }
            }
            LLVMDisposeModule(module);
            LLVMContextDispose(context);
        });
    }
    for (auto& thread : threads) thread.join();
    for (const std::string& error : errors) {
        if (!error.empty()) throw CompileError(SourceLoc{}, error);
    }
    return paths;
}

std::string Codegen::dumpIR() {
    char* text = LLVMPrintModuleToString(module_);
    std::string result = text ? text : "";
    LLVMDisposeMessage(text);
    return result;
}

bool Codegen::needsStaticLink(const Program& program) {
    for (const auto& proc : program.procs) {
        if (!proc->isForeign) continue;
        if (proc->isPolyTemplate ||
            (proc->hasCompileTimeParams() && !proc->isPolyInstance)) {
            continue;
        }
        if (proc->ownerStruct && proc->ownerStruct->isPolyTemplate && !proc->isPolyInstance) {
            continue;
        }
        if (resolveProcLibrary(program, proc.get()).noDll) return true;
    }
    return false;
}

std::vector<std::string> Codegen::foreignLibraries() const {
    std::vector<std::string> libraries;
    for (const ForeignRef& ref : foreignFns_) {
        if (ref.library.empty()) continue;
        if (std::find(libraries.begin(), libraries.end(), ref.library) != libraries.end()) {
            continue;
        }
        libraries.push_back(ref.library);
    }
    return libraries;
}

// The backend lowers "llvm.memset" and large stack frames to calls to the C
// runtime ("memset", "__chkstk"). The JIT cannot resolve those helpers, so the
// module defines them itself: a byte loop for "memset"/"memcpy", and a no-op
// stack probe (the JIT runs on the compiler's committed 32 MB stack).
void Codegen::defineRuntimeHelpers() {
    LLVMTypeRef i8Ty = LLVMInt8TypeInContext(context_);
    LLVMTypeRef i32Ty = LLVMInt32TypeInContext(context_);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    LLVMTypeRef memsetParams[] = {ptrTy, i32Ty, i64Ty};
    LLVMTypeRef memcpyParams[] = {ptrTy, ptrTy, i64Ty};
    LLVMTypeRef memsetTy = LLVMFunctionType(ptrTy, memsetParams, 3, 0);
    LLVMTypeRef memcpyTy = LLVMFunctionType(ptrTy, memcpyParams, 3, 0);
    LLVMValueRef zero = LLVMConstInt(i64Ty, 0, 0);
    LLVMValueRef one = LLVMConstInt(i64Ty, 1, 0);

    auto addByteLoop = [&](const char* name, LLVMTypeRef fnType, bool fill) {
        // The prelude declares "memset"/"memcpy" as #intrinsic procedures, so
        // the module usually holds a declaration we only need to give a body.
        LLVMValueRef fn = LLVMGetNamedFunction(module_, name);
        if (fn) {
            if (LLVMCountBasicBlocks(fn) > 0) return;
        } else {
            fn = LLVMAddFunction(module_, name, fnType);
        }
        LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(context_, fn, "entry");
        LLVMBasicBlockRef loop = LLVMAppendBasicBlockInContext(context_, fn, "loop");
        LLVMBasicBlockRef done = LLVMAppendBasicBlockInContext(context_, fn, "done");
        LLVMPositionBuilderAtEnd(builder_, entry);
        LLVMValueRef dst = LLVMGetParam(fn, 0);
        LLVMValueRef src = LLVMGetParam(fn, 1);
        LLVMValueRef count = LLVMGetParam(fn, 2);
        LLVMValueRef byte = nullptr;
        if (fill && LLVMTypeOf(src) != i8Ty) {
            byte = LLVMBuildTrunc(builder_, src, i8Ty, "byte");
        } else if (fill) {
            byte = src;
        }
        LLVMTypeRef returnType = LLVMGetReturnType(LLVMGlobalGetValueType(fn));
        LLVMValueRef empty = LLVMBuildICmp(builder_, LLVMIntEQ, count, zero, "");
        LLVMBuildCondBr(builder_, empty, done, loop);
        LLVMPositionBuilderAtEnd(builder_, loop);
        LLVMValueRef index = LLVMBuildPhi(builder_, i64Ty, "index");
        LLVMValueRef dstPtr = LLVMBuildGEP2(builder_, i8Ty, dst, &index, 1, "");
        if (fill) {
            LLVMBuildStore(builder_, byte, dstPtr);
        } else {
            LLVMValueRef srcPtr = LLVMBuildGEP2(builder_, i8Ty, src, &index, 1, "");
            LLVMBuildStore(builder_, LLVMBuildLoad2(builder_, i8Ty, srcPtr, ""), dstPtr);
        }
        LLVMValueRef next = LLVMBuildAdd(builder_, index, one, "");
        LLVMAddIncoming(index, &zero, &entry, 1);
        LLVMAddIncoming(index, &next, &loop, 1);
        LLVMValueRef more = LLVMBuildICmp(builder_, LLVMIntULT, next, count, "");
        LLVMBuildCondBr(builder_, more, loop, done);
        LLVMPositionBuilderAtEnd(builder_, done);
        if (LLVMGetTypeKind(returnType) == LLVMVoidTypeKind) {
            LLVMBuildRetVoid(builder_);
        } else {
            LLVMBuildRet(builder_, dst);
        }
    };

    addByteLoop("memset", memsetTy, true);
    addByteLoop("memcpy", memcpyTy, false);

    if (sizeof(void*) == 8 && !LLVMGetNamedFunction(module_, "__chkstk")) {
        LLVMValueRef probe = LLVMAddFunction(
            module_, "__chkstk",
            LLVMFunctionType(LLVMVoidTypeInContext(context_), nullptr, 0, 0));
        LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(context_, probe, "entry");
        LLVMPositionBuilderAtEnd(builder_, entry);
        LLVMBuildRetVoid(builder_);
    }
}

// Gives "fn" a body that forwards to the host function whose address is later
// stored in "@<name>.import". The JIT cannot resolve external calls through the
// process symbol table, so host code is reached through this slot instead.
void Codegen::defineImportThunk(LLVMValueRef fn) {
    if (!fn || LLVMCountBasicBlocks(fn) != 0) return;
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    std::string slotName = std::string(LLVMGetValueName(fn)) + ".import";
    LLVMValueRef slot = LLVMGetNamedGlobal(module_, slotName.c_str());
    if (!slot) {
        slot = LLVMAddGlobal(module_, ptrTy, slotName.c_str());
        LLVMSetInitializer(slot, LLVMConstNull(ptrTy));
    }

    LLVMTypeRef fnType = LLVMGlobalGetValueType(fn);
    LLVMTypeRef returnType = LLVMGetReturnType(fnType);
    unsigned count = LLVMCountParams(fn);
    std::vector<LLVMValueRef> args;
    args.reserve(count);
    for (unsigned i = 0; i < count; ++i) args.push_back(LLVMGetParam(fn, i));

    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(context_, fn, "entry");
    LLVMPositionBuilderAtEnd(builder_, entry);
    LLVMValueRef target = LLVMBuildLoad2(builder_, ptrTy, slot, "target");
    LLVMValueRef result = LLVMBuildCall2(builder_, fnType, target,
                                         args.empty() ? nullptr : args.data(), count, "");
    if (LLVMGetTypeKind(returnType) == LLVMVoidTypeKind) {
        LLVMBuildRetVoid(builder_);
    } else {
        LLVMBuildRet(builder_, result);
    }
}

int Codegen::run() {
    if (!generated_) generate();

    LLVMInitializeNativeTarget();
    LLVMInitializeNativeAsmPrinter();
    LLVMInitializeNativeAsmParser();
    LLVMLinkInMCJIT();

#ifdef _WIN32
    // MCJIT resolves symbols the generated code needs (memset, __chkstk, ...)
    // through the process, which only sees symbols from libraries loaded this
    // way.
    LLVMLoadLibraryPermanently("ucrtbase.dll");
    LLVMLoadLibraryPermanently("vcruntime140.dll");
    LLVMLoadLibraryPermanently("msvcp140.dll");
#else
    LLVMLoadLibraryPermanently(nullptr);
#endif
    defineRuntimeHelpers();

    char* triple = LLVMGetDefaultTargetTriple();
    LLVMTargetRef target = nullptr;
    char* error = nullptr;
    if (LLVMGetTargetFromTriple(triple, &target, &error)) {
        std::string message = error ? error : "unknown target error";
        LLVMDisposeMessage(error);
        LLVMDisposeMessage(triple);
        throw CompileError(SourceLoc{}, "cannot initialize the native target: " + message);
    }

    LLVMTargetMachineRef targetMachine =
        LLVMCreateTargetMachine(target, triple, "generic", "",
                                LLVMCodeGenLevelDefault, LLVMRelocDefault,
                                LLVMCodeModelJITDefault);
    win64CAbi_ = std::strstr(triple, "windows") != nullptr &&
                 (std::strstr(triple, "x86_64") != nullptr ||
                  std::strstr(triple, "amd64") != nullptr);
    LLVMDisposeMessage(triple);
    if (!targetMachine) {
        throw CompileError(SourceLoc{}, "cannot create a target machine");
    }
    LLVMSetModuleDataLayout(module_, LLVMCreateTargetDataLayout(targetMachine));

    prepareImports();

    error = nullptr;
    if (LLVMCreateExecutionEngineForModule(&engine_, module_, &error)) {
        std::string message = error ? error : "unknown JIT error";
        LLVMDisposeMessage(error);
        LLVMDisposeTargetMachine(targetMachine);
        throw CompileError(SourceLoc{}, "cannot create the JIT: " + message);
    }
    LLVMDisposeTargetMachine(targetMachine);

    bindImports();
    // "program_entry" performs the same startup as the module's system entry
    // point: global initialization, runtime allocator wiring, "#run" blocks and
    // finally the program's entry procedure.
    using EntryFn = int (*)();
    EntryFn entry = reinterpret_cast<EntryFn>(LLVMGetFunctionAddress(engine_, "program_entry"));
    if (entry) return entry();
    return 0;
}

void Codegen::prepareImports() {
    for (auto& binding : runtimeBindings_) {
        defineImportThunk(binding.first);
        importAddresses_.emplace_back(binding.first, binding.second);
    }

    // Helpers implemented in runtime.cpp are linked into the executable but
    // are not exported, so map them explicitly instead of searching DLLs.
    auto ownRuntime = [](const std::string& symbol) -> void* {
        if (symbol == "__dai_build_add_executable")
            return reinterpret_cast<void*>(&__dai_build_add_executable);
        if (symbol == "__dai_assert_fail")
            return reinterpret_cast<void*>(&__dai_assert_fail);
        if (symbol == "__dai_time_ns") return reinterpret_cast<void*>(&__dai_time_ns);
        if (symbol == "__dai_seconds_since_init")
            return reinterpret_cast<void*>(&__dai_seconds_since_init);
        if (symbol == "__dai_sin") return reinterpret_cast<void*>(&__dai_sin);
        if (symbol == "__dai_cos") return reinterpret_cast<void*>(&__dai_cos);
        if (symbol == "__dai_tan") return reinterpret_cast<void*>(&__dai_tan);
        if (symbol == "__dai_atan2") return reinterpret_cast<void*>(&__dai_atan2);
        if (symbol == "__dai_pow") return reinterpret_cast<void*>(&__dai_pow);
        if (symbol == "__dai_sqrt") return reinterpret_cast<void*>(&__dai_sqrt);
        if (symbol == "__dai_sleep_ms") return reinterpret_cast<void*>(&__dai_sleep_ms);
        if (symbol == "__dai_current_time_seconds")
            return reinterpret_cast<void*>(&__dai_current_time_seconds);
        if (symbol == "__dai_localtime64")
            return reinterpret_cast<void*>(&__dai_localtime64);
        if (symbol == "__dai_gmtime64")
            return reinterpret_cast<void*>(&__dai_gmtime64);
        if (symbol == "__dai_compiler_create_workspace")
            return reinterpret_cast<void*>(&__dai_compiler_create_workspace);
        if (symbol == "__dai_compiler_destroy_workspace")
            return reinterpret_cast<void*>(&__dai_compiler_destroy_workspace);
        if (symbol == "__dai_compiler_begin_intercept")
            return reinterpret_cast<void*>(&__dai_compiler_begin_intercept);
        if (symbol == "__dai_compiler_end_intercept")
            return reinterpret_cast<void*>(&__dai_compiler_end_intercept);
        if (symbol == "__dai_compiler_set_output")
            return reinterpret_cast<void*>(&__dai_compiler_set_output);
        if (symbol == "__dai_compiler_set_paths")
            return reinterpret_cast<void*>(&__dai_compiler_set_paths);
        if (symbol == "__dai_compiler_clear_import_paths")
            return reinterpret_cast<void*>(&__dai_compiler_clear_import_paths);
        if (symbol == "__dai_compiler_add_build_string")
            return reinterpret_cast<void*>(&__dai_compiler_add_build_string);
        if (symbol == "__dai_compiler_set_entry_point")
            return reinterpret_cast<void*>(&__dai_compiler_set_entry_point);
        if (symbol == "__dai_compiler_set_optimization")
            return reinterpret_cast<void*>(&__dai_compiler_set_optimization);
        if (symbol == "__dai_compiler_add_import_path")
            return reinterpret_cast<void*>(&__dai_compiler_add_import_path);
        if (symbol == "__dai_compiler_remap_import")
            return reinterpret_cast<void*>(&__dai_compiler_remap_import);
        if (symbol == "__dai_compiler_add_build_file")
            return reinterpret_cast<void*>(&__dai_compiler_add_build_file);
        if (symbol == "__dai_compiler_wait_message")
            return reinterpret_cast<void*>(&__dai_compiler_wait_message);
        if (symbol == "__dai_format_int") return reinterpret_cast<void*>(&__dai_format_int);
        if (symbol == "__dai_format_float") return reinterpret_cast<void*>(&__dai_format_float);
        if (symbol == "__dai_random_next") return reinterpret_cast<void*>(&__dai_random_next);
        if (symbol == "__dai_random_seed") return reinterpret_cast<void*>(&__dai_random_seed);
        if (symbol == "__dai_to_c_string") return reinterpret_cast<void*>(&__dai_to_c_string);
        if (symbol == "__dai_c_style_strlen")
            return reinterpret_cast<void*>(&__dai_c_style_strlen);
        if (symbol == "__dai_memcmp") return reinterpret_cast<void*>(&__dai_memcmp);
        if (symbol == "__dai_file_open") return reinterpret_cast<void*>(&__dai_file_open);
        if (symbol == "__dai_file_length") return reinterpret_cast<void*>(&__dai_file_length);
        if (symbol == "__dai_file_set_position")
            return reinterpret_cast<void*>(&__dai_file_set_position);
        if (symbol == "__dai_file_write") return reinterpret_cast<void*>(&__dai_file_write);
        if (symbol == "__dai_file_read") return reinterpret_cast<void*>(&__dai_file_read);
        if (symbol == "__dai_file_close") return reinterpret_cast<void*>(&__dai_file_close);
        if (symbol == "__dai_write_entire_file")
            return reinterpret_cast<void*>(&__dai_write_entire_file);
        if (symbol == "__dai_read_entire_file")
            return reinterpret_cast<void*>(&__dai_read_entire_file);
        if (symbol == "__dai_make_directory")
            return reinterpret_cast<void*>(&__dai_make_directory);
        if (symbol == "__dai_file_exists") return reinterpret_cast<void*>(&__dai_file_exists);
        if (symbol == "__dai_file_delete") return reinterpret_cast<void*>(&__dai_file_delete);
        if (symbol == "__dai_file_modtime_and_size")
            return reinterpret_cast<void*>(&__dai_file_modtime_and_size);
        if (symbol == "__dai_thread_create")
            return reinterpret_cast<void*>(&__dai_thread_create);
        if (symbol == "__dai_thread_join") return reinterpret_cast<void*>(&__dai_thread_join);
        if (symbol == "__dai_mutex_create") return reinterpret_cast<void*>(&__dai_mutex_create);
        if (symbol == "__dai_mutex_lock") return reinterpret_cast<void*>(&__dai_mutex_lock);
        if (symbol == "__dai_mutex_unlock") return reinterpret_cast<void*>(&__dai_mutex_unlock);
        if (symbol == "__dai_mutex_destroy")
            return reinterpret_cast<void*>(&__dai_mutex_destroy);
        if (symbol == "__dai_copy_file") return reinterpret_cast<void*>(&__dai_copy_file);
        if (symbol == "__dai_delete_directory")
            return reinterpret_cast<void*>(&__dai_delete_directory);
        if (symbol == "__dai_list_directory")
            return reinterpret_cast<void*>(&__dai_list_directory);
        if (symbol == "__dai_free_directory_listing")
            return reinterpret_cast<void*>(&__dai_free_directory_listing);
        if (symbol == "__dai_executable_path")
            return reinterpret_cast<void*>(&__dai_executable_path);
        if (symbol == "__dai_set_working_directory")
            return reinterpret_cast<void*>(&__dai_set_working_directory);
        if (symbol == "__dai_get_working_directory")
            return reinterpret_cast<void*>(&__dai_get_working_directory);
        return nullptr;
    };

    for (ForeignRef& ref : foreignFns_) {
        void* address = ownRuntime(ref.symbol);
        if (!address) address = findForeignAddress(ref.library, ref.symbol);
        if (!address) {
            // Imported modules often declare foreign procedures they never
            // call; those do not need to resolve.
            if (!LLVMGetFirstUse(ref.fn)) continue;
            throw CompileError(SourceLoc{},
                               "cannot resolve foreign symbol '" + ref.symbol + "'" +
                                   (ref.library.empty() ? std::string()
                                                        : " (library '" + ref.library + "')"));
        }
        defineImportThunk(ref.fn);
        importAddresses_.emplace_back(ref.fn, address);
    }
}

void Codegen::bindImports() {
    for (auto& item : importAddresses_) {
        std::string slotName = std::string(LLVMGetValueName(item.first)) + ".import";
        uint64_t address = LLVMGetGlobalValueAddress(engine_, slotName.c_str());
        if (!address) continue;
        *reinterpret_cast<void**>(static_cast<uintptr_t>(address)) = item.second;
    }
}

// ---------------------------------------------------------------------------
// Expressions
// ---------------------------------------------------------------------------

LLVMValueRef Codegen::genIdent(IdentExpr* expr) {
    if (expr->isType) {
        // A type name used as a "Type" value yields its runtime descriptor;
        // in a string context it is the type's printed name.
        if (expr->type && expr->type->kind == TypeKind::TypeInfo && expr->typeValue) {
            return LLVMConstPtrToInt(typeDescriptor(expr->typeValue),
                                     llvmType(expr->type));
        }
        return stringConstant(expr->typeNameText);
    }
    if (expr->isConstant) {
        if (expr->constantIsString) return stringConstant(expr->constantString);
        if (expr->constantIsFloat) {
            return LLVMConstReal(llvmType(expr->type), expr->constantFloat);
        }
        // A pointer constant ("CurrentProcess := cast(*void) -1") is an
        // integer constant converted to the pointer type.
        if (expr->type && (expr->type->kind == TypeKind::Pointer ||
                           expr->type->kind == TypeKind::Proc)) {
            LLVMValueRef bits = constInt(types_.intType(64, true), expr->constantInt);
            return LLVMBuildIntToPtr(builder_, bits, llvmType(expr->type), expr->name.c_str());
        }
        return constInt(expr->type, expr->constantInt);
    }
    if (expr->isEnumValue) {
        return constInt(expr->type, expr->enumValue);
    }
    if (expr->type && expr->type->kind == TypeKind::Void) return nullptr;
    if (expr->var) {
        if (expr->type && expr->type->kind == TypeKind::Code) {
            return constInt(types_.intType(64, true), 0);
        }
        if (expr->type && expr->type->kind == TypeKind::TypeInfo) {
            // A "Type" value that names a known type is its descriptor.
            if (expr->var->reflectedType) {
                return LLVMConstPtrToInt(typeDescriptor(expr->var->reflectedType),
                                         llvmType(expr->type));
            }
            LLVMValueRef addr = varAddr(expr->var);
            return LLVMBuildLoad2(builder_, llvmType(expr->type), addr, expr->name.c_str());
        }
        // A struct-body constant ("default_allocator :: Allocator.{...}") is a
        // value, not storage: build it at the use site. Its static global is
        // only filled by "__dai_globals_init", which runs after
        // "__jai_runtime_init" builds the context from these constants.
        VarDecl* var = expr->var;
        if (var->init && var->isGlobal && var->name.rfind("__static_", 0) == 0 &&
            staticConstInlining_.count(var) == 0) {
            staticConstInlining_.insert(var);
            LLVMValueRef value = genExpr(var->init.get());
            staticConstInlining_.erase(var);
            if (value) return convert(value, var->init->type, expr->type);
        }
        LLVMValueRef addr = varAddr(expr->var);
        return LLVMBuildLoad2(builder_, llvmType(expr->type), addr, expr->name.c_str());
    }
    if (expr->proc) {
        auto wrapper = ccallWrappers_.find(expr->proc);
        if (wrapper != ccallWrappers_.end()) return wrapper->second;
        if (LLVMValueRef fn = functionFor(expr->proc)) {
            if (LLVMValueRef value = ensureValueWrapper(expr->proc)) return value;
            return fn;
        }
    }
    if (expr->usingBase) {
        LLVMValueRef addr = genAddr(static_cast<Expr*>(expr));
        return LLVMBuildLoad2(builder_, llvmType(expr->type), addr, expr->name.c_str());
    }
    throw CompileError(expr->loc, "cannot use '" + expr->name + "' as a value");
}

LLVMValueRef Codegen::genAddr(Expr* expr) {
    if (auto* ident = dynamic_cast<IdentExpr*>(expr)) {
        if (ident->usingBase) {
            Type* baseType = ident->usingBase->type;
            LLVMValueRef base = nullptr;
            if (baseType && baseType->kind == TypeKind::Pointer) {
                base = genExpr(ident->usingBase);
                baseType = baseType->elem;
            } else {
                base = genAddr(ident->usingBase);
            }
            StructDecl* decl = baseType ? baseType->structDecl : nullptr;
            if (!decl) throw CompileError(expr->loc, "bad 'using' base");
            int64_t offset = 0;
            StructDecl* current = decl;
            for (int index : ident->usingPath) {
                if (!current || index < 0 ||
                    static_cast<size_t>(index) >= current->fields.size()) {
                    throw CompileError(expr->loc, "bad using field");
                }
                offset += current->fields[static_cast<size_t>(index)].offset;
                Type* fieldType = current->fields[static_cast<size_t>(index)].type;
                current = fieldType && fieldType->kind == TypeKind::Struct
                              ? fieldType->structDecl
                              : nullptr;
            }
            LLVMValueRef indices[1] = {LLVMConstInt(LLVMInt64TypeInContext(context_),
                                                    static_cast<uint64_t>(offset), 0)};
            return LLVMBuildGEP2(builder_, LLVMInt8TypeInContext(context_), base, indices, 1,
                                 "");
        }
        if (!ident->var) {
            if (std::getenv("DAI_TRACE_CODEGEN")) {
                std::fprintf(stderr, "[genaddr] name=%s isType=%d typeValue=%s\n",
                             ident->name.c_str(), ident->isType ? 1 : 0,
                             ident->typeValue ? typeName(ident->typeValue).c_str() : "null");
            }
            throw CompileError(expr->loc, "'" + ident->name + "' has no address");
        }
        return varAddr(ident->var);
    }

    // A struct or array literal materialized as a temporary, so "*T.{...}"
    // produces the address of a real instance.
    if (auto* lit = dynamic_cast<StructLitExpr*>(expr)) {
        if (!lit->type) throw CompileError(expr->loc, "unsized struct literal");
        LLVMValueRef slot = entryAlloca(llvmType(lit->type), ".templit");
        LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(lit->type)));
        LLVMBuildStore(builder_, genStructLiteral(lit), slot);
        return slot;
    }
    if (auto* lit = dynamic_cast<ArrayLitExpr*>(expr)) {
        if (!lit->type) throw CompileError(expr->loc, "unsized array literal");
        LLVMValueRef slot = entryAlloca(llvmType(lit->type), ".temparr");
        LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(lit->type)));
        LLVMBuildStore(builder_, genArrayLiteral(lit), slot);
        return slot;
    }

    if (auto* member = dynamic_cast<MemberExpr*>(expr)) {
        if (member->moduleVar) return varAddr(member->moduleVar);
        if (member->isNotesList) {
            // "member.notes" folds to an array of note strings; iterating it
            // needs an addressable copy.
            LLVMValueRef slot = entryAlloca(llvmType(member->type), ".noteslist");
            LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(member->type)));
            LLVMBuildStore(builder_, genMember(member), slot);
            return slot;
        }
        if (member->isReflection && member->type) {
            // A reflection placeholder has no storage of its own; an
            // address-taken copy keeps the constant the member folds to.
            LLVMValueRef slot = entryAlloca(llvmType(member->type), ".reflecttmp");
            LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(member->type)));
            LLVMValueRef value = member->type->kind == TypeKind::String
                                     ? stringConstant(member->reflectionString)
                                     : genMember(member);
            LLVMBuildStore(builder_, value, slot);
            return slot;
        }
        // "arr[i].field" where arr is an array-of-SOA: the fields of an element
        // are scattered across per-field arrays, so compute the address directly.
        if (auto* index = dynamic_cast<IndexExpr*>(member->base.get())) {
            if (index->isSoaIndex) {
                if (member->fieldIndex < 0) {
                    throw CompileError(expr->loc,
                                       "'using' fields are not supported on an SOA element");
                }
                return soaFieldAddr(index, static_cast<size_t>(member->fieldIndex));
            }
        }
        Type* baseType = member->base->type;
        LLVMValueRef baseAddr = nullptr;
        if (baseType && baseType->kind == TypeKind::Pointer) {
            baseAddr = genExpr(member->base.get());
            baseType = baseType->elem;
        } else if (isAddressable(member->base.get())) {
            baseAddr = genAddr(member->base.get());
        } else {
            // A member of a temporary, e.g. "find(...).array".
            LLVMValueRef slot = entryAlloca(llvmType(baseType), ".membertmp");
            LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(baseType)));
            LLVMBuildStore(builder_, genExpr(member->base.get()), slot);
            baseAddr = slot;
        }
        if (!baseType) throw CompileError(expr->loc, "member access on an unknown type");

        // "arr.data" on a fixed array is the address of the array itself.
        if (member->isData && baseType->kind == TypeKind::Array) return baseAddr;

        if (member->isDynAllocator) {
            // The header is {count, data, allocated, allocator}; every array
            // keeps its own allocator so arrays with different allocators can
            // live side by side (a pool-backed one next to a context one).
            return LLVMBuildStructGEP2(builder_, llvmType(baseType), baseAddr, 3, "allocator");
        }
        if (baseType->kind == TypeKind::String || baseType->kind == TypeKind::Slice ||
            baseType->kind == TypeKind::DynArray) {
            Type* agg = baseType->kind == TypeKind::String ? types_.stringType() : baseType;
            unsigned index = member->isCount ? 0u : member->isAllocated ? 2u : 1u;
            return LLVMBuildStructGEP2(builder_, llvmType(agg), baseAddr, index, "");
        }
        if (baseType->kind == TypeKind::Any) {
            unsigned index = member->name == "value_pointer" ? 1u : 0u;
            return LLVMBuildStructGEP2(builder_, llvmType(baseType), baseAddr, index, "");
        }
        if (baseType->kind == TypeKind::Struct) {
            StructDecl* decl = baseType->structDecl;
            int64_t offset = 0;
            if (!member->fieldPath.empty()) {
                StructDecl* current = decl;
                for (int index : member->fieldPath) {
                    if (!current || index < 0 ||
                        static_cast<size_t>(index) >= current->fields.size()) {
                        throw CompileError(expr->loc, "bad struct field");
                    }
                    offset += current->fields[static_cast<size_t>(index)].offset;
                    Type* fieldType = current->fields[static_cast<size_t>(index)].type;
                    current = fieldType && fieldType->kind == TypeKind::Struct
                                  ? fieldType->structDecl
                                  : nullptr;
                }
            } else {
                if (member->fieldIndex < 0 ||
                    static_cast<size_t>(member->fieldIndex) >= decl->fields.size()) {
                    throw CompileError(expr->loc, "bad struct field");
                }
                offset = decl->fields[static_cast<size_t>(member->fieldIndex)].offset;
            }
            LLVMValueRef indices[1] = {
                LLVMConstInt(LLVMInt64TypeInContext(context_), static_cast<uint64_t>(offset), 0)};
            return LLVMBuildGEP2(builder_, LLVMInt8TypeInContext(context_), baseAddr, indices, 1,
                                 "");
        }
        throw CompileError(expr->loc, "cannot take the address of this member");
    }

    if (auto* index = dynamic_cast<IndexExpr*>(expr)) {
        if (index->isSoaIndex) {
            throw CompileError(expr->loc,
                               "an element of an SOA array has no single address; "
                               "access its fields directly");
        }
        // "operator *[]" already yields the element's address.
        if (index->overload && index->pointerIndex) {
            return genIndexCall(index->overload, index, nullptr);
        }
        Type* baseType = index->base->type;
        LLVMValueRef dataPtr = nullptr;
        Type* elem = nullptr;

        if (baseType->kind == TypeKind::Array) {
            dataPtr = genAddr(index->base.get());
            elem = baseType->elem;
        } else if (baseType->kind == TypeKind::Pointer) {
            dataPtr = genExpr(index->base.get());
            elem = baseType->elem;
        } else if (baseType->kind == TypeKind::Slice ||
                   baseType->kind == TypeKind::DynArray ||
                   baseType->kind == TypeKind::String) {
            LLVMValueRef aggregate = genExpr(index->base.get());
            dataPtr = LLVMBuildExtractValue(builder_, aggregate, 1, "data");
            elem = baseType->kind == TypeKind::String
                       ? types_.intType(8, false)
                       : baseType->elem;
        } else if (baseType->kind == TypeKind::Struct && baseType->structDecl &&
                   baseType->structDecl->polyTypeBindings.count("T") != 0 &&
                   baseType->structDecl->polyIntBindings.count("N") != 0 &&
                   baseType->structDecl->fields.size() == 1) {
            // A SIMD vector ("Vector(u8, 16)"): lane i lives in its "lanes"
            // array, the struct's only field, so the vector's address is the
            // address of lane 0.
            elem = baseType->structDecl->polyTypeBindings.at("T");
            dataPtr = genAddr(index->base.get());
        } else {
            throw CompileError(expr->loc,
                               "cannot index a value of type " + typeName(baseType));
        }

        LLVMValueRef idx = genExpr(index->index.get());
        idx = convert(idx, index->index->type, types_.intType(64, true));
        return LLVMBuildGEP2(builder_, llvmType(elem), dataPtr, &idx, 1, "");
    }

    if (auto* unary = dynamic_cast<UnaryExpr*>(expr)) {
        if (unary->op == Tok::Shl) return genExpr(unary->operand.get());
    }

    // Address of an rvalue ("*cast(u8) it"): materialize a temporary so the
    // caller has storage to point at.
    if (expr->type) {
        LLVMValueRef slot = entryAlloca(llvmType(expr->type), ".addr.tmp");
        LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(expr->type)));
        LLVMValueRef value = genExpr(expr);
        if (value) LLVMBuildStore(builder_, value, slot);
        return slot;
    }

    throw CompileError(expr->loc, "expression is not addressable");
}

LLVMValueRef Codegen::genMember(MemberExpr* expr) {
    // A field of type "void" has no value to load ("entry.value" in a
    // Table(Key, void) instantiation): keep the base's side effects only.
    if (expr->type && expr->type->kind == TypeKind::Void) {
        if (expr->base) genExpr(expr->base.get());
        return nullptr;
    }
    if (expr->valueArray) return genExpr(expr->valueArray.get());
    if (expr->isConstant) {
        if (expr->constantIsString) return stringConstant(expr->constantString);
        if (expr->constantIsFloat) {
            return LLVMConstReal(llvmType(expr->type), expr->constantFloat);
        }
        // A pointer constant ("CurrentProcess := cast(*void) -1") is an
        // integer constant converted to the pointer type.
        if (expr->type && (expr->type->kind == TypeKind::Pointer ||
                           expr->type->kind == TypeKind::Proc)) {
            LLVMValueRef bits = constInt(types_.intType(64, true), expr->constantInt);
            return LLVMBuildIntToPtr(builder_, bits, llvmType(expr->type), expr->name.c_str());
        }
        return constInt(expr->type, expr->constantInt);
    }
    if (expr->moduleVar) {
        LLVMValueRef slot = varAddr(expr->moduleVar);
        return LLVMBuildLoad2(builder_, llvmType(expr->type), slot, "");
    }
    if (expr->moduleProc) {
        // "Mod.proc" used as a function pointer.
        auto wrapper = ccallWrappers_.find(expr->moduleProc);
        if (wrapper != ccallWrappers_.end()) return wrapper->second;
        if (LLVMValueRef fn = procValueFunction(expr->moduleProc)) {
            if (LLVMValueRef value = ensureValueWrapper(expr->moduleProc)) return value;
            return fn;
        }
        if (std::getenv("DAI_TRACE_CODEGEN")) {
            std::fprintf(stderr, "[genmember] name=%s moduleProc=%s no function\n",
                         expr->name.c_str(), expr->moduleProc->name.c_str());
        }
    }
    if (expr->isNotesList) {
        // Compile-time notes folded into an array of string constants.
        int64_t count = expr->type && expr->type->kind == TypeKind::Array ? expr->type->count : 0;
        LLVMValueRef value = LLVMGetUndef(llvmType(expr->type));
        for (int64_t i = 0; i < count; ++i) {
            std::string text = static_cast<size_t>(i) < expr->notes.size()
                                   ? expr->notes[static_cast<size_t>(i)]
                                   : std::string();
            value = LLVMBuildInsertValue(builder_, value, stringConstant(text),
                                         static_cast<unsigned>(i), "");
        }
        return value;
    }
    if (expr->isType) {
        if (expr->type && expr->type->kind == TypeKind::TypeInfo && expr->typeValue) {
            return LLVMConstPtrToInt(typeDescriptor(expr->typeValue),
                                     llvmType(expr->type));
        }
        return stringConstant(expr->typeNameText);
    }
    if (expr->isReflection) {
        // A "Type" value only known at run time ("cast(*Type_Info) T" inside a
        // procedure taking "T: Type"): the descriptor really exists then, so
        // read its generic head fields instead of the check-time placeholder.
        Type* dynBase = expr->base ? expr->base->type : nullptr;
        bool descriptorPointer = false;
        bool descriptorValue = dynBase && dynBase->kind == TypeKind::TypeInfo;
        if (dynBase && dynBase->kind == TypeKind::Pointer && dynBase->elem) {
            Type* elem = dynBase->elem;
            descriptorPointer =
                elem->kind == TypeKind::TypeInfo ||
                (elem->kind == TypeKind::Struct && elem->name.rfind("Type_Info", 0) == 0);
        }
        if (expr->reflectionDynamic && (descriptorPointer || descriptorValue)) {
            LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
            LLVMTypeRef i8Ty = LLVMInt8TypeInContext(context_);
            LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
            LLVMValueRef descriptor = genExpr(expr->base.get());
            if (descriptorValue) {
                // A "Type" value is the descriptor's address as an integer.
                descriptor = LLVMBuildIntToPtr(builder_, descriptor, ptrTy, "descriptor");
            }
            auto loadField = [&](int64_t offset, LLVMTypeRef fieldType,
                                 const char* name) {
                LLVMValueRef index = LLVMConstInt(i64Ty, static_cast<uint64_t>(offset), 0);
                LLVMValueRef slot = LLVMBuildGEP2(builder_, i8Ty, descriptor, &index, 1, "");
                return LLVMBuildLoad2(builder_, fieldType, slot, name);
            };
            if (expr->name == "names" || expr->name == "values") {
                // names: {count@40, data@48}; values: {count@56, data@64} in
                // the enum's runtime descriptor; both use the slice layout.
                bool names = expr->name == "names";
                LLVMValueRef count = loadField(names ? 40 : 56, i64Ty, "reflection.count");
                LLVMValueRef data = loadField(names ? 48 : 64, ptrTy, "reflection.data");
                LLVMValueRef slice = LLVMGetUndef(llvmType(expr->type));
                slice = LLVMBuildInsertValue(builder_, slice, count, 0, "");
                slice = LLVMBuildInsertValue(builder_, slice, data, 1, "");
                return slice;
            }
            if (expr->name == "parameters" || expr->name == "specified_parameters" ||
                expr->name == "constant_storage") {
                // Type_Info_Struct: parameters at 32, specified at 48,
                // constant_storage at 128; each a {count, data} slice.
                int64_t offset = expr->name == "parameters" ? 32
                                 : expr->name == "specified_parameters" ? 48 : 128;
                LLVMValueRef count = loadField(offset, i64Ty, "reflection.count");
                LLVMValueRef data = loadField(offset + 8, ptrTy, "reflection.data");
                LLVMValueRef slice = LLVMGetUndef(llvmType(expr->type));
                slice = LLVMBuildInsertValue(builder_, slice, count, 0, "");
                slice = LLVMBuildInsertValue(builder_, slice, data, 1, "");
                return slice;
            }
            if (expr->name == "polymorph_source_struct") {
                return loadField(112, ptrTy, "polymorph_source_struct");
            }
            if (expr->name == "runtime_size" || expr->name == "size" ||
                expr->name == "type") {
                int64_t offset = expr->name == "type" ? 0 : 8;
                return loadField(offset, llvmType(expr->type), expr->name.c_str());
            }
        }
        if (expr->reflectionIsString) return stringConstant(expr->reflectionString);
        if (expr->type && (expr->type->kind == TypeKind::Array ||
                           expr->type->kind == TypeKind::Slice ||
                           expr->type->kind == TypeKind::DynArray)) {
            return LLVMConstNull(llvmType(expr->type));
        }
        return constInt(expr->type, expr->reflectionInt);
    }
    if (expr->isEnumValue) {
        return constInt(expr->type, expr->enumValue);
    }
    if (expr->isDynAllocator) {
        // "arr.allocator" reads the array's own Allocator field (see genAddr).
        return LLVMBuildLoad2(builder_, llvmType(expr->type), genAddr(expr), "allocator");
    }

    Type* baseType = expr->base->type;
    if (baseType && baseType->kind == TypeKind::Pointer) baseType = baseType->elem;

    if (expr->isCount && baseType && baseType->kind == TypeKind::Array) {
        return LLVMConstInt(LLVMInt64TypeInContext(context_),
                            static_cast<uint64_t>(baseType->count), 0);
    }
    if (expr->isCount && baseType && baseType->kind == TypeKind::Struct &&
        baseType->structDecl->isSoaArray) {
        return LLVMConstInt(LLVMInt64TypeInContext(context_),
                            static_cast<uint64_t>(baseType->structDecl->soaCount), 0);
    }
    if (expr->isData && baseType && baseType->kind == TypeKind::Array) {
        // "p.data" on a pointer to an array is the pointer itself; taking the
        // address of the pointer variable would yield a "**T".
        Type* base = expr->base->type;
        if (base && base->kind == TypeKind::Pointer) return genExpr(expr->base.get());
        return genAddr(expr->base.get());
    }
    if (baseType && baseType->kind == TypeKind::Int &&
        (expr->name == "low" || expr->name == "high")) {
        if (expr->name == "high") {
            return LLVMConstInt(LLVMInt64TypeInContext(context_), 0, 0);
        }
        return convert(genExpr(expr->base.get()), baseType, types_.intType(64, false));
    }

    // "any.type" is typed "*Type_Info" but stored as a 64-bit descriptor
    // address in the Any header.
    if (baseType && baseType->kind == TypeKind::Any && expr->name == "type") {
        LLVMValueRef slot = genAddr(expr);
        LLVMValueRef bits = LLVMBuildLoad2(builder_, LLVMInt64TypeInContext(context_), slot,
                                          "any.type");
        return LLVMBuildIntToPtr(builder_, bits, LLVMPointerTypeInContext(context_, 0),
                                 "any.typeptr");
    }

    LLVMValueRef addr = genAddr(expr);
    return LLVMBuildLoad2(builder_, llvmType(expr->type), addr, expr->name.c_str());
}

LLVMValueRef Codegen::genIndex(IndexExpr* expr) {
    if (expr->isReflectionString) return stringConstant(expr->reflectionString);
    if (expr->overload) {
        LLVMValueRef result = genIndexCall(expr->overload, expr, nullptr);
        if (expr->pointerIndex) {
            return LLVMBuildLoad2(builder_, llvmType(expr->type), result, "");
        }
        return result;
    }
    if (expr->isSoaIndex) return genSoaIndex(expr);
    LLVMValueRef addr = genAddr(expr);
    return LLVMBuildLoad2(builder_, llvmType(expr->type), addr, "");
}

// Calls a user-defined indexing operator: "operator []", "operator []=" or
// "operator *[]". "third" is the assigned value for "operator []=".
LLVMValueRef Codegen::genIndexCall(ProcDecl* proc, IndexExpr* index, Expr* third) {
    std::vector<LLVMValueRef> args;
    bool largeRet = proc->returns.size() == 1 && largeAggregate(proc->returns[0].type);
    LLVMValueRef sretSlot = nullptr;
    if (largeRet) {
        sretSlot = entryAlloca(llvmType(proc->returns[0].type), ".idxret");
        args.push_back(sretSlot);
    }
    Type* baseType = index->base->type;
    Type* firstParam = proc->params.empty() ? nullptr : proc->params[0].type;
    if (!proc->params.empty() && proc->params[0].isUsingByRef) {
        args.push_back(genParamArg(proc->params[0], index->base.get()));
    } else if (firstParam && firstParam->kind == TypeKind::Pointer && baseType &&
               baseType->kind != TypeKind::Pointer) {
        args.push_back(genAddr(index->base.get()));
    } else if (largeAggregate(firstParam)) {
        args.push_back(largeAggregateArgAddr(index->base.get(), firstParam));
    } else {
        args.push_back(genExpr(index->base.get()));
    }
    LLVMValueRef idx = genExpr(index->index.get());
    args.push_back(convert(idx, index->index->type,
                           proc->params.size() > 1 ? proc->params[1].type : nullptr));
    if (third) {
        LLVMValueRef value = genExpr(third);
        args.push_back(convert(value, third->type,
                               proc->params.size() > 2 ? proc->params[2].type : nullptr));
    }
    if (largeRet) {
        LLVMBuildCall2(builder_, llvmProcFnType(proc), functionFor(proc), args.data(),
                       static_cast<unsigned>(args.size()), "");
        return LLVMBuildLoad2(builder_, llvmType(proc->returns[0].type), sretSlot, "");
    }
    if (proc->returns.empty()) {
        LLVMBuildCall2(builder_, llvmProcFnType(proc), functionFor(proc), args.data(),
                       static_cast<unsigned>(args.size()), "");
        return nullptr;
    }
    if (proc->returns.size() == 1) {
        return LLVMBuildCall2(builder_, llvmProcFnType(proc), functionFor(proc),
                              args.data(), static_cast<unsigned>(args.size()), "");
    }
    std::vector<LLVMValueRef> slots;
    for (auto& ret : proc->returns) {
        LLVMValueRef slot = entryAlloca(llvmType(ret.type), ".idxret");
        LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(ret.type)));
        slots.push_back(slot);
    }
    for (LLVMValueRef slot : slots) args.push_back(slot);
    LLVMBuildCall2(builder_, llvmProcFnType(proc), functionFor(proc), args.data(),
                   static_cast<unsigned>(args.size()), "");
    return LLVMBuildLoad2(builder_, llvmType(proc->returns[0].type), slots[0], "");
}

// Address of field "fieldIndex" of element "idx" inside an array-of-SOA.
LLVMValueRef Codegen::soaFieldAddrFrom(StructDecl* layout, size_t fieldIndex,
                                       LLVMValueRef baseAddr, LLVMValueRef idx) {
    StructDecl* elemDecl = layout->soaElement->structDecl;
    if (fieldIndex >= layout->fields.size() || fieldIndex >= elemDecl->fields.size()) {
        throw CompileError(SourceLoc{}, "bad SOA field");
    }

    LLVMTypeRef i8Ty = LLVMInt8TypeInContext(context_);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    int64_t arrayOffset = layout->fields[fieldIndex].offset;
    int64_t fieldSize = sizeOfType(elemDecl->fields[fieldIndex].type);
    LLVMValueRef scaled =
        LLVMBuildMul(builder_, idx, LLVMConstInt(i64Ty, static_cast<uint64_t>(fieldSize), 0),
                     "soa.offset");
    LLVMValueRef total =
        LLVMBuildAdd(builder_, scaled, LLVMConstInt(i64Ty, static_cast<uint64_t>(arrayOffset), 0),
                     "soa.offset");
    return LLVMBuildGEP2(builder_, i8Ty, baseAddr, &total, 1, "soa.ptr");
}

LLVMValueRef Codegen::soaFieldAddr(IndexExpr* index, size_t fieldIndex) {
    StructDecl* layout = index->base->type->structDecl;
    LLVMValueRef baseAddr = genAddr(index->base.get());
    LLVMValueRef idx = genExpr(index->index.get());
    idx = convert(idx, index->index->type, types_.intType(64, true));
    return soaFieldAddrFrom(layout, fieldIndex, baseAddr, idx);
}

// Materializes one element of an array-of-SOA as a plain struct value.
LLVMValueRef Codegen::genSoaIndex(IndexExpr* expr) {
    Type* elemType = expr->type;
    StructDecl* elemDecl = elemType->structDecl;
    StructDecl* layout = expr->base->type->structDecl;
    LLVMTypeRef i8Ty = LLVMInt8TypeInContext(context_);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);

    LLVMValueRef baseAddr = genAddr(expr->base.get());
    LLVMValueRef idx = genExpr(expr->index.get());
    idx = convert(idx, expr->index->type, types_.intType(64, true));

    LLVMValueRef slot = entryAlloca(llvmType(elemType), ".soa.elem");
    LLVMBuildStore(builder_, zeroValue(elemType), slot);

    for (size_t i = 0; i < elemDecl->fields.size(); ++i) {
        Type* fieldType = elemDecl->fields[i].type;
        LLVMValueRef src = soaFieldAddrFrom(layout, i, baseAddr, idx);
        LLVMValueRef value = LLVMBuildLoad2(builder_, llvmType(fieldType), src, "soa.value");
        LLVMSetAlignment(value, static_cast<unsigned>(alignOfType(fieldType)));

        LLVMValueRef offsetVal =
            LLVMConstInt(i64Ty, static_cast<uint64_t>(elemDecl->fields[i].offset), 0);
        LLVMValueRef dst = LLVMBuildGEP2(builder_, i8Ty, slot, &offsetVal, 1, "soa.field");
        LLVMValueRef store = LLVMBuildStore(builder_, value, dst);
        LLVMSetAlignment(store, static_cast<unsigned>(alignOfType(fieldType)));
    }
    return LLVMBuildLoad2(builder_, llvmType(elemType), slot, "soa.element");
}

LLVMValueRef Codegen::genSlice(SliceExpr* expr) {
    Type* baseType = expr->base->type;
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    Type* indexType = types_.intType(64, true);

    LLVMValueRef dataPtr = nullptr;
    LLVMValueRef count = nullptr;
    Type* element = nullptr;

    if (baseType->kind == TypeKind::Array) {
        if (isAddressable(expr->base.get())) {
            dataPtr = genAddr(expr->base.get());
        } else {
            LLVMValueRef slot = entryAlloca(llvmType(baseType), ".slicearray");
            LLVMBuildStore(builder_, genExpr(expr->base.get()), slot);
            dataPtr = slot;
        }
        count = LLVMConstInt(i64Ty, static_cast<uint64_t>(baseType->count), 0);
        element = baseType->elem;
    } else {
        LLVMValueRef aggregate = genExpr(expr->base.get());
        count = LLVMBuildExtractValue(builder_, aggregate, 0, "count");
        dataPtr = LLVMBuildExtractValue(builder_, aggregate, 1, "data");
        element = baseType->kind == TypeKind::String ? types_.intType(8, false) : baseType->elem;
    }

    LLVMValueRef zero = LLVMConstInt(i64Ty, 0, 0);
    LLVMValueRef one = LLVMConstInt(i64Ty, 1, 0);
    LLVMValueRef start = expr->start
                             ? convert(genExpr(expr->start.get()), expr->start->type, indexType)
                             : zero;
    LLVMValueRef end = expr->end
                           ? convert(genExpr(expr->end.get()), expr->end->type, indexType)
                           : LLVMBuildSub(builder_, count, one, "");

    LLVMValueRef length =
        LLVMBuildAdd(builder_, LLVMBuildSub(builder_, end, start, ""), one, "slicelen");
    LLVMValueRef pointer = LLVMBuildGEP2(builder_, llvmType(element), dataPtr, &start, 1, "");

    LLVMValueRef result = LLVMGetUndef(llvmType(expr->type));
    result = LLVMBuildInsertValue(builder_, result, length, 0, "");
    result = LLVMBuildInsertValue(builder_, result, pointer, 1, "");
    return result;
}

LLVMValueRef Codegen::genStructLiteral(StructLitExpr* expr) {
    Type* structType = expr->structType;
    // "f(.{})" with an enum_flags parameter: the zero flag set.
    if (structType && structType->kind == TypeKind::Enum) {
        return LLVMConstNull(llvmType(structType));
    }
    // "([] T).{ count, data }": a slice (or dynamic array) value is its
    // {count, data} pair built directly.
    if (structType &&
        (structType->kind == TypeKind::Slice || structType->kind == TypeKind::DynArray ||
         structType->kind == TypeKind::String || structType->kind == TypeKind::Any)) {
        LLVMTypeRef ty = llvmType(structType);
        // "undef" would leave the unspecified fields (a dynamic array's
        // capacity and allocator) holding whatever the destination slot had
        // before; a fresh array value has all of them cleared.
        LLVMValueRef value = LLVMConstNull(ty);
        value = LLVMBuildInsertValue(
            builder_, value, LLVMConstInt(LLVMInt64TypeInContext(context_), 0, 0), 0, "");
        value = LLVMBuildInsertValue(
            builder_, value, LLVMConstPointerNull(LLVMPointerTypeInContext(context_, 0)), 1, "");
        for (auto& init : expr->fields) {
            int index = init.fieldPath.empty() ? 0 : init.fieldPath[0];
            LLVMValueRef fieldValue = genExpr(init.value.get());
            if (index == 0 || index == 2) {
                fieldValue = convert(fieldValue, init.value->type,
                                     types_.intType(64, true));
            }
            value = LLVMBuildInsertValue(builder_, value, fieldValue, index, "");
        }
        return value;
    }
    // ".{}" (or ".{ a, b }") with an array type from the expected type.
    if (structType && structType->kind == TypeKind::Array) {
        LLVMTypeRef ty = llvmType(structType);
        if (expr->fields.empty()) return LLVMConstNull(ty);
        LLVMValueRef value = LLVMGetUndef(ty);
        for (size_t i = 0;
             i < expr->fields.size() && i < static_cast<size_t>(structType->count); ++i) {
            auto& init = expr->fields[i];
            LLVMValueRef element =
                convert(genExpr(init.value.get()), init.value->type, structType->elem);
            value = LLVMBuildInsertValue(builder_, value, element, static_cast<unsigned>(i), "");
        }
        return value;
    }
    // ".{}" with a scalar type from the expected type: the zero value.
    if (structType && expr->fields.empty() && structType->kind != TypeKind::Struct) {
        return LLVMConstNull(llvmType(structType));
    }
    if (!structType || structType->kind != TypeKind::Struct) {
        throw CompileError(expr->loc, "struct literal without a struct type");
    }
    StructDecl* decl = structType->structDecl;
    LLVMTypeRef ty = llvmType(structType);

    LLVMValueRef slot = entryAlloca(ty, ".structlit");
    LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(structType)));
    fillStructLiteral(expr, slot);
    return LLVMBuildLoad2(builder_, ty, slot, "");
}

// Stores a struct literal's fields into the storage at "slot". Kept separate so
// a large aggregate can initialize memory in place without a value round trip.
void Codegen::fillStructLiteral(StructLitExpr* expr, LLVMValueRef slot) {
    Type* structType = expr->structType;
    StructDecl* decl = structType->structDecl;
    LLVMBuildMemSet(builder_, slot, LLVMConstInt(LLVMInt8TypeInContext(context_), 0, 0),
                    LLVMConstInt(LLVMInt64TypeInContext(context_),
                                 static_cast<uint64_t>(decl->size > 0 ? decl->size : 1), 0),
                    static_cast<unsigned>(decl->align > 0 ? decl->align : 1));

    // Apply declared field defaults first; explicit initializers below overwrite
    // them, so omitted fields keep the values declared in the struct body.
    LLVMTypeRef i8Ty = LLVMInt8TypeInContext(context_);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    for (auto& field : decl->fields) {
        LLVMValueRef fieldValue = nullptr;
        if (field.defaultValue) {
            if (dynamic_cast<UninitExpr*>(field.defaultValue.get())) continue;
            fieldValue = genExpr(field.defaultValue.get());
            fieldValue = convert(fieldValue, field.defaultValue->type, field.type);
        } else if (field.type && field.type->kind == TypeKind::Struct &&
                   hasStructDefaults(field.type)) {
            fieldValue = defaultStructValue(field.type);
        }
        if (!fieldValue) continue;
        LLVMValueRef defaultIndices[1] = {
            LLVMConstInt(i64Ty, static_cast<uint64_t>(field.offset), 0)};
        LLVMBuildStore(builder_, fieldValue,
                       LLVMBuildGEP2(builder_, i8Ty, slot, defaultIndices, 1, ""));
    }
    applyStructInsertAssignments(decl, slot);

    size_t positional = 0;
    for (auto& init : expr->fields) {
        std::vector<int> path;
        if (!init.name.empty()) {
            if (!init.fieldPath.empty()) {
                path = init.fieldPath;
            } else {
                int fieldIndex = structFieldIndex(structType, init.name);
                if (fieldIndex < 0) {
                    throw CompileError(init.value->loc,
                                       "struct '" + decl->name + "' has no field '" + init.name + "'");
                }
                path.push_back(fieldIndex);
            }
        } else {
            if (positional >= decl->fields.size()) {
                throw CompileError(init.value->loc, "too many fields in a struct literal");
            }
            path.push_back(static_cast<int>(positional++));
        }
        // Walk through "using" fields (an anonymous union, for example) to the
        // field that is actually initialized.
        LLVMValueRef fieldAddr = slot;
        Type* fieldType = structType;
        for (int index : path) {
            StructDecl* owner = fieldType->structDecl;
            StructFieldDecl& field = owner->fields[static_cast<size_t>(index)];
            LLVMValueRef indices[1] = {
                LLVMConstInt(LLVMInt64TypeInContext(context_),
                             static_cast<uint64_t>(field.offset), 0)};
            fieldAddr = LLVMBuildGEP2(builder_, LLVMInt8TypeInContext(context_), fieldAddr,
                                      indices, 1, "");
            fieldType = field.type;
        }
        // "field[i] = value" stores into an element of an array field.
        for (auto& indexExpr : init.indices) {
            LLVMValueRef indexValue = genExpr(indexExpr.get());
            Type* indexType = indexExpr->type;
            if (indexType && isInteger(indexType) && indexType->bits < 64) {
                indexValue = convert(indexValue, indexType,
                                     types_.intType(64, indexType->isSigned));
            }
            fieldAddr = LLVMBuildGEP2(builder_, llvmType(fieldType), fieldAddr,
                                      &indexValue, 1, "");
            fieldType = fieldType->elem;
        }
        LLVMValueRef value = genExpr(init.value.get());
        value = convert(value, init.value->type, fieldType);
        LLVMBuildStore(builder_, value, fieldAddr);
    }
}

// Builds a struct value with its declared field defaults applied. Used when a
// variable is declared without an initializer.
bool Codegen::hasStructDefaults(Type* type) {
    if (!type || type->kind != TypeKind::Struct || !type->structDecl) return false;
    if (!type->structDecl->insertAssignments.empty()) return true;
    for (auto& field : type->structDecl->fields) {
        if (field.defaultValue && !dynamic_cast<UninitExpr*>(field.defaultValue.get())) {
            return true;
        }
        if (field.type && field.type->kind == TypeKind::Struct &&
            hasStructDefaults(field.type)) {
            return true;
        }
    }
    return false;
}

LLVMValueRef Codegen::defaultStructValue(Type* type, LLVMValueRef dest) {
    StructDecl* decl = type->structDecl;
    LLVMTypeRef ty = llvmType(type);
    if (!decl) return dest ? nullptr : LLVMConstNull(ty);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef i8Ty = LLVMInt8TypeInContext(context_);
    LLVMValueRef slot = dest ? dest : entryAlloca(ty, ".structdef");
    unsigned align = static_cast<unsigned>(decl->align > 0 ? decl->align : 1);
    if (!dest) LLVMSetAlignment(slot, align);
    LLVMBuildMemSet(builder_, slot, LLVMConstInt(i8Ty, 0, 0),
                    LLVMConstInt(i64Ty,
                                 static_cast<uint64_t>(decl->size > 0 ? decl->size : 1), 0),
                    align);
    for (auto& field : decl->fields) {
        LLVMValueRef indices[1] = {
            LLVMConstInt(i64Ty, static_cast<uint64_t>(field.offset), 0)};
        LLVMValueRef fieldAddr = LLVMBuildGEP2(builder_, i8Ty, slot, indices, 1, "");
        if (field.defaultValue) {
            if (dynamic_cast<UninitExpr*>(field.defaultValue.get())) continue;
            LLVMValueRef fieldValue = genExpr(field.defaultValue.get());
            fieldValue = convert(fieldValue, field.defaultValue->type, field.type);
            LLVMBuildStore(builder_, fieldValue, fieldAddr);
        } else if (field.type && field.type->kind == TypeKind::Struct &&
                   field.type->structDecl) {
            // Nested struct fields inherit their own declared defaults. They are
            // filled in place: loading a large aggregate just to store it again
            // makes the back end scalarize the copy byte by byte.
            defaultStructValue(field.type, fieldAddr);
        }
    }
    applyStructInsertAssignments(decl, slot);
    if (dest) return nullptr;
    return LLVMBuildLoad2(builder_, ty, slot, "");
}

LLVMValueRef Codegen::defaultValue(Type* type) {
    if (!type) return nullptr;
    if (type->kind == TypeKind::Struct) {
        return hasStructDefaults(type) ? defaultStructValue(type) : nullptr;
    }
    if (type->kind == TypeKind::Array && type->elem && type->count > 0) {
        LLVMValueRef element = defaultValue(type->elem);
        if (!element) return nullptr;
        LLVMValueRef value = LLVMGetUndef(llvmType(type));
        for (int64_t i = 0; i < type->count; ++i) {
            value = LLVMBuildInsertValue(builder_, value, element,
                                         static_cast<unsigned>(i), "");
        }
        return value;
    }
    return nullptr;
}

void Codegen::applyStructInsertAssignments(StructDecl* decl, LLVMValueRef slot) {
    if (!decl || decl->insertAssignments.empty()) return;
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef i8Ty = LLVMInt8TypeInContext(context_);
    for (auto& assign : decl->insertAssignments) {
        // Walk the resolved field path; it descends through "using" subobjects.
        int64_t fieldOffset = 0;
        StructDecl* current = decl;
        bool ok = !assign.path.empty();
        for (int index : assign.path) {
            if (!ok || !current || index < 0 ||
                static_cast<size_t>(index) >= current->fields.size()) {
                ok = false;
                break;
            }
            StructFieldDecl& field = current->fields[static_cast<size_t>(index)];
            fieldOffset += field.offset;
            current = field.type && field.type->kind == TypeKind::Struct
                          ? field.type->structDecl
                          : nullptr;
        }
        if (!ok) continue;
        Type* storeType = assign.type;
        if (!storeType) continue;
        LLVMValueRef byteOffset =
            LLVMConstInt(i64Ty, static_cast<uint64_t>(fieldOffset), 0);
        if (assign.index) {
            LLVMValueRef idx = genExpr(assign.index.get());
            idx = convert(idx, assign.index->type, types_.intType(64, true));
            LLVMValueRef stride =
                LLVMConstInt(i64Ty, static_cast<uint64_t>(sizeOfType(storeType)), 0);
            LLVMValueRef scaled = LLVMBuildMul(builder_, idx, stride, "");
            byteOffset = LLVMBuildAdd(builder_, byteOffset, scaled, "");
        }
        LLVMValueRef addr = LLVMBuildGEP2(builder_, i8Ty, slot, &byteOffset, 1, "");
        LLVMValueRef typed = LLVMBuildBitCast(
            builder_, addr, LLVMPointerType(llvmType(storeType), 0), "");
        LLVMValueRef value = genExpr(assign.value.get());
        value = convert(value, assign.value->type, storeType);
        LLVMBuildStore(builder_, value, typed);
    }
}

LLVMValueRef Codegen::genArrayLiteral(ArrayLitExpr* expr) {
    Type* arrayType = expr->type;
    if (arrayType && (arrayType->kind == TypeKind::Slice ||
                      arrayType->kind == TypeKind::DynArray)) {
        // ".[]" where a slice is expected: the zero-length slice.
        return LLVMConstNull(llvmType(arrayType));
    }
    if (!arrayType || arrayType->kind != TypeKind::Array) {
        throw CompileError(expr->loc, "array literal without an array type");
    }
    LLVMTypeRef ty = llvmType(arrayType);
    LLVMTypeRef elemTy = llvmType(arrayType->elem);
    std::vector<LLVMValueRef> values;
    values.reserve(expr->elements.size());
    bool allConstant = true;
    for (size_t i = 0; i < expr->elements.size(); ++i) {
        LLVMValueRef value = genExpr(expr->elements[i].get());
        // A void element ("..Any" packing a call that produced no value)
        // contributes the element type's zero value.
        if (!value) value = LLVMConstNull(elemTy);
        value = convert(value, expr->elements[i]->type, arrayType->elem);
        if (!value) value = LLVMConstNull(elemTy);
        if (!LLVMIsConstant(value)) allConstant = false;
        values.push_back(value);
    }
    // A literal whose elements are all constants ("[..] u8" font and table
    // data) becomes constant data. Keeping it out of a stack slot matters:
    // global initializers run in one function, and several large literals
    // used to overflow the main thread's stack there.
    if (allConstant) return LLVMConstArray2(elemTy, values.data(), values.size());

    LLVMValueRef slot = entryAlloca(ty, ".arraylit");
    LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(arrayType)));
    for (size_t i = 0; i < values.size(); ++i) {
        LLVMValueRef idx = LLVMConstInt(LLVMInt64TypeInContext(context_),
                                        static_cast<uint64_t>(i), 0);
        LLVMValueRef addr = LLVMBuildGEP2(builder_, elemTy, slot, &idx, 1, "");
        LLVMBuildStore(builder_, values[i], addr);
    }
    return LLVMBuildLoad2(builder_, ty, slot, "");
}

LLVMValueRef Codegen::genUnary(UnaryExpr* expr) {
    if (expr->opOverload) {
        if (expr->op == Tok::Star) {
            if (auto* index = dynamic_cast<IndexExpr*>(expr->operand.get())) {
                return genIndexCall(expr->opOverload, index, nullptr);
            }
        }
        return genOperatorCall(expr);
    }
    switch (expr->op) {
    case Tok::Star:
        if (expr->pointerType) {
            // "*T" on a Type value: the descriptor of the pointer type.
            if (expr->type && expr->type->kind == TypeKind::TypeInfo) {
                return LLVMConstPtrToInt(typeDescriptor(expr->pointerType),
                                         llvmType(expr->type));
            }
            return LLVMConstPointerNull(llvmType(expr->pointerType));
        }
        return genAddr(expr->operand.get());
    case Tok::Shl: {
        if (expr->valueDeref) return genExpr(expr->operand.get());
        if (expr->type && expr->type->kind == TypeKind::Void) {
            // Dereferencing a *void yields the (empty) void value.
            genExpr(expr->operand.get());
            return nullptr;
        }
        LLVMValueRef pointer = genExpr(expr->operand.get());
        LLVMTypeRef valueTy = llvmType(expr->type);
        if (!fn_ || !fn_->fn) return LLVMBuildLoad2(builder_, valueTy, pointer, "");
        // A null pointer has no value behind it, so reading yields the type's
        // null value instead of faulting.
        LLVMValueRef pointerNull = LLVMBuildICmp(
            builder_, LLVMIntEQ, pointer, LLVMConstPointerNull(
                                              LLVMPointerTypeInContext(context_, 0)),
            "deref.isnull");
        LLVMBasicBlockRef loadBlock =
            LLVMAppendBasicBlockInContext(context_, fn_->fn, "deref.load");
        LLVMBasicBlockRef nullBlock =
            LLVMAppendBasicBlockInContext(context_, fn_->fn, "deref.null");
        LLVMBasicBlockRef mergeBlock =
            LLVMAppendBasicBlockInContext(context_, fn_->fn, "deref.merge");
        LLVMBuildCondBr(builder_, pointerNull, nullBlock, loadBlock);
        LLVMPositionBuilderAtEnd(builder_, loadBlock);
        LLVMValueRef loaded = LLVMBuildLoad2(builder_, valueTy, pointer, "");
        LLVMBuildBr(builder_, mergeBlock);
        LLVMBasicBlockRef loadedBlock = LLVMGetInsertBlock(builder_);
        LLVMPositionBuilderAtEnd(builder_, nullBlock);
        LLVMBuildBr(builder_, mergeBlock);
        LLVMPositionBuilderAtEnd(builder_, mergeBlock);
        LLVMValueRef phi = LLVMBuildPhi(builder_, valueTy, "deref.value");
        LLVMValueRef incoming[2] = {loaded, LLVMConstNull(valueTy)};
        LLVMBasicBlockRef incomingBlocks[2] = {loadedBlock, nullBlock};
        LLVMAddIncoming(phi, incoming, incomingBlocks, 2);
        return phi;
    }
    case Tok::Minus: {
        LLVMValueRef value = genExpr(expr->operand.get());
        if (isFloat(expr->type)) return LLVMBuildFNeg(builder_, value, "");
        return LLVMBuildNeg(builder_, value, "");
    }
    case Tok::Plus:
        return genExpr(expr->operand.get());
    case Tok::Bang: {
        LLVMValueRef value = genExpr(expr->operand.get());
        LLVMValueRef bit = truthy(value, expr->operand->type);
        LLVMValueRef flipped =
            LLVMBuildXor(builder_, bit, LLVMConstInt(LLVMInt1TypeInContext(context_), 1, 0), "");
        return LLVMBuildZExt(builder_, flipped, LLVMInt8TypeInContext(context_), "");
    }
    case Tok::Tilde: {
        LLVMValueRef value = genExpr(expr->operand.get());
        return LLVMBuildNot(builder_, value, "");
    }
    default:
        break;
    }
    throw CompileError(expr->loc, "unsupported unary operator");
}

LLVMValueRef Codegen::genBinary(BinaryExpr* expr) {
    Tok op = expr->op;

    if (op == Tok::EqEq || op == Tok::NotEq) {
        // "type_of(T)" with a type argument produces the Type value, so two of
        // them always compare equal. (This must run before operator overloads:
        // the operands are strings internally.)
        auto isTypeValue = [](Expr* e) -> bool {
            if (auto* toe = dynamic_cast<TypeOfExpr*>(e)) return toe->typeTarget != nullptr;
            auto* call = dynamic_cast<CallExpr*>(e);
            if (!call || call->builtin != "type_of" || call->args.size() != 1) return false;
            auto* toe = dynamic_cast<TypeOfExpr*>(call->args[0].get());
            return toe && toe->typeTarget != nullptr;
        };
        if (isTypeValue(expr->lhs.get()) && isTypeValue(expr->rhs.get())) {
            return LLVMConstInt(LLVMInt8TypeInContext(context_), op == Tok::EqEq ? 1 : 0, 0);
        }
        // Type_Info values are compile-time only; treat them as equal here.
        auto isTypeInfo = [](Expr* e) -> bool {
            return e->type && e->type->kind == TypeKind::TypeInfo;
        };
        if (isTypeInfo(expr->lhs.get()) || isTypeInfo(expr->rhs.get())) {
            return LLVMConstInt(LLVMInt8TypeInContext(context_), op == Tok::EqEq ? 1 : 0, 0);
        }
    }

    if (expr->opOverload) return genOperatorCall(expr);

    if (op == Tok::AmpAmp || op == Tok::PipePipe) {
        LLVMBasicBlockRef rhsBlock = LLVMAppendBasicBlockInContext(context_, fn_->fn, "logic.rhs");
        LLVMBasicBlockRef endBlock = LLVMAppendBasicBlockInContext(context_, fn_->fn, "logic.end");

        LLVMValueRef lhs = truthy(genExpr(expr->lhs.get()), expr->lhs->type);
        // The lhs may itself contain control flow (nested &&/||, calls, ...).
        LLVMBasicBlockRef startBlock = LLVMGetInsertBlock(builder_);
        if (op == Tok::AmpAmp) {
            LLVMBuildCondBr(builder_, lhs, rhsBlock, endBlock);
        } else {
            LLVMBuildCondBr(builder_, lhs, endBlock, rhsBlock);
        }

        LLVMPositionBuilderAtEnd(builder_, rhsBlock);
        LLVMValueRef rhs = truthy(genExpr(expr->rhs.get()), expr->rhs->type);
        LLVMValueRef rhsValue =
            LLVMBuildZExt(builder_, rhs, LLVMInt8TypeInContext(context_), "");
        LLVMBasicBlockRef rhsEnd = LLVMGetInsertBlock(builder_);
        LLVMBuildBr(builder_, endBlock);

        LLVMPositionBuilderAtEnd(builder_, endBlock);
        LLVMValueRef phi = LLVMBuildPhi(builder_, LLVMInt8TypeInContext(context_), "logic");
        LLVMValueRef shortValue =
            LLVMConstInt(LLVMInt8TypeInContext(context_), op == Tok::PipePipe ? 1 : 0, 0);
        LLVMValueRef incomingValues[2] = {shortValue, rhsValue};
        LLVMBasicBlockRef incomingBlocks[2] = {startBlock, rhsEnd};
        LLVMAddIncoming(phi, incomingValues, incomingBlocks, 2);
        return phi;
    }

    LLVMValueRef lhs = genExpr(expr->lhs.get());
    LLVMValueRef rhs = genExpr(expr->rhs.get());
    Type* lhsType = expr->lhs->type;
    Type* rhsType = expr->rhs->type;
    if (!lhsType || !rhsType) {
        throw CompileError(expr->loc, "internal: binary operands are untyped");
    }

    const bool comparison = op == Tok::EqEq || op == Tok::NotEq || op == Tok::Lt ||
                            op == Tok::LtEq || op == Tok::Gt || op == Tok::GtEq;

    // Bitwise operations on aggregates of the same type (SIMD masks are structs
    // holding their lanes) work on the values' raw bits.
    if (!comparison && lhsType == rhsType && isAggregateType(lhsType) &&
        (op == Tok::Amp || op == Tok::Pipe || op == Tok::Caret)) {
        unsigned bits = static_cast<unsigned>(sizeOfType(lhsType) * 8);
        if (bits >= 8 && bits <= 1024 && bits % 8 == 0) {
            LLVMTypeRef intTy = LLVMIntTypeInContext(context_, bits);
            LLVMTypeRef valueTy = llvmType(lhsType);
            unsigned alignment = std::max(static_cast<unsigned>(alignOfType(lhsType)),
                                          bits / 8);
            // Aggregates cannot be bitcast directly, so round-trip them through
            // an integer-typed stack slot.
            auto toBits = [&](LLVMValueRef value, const char* name) {
                LLVMValueRef slot = entryAlloca(intTy, name);
                LLVMSetAlignment(slot, alignment);
                LLVMBuildStore(builder_, value,
                               LLVMBuildBitCast(builder_, slot, LLVMPointerType(valueTy, 0), ""));
                return LLVMBuildLoad2(builder_, intTy, slot, "");
            };
            LLVMValueRef a = toBits(lhs, ".bits.lhs");
            LLVMValueRef b = toBits(rhs, ".bits.rhs");
            LLVMValueRef result = op == Tok::Amp   ? LLVMBuildAnd(builder_, a, b, "")
                                  : op == Tok::Pipe ? LLVMBuildOr(builder_, a, b, "")
                                                    : LLVMBuildXor(builder_, a, b, "");
            LLVMValueRef resultSlot = entryAlloca(intTy, ".bits.result");
            LLVMSetAlignment(resultSlot, alignment);
            LLVMBuildStore(builder_, result, resultSlot);
            return LLVMBuildLoad2(
                builder_, valueTy,
                LLVMBuildBitCast(builder_, resultSlot, LLVMPointerType(valueTy, 0), ""), "");
        }
    }

    // Element-wise arithmetic on equal aggregates (a SIMD vector is a struct
    // holding its lanes in a single array field).
    if (!comparison && lhsType == rhsType && lhsType->kind == TypeKind::Struct &&
        lhsType->structDecl && lhsType->structDecl->fields.size() == 1 &&
        (op == Tok::Plus || op == Tok::Minus || op == Tok::Star || op == Tok::Slash)) {
        Type* lanes = lhsType->structDecl->fields[0].type;
        if (lanes && lanes->kind == TypeKind::Array && lanes->elem && lanes->count > 0 &&
            lanes->count <= 64 &&
            (isInteger(lanes->elem) || isFloat(lanes->elem))) {
            Type* elem = lanes->elem;
            bool isFloatLane = isFloat(elem);
            LLVMTypeRef valueTy = llvmType(lhsType);
            LLVMTypeRef elemTy = llvmType(elem);
            LLVMTypeRef elemPtrTy = LLVMPointerType(elemTy, 0);
            unsigned alignment = static_cast<unsigned>(alignOfType(lhsType));
            LLVMValueRef aSlot = entryAlloca(valueTy, ".vec.lhs");
            LLVMSetAlignment(aSlot, alignment);
            LLVMBuildStore(builder_, lhs, aSlot);
            LLVMValueRef bSlot = entryAlloca(valueTy, ".vec.rhs");
            LLVMSetAlignment(bSlot, alignment);
            LLVMBuildStore(builder_, rhs, bSlot);
            LLVMValueRef rSlot = entryAlloca(valueTy, ".vec.result");
            LLVMSetAlignment(rSlot, alignment);
            LLVMValueRef aPtr = LLVMBuildBitCast(builder_, aSlot, elemPtrTy, "");
            LLVMValueRef bPtr = LLVMBuildBitCast(builder_, bSlot, elemPtrTy, "");
            LLVMValueRef rPtr = LLVMBuildBitCast(builder_, rSlot, elemPtrTy, "");
            for (int64_t i = 0; i < lanes->count; ++i) {
                LLVMValueRef index = LLVMConstInt(LLVMInt64TypeInContext(context_),
                                                  static_cast<uint64_t>(i), 0);
                LLVMValueRef x = LLVMBuildLoad2(
                    builder_, elemTy, LLVMBuildGEP2(builder_, elemTy, aPtr, &index, 1, ""), "");
                LLVMValueRef y = LLVMBuildLoad2(
                    builder_, elemTy, LLVMBuildGEP2(builder_, elemTy, bPtr, &index, 1, ""), "");
                LLVMValueRef z = nullptr;
                if (isFloatLane) {
                    z = op == Tok::Plus    ? LLVMBuildFAdd(builder_, x, y, "")
                        : op == Tok::Minus ? LLVMBuildFSub(builder_, x, y, "")
                        : op == Tok::Star  ? LLVMBuildFMul(builder_, x, y, "")
                                           : LLVMBuildFDiv(builder_, x, y, "");
                } else {
                    z = op == Tok::Plus    ? LLVMBuildAdd(builder_, x, y, "")
                        : op == Tok::Minus ? LLVMBuildSub(builder_, x, y, "")
                        : op == Tok::Star  ? LLVMBuildMul(builder_, x, y, "")
                        : elem->isSigned   ? LLVMBuildSDiv(builder_, x, y, "")
                                           : LLVMBuildUDiv(builder_, x, y, "");
                }
                LLVMBuildStore(
                    builder_, z, LLVMBuildGEP2(builder_, elemTy, rPtr, &index, 1, ""));
            }
            return LLVMBuildLoad2(builder_, valueTy, rSlot, "");
        }
    }

    // Pointer arithmetic steps by element; "*void" steps by byte.
    auto pointerElemTy = [&](Type* t) -> LLVMTypeRef {
        Type* elem = t ? t->elem : nullptr;
        if (!elem || elem->kind == TypeKind::Void) {
            return LLVMInt8TypeInContext(context_);
        }
        return llvmType(elem);
    };
    if ((op == Tok::Plus || op == Tok::Minus) && lhsType->kind == TypeKind::Pointer &&
        isInteger(rhsType)) {
        LLVMValueRef index = convert(rhs, rhsType, types_.intType(64, true));
        if (op == Tok::Minus) index = LLVMBuildNeg(builder_, index, "negidx");
        return LLVMBuildGEP2(builder_, pointerElemTy(lhsType), lhs, &index, 1, "ptradd");
    }
    if (op == Tok::Plus && isInteger(lhsType) && rhsType->kind == TypeKind::Pointer) {
        LLVMValueRef index = convert(lhs, lhsType, types_.intType(64, true));
        return LLVMBuildGEP2(builder_, pointerElemTy(rhsType), rhs, &index, 1, "ptradd");
    }
    // Pointer difference: the number of elements between two addresses.
    if (op == Tok::Minus && lhsType->kind == TypeKind::Pointer &&
        rhsType->kind == TypeKind::Pointer && lhsType->elem) {
        LLVMTypeRef i64 = LLVMInt64TypeInContext(context_);
        LLVMValueRef a = LLVMBuildPtrToInt(builder_, lhs, i64, "ptr_a");
        LLVMValueRef b = LLVMBuildPtrToInt(builder_, rhs, i64, "ptr_b");
        LLVMValueRef diff = LLVMBuildSub(builder_, a, b, "ptrdiff");
        int64_t elemSize = sizeOfType(lhsType->elem);
        if (elemSize > 1) {
            diff = LLVMBuildSDiv(builder_, diff,
                                 LLVMConstInt(i64, static_cast<uint64_t>(elemSize), 0),
                                 "ptrelems");
        }
        return diff;
    }

    // enum_flags operations stay in the flag type, so the operands must be
    // converted to the enum's underlying representation.
    auto isFlagType = [](Type* t) {
        return t && t->kind == TypeKind::Enum && t->enumDecl && t->enumDecl->isFlags;
    };
    if (isFlagType(lhsType) || isFlagType(rhsType)) {
        Type* flag = isFlagType(lhsType) ? lhsType : rhsType;
        lhs = convert(lhs, lhsType, flag);
        rhs = convert(rhs, rhsType, flag);
        lhsType = flag;
        rhsType = flag;
    }

    // Structural equality: compare a struct member by member.
    if ((op == Tok::EqEq || op == Tok::NotEq) &&
        lhsType->kind == TypeKind::Struct && rhsType->kind == TypeKind::Struct) {
        LLVMValueRef lslot = entryAlloca(llvmType(lhsType), ".cmpl");
        LLVMValueRef rslot = entryAlloca(llvmType(rhsType), ".cmpr");
        LLVMBuildStore(builder_, lhs, lslot);
        LLVMBuildStore(builder_, rhs, rslot);
        LLVMTypeRef i8 = LLVMInt8TypeInContext(context_);
        LLVMTypeRef i1 = LLVMInt1TypeInContext(context_);
        std::function<LLVMValueRef(LLVMValueRef, LLVMValueRef, Type*)> compare =
            [&](LLVMValueRef lp, LLVMValueRef rp, Type* t) -> LLVMValueRef {
            if (!t) return LLVMConstInt(i1, 1, 0);
            if (t->kind == TypeKind::Array && t->elem) {
                LLVMValueRef result = LLVMConstInt(i1, 1, 0);
                for (int64_t i = 0; i < t->count; ++i) {
                    LLVMValueRef index = LLVMConstInt(LLVMInt64TypeInContext(context_),
                                                      static_cast<uint64_t>(i), 0);
                    LLVMValueRef la = LLVMBuildGEP2(builder_, llvmType(t), lp, &index, 1, "");
                    LLVMValueRef ra = LLVMBuildGEP2(builder_, llvmType(t), rp, &index, 1, "");
                    result = LLVMBuildAnd(builder_, result, compare(la, ra, t->elem), "");
                }
                return result;
            }
            if (t->kind == TypeKind::Struct && t->structDecl) {
                LLVMValueRef result = LLVMConstInt(i1, 1, 0);
                for (auto& field : t->structDecl->fields) {
                    if (!field.type) continue;
                    LLVMValueRef offset = LLVMConstInt(LLVMInt64TypeInContext(context_),
                                                       static_cast<uint64_t>(field.offset), 0);
                    LLVMValueRef la = LLVMBuildGEP2(
                        builder_, i8, LLVMBuildBitCast(builder_, lp, LLVMPointerTypeInContext(context_, 0), ""),
                        &offset, 1, "");
                    LLVMValueRef ra = LLVMBuildGEP2(
                        builder_, i8, LLVMBuildBitCast(builder_, rp, LLVMPointerTypeInContext(context_, 0), ""),
                        &offset, 1, "");
                    result = LLVMBuildAnd(builder_, result, compare(la, ra, field.type), "");
                }
                return result;
            }
            LLVMValueRef lv = LLVMBuildLoad2(builder_, llvmType(t), lp, "");
            LLVMValueRef rv = LLVMBuildLoad2(builder_, llvmType(t), rp, "");
            if (t->kind == TypeKind::Float) {
                return LLVMBuildFCmp(builder_, LLVMRealOEQ, lv, rv, "");
            }
            return LLVMBuildICmp(builder_, LLVMIntEQ, lv, rv, "");
        };
        LLVMValueRef equal = compare(lslot, rslot, lhsType);
        if (op == Tok::NotEq) equal = LLVMBuildNot(builder_, equal, "");
        return equal;
    }

    // Bitwise and shift operators keep the left operand's type, matching Sema:
    // the right operand is converted to it instead of widening the result.
    switch (op) {
    case Tok::Amp:
    case Tok::Pipe:
    case Tok::Caret:
    case Tok::Shl:
    case Tok::Shr:
    case Tok::Shl3:
    case Tok::Shr3: {
        if (lhsType->kind != TypeKind::Int && lhsType->kind != TypeKind::Enum &&
            lhsType->kind != TypeKind::Bool) {
            break;
        }
        LLVMValueRef right = convert(rhs, rhsType, lhsType);
        switch (op) {
        case Tok::Amp: return LLVMBuildAnd(builder_, lhs, right, "");
        case Tok::Pipe: return LLVMBuildOr(builder_, lhs, right, "");
        case Tok::Caret: return LLVMBuildXor(builder_, lhs, right, "");
        case Tok::Shl:
        case Tok::Shl3: return LLVMBuildShl(builder_, lhs, right, "");
        case Tok::Shr:
            return lhsType->isSigned ? LLVMBuildAShr(builder_, lhs, right, "")
                                     : LLVMBuildLShr(builder_, lhs, right, "");
        default: return LLVMBuildAShr(builder_, lhs, right, "");
        }
    }
    default:
        break;
    }

    // Procedure values compare as addresses ("fn != null", "a == b").
    if (comparison && (lhsType->kind == TypeKind::Proc || rhsType->kind == TypeKind::Proc)) {
        Type* target = lhsType->kind == TypeKind::Proc ? lhsType : rhsType;
        lhs = convert(lhs, lhsType, target);
        rhs = convert(rhs, rhsType, target);
        LLVMIntPredicate predicate = LLVMIntEQ;
        switch (op) {
        case Tok::EqEq: predicate = LLVMIntEQ; break;
        case Tok::NotEq: predicate = LLVMIntNE; break;
        case Tok::Lt: predicate = LLVMIntULT; break;
        case Tok::LtEq: predicate = LLVMIntULE; break;
        case Tok::Gt: predicate = LLVMIntUGT; break;
        case Tok::GtEq: predicate = LLVMIntUGE; break;
        default: break;
        }
        return LLVMBuildZExt(builder_, LLVMBuildICmp(builder_, predicate, lhs, rhs, "proccmp"),
                             LLVMInt8TypeInContext(context_), "");
    }

    Type* operandType = lhsType;
    if (lhsType != rhsType) {
        if (isFloat(lhsType) || isFloat(rhsType)) {
            // Mixed float widths promote to the wider one: "float / double"
            // must divide two doubles, not a float by a double.
            if (isFloat(lhsType) && isFloat(rhsType)) {
                operandType = rhsType->bits > lhsType->bits ? rhsType : lhsType;
            } else {
                operandType = isFloat(lhsType) ? lhsType : rhsType;
            }
        } else if (lhsType->bits >= rhsType->bits) {
            operandType = lhsType;
        } else {
            operandType = rhsType;
        }
    }
    lhs = convert(lhs, lhsType, operandType);
    rhs = convert(rhs, rhsType, operandType);

    if (comparison && operandType->kind == TypeKind::String) {
        LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
        LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
        LLVMValueRef aLen = LLVMBuildExtractValue(builder_, lhs, 0, "");
        LLVMValueRef aData = LLVMBuildExtractValue(builder_, lhs, 1, "");
        LLVMValueRef bLen = LLVMBuildExtractValue(builder_, rhs, 0, "");
        LLVMValueRef bData = LLVMBuildExtractValue(builder_, rhs, 1, "");
        if (op == Tok::EqEq || op == Tok::NotEq) {
            LLVMValueRef fn = runtimeFn("__dai_string_eq", i64Ty, {i64Ty, ptrTy, i64Ty, ptrTy},
                                        reinterpret_cast<void*>(&__dai_string_eq));
            LLVMValueRef args[4] = {aLen, aData, bLen, bData};
            LLVMTypeRef paramTypes[4] = {i64Ty, ptrTy, i64Ty, ptrTy};
            LLVMValueRef result = LLVMBuildCall2(
                builder_, LLVMFunctionType(i64Ty, paramTypes, 4, 0), fn, args, 4, "");
            return LLVMBuildZExt(
                builder_,
                LLVMBuildICmp(builder_, op == Tok::EqEq ? LLVMIntNE : LLVMIntEQ, result,
                              LLVMConstInt(i64Ty, 0, 0), "strcmp"),
                LLVMInt8TypeInContext(context_), "");
        }
        LLVMValueRef fn = runtimeFn("__dai_string_cmp", i64Ty, {i64Ty, ptrTy, i64Ty, ptrTy},
                                    reinterpret_cast<void*>(&__dai_string_cmp));
        LLVMValueRef args[4] = {aLen, aData, bLen, bData};
        LLVMTypeRef paramTypes[4] = {i64Ty, ptrTy, i64Ty, ptrTy};
        LLVMValueRef result = LLVMBuildCall2(
            builder_, LLVMFunctionType(i64Ty, paramTypes, 4, 0), fn, args, 4, "");
        LLVMIntPredicate predicate = LLVMIntEQ;
        switch (op) {
        case Tok::Lt: predicate = LLVMIntSLT; break;
        case Tok::LtEq: predicate = LLVMIntSLE; break;
        case Tok::Gt: predicate = LLVMIntSGT; break;
        case Tok::GtEq: predicate = LLVMIntSGE; break;
        default: break;
        }
        return LLVMBuildZExt(
            builder_,
            LLVMBuildICmp(builder_, predicate, result, LLVMConstInt(i64Ty, 0, 0), "strcmp"),
            LLVMInt8TypeInContext(context_), "");
    }

    auto toBool = [&](LLVMValueRef bitValue) {
        return LLVMBuildZExt(builder_, bitValue, LLVMInt8TypeInContext(context_), "");
    };

    if (isFloat(operandType)) {
        if (comparison) {
            // IEEE semantics: any comparison with NaN is false, except "!="
            // which is true (that is how "isnan(x)" is written as "x != x").
            LLVMRealPredicate predicate = LLVMRealOEQ;
            switch (op) {
            case Tok::EqEq: predicate = LLVMRealOEQ; break;
            case Tok::NotEq: predicate = LLVMRealUNE; break;
            // Ordered comparisons, so "<" is false when either side is NaN.
            case Tok::Lt: predicate = LLVMRealOLT; break;
            case Tok::LtEq: predicate = LLVMRealOLE; break;
            case Tok::Gt: predicate = LLVMRealOGT; break;
            case Tok::GtEq: predicate = LLVMRealOGE; break;
            default: break;
            }
            return toBool(LLVMBuildFCmp(builder_, predicate, lhs, rhs, "cmp"));
        }
        switch (op) {
        case Tok::Plus: return LLVMBuildFAdd(builder_, lhs, rhs, "");
        case Tok::Minus: return LLVMBuildFSub(builder_, lhs, rhs, "");
        case Tok::Star: return LLVMBuildFMul(builder_, lhs, rhs, "");
        case Tok::Slash: return LLVMBuildFDiv(builder_, lhs, rhs, "");
        case Tok::Percent: return LLVMBuildFRem(builder_, lhs, rhs, "");
        default: break;
        }
        throw CompileError(expr->loc, "unsupported floating point operator");
    }

    auto predicateFor = [&](bool signedComparison) {
        switch (op) {
        case Tok::EqEq: return LLVMIntEQ;
        case Tok::NotEq: return LLVMIntNE;
        case Tok::Lt: return signedComparison ? LLVMIntSLT : LLVMIntULT;
        case Tok::LtEq: return signedComparison ? LLVMIntSLE : LLVMIntULE;
        case Tok::Gt: return signedComparison ? LLVMIntSGT : LLVMIntUGT;
        case Tok::GtEq: return signedComparison ? LLVMIntSGE : LLVMIntUGE;
        default: return LLVMIntEQ;
        }
    };

    if (comparison) {
        // The two sides can have different integer widths (a bool compared with
        // a u8, for example); widen both before comparing so the ICmp operands
        // have one type.
        LLVMTypeRef lhsLlvm = LLVMTypeOf(lhs);
        LLVMTypeRef rhsLlvm = LLVMTypeOf(rhs);
        if (lhsLlvm != rhsLlvm &&
            LLVMGetTypeKind(lhsLlvm) == LLVMIntegerTypeKind &&
            LLVMGetTypeKind(rhsLlvm) == LLVMIntegerTypeKind) {
            unsigned lhsWidth = LLVMGetIntTypeWidth(lhsLlvm);
            unsigned rhsWidth = LLVMGetIntTypeWidth(rhsLlvm);
            unsigned width = std::max(lhsWidth, rhsWidth);
            LLVMTypeRef wide = LLVMIntTypeInContext(context_, width);
            auto widen = [&](LLVMValueRef value, Type* type, unsigned from) {
                if (from == width) return value;
                // Enums are integers with the underlying type's signedness.
                bool signExtend = type && (type->kind == TypeKind::Int ||
                                           type->kind == TypeKind::Enum) &&
                                  type->isSigned;
                return signExtend ? LLVMBuildSExt(builder_, value, wide, "")
                                  : LLVMBuildZExt(builder_, value, wide, "");
            };
            lhs = widen(lhs, lhsType, lhsWidth);
            rhs = widen(rhs, rhsType, rhsWidth);
        }
        bool isSigned = operandType &&
                        (operandType->kind == TypeKind::Int ||
                         operandType->kind == TypeKind::Enum) &&
                        operandType->isSigned;
        return toBool(LLVMBuildICmp(builder_, predicateFor(isSigned), lhs, rhs, "cmp"));
    }

    switch (op) {
    case Tok::Plus: return LLVMBuildAdd(builder_, lhs, rhs, "");
    case Tok::Minus: return LLVMBuildSub(builder_, lhs, rhs, "");
    case Tok::Star: return LLVMBuildMul(builder_, lhs, rhs, "");
    case Tok::Slash:
        return operandType->isSigned ? LLVMBuildSDiv(builder_, lhs, rhs, "")
                                     : LLVMBuildUDiv(builder_, lhs, rhs, "");
    case Tok::Percent:
        return operandType->isSigned ? LLVMBuildSRem(builder_, lhs, rhs, "")
                                     : LLVMBuildURem(builder_, lhs, rhs, "");
    case Tok::Amp: return LLVMBuildAnd(builder_, lhs, rhs, "");
    case Tok::Pipe: return LLVMBuildOr(builder_, lhs, rhs, "");
    case Tok::Caret: return LLVMBuildXor(builder_, lhs, rhs, "");
    case Tok::Shl: return LLVMBuildShl(builder_, lhs, rhs, "");
    case Tok::Shr:
        return operandType->isSigned ? LLVMBuildAShr(builder_, lhs, rhs, "")
                                     : LLVMBuildLShr(builder_, lhs, rhs, "");
    case Tok::Shl3: return LLVMBuildShl(builder_, lhs, rhs, "");
    case Tok::Shr3:
        return LLVMBuildAShr(builder_, lhs, rhs, "");
    default:
        break;
    }
    throw CompileError(expr->loc, "unsupported binary operator");
}

LLVMValueRef Codegen::genCast(CastExpr* expr) {
    if (expr->typeValueCast) {
        if (expr->typeValue) {
            // A cast of a type name yields the descriptor of that type.
            return LLVMConstPointerCast(typeDescriptor(expr->typeValue),
                                        llvmType(expr->target));
        }
        // A cast of a "Type" value keeps its runtime descriptor.
        LLVMValueRef value = genExpr(expr->value.get());
        return convert(value, expr->value->type, expr->target);
    }
    if (expr->addressOfCast) {
        LLVMValueRef addr = genAddr(expr->value.get());
        return LLVMBuildPointerCast(builder_, addr, llvmType(expr->target), "");
    }
    LLVMValueRef value = genExpr(expr->value.get());
    // "cast,force(T)": the value's bits, reinterpreted as T. Same-size scalars
    // ("cast,force(u64) float64") round-trip through a stack slot, which is how
    // the Json number code reads a float's sign, exponent and mantissa bits.
    if (expr->force && expr->value->type && expr->target) {
        Type* from = expr->value->type;
        Type* to = expr->target;
        bool fromScalar = from->kind == TypeKind::Int || from->kind == TypeKind::Float ||
                          from->kind == TypeKind::Pointer || from->kind == TypeKind::Bool;
        bool toScalar = to->kind == TypeKind::Int || to->kind == TypeKind::Float ||
                        to->kind == TypeKind::Pointer || to->kind == TypeKind::Bool;
        int64_t fromSize = sizeOfType(from);
        int64_t toSize = sizeOfType(to);
        bool sameFamily = (isFloat(from) && isFloat(to)) ||
                          (isInteger(from) && isInteger(to));
        if (fromScalar && toScalar && fromSize == toSize && fromSize > 0 && !sameFamily) {
            LLVMTypeRef fromTy = llvmType(from);
            LLVMTypeRef toTy = llvmType(to);
            LLVMValueRef slot = entryAlloca(fromTy, ".cast.force");
            LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(from)));
            LLVMBuildStore(builder_, value, slot);
            return LLVMBuildLoad2(builder_, toTy,
                                  LLVMBuildBitCast(builder_, slot,
                                                   LLVMPointerType(toTy, 0), ""), "");
        }
    }
    return convert(value, expr->value->type, expr->target);
}

LLVMValueRef Codegen::genStoreWithOp(Expr* targetExpr, Tok op, Expr* valueExpr) {
    LLVMValueRef addr = genAddr(targetExpr);
    Type* targetType = targetExpr->type;
    Type* valueType = valueExpr->type;
    // "any.type" holds a 64-bit descriptor address although it is typed
    // "*Type_Info".
    if (auto* member = dynamic_cast<MemberExpr*>(targetExpr)) {
        Type* baseType = member->base->type;
        if (baseType && baseType->kind == TypeKind::Pointer) baseType = baseType->elem;
        if (baseType && baseType->kind == TypeKind::Any && member->name == "type") {
            LLVMValueRef value = genExpr(valueExpr);
            LLVMValueRef pointer =
                (valueType && valueType->kind == TypeKind::Pointer)
                    ? value
                    : LLVMBuildIntToPtr(builder_, value,
                                        LLVMPointerTypeInContext(context_, 0), "");
            LLVMValueRef bits = LLVMBuildPtrToInt(
                builder_, pointer, LLVMInt64TypeInContext(context_), "any.type");
            LLVMBuildStore(builder_, bits, addr);
            return pointer;
        }
    }
    // A struct literal assigned to struct-typed storage is filled in place:
    // materializing the aggregate value makes the back end expand a large
    // load/store into one move per byte at -O0.
    if (op == Tok::Eq) {
        if (auto* literal = dynamic_cast<StructLitExpr*>(valueExpr);
            literal && targetType && targetType->kind == TypeKind::Struct &&
            literal->structType == targetType) {
            fillStructLiteral(literal, addr);
            return LLVMBuildLoad2(builder_, llvmType(targetType), addr, "");
        }
    }
    LLVMValueRef value = genExpr(valueExpr);
    if (!value) {
        // A void value has nothing to store ("entry.value = value" in a
        // Table(Key, void) instantiation).
        return nullptr;
    }
    if (op != Tok::Eq) {
        LLVMValueRef current = LLVMBuildLoad2(builder_, llvmType(targetType), addr, "");
        if (targetType->kind == TypeKind::Pointer &&
            (op == Tok::PlusEq || op == Tok::MinusEq)) {
            LLVMValueRef index = convert(value, valueType, types_.intType(64, true));
            if (op == Tok::MinusEq) index = LLVMBuildNeg(builder_, index, "negidx");
            LLVMTypeRef elemTy =
                (!targetType->elem || targetType->elem->kind == TypeKind::Void)
                    ? LLVMInt8TypeInContext(context_)
                    : llvmType(targetType->elem);
            value = LLVMBuildGEP2(builder_, elemTy, current, &index, 1, "ptradd");
            LLVMBuildStore(builder_, value, addr);
            return value;
        }
        value = convert(value, valueType, targetType);
        switch (op) {
        case Tok::PlusEq:
            value = isFloat(targetType) ? LLVMBuildFAdd(builder_, current, value, "")
                                        : LLVMBuildAdd(builder_, current, value, "");
            break;
        case Tok::MinusEq:
            value = isFloat(targetType) ? LLVMBuildFSub(builder_, current, value, "")
                                        : LLVMBuildSub(builder_, current, value, "");
            break;
        case Tok::StarEq:
            value = isFloat(targetType) ? LLVMBuildFMul(builder_, current, value, "")
                                        : LLVMBuildMul(builder_, current, value, "");
            break;
        case Tok::SlashEq:
            value = isFloat(targetType)
                        ? LLVMBuildFDiv(builder_, current, value, "")
                        : (targetType->isSigned ? LLVMBuildSDiv(builder_, current, value, "")
                                                : LLVMBuildUDiv(builder_, current, value, ""));
            break;
        case Tok::PercentEq:
            value = isFloat(targetType)
                        ? LLVMBuildFRem(builder_, current, value, "")
                        : (targetType->isSigned ? LLVMBuildSRem(builder_, current, value, "")
                                                : LLVMBuildURem(builder_, current, value, ""));
            break;
        case Tok::AmpEq: value = LLVMBuildAnd(builder_, current, value, ""); break;
        case Tok::PipeEq: value = LLVMBuildOr(builder_, current, value, ""); break;
        case Tok::AmpAmpEq: value = LLVMBuildAnd(builder_, current, value, ""); break;
        case Tok::PipePipeEq: value = LLVMBuildOr(builder_, current, value, ""); break;
        case Tok::CaretEq: value = LLVMBuildXor(builder_, current, value, ""); break;
        case Tok::ShlEq: value = LLVMBuildShl(builder_, current, value, ""); break;
        case Tok::ShrEq:
            value = targetType->isSigned ? LLVMBuildAShr(builder_, current, value, "")
                                         : LLVMBuildLShr(builder_, current, value, "");
            break;
        default: break;
        }
    } else {
        // "slice = static_array;" is a view over the array's own storage, so a
        // write through either one is visible in the other.
        if (valueType && targetType && valueType->kind == TypeKind::Array &&
            isAddressable(valueExpr) &&
            ((targetType->kind == TypeKind::Slice && valueType->elem == targetType->elem) ||
             (targetType->kind == TypeKind::String && valueType->elem &&
              valueType->elem->kind == TypeKind::Int && valueType->elem->bits == 8))) {
            LLVMValueRef data = genAddr(valueExpr);
            value = LLVMGetUndef(llvmType(targetType));
            value = LLVMBuildInsertValue(
                builder_, value,
                LLVMConstInt(LLVMInt64TypeInContext(context_),
                             static_cast<uint64_t>(valueType->count), 0),
                0, "");
            value = LLVMBuildInsertValue(builder_, value, data, 1, "");
        } else {
            value = convert(value, valueType, targetType);
        }
    }
    LLVMBuildStore(builder_, value, addr);
    return value;
}

LLVMValueRef Codegen::genCompoundAssign(AssignExpr* expr) {
    ProcDecl* target = expr->opOverload;
    LLVMValueRef addr = genAddr(expr->target.get());
    Type* storedType = expr->target->type;
    std::vector<LLVMValueRef> args;
    bool largeRet = target->returns.size() == 1 && largeAggregate(target->returns[0].type);
    LLVMValueRef sretSlot = nullptr;
    if (largeRet) {
        // A separate slot: the receiver may be the very object being assigned,
        // and the callee zeroes its result storage on entry.
        sretSlot = entryAlloca(llvmType(target->returns[0].type), ".opret");
        args.push_back(sretSlot);
    }
    // "operator *=" may take the receiver by pointer, e.g. "obj *= 2".
    if (!target->params.empty() && target->params[0].type &&
        target->params[0].type->kind == TypeKind::Pointer &&
        storedType->kind != TypeKind::Pointer) {
        args.push_back(addr);
    } else if (!target->params.empty() && largeAggregate(target->params[0].type)) {
        args.push_back(addr);
    } else {
        LLVMValueRef current = LLVMBuildLoad2(builder_, llvmType(storedType), addr, "");
        args.push_back(convert(current, storedType, target->params[0].type));
    }
    LLVMValueRef value = genExpr(expr->value.get());
    args.push_back(convert(value, expr->value->type, target->params[1].type));

    if (largeRet) {
        LLVMBuildCall2(builder_, llvmProcFnType(target), functionFor(target), args.data(),
                       static_cast<unsigned>(args.size()), "");
        LLVMValueRef result =
            LLVMBuildLoad2(builder_, llvmType(target->returns[0].type), sretSlot, "");
        LLVMBuildStore(builder_, result, addr);
        return result;
    }
    if (target->returns.empty()) {
        LLVMBuildCall2(builder_, llvmProcFnType(target), functionFor(target), args.data(),
                       static_cast<unsigned>(args.size()), "");
        return nullptr;
    }

    if (target->returns.size() == 1) {
        LLVMValueRef result =
            LLVMBuildCall2(builder_, llvmProcFnType(target), functionFor(target),
                           args.data(), static_cast<unsigned>(args.size()), "");
        LLVMBuildStore(builder_, result, addr);
        return result;
    }

    std::vector<LLVMValueRef> slots;
    for (auto& ret : target->returns) {
        LLVMValueRef slot = entryAlloca(llvmType(ret.type), ".opret");
        LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(ret.type)));
        slots.push_back(slot);
    }
    for (LLVMValueRef slot : slots) args.push_back(slot);
    LLVMBuildCall2(builder_, llvmProcFnType(target), functionFor(target), args.data(),
                   static_cast<unsigned>(args.size()), "");
    LLVMValueRef result =
        LLVMBuildLoad2(builder_, llvmType(target->returns[0].type), slots[0], "");
    LLVMBuildStore(builder_, result, addr);
    return result;
}

LLVMValueRef Codegen::genExpr(Expr* expr) {
    if (!expr) return nullptr;

    if (auto* e = dynamic_cast<CodeExpr*>(expr)) {
        if (e->parsed) return genExpr(e->parsed.get());
        // A compile-time Code value never reaches code generation.
        return constInt(types_.intType(64, true), 0);
    }
    if (auto* e = dynamic_cast<InsertExpr*>(expr)) {
        return e->parsed ? genExpr(e->parsed.get()) : nullptr;
    }
    if (auto* e = dynamic_cast<BlockExpr*>(expr)) {
        for (auto& stmt : e->stmts) genStmt(stmt.get());
        return e->value ? genExpr(e->value.get()) : nullptr;
    }
    if (auto* e = dynamic_cast<TupleExpr*>(expr)) {
        // Multiple results of an "#expand" macro in a single-value context.
        return e->values.empty() ? nullptr : genExpr(e->values.front().get());
    }
    if (auto* e = dynamic_cast<RunExpr*>(expr)) {
        // "#run expr" is evaluated at compile time; code generation sees the
        // operand as an ordinary value.
        if (e->isBlock || !e->expr) {
            throw CompileError(e->loc,
                               "a '#run -> Type' block was not evaluated at compile time");
        }
        return genExpr(e->expr.get());
    }
    if (auto* e = dynamic_cast<DataRefExpr*>(expr)) {
        // A slice over a program data block: "{ count, @block }".
        LLVMValueRef global = dataSegmentGlobal(e->block);
        if (!global) throw CompileError(e->loc, "unknown program data block");
        const auto& segments = compilerDataSegments();
        const CompilerDataSegmentInfo& segment =
            segments[static_cast<size_t>(e->block)];
        LLVMTypeRef sliceTy = llvmType(e->type);
        LLVMValueRef slice = LLVMGetUndef(sliceTy);
        LLVMValueRef count =
            LLVMConstInt(LLVMInt64TypeInContext(context_), static_cast<uint64_t>(segment.count), 0);
        LLVMTypeRef i8ptr = LLVMPointerTypeInContext(context_, 0);
        slice = LLVMBuildInsertValue(builder_, slice, count, 0, "");
        slice = LLVMBuildInsertValue(builder_, slice, LLVMConstBitCast(global, i8ptr), 1, "");
        return slice;
    }
    if (auto* e = dynamic_cast<ProcedureOfCallExpr*>(expr)) {
        ProcDecl* target = e->target;
        if (!target) throw CompileError(e->loc, "#procedure_of_call has no target");
        auto wrapper = ccallWrappers_.find(target);
        LLVMValueRef fn = wrapper != ccallWrappers_.end() ? wrapper->second
                                                         : functionFor(target);
        if (LLVMValueRef value = ensureValueWrapper(target)) fn = value;
        return LLVMConstPointerCast(fn, llvmType(e->type));
    }
    if (auto* e = dynamic_cast<TypeInfoExpr*>(expr)) {
        // "type_info(T)" for a runtime Type value is the value itself.
        if (e->runtimeTypeValue) {
            LLVMValueRef value = genExpr(e->target.get());
            // A "*Type_Info" context holds the same address as a pointer.
            if (value && e->type &&
                LLVMGetTypeKind(llvmType(e->type)) == LLVMPointerTypeKind &&
                LLVMGetTypeKind(LLVMTypeOf(value)) == LLVMIntegerTypeKind) {
                value = LLVMBuildIntToPtr(builder_, value, llvmType(e->type), "");
            }
            return value;
        }
        // A pointer to the static descriptor of the reflected type.
        return LLVMConstPointerCast(typeDescriptor(e->reflected), llvmType(e->type));
    }
    if (auto* e = dynamic_cast<IntLitExpr*>(expr)) {
        if (e->type && e->type->kind == TypeKind::Float) {
            return LLVMConstReal(llvmType(e->type), static_cast<double>(e->value));
        }
        return constInt(e->type, e->value);
    }
    if (auto* e = dynamic_cast<FloatLitExpr*>(expr)) {
        return LLVMConstReal(llvmType(e->type), e->value);
    }
    if (auto* e = dynamic_cast<StringLitExpr*>(expr)) {
        return stringConstant(e->value);
    }
    if (auto* e = dynamic_cast<BoolLitExpr*>(expr)) {
        return LLVMConstInt(LLVMInt8TypeInContext(context_), e->value ? 1 : 0, 0);
    }
    if (auto* e = dynamic_cast<ExistsExpr*>(expr)) {
        if (!e->resolved) {
            throw CompileError(e->loc, "internal: '#exists' was not resolved");
        }
        return LLVMConstInt(LLVMInt8TypeInContext(context_), e->value ? 1 : 0, 0);
    }
    if (dynamic_cast<NullLitExpr*>(expr)) {
        return LLVMConstPointerNull(LLVMPointerTypeInContext(context_, 0));
    }
    if (auto* e = dynamic_cast<IdentExpr*>(expr)) return genIdent(e);
    if (dynamic_cast<UninitExpr*>(expr)) {
        if (!expr->type) throw CompileError(expr->loc, "'---' has no type");
        return LLVMConstNull(llvmType(expr->type));
    }
    if (auto* e = dynamic_cast<TypeOfExpr*>(expr)) {
        // A "Type" value stores the address of the type descriptor.
        if (e->type && e->type->kind == TypeKind::TypeInfo && e->resolvedType) {
            return LLVMConstPtrToInt(typeDescriptor(e->resolvedType),
                                     llvmType(e->type));
        }
        return stringConstant(e->typeNameText);
    }
    if (auto* e = dynamic_cast<AnonProcExpr*>(expr)) {
        if (e->resolved) {
            // A "#c_call" anonymous procedure is handed to C through its
            // C-ABI thunk, never the Jai-ABI body.
            auto wrapper = ccallWrappers_.find(e->resolved);
            if (wrapper != ccallWrappers_.end()) return wrapper->second;
            if (LLVMValueRef fn = functionFor(e->resolved)) {
                if (LLVMValueRef value = ensureValueWrapper(e->resolved)) return value;
                return fn;
            }
        }
        throw CompileError(expr->loc, "cannot use an anonymous procedure here");
    }
    if (auto* e = dynamic_cast<MultiAssignExpr*>(expr)) {
        auto isDiscard = [](Expr* target) {
            auto* ident = dynamic_cast<IdentExpr*>(target);
            return ident && ident->name == "_";
        };
        if (e->op != Tok::Eq) {
            for (size_t i = 0; i < e->targets.size(); ++i) {
                if (isDiscard(e->targets[i].get())) continue;
                size_t index = std::min(i, e->values.size() - 1);
                genStoreWithOp(e->targets[i].get(), e->op, e->values[index].get());
            }
            return nullptr;
        }
        if (e->values.size() == 1 && e->targets.size() > 1) {
            auto* call = dynamic_cast<CallExpr*>(e->values[0].get());
            if (call && call->resultTypes.size() >= e->targets.size()) {
                std::vector<LLVMValueRef> slots;
                for (Type* type : call->resultTypes) {
                    LLVMValueRef slot = entryAlloca(llvmType(type), ".maret");
                    LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(type)));
                    slots.push_back(slot);
                }
                genCallInto(call, slots);
                for (size_t i = 0; i < e->targets.size(); ++i) {
                    if (isDiscard(e->targets[i].get())) continue;
                    LLVMValueRef addr = genAddr(e->targets[i].get());
                    Type* targetType = e->targets[i]->type;
                    LLVMValueRef value =
                        LLVMBuildLoad2(builder_, llvmType(call->resultTypes[i]), slots[i], "");
                    LLVMBuildStore(builder_,
                                   convert(value, call->resultTypes[i], targetType), addr);
                }
                return nullptr;
            }
            // "a, b = 0;" fills every target with the same value.
            LLVMValueRef fill = genExpr(e->values[0].get());
            for (size_t i = 0; i < e->targets.size(); ++i) {
                if (isDiscard(e->targets[i].get())) continue;
                LLVMValueRef addr = genAddr(e->targets[i].get());
                Type* targetType = e->targets[i]->type;
                LLVMBuildStore(builder_, convert(fill, e->values[0]->type, targetType), addr);
            }
            return nullptr;
        }
        std::vector<LLVMValueRef> values;
        for (auto& value : e->values) values.push_back(genExpr(value.get()));
        for (size_t i = 0; i < e->targets.size(); ++i) {
            if (isDiscard(e->targets[i].get())) continue;
            LLVMValueRef addr = genAddr(e->targets[i].get());
            Type* targetType = e->targets[i]->type;
            LLVMValueRef converted = convert(values[i], e->values[i]->type, targetType);
            LLVMBuildStore(builder_, converted, addr);
        }
        return nullptr;
    }
    if (auto* e = dynamic_cast<UnaryExpr*>(expr)) return genUnary(e);
    if (auto* e = dynamic_cast<BinaryExpr*>(expr)) return genBinary(e);
    if (auto* e = dynamic_cast<AssignExpr*>(expr)) {
        // "_ = expr;" evaluates the right side for its side effects only.
        if (auto* ident = dynamic_cast<IdentExpr*>(e->target.get());
            ident && ident->name == "_") {
            genExpr(e->value.get());
            return nullptr;
        }
        if (auto* index = dynamic_cast<IndexExpr*>(e->target.get());
            index && index->isWrite && index->overload) {
            return genIndexCall(index->overload, index, e->value.get());
        }
        if (e->opOverload) return genCompoundAssign(e);
        return genStoreWithOp(e->target.get(), e->op, e->value.get());
    }
    // A value-returning "#expand" call: emit the inlined body in place.
    if (auto* e = dynamic_cast<CallExpr*>(expr); e && e->inlineExpansion) {
        return genExpr(e->inlineExpansion.get());
    }
    if (auto* e = dynamic_cast<CallExpr*>(expr)) return genCall(e);
    if (auto* e = dynamic_cast<IndexExpr*>(expr)) return genIndex(e);
    if (auto* e = dynamic_cast<SliceExpr*>(expr)) return genSlice(e);
    if (auto* e = dynamic_cast<MemberExpr*>(expr)) return genMember(e);
    if (auto* e = dynamic_cast<StructLitExpr*>(expr)) return genStructLiteral(e);
    if (auto* e = dynamic_cast<ArrayLitExpr*>(expr)) return genArrayLiteral(e);
    if (auto* e = dynamic_cast<CastExpr*>(expr)) return genCast(e);
    if (auto* e = dynamic_cast<EnumValueExpr*>(expr)) {
        if (!e->type || e->type->kind != TypeKind::Enum) {
            throw CompileError(e->loc, "cannot resolve enum value '." + e->member + "'");
        }
        for (auto& m : e->type->enumDecl->members) {
            if (m.name == e->member) return constInt(e->type, m.value);
        }
        throw CompileError(e->loc, "enum has no member '" + e->member + "'");
    }
    if (auto* e = dynamic_cast<SizeOfExpr*>(expr)) {
        int64_t value = e->isAlign ? alignOfType(e->target) : sizeOfType(e->target);
        return LLVMConstInt(LLVMInt64TypeInContext(context_),
                            static_cast<uint64_t>(value), 0);
    }
    if (auto* e = dynamic_cast<IfxExpr*>(expr)) {
        Expr* thenSrc = e->thenExpr ? e->thenExpr.get() : e->implicitThen;
        if (!thenSrc) thenSrc = e->cond.get();
        LLVMValueRef cond = truthy(genExpr(e->cond.get()), e->cond->type);
        // Only the branch that is taken may run: the other one can be invalid for
        // this value ("ifx p then p.field else 0" with a null p).
        if (fn_ && fn_->fn) {
            LLVMTypeRef valueTy = llvmType(e->type);
            bool isVoid = e->type && e->type->kind == TypeKind::Void;
            LLVMBasicBlockRef thenBlock =
                LLVMAppendBasicBlockInContext(context_, fn_->fn, "ifx.then");
            LLVMBasicBlockRef elseBlock =
                LLVMAppendBasicBlockInContext(context_, fn_->fn, "ifx.else");
            LLVMBasicBlockRef endBlock =
                LLVMAppendBasicBlockInContext(context_, fn_->fn, "ifx.end");
            LLVMBuildCondBr(builder_, cond, thenBlock, elseBlock);

            LLVMPositionBuilderAtEnd(builder_, thenBlock);
            LLVMValueRef thenValue = genExpr(thenSrc);
            if (!isVoid) thenValue = convert(thenValue, thenSrc->type, e->type);
            LLVMBasicBlockRef thenEnd = LLVMGetInsertBlock(builder_);
            bool thenFlows = !blockTerminated();
            if (thenFlows) LLVMBuildBr(builder_, endBlock);

            LLVMPositionBuilderAtEnd(builder_, elseBlock);
            LLVMValueRef elseValue =
                e->elseExpr ? genExpr(e->elseExpr.get()) : zeroValue(e->type);
            if (!isVoid && e->elseExpr) elseValue = convert(elseValue, e->elseExpr->type, e->type);
            LLVMBasicBlockRef elseEnd = LLVMGetInsertBlock(builder_);
            bool elseFlows = !blockTerminated();
            if (elseFlows) LLVMBuildBr(builder_, endBlock);

            LLVMPositionBuilderAtEnd(builder_, endBlock);
            if (isVoid) return nullptr;
            // A branch that ended in a jump never reaches here, so it has no value
            // to contribute.
            if (!thenFlows && !elseFlows) return LLVMConstNull(valueTy);

            LLVMValueRef phi = LLVMBuildPhi(builder_, valueTy, "ifx");
            LLVMValueRef incoming[2];
            LLVMBasicBlockRef incomingBlocks[2];
            unsigned incomingCount = 0;
            if (thenFlows) {
                incoming[incomingCount] = thenValue;
                incomingBlocks[incomingCount] = thenEnd;
                incomingCount += 1;
            }
            if (elseFlows) {
                incoming[incomingCount] = elseValue;
                incomingBlocks[incomingCount] = elseEnd;
                incomingCount += 1;
            }
            LLVMAddIncoming(phi, incoming, incomingBlocks, incomingCount);
            return phi;
        }
        LLVMValueRef thenValue = genExpr(thenSrc);
        LLVMValueRef elseValue =
            e->elseExpr ? genExpr(e->elseExpr.get()) : zeroValue(e->type);
        thenValue = convert(thenValue, thenSrc->type, e->type);
        if (e->elseExpr) elseValue = convert(elseValue, e->elseExpr->type, e->type);
        return LLVMBuildSelect(builder_, cond, thenValue, elseValue, "ifx");
    }

    throw CompileError(expr->loc, "unsupported expression in code generation");
}

// ---------------------------------------------------------------------------
// Calls
// ---------------------------------------------------------------------------

void Codegen::genCallInto(CallExpr* expr, const std::vector<LLVMValueRef>& slots) {
    if (expr->inlineExpansion) {
        // An "#expand" macro call whose expansion yields several values: run
        // its statements once, then store each result into its slot.
        auto* block = dynamic_cast<BlockExpr*>(expr->inlineExpansion.get());
        Expr* value = block ? block->value.get() : expr->inlineExpansion.get();
        if (block) {
            for (auto& stmt : block->stmts) genStmt(stmt.get());
        }
        if (auto* tuple = dynamic_cast<TupleExpr*>(value)) {
            for (size_t i = 0; i < slots.size() && i < tuple->values.size(); ++i) {
                LLVMValueRef result = genExpr(tuple->values[i].get());
                if (!result) continue;
                Type* to = i < expr->resultTypes.size() ? expr->resultTypes[i] : nullptr;
                LLVMBuildStore(builder_, convert(result, tuple->values[i]->type, to),
                               slots[i]);
            }
            return;
        }
        LLVMValueRef result = value ? genExpr(value) : nullptr;
        if (result && !slots.empty()) {
            Type* to = expr->resultTypes.empty() ? value->type : expr->resultTypes[0];
            LLVMBuildStore(builder_, convert(result, value->type, to), slots[0]);
        }
        return;
    }
    if (expr->builtin == "enum_range") {
        int64_t low = 0;
        int64_t high = 0;
        auto& members = expr->allocationType->enumDecl->members;
        if (!members.empty()) {
            low = members[0].value;
            high = low;
            for (auto& member : members) {
                if (member.value < low) low = member.value;
                if (member.value > high) high = member.value;
            }
        }
        LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
        if (!slots.empty()) {
            LLVMBuildStore(builder_, LLVMConstInt(i64Ty, static_cast<uint64_t>(low), 1),
                           slots[0]);
        }
        if (slots.size() > 1) {
            LLVMBuildStore(builder_, LLVMConstInt(i64Ty, static_cast<uint64_t>(high), 1),
                           slots[1]);
        }
        return;
    }
    if (expr->builtin == "get_field") {
        StructDecl* owner = expr->reflectStruct;
        if (slots.empty() || !owner || expr->reflectField < 0 ||
            static_cast<size_t>(expr->reflectField) >= owner->fields.size()) {
            return;
        }
        const StructFieldDecl& field = owner->fields[static_cast<size_t>(expr->reflectField)];
        // "get_field" hands out a pointer into the struct's member table, which
        // is a constant global and therefore outlives the call.
        LLVMTypeRef i8Ty = LLVMInt8TypeInContext(context_);
        LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
        LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
        LLVMValueRef result = LLVMConstNull(ptrTy);
        if (LLVMValueRef table = memberTable(owner)) {
            LLVMValueRef index[1] = {LLVMConstInt(
                i64Ty, static_cast<uint64_t>(kMemberRecordSize) *
                             static_cast<uint64_t>(expr->reflectField), 0)};
            result = LLVMBuildGEP2(builder_, i8Ty, table, index, 1, "field.member");
        }
        LLVMBuildStore(builder_, result, slots[0]);
        LLVMValueRef offsetValue =
            LLVMConstInt(i64Ty, static_cast<uint64_t>(field.offset), 1);
        if (slots.size() > 1) LLVMBuildStore(builder_, offsetValue, slots[1]);
        return;
    }
    if (expr->builtin == "get_field_runtime") {
        StructDecl* owner = expr->reflectStruct;
        if (slots.empty() || !owner || expr->args.size() < 2) return;
        LLVMTypeRef i8Ty = LLVMInt8TypeInContext(context_);
        LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
        LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
        LLVMValueRef table = memberTable(owner);
        if (!table) {
            LLVMBuildStore(builder_, LLVMConstNull(ptrTy), slots[0]);
            return;
        }
        int64_t elemSize = kMemberRecordSize;
        int64_t nameOffset = kMemberNameOffset;

        LLVMValueRef name = genExpr(expr->args[1].get());
        LLVMValueRef nameLen = LLVMBuildExtractValue(builder_, name, 0, "");
        LLVMValueRef nameData = LLVMBuildExtractValue(builder_, name, 1, "");
        LLVMValueRef eqFn = runtimeFn(
            "__dai_string_eq", i64Ty, {i64Ty, ptrTy, i64Ty, ptrTy},
            reinterpret_cast<void*>(&__dai_string_eq));

        auto bytePtr = [&](LLVMValueRef base, int64_t offset) {
            LLVMValueRef index[1] = {
                LLVMConstInt(i64Ty, static_cast<uint64_t>(offset), 0)};
            return LLVMBuildGEP2(builder_, i8Ty, base, index, 1, "");
        };

        LLVMValueRef result = LLVMConstNull(ptrTy);
        for (size_t i = 0; i < owner->fields.size(); i++) {
            LLVMValueRef elem =
                bytePtr(table, static_cast<int64_t>(i) * elemSize);
            if (i == 0) {
                // The table is built lazily; make sure it exists in memory.
                (void)elem;
            }
            LLVMValueRef memberLen =
                LLVMBuildLoad2(builder_, i64Ty,
                               bytePtr(elem, nameOffset), "");
            LLVMValueRef memberData =
                LLVMBuildLoad2(builder_, ptrTy,
                               bytePtr(elem, nameOffset + 8), "");
            LLVMValueRef args[4] = {nameLen, nameData, memberLen, memberData};
            LLVMTypeRef paramTypes[4] = {i64Ty, ptrTy, i64Ty, ptrTy};
            LLVMValueRef eq = LLVMBuildCall2(
                builder_, LLVMFunctionType(i64Ty, paramTypes, 4, 0), eqFn, args,
                4, "");
            LLVMValueRef matched = LLVMBuildICmp(
                builder_, LLVMIntNE, eq, LLVMConstInt(i64Ty, 0, 0), "");
            result = LLVMBuildSelect(builder_, matched, elem, result, "");
        }
        LLVMBuildStore(builder_, result, slots[0]);
        return;
    }
    if (expr->builtin == "NewArray") {
        LLVMValueRef data = nullptr;
        LLVMValueRef count = emitNewArray(expr, &data);
        if (!slots.empty()) {
            LLVMValueRef result = LLVMGetUndef(llvmType(expr->resultTypes[0]));
            result = LLVMBuildInsertValue(builder_, result, count, 0, "");
            result = LLVMBuildInsertValue(builder_, result, data, 1, "");
            LLVMBuildStore(builder_, result, slots[0]);
        }
        if (slots.size() > 1) LLVMBuildStore(builder_, data, slots[1]);
        return;
    }
    if (expr->target) {
        ProcDecl* target = expr->target;
        if (target->isIntrinsic && emitIntrinsicCall(expr, slots, nullptr)) return;
        ensureFunction(target);
        // A compiler-side procedure ("#compiler") has no run-time body: calls
        // to it are resolved during semantic analysis, so emit zeroed results
        // instead of an unresolved external symbol. "#entry_point" is the
        // exception: the compiler supplies that body (see "buildEntryWrapper").
        if (!target->isForeign && !target->isEntryPointDecl && !target->body &&
            !target->exprBody) {
            for (size_t i = 0; i < slots.size() && i < expr->resultTypes.size(); ++i) {
                LLVMBuildStore(builder_, LLVMConstNull(llvmType(expr->resultTypes[i])),
                               slots[i]);
            }
            return;
        }
        std::vector<LLVMValueRef> args;
        std::vector<bool> used(expr->args.size(), false);
        size_t positional = 0;
        // A huge aggregate result is written through a hidden out-pointer.
        bool largeRet = target->returns.size() == 1 && largeAggregate(target->returns[0].type);
        if (largeRet) {
            args.push_back(slots.empty()
                               ? entryAlloca(llvmType(target->returns[0].type), ".sret")
                               : slots[0]);
        }

        for (size_t i = 0; i < target->params.size(); ++i) {
            Param& param = target->params[i];
            if (param.isVariadic && expr->hasVariadicPack) {
                // Mark the arguments that formed the pack so that later named
                // parameters do not pick them up as positionals.
                for (size_t a = 0; a < expr->args.size(); ++a) {
                    if (!used[a] && expr->argNames[a] == param.name) used[a] = true;
                }
                for (size_t a = 0; a < expr->args.size(); ++a) {
                    if (used[a] || !expr->argNames[a].empty()) continue;
                    used[a] = true;
                    if (a < expr->argSpreads.size() && expr->argSpreads[a]) break;
                }
                Expr* pack = expr->variadicPack.get();
                LLVMValueRef value = nullptr;
                if (pack->type && (pack->type->kind == TypeKind::Slice ||
                                   pack->type->kind == TypeKind::DynArray)) {
                    value = convert(genExpr(pack), pack->type, param.type);
                } else {
                    value = genArgValue(pack, param.type);
                }
                args.push_back(value);
                continue;
            }
            int argIndex = -1;
            std::string paramName = param.name;
            if (!paramName.empty() && paramName[0] == '$') paramName.erase(0, 1);
            for (size_t a = 0; a < expr->args.size(); ++a) {
                if (!used[a] && expr->argNames[a] == paramName) {
                    argIndex = static_cast<int>(a);
                    break;
                }
            }
            if (argIndex < 0) {
                while (positional < expr->args.size() &&
                       (used[positional] || !expr->argNames[positional].empty())) {
                    ++positional;
                }
                if (positional < expr->args.size()) {
                    argIndex = static_cast<int>(positional++);
                }
            }

            LLVMValueRef value = nullptr;
            if (argIndex >= 0) {
                used[static_cast<size_t>(argIndex)] = true;
                Expr* arg = expr->args[static_cast<size_t>(argIndex)].get();
                value = genParamArg(param, arg);
            } else if (param.defaultValue) {
                applyCallerLocation(param.defaultValue, expr->loc);
                value = genParamArg(param, param.defaultValue);
            } else {
                throw CompileError(expr->loc, "missing argument '" + param.name + "'");
            }
            args.push_back(value);
        }

        LLVMValueRef calleeFn = functionFor(target);
        if (!calleeFn && takesVariadicTypes(target) &&
            (target->body || target->exprBody)) {
            calleeFn = declareVariadicTypesProc(target);
            ensureFunction(target);
        }
        if (!calleeFn) {
            // A compile-time-only procedure ("declare_variant(..types)") has no
            // runtime body; a call that survives to code generation yields the
            // zero value rather than an invalid call.
            if (target->returns.size() == 1 && !largeRet && !slots.empty()) {
                LLVMBuildStore(builder_, LLVMConstNull(llvmType(target->returns[0].type)),
                               slots[0]);
            }
            return;
        }
        LLVMValueRef savedContext = beginContextOverride(expr);
        if (largeRet) {
            LLVMBuildCall2(builder_, llvmProcFnType(target), calleeFn,
                           args.data(), static_cast<unsigned>(args.size()), "");
            endContextOverride(savedContext);
            return;
        }
        if (target->returns.size() == 1) {
            LLVMValueRef result =
                LLVMBuildCall2(builder_, llvmProcFnType(target), calleeFn,
                               args.data(), static_cast<unsigned>(args.size()), "");
            endContextOverride(savedContext);
            if (!slots.empty()) LLVMBuildStore(builder_, result, slots[0]);
            return;
        }
        for (LLVMValueRef slot : slots) args.push_back(slot);

        LLVMBuildCall2(builder_, llvmProcFnType(target), calleeFn, args.data(),
                       static_cast<unsigned>(args.size()), "");
        endContextOverride(savedContext);
        return;
    }

    LLVMValueRef callee = genExpr(expr->callee.get());
    Type* calleeType = expr->callee->type;
    if (!calleeType || calleeType->kind != TypeKind::Proc) {
        throw CompileError(expr->loc, "the callee is not a procedure");
    }

    std::vector<LLVMValueRef> args;
    // A variadic procedure's tail arrives as one packed array argument, exactly
    // like a direct call.
    size_t fixedCount = calleeType->params.size();
    if (calleeType->variadic && fixedCount > 0) --fixedCount;

    if (calleeType->cCallAbi && win64CAbi_) {
        // A "#c_call" procedure type holds a C function pointer, so the call
        // follows the C ABI: 1/2/4/8-byte aggregates travel as the integer that
        // carries them, larger ones through a pointer, a large result likewise.
        bool retIndirect = calleeType->returns.size() == 1 &&
                           cAbiIndirect(calleeType->returns[0]);
        LLVMValueRef retSlot = nullptr;
        if (retIndirect) {
            retSlot = slots.empty() ? entryAlloca(llvmType(calleeType->returns[0]), ".csret")
                                    : slots[0];
            args.push_back(retSlot);
        }
        for (size_t i = 0; i < fixedCount && i < expr->args.size(); ++i) {
            Expr* arg = expr->args[i].get();
            Type* paramType =
                i < calleeType->params.size() ? calleeType->params[i] : arg->type;
            LLVMValueRef value = genArgValue(arg, paramType);
            if (LLVMTypeRef scalar = cAbiScalarShape(paramType)) {
                LLVMTypeRef aggTy = llvmType(paramType);
                LLVMValueRef slot = entryAlloca(aggTy, ".carg");
                LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(paramType)));
                LLVMBuildStore(builder_, value, slot);
                value = LLVMBuildLoad2(builder_, scalar, slot, "");
            } else if (cAbiIndirect(paramType)) {
                LLVMTypeRef aggTy = llvmType(paramType);
                LLVMValueRef slot = entryAlloca(aggTy, ".carg");
                LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(paramType)));
                LLVMBuildStore(builder_, value, slot);
                value = slot;
            }
            args.push_back(value);
        }
        if (calleeType->variadic && !calleeType->params.empty()) {
            Type* packType = calleeType->params.back();
            Expr* pack = expr->variadicPack.get();
            if (pack) {
                args.push_back(genArgValue(pack, packType));
            } else {
                args.push_back(LLVMConstNull(llvmType(packType)));
            }
        }
        LLVMValueRef call = LLVMBuildCall2(builder_, llvmProcTypeCCall(calleeType), callee,
                                           args.data(),
                                           static_cast<unsigned>(args.size()), "");
        applyCAbiCallAttrs(call, calleeType);
        if (retIndirect) return;
        if (calleeType->returns.size() == 1) {
            LLVMValueRef result = call;
            Type* retType = calleeType->returns[0];
            if (LLVMTypeRef scalar = cAbiScalarShape(retType)) {
                LLVMTypeRef aggTy = llvmType(retType);
                LLVMValueRef slot = entryAlloca(aggTy, ".cret");
                LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(retType)));
                LLVMBuildStore(builder_, result, slot);
                result = LLVMBuildLoad2(builder_, aggTy, slot, "");
            }
            if (!slots.empty()) LLVMBuildStore(builder_, result, slots[0]);
            return;
        }
        for (LLVMValueRef slot : slots) args.push_back(slot);
        LLVMBuildCall2(builder_, llvmProcTypeCCall(calleeType), callee, args.data(),
                       static_cast<unsigned>(args.size()), "");
        return;
    }

    bool largeRet = calleeType->returns.size() == 1 &&
                    largeAggregate(calleeType->returns[0]);
    if (largeRet) {
        args.push_back(slots.empty()
                           ? entryAlloca(llvmType(calleeType->returns[0]), ".sret")
                           : slots[0]);
    }
    for (size_t i = 0; i < fixedCount && i < expr->args.size(); ++i) {
        Expr* arg = expr->args[i].get();
        Type* paramType = i < calleeType->params.size() ? calleeType->params[i] : arg->type;
        args.push_back(largeAggregate(paramType) ? largeAggregateArgAddr(arg, paramType)
                                                 : genArgValue(arg, paramType));
    }
    if (calleeType->variadic && !calleeType->params.empty()) {
        Type* packType = calleeType->params.back();
        Expr* pack = expr->variadicPack.get();
        if (pack) {
            if (pack->type && (pack->type->kind == TypeKind::Slice ||
                               pack->type->kind == TypeKind::DynArray)) {
                args.push_back(convert(genExpr(pack), pack->type, packType));
            } else {
                args.push_back(genArgValue(pack, packType));
            }
        } else {
            args.push_back(LLVMConstNull(llvmType(packType)));
        }
    }

    LLVMTypeRef fnType = llvmProcPointerType(calleeType->params, calleeType->returns);
    if (largeRet) {
        LLVMBuildCall2(builder_, fnType, callee, args.data(),
                       static_cast<unsigned>(args.size()), "");
        return;
    }
    if (calleeType->returns.size() == 1) {
        LLVMValueRef result = LLVMBuildCall2(builder_, fnType, callee, args.data(),
                                             static_cast<unsigned>(args.size()), "");
        if (!slots.empty()) LLVMBuildStore(builder_, result, slots[0]);
        return;
    }
    for (LLVMValueRef slot : slots) args.push_back(slot);
    LLVMBuildCall2(builder_, fnType, callee, args.data(),
                   static_cast<unsigned>(args.size()), "");
}

LLVMValueRef Codegen::genOperatorCall(BinaryExpr* expr) {
    ProcDecl* target = expr->opOverload;
    Expr* first = expr->opSwap ? expr->rhs.get() : expr->lhs.get();
    Expr* second = expr->opSwap ? expr->lhs.get() : expr->rhs.get();
    std::vector<LLVMValueRef> args;
    args.push_back(genParamArg(target->params[0], first));
    args.push_back(genParamArg(target->params[1], second));
    LLVMValueRef fn = functionFor(target);
    bool largeRet = target->returns.size() == 1 && largeAggregate(target->returns[0].type);
    LLVMValueRef sretSlot = nullptr;
    if (largeRet) {
        sretSlot = entryAlloca(llvmType(target->returns[0].type), ".opret");
        args.insert(args.begin(), sretSlot);
    }

    if (largeRet) {
        LLVMBuildCall2(builder_, llvmProcFnType(target), fn, args.data(),
                       static_cast<unsigned>(args.size()), "");
        return LLVMBuildLoad2(builder_, llvmType(target->returns[0].type), sretSlot, "");
    }
    if (target->returns.empty()) {
        LLVMBuildCall2(builder_, llvmProcFnType(target), fn, args.data(),
                       static_cast<unsigned>(args.size()), "");
        return nullptr;
    }
    if (target->returns.size() == 1) {
        return LLVMBuildCall2(builder_, llvmProcFnType(target), fn,
                              args.data(), static_cast<unsigned>(args.size()), "");
    }

    std::vector<LLVMValueRef> slots;
    for (auto& ret : target->returns) {
        LLVMValueRef slot = entryAlloca(llvmType(ret.type), ".opret");
        LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(ret.type)));
        slots.push_back(slot);
    }
    for (LLVMValueRef slot : slots) args.push_back(slot);

    LLVMBuildCall2(builder_, llvmProcFnType(target), fn, args.data(),
                   static_cast<unsigned>(args.size()), "");
    return LLVMBuildLoad2(builder_, llvmType(target->returns[0].type), slots[0], "");
}

LLVMValueRef Codegen::genOperatorCall(UnaryExpr* expr) {
    ProcDecl* target = expr->opOverload;
    std::vector<LLVMValueRef> args;
    args.push_back(genParamArg(target->params[0], expr->operand.get()));
    LLVMValueRef fn = functionFor(target);
    bool largeRet = target->returns.size() == 1 && largeAggregate(target->returns[0].type);
    LLVMValueRef sretSlot = nullptr;
    if (largeRet) {
        sretSlot = entryAlloca(llvmType(target->returns[0].type), ".opret");
        args.insert(args.begin(), sretSlot);
    }

    if (largeRet) {
        LLVMBuildCall2(builder_, llvmProcFnType(target), fn, args.data(),
                       static_cast<unsigned>(args.size()), "");
        return LLVMBuildLoad2(builder_, llvmType(target->returns[0].type), sretSlot, "");
    }
    if (target->returns.empty()) {
        LLVMBuildCall2(builder_, llvmProcFnType(target), fn, args.data(),
                       static_cast<unsigned>(args.size()), "");
        return nullptr;
    }
    if (target->returns.size() == 1) {
        return LLVMBuildCall2(builder_, llvmProcFnType(target), fn,
                              args.data(), static_cast<unsigned>(args.size()), "");
    }

    std::vector<LLVMValueRef> slots;
    for (auto& ret : target->returns) {
        LLVMValueRef slot = entryAlloca(llvmType(ret.type), ".opret");
        LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(ret.type)));
        slots.push_back(slot);
    }
    for (LLVMValueRef slot : slots) args.push_back(slot);

    LLVMBuildCall2(builder_, llvmProcFnType(target), fn, args.data(),
                   static_cast<unsigned>(args.size()), "");
    return LLVMBuildLoad2(builder_, llvmType(target->returns[0].type), slots[0], "");
}

LLVMValueRef Codegen::genCall(CallExpr* expr) {
    // The caller's trace node records where it is now, so a capture inside the
    // callee sees this call site's line.
    if (expr && !expr->isBake && expr->builtin.empty()) emitStackTraceLine(expr->loc);
    if (expr->isBake) {
        LLVMTypeRef type = llvmType(expr->type);
        if (expr->bakeIsInt) {
            return LLVMConstInt(type, static_cast<unsigned long long>(expr->bakeInt), 1);
        }
        return LLVMConstReal(type, expr->bakeFloat);
    }
    if (expr->builtin == "is_constant") {
        return LLVMConstInt(LLVMInt8TypeInContext(context_), expr->bakeInt ? 1 : 0, 0);
    }
    if (expr->builtin == "type_value") {
        if (auto* ident = dynamic_cast<IdentExpr*>(expr->callee.get())) {
            if (expr->type && expr->type->kind == TypeKind::TypeInfo &&
                ident->typeValue) {
                return LLVMConstPtrToInt(typeDescriptor(ident->typeValue),
                                         llvmType(expr->type));
            }
            return stringConstant(ident->typeNameText);
        }
        return stringConstant("");
    }
    if (expr->builtin == "type_to_string") {
        return stringConstant(expr->bakeString);
    }
    if (expr->builtin == "log" || expr->builtin == "log_value") {
        LLVMValueRef written = emitPrint(expr);
        // log adds a newline unless the message already ends with one.
        bool needsNewline = true;
        if (expr->builtin == "log") {
            if (auto* fmt = dynamic_cast<StringLitExpr*>(expr->args[0].get())) {
                needsNewline = fmt->value.empty() || fmt->value.back() != '\n';
            }
        }
        if (needsNewline) {
            LLVMTypeRef voidTy = LLVMVoidTypeInContext(context_);
            LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
            LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
            LLVMValueRef newline = LLVMBuildGlobalStringPtr(builder_, "\n", ".log_nl");
            LLVMValueRef fn = runtimeFn("__dai_print_bytes", voidTy, {ptrTy, i64Ty},
                                        reinterpret_cast<void*>(&__dai_print_bytes));
            LLVMValueRef args[2] = {newline, LLVMConstInt(i64Ty, 1, 0)};
            LLVMTypeRef params[2] = {ptrTy, i64Ty};
            LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, params, 2, 0), fn, args, 2, "");
        }
        return written;
    }
    if (expr->builtin == "print_dynamic" || expr->builtin == "log_dynamic" ||
        expr->builtin == "tprint_dynamic") {
        return emitDynamicPrint(expr);
    }
    if (expr->builtin == "print" || expr->builtin == "print_value") {
        return emitPrint(expr);
    }
    if (expr->builtin == "tprint" || expr->builtin == "tprint_value") {
        return emitTPrint(expr);
    }
    if (expr->builtin == "print_to_builder") {
        return emitPrintToBuilder(expr);
    }
    if (expr->builtin == "deinit") return emitDeinit(expr);
    if (expr->builtin == "print_item_to_builder") return emitPrintItemToBuilder(expr);
    if (expr->builtin == "memcpy") {
        LLVMValueRef destination = genExpr(expr->args[0].get());
        LLVMValueRef source = genExpr(expr->args[1].get());
        LLVMValueRef size = convert(genExpr(expr->args[2].get()), expr->args[2]->type,
                                    types_.intType(64, true));
        LLVMBuildMemCpy(builder_, destination, 1, source, 1, size);
        return nullptr;
    }
    if (expr->builtin == "memset") {
        LLVMValueRef destination = genExpr(expr->args[0].get());
        LLVMValueRef value = convert(genExpr(expr->args[1].get()), expr->args[1]->type,
                                     types_.intType(8, false));
        LLVMValueRef count = convert(genExpr(expr->args[2].get()), expr->args[2]->type,
                                     types_.intType(64, true));
        LLVMBuildMemSet(builder_, destination, value, count, 1);
        return nullptr;
    }
    if (expr->builtin == "New") {
        LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
        LLVMValueRef ptrTy = LLVMConstPointerNull(LLVMPointerTypeInContext(context_, 0));
        uint64_t size = static_cast<uint64_t>(sizeOfType(expr->allocationType));
        LLVMValueRef sizeValue = LLVMConstInt(i64Ty, size, 0);
        unsigned alignment = static_cast<unsigned>(alignOfType(expr->allocationType));
        LLVMValueRef block =
            emitAllocatorCall(sizeValue, LLVMConstInt(i64Ty, alignment, 0), ptrTy,
                              LLVMConstInt(i64Ty, 0, 0));
        // New returns zeroed memory, like the prelude wrapper it replaces.
        LLVMBuildMemSet(builder_, block,
                        LLVMConstInt(LLVMInt8TypeInContext(context_), 0, 0), sizeValue,
                        alignment > 0 ? alignment : 1);
        // Declared field defaults still apply on top of the zero fill.
        if (LLVMValueRef defaults = defaultValue(expr->allocationType)) {
            LLVMBuildStore(builder_, defaults, block);
        }
        return block;
    }
    if (expr->builtin == "NewArray") {
        LLVMValueRef data = nullptr;
        LLVMValueRef count = emitNewArray(expr, &data);
        LLVMValueRef result = LLVMGetUndef(llvmType(expr->type));
        result = LLVMBuildInsertValue(builder_, result, count, 0, "");
        result = LLVMBuildInsertValue(builder_, result, data, 1, "");
        return result;
    }
    // "assert" builds its message lazily: the message and the extra arguments
    // are only evaluated when the check fails. Real code relies on this, e.g.
    // "assert(p, \"%\", p.*)" where p is allowed to be null.
    if (expr->target && expr->target->name == "assert" && expr->args.size() >= 2 &&
        expr->resultTypes.empty()) {
        LLVMValueRef condition =
            truthy(genExpr(expr->args[0].get()), expr->args[0]->type);
        LLVMValueRef function = LLVMGetBasicBlockParent(LLVMGetInsertBlock(builder_));
        LLVMBasicBlockRef failBlock =
            LLVMAppendBasicBlockInContext(context_, function, "assert.fail");
        LLVMBasicBlockRef contBlock =
            LLVMAppendBasicBlockInContext(context_, function, "assert.end");
        LLVMBuildCondBr(builder_, condition, contBlock, failBlock);
        LLVMPositionBuilderAtEnd(builder_, failBlock);
        genCallInto(expr, {});
        LLVMBuildBr(builder_, contBlock);
        LLVMPositionBuilderAtEnd(builder_, contBlock);
        return nullptr;
    }
    if (expr->target && expr->target->isIntrinsic) {
        LLVMValueRef value = nullptr;
        if (emitIntrinsicCall(expr, {}, &value)) return value;
    }
    if (expr->target && !expr->target->isForeign && !expr->target->isEntryPointDecl &&
        !expr->target->body && !expr->target->exprBody) {
        // A compile-time-only helper has no runtime body: yield zeroed results
        // instead of an unresolved external symbol. "#entry_point" is the
        // exception: the compiler supplies that body (see "buildEntryWrapper").
        for (Type* type : expr->resultTypes) {
            LLVMValueRef zero = LLVMConstNull(llvmType(type));
            (void)zero;
            return zero;
        }
        return nullptr;
    }
    if (expr->target && expr->target->isForeign) {
        return genForeignCall(expr);
    }

    size_t resultCount = expr->resultTypes.size();
    if (resultCount == 0) {
        genCallInto(expr, {});
        return nullptr;
    }

    std::vector<LLVMValueRef> slots;
    for (Type* type : expr->resultTypes) {
        LLVMValueRef slot = entryAlloca(llvmType(type), ".callret");
        LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(type)));
        slots.push_back(slot);
    }
    genCallInto(expr, slots);

    // A call with several results used as a plain value keeps the first one;
    // the remaining results are discarded (Jai allows "x := f()" here).
    return LLVMBuildLoad2(builder_, llvmType(expr->resultTypes[0]), slots[0], "");
}

bool Codegen::emitIntrinsicCall(CallExpr* expr, const std::vector<LLVMValueRef>& slots,
                                LLVMValueRef* value) {
    ProcDecl* target = expr->target;
    const std::string& name = target->name;

    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef voidTy = LLVMVoidTypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);

    auto finish = [&](const std::vector<LLVMValueRef>& values) -> LLVMValueRef {
        std::vector<LLVMValueRef> targets = slots;
        bool owned = targets.empty() && !expr->resultTypes.empty();
        if (owned) {
            for (Type* resultType : expr->resultTypes) {
                LLVMValueRef slot = entryAlloca(llvmType(resultType), ".intrret");
                LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(resultType)));
                targets.push_back(slot);
            }
        }
        for (size_t i = 0; i < targets.size() && i < expr->resultTypes.size(); ++i) {
            Type* resultType = expr->resultTypes[i];
            LLVMTypeRef slotTy = llvmType(resultType);
            LLVMValueRef v =
                i < values.size() && values[i] ? values[i] : LLVMConstNull(slotTy);
            if (LLVMTypeOf(v) != slotTy) {
                if (LLVMGetTypeKind(LLVMTypeOf(v)) == LLVMIntegerTypeKind &&
                    LLVMGetTypeKind(slotTy) == LLVMIntegerTypeKind) {
                    unsigned fromBits = LLVMGetIntTypeWidth(LLVMTypeOf(v));
                    unsigned toBits = LLVMGetIntTypeWidth(slotTy);
                    v = fromBits < toBits ? LLVMBuildZExt(builder_, v, slotTy, "")
                                          : LLVMBuildTrunc(builder_, v, slotTy, "");
                } else {
                    v = LLVMConstNull(slotTy);
                }
            }
            LLVMBuildStore(builder_, v, targets[i]);
        }
        if (owned) {
            return LLVMBuildLoad2(builder_, llvmType(expr->resultTypes[0]), targets[0], "");
        }
        return nullptr;
    };
    auto deliver = [&](const std::vector<LLVMValueRef>& values) {
        LLVMValueRef result = finish(values);
        if (value) *value = result;
    };

    // The temporary-storage size the build script chose with
    // "set_build_options" (Compiler module), read by the runtime at startup.
    if (name == "__jaic_runtime_temporary_storage_size") {
        deliver({constInt(types_.intType(64, true), scriptTemporaryStorageSize())});
        return true;
    }

    // "get_runtime_info(w)" has a body ("return __runtime_info;"), so the
    // normal call path reads the global defineRuntimeInfo fills.

    if ((name == "sqrt" || name == "sin" || name == "cos" || name == "floor" ||
         name == "ceil") &&
        expr->args.size() == 1 && expr->args[0]->type && isFloat(expr->args[0]->type)) {
        // "sqrt", "sin", "cos", "floor" and "ceil" are declared #intrinsic so
        // they lower to the matching LLVM intrinsic at the declared width.
        Type* argType = expr->args[0]->type;
        bool is64 = argType->bits == 64;
        std::string intrinsicName = "llvm." + name + (is64 ? ".f64" : ".f32");
        unsigned id = LLVMLookupIntrinsicID(intrinsicName.c_str(), intrinsicName.size());
        if (id) {
            LLVMTypeRef paramTypes[1] = {llvmType(argType)};
            LLVMValueRef fn = LLVMGetIntrinsicDeclaration(module_, id, paramTypes, 1);
            LLVMValueRef arg = genArgValue(expr->args[0].get(), argType);
            LLVMValueRef args[1] = {arg};
            LLVMValueRef result =
                LLVMBuildCall2(builder_, LLVMGlobalGetValueType(fn), fn, args, 1, name.c_str());
            deliver({result});
            return true;
        }
    }

    // "fiber_init"/"fiber_switch"/"fiber_free" are the compiler's
    // stack-switching primitives (Extensions/Io runs its fibers on them).
    if (name == "fiber_init" && expr->args.size() == 5) {
        LLVMValueRef ctx = genExpr(expr->args[0].get());
        LLVMValueRef stack = genExpr(expr->args[1].get());
        LLVMValueRef size = convert(genExpr(expr->args[2].get()), expr->args[2]->type,
                                    types_.intType(64, true));
        LLVMValueRef entry = genExpr(expr->args[3].get());
        LLVMValueRef data = genExpr(expr->args[4].get());
        LLVMValueRef fn = runtimeFn("__dai_fiber_init", voidTy,
                                    {ptrTy, ptrTy, i64Ty, ptrTy, ptrTy},
                                    reinterpret_cast<void*>(&__dai_fiber_init));
        LLVMTypeRef params[5] = {ptrTy, ptrTy, i64Ty, ptrTy, ptrTy};
        LLVMValueRef args[5] = {ctx, stack, size, entry, data};
        LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, params, 5, 0), fn, args, 5, "");
        return true;
    }
    if (name == "fiber_switch" && expr->args.size() == 2) {
        LLVMValueRef from = genExpr(expr->args[0].get());
        LLVMValueRef to = genExpr(expr->args[1].get());
        // Each fiber keeps its own "context", so the switch saves the leaving
        // fiber's value and restores the entering one's.
        Type* contextType = nullptr;
        for (auto& var : program_.globals) {
            if (var->name == "context") {
                contextType = var->type;
                break;
            }
        }
        LLVMValueRef contextPtr = contextGlobal();
        LLVMValueRef contextSize = LLVMConstInt(
            i64Ty, contextType ? static_cast<unsigned long long>(sizeOfType(contextType)) : 0, 0);
        LLVMValueRef fn = runtimeFn("__dai_fiber_switch", voidTy,
                                    {ptrTy, ptrTy, ptrTy, i64Ty},
                                    reinterpret_cast<void*>(&__dai_fiber_switch));
        LLVMTypeRef params[4] = {ptrTy, ptrTy, ptrTy, i64Ty};
        LLVMValueRef args[4] = {from, to, contextPtr, contextSize};
        LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, params, 4, 0), fn, args, 4, "");
        return true;
    }
    if (name == "fiber_free" && expr->args.size() == 1) {
        LLVMValueRef ctx = genExpr(expr->args[0].get());
        LLVMValueRef fn = runtimeFn("__dai_fiber_free", voidTy, {ptrTy},
                                    reinterpret_cast<void*>(&__dai_fiber_free));
        LLVMTypeRef params[1] = {ptrTy};
        LLVMValueRef args[1] = {ctx};
        LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, params, 1, 0), fn, args, 1, "");
        return true;
    }

    if (name == "memcmp" && expr->args.size() == 3) {
        // "memcmp" is declared #intrinsic with no body; without this lowering it
        // fell into the "bodyless procedure" rule and always returned zero,
        // which made every byte comparison look equal.
        LLVMValueRef a = genExpr(expr->args[0].get());
        LLVMValueRef b = genExpr(expr->args[1].get());
        LLVMValueRef count = convert(genExpr(expr->args[2].get()), expr->args[2]->type,
                                     types_.intType(64, true));
        LLVMValueRef fn = runtimeFn("__dai_memcmp", i64Ty, {ptrTy, ptrTy, i64Ty},
                                    reinterpret_cast<void*>(&__dai_memcmp));
        LLVMValueRef args[3] = {a, b, count};
        LLVMTypeRef params[3] = {ptrTy, ptrTy, i64Ty};
        deliver({LLVMBuildCall2(builder_, LLVMFunctionType(i64Ty, params, 3, 0), fn, args, 3,
                                "")});
        return true;
    }
    if (name == "sign_mask" && expr->args.size() == 2) {
        LLVMValueRef source = genExpr(expr->args[0].get());
        LLVMValueRef width = genExpr(expr->args[1].get());
        LLVMValueRef fn = runtimeFn("__dai_sign_mask", i64Ty, {ptrTy, i64Ty},
                                    reinterpret_cast<void*>(&__dai_sign_mask));
        LLVMValueRef args[2] = {source, width};
        LLVMTypeRef params[2] = {ptrTy, i64Ty};
        deliver({LLVMBuildCall2(builder_, LLVMFunctionType(i64Ty, params, 2, 0), fn, args, 2,
                                "")});
        return true;
    }
    if (name == "byte_lookup" && expr->args.size() == 4) {
        LLVMValueRef dest = genExpr(expr->args[0].get());
        LLVMValueRef table = genExpr(expr->args[1].get());
        LLVMValueRef indices = genExpr(expr->args[2].get());
        LLVMValueRef width = genExpr(expr->args[3].get());
        LLVMValueRef fn = runtimeFn("__dai_byte_lookup", voidTy, {ptrTy, ptrTy, ptrTy, i64Ty},
                                    reinterpret_cast<void*>(&__dai_byte_lookup));
        LLVMValueRef args[4] = {dest, table, indices, width};
        LLVMTypeRef params[4] = {ptrTy, ptrTy, ptrTy, i64Ty};
        LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, params, 4, 0), fn, args, 4, "");
        deliver({});
        return true;
    }

    Type* pointerType = expr->args.empty() ? nullptr : expr->args[0]->type;
    Type* element = pointerType && pointerType->kind == TypeKind::Pointer ? pointerType->elem
                                                                         : nullptr;
    bool atomicElement =
        element && (element->kind == TypeKind::Int || element->kind == TypeKind::Bool ||
                    element->kind == TypeKind::Pointer || element->kind == TypeKind::Enum ||
                    // Procedure values are plain pointers, so atomics apply to them
                    // ("atomic_exchange(*callback, next)").
                    element->kind == TypeKind::Proc);
    if (!atomicElement) return false;

    LLVMTypeRef valueTy = llvmType(element);
    if (name == "atomic_load" && expr->args.size() == 1) {
        // A compare-exchange that can never change the value reads it atomically.
        LLVMValueRef ptr = genExpr(expr->args[0].get());
        LLVMValueRef zero = LLVMConstNull(valueTy);
        LLVMValueRef exchange =
            LLVMBuildAtomicCmpXchg(builder_, ptr, zero, zero,
                                   LLVMAtomicOrderingSequentiallyConsistent,
                                   LLVMAtomicOrderingSequentiallyConsistent, 0);
        deliver({LLVMBuildExtractValue(builder_, exchange, 0, "")});
        return true;
    }
    if (name == "atomic_store" && expr->args.size() == 2) {
        LLVMValueRef ptr = genExpr(expr->args[0].get());
        LLVMValueRef stored = genExpr(expr->args[1].get());
        LLVMBuildAtomicRMW(builder_, LLVMAtomicRMWBinOpXchg, ptr, stored,
                           LLVMAtomicOrderingSequentiallyConsistent, 0);
        deliver({});
        return true;
    }
    if (name == "atomic_exchange" && expr->args.size() == 2) {
        LLVMValueRef ptr = genExpr(expr->args[0].get());
        LLVMValueRef stored = genExpr(expr->args[1].get());
        LLVMValueRef old = LLVMBuildAtomicRMW(builder_, LLVMAtomicRMWBinOpXchg, ptr, stored,
                                              LLVMAtomicOrderingSequentiallyConsistent, 0);
        deliver({old});
        return true;
    }
    if (name == "compare_and_swap" && expr->args.size() == 3) {
        LLVMValueRef ptr = genExpr(expr->args[0].get());
        LLVMValueRef expected = genExpr(expr->args[1].get());
        LLVMValueRef desired = genExpr(expr->args[2].get());
        LLVMValueRef exchange =
            LLVMBuildAtomicCmpXchg(builder_, ptr, expected, desired,
                                   LLVMAtomicOrderingSequentiallyConsistent,
                                   LLVMAtomicOrderingSequentiallyConsistent, 0);
        LLVMValueRef oldValue = LLVMBuildExtractValue(builder_, exchange, 0, "");
        LLVMValueRef successBit = LLVMBuildExtractValue(builder_, exchange, 1, "");
        LLVMValueRef success =
            LLVMBuildZExt(builder_, successBit, LLVMInt8TypeInContext(context_), "");
        deliver({success, oldValue});
        return true;
    }
    return false;
}

// Calls a C function declared with "#foreign": arguments and results use the
// C ABI directly instead of the internal out-pointer convention.
LLVMValueRef Codegen::genForeignCall(CallExpr* expr) {
    ProcDecl* target = expr->target;
    std::vector<LLVMValueRef> args;
    std::vector<bool> used(expr->args.size(), false);
    size_t positional = 0;

    for (size_t i = 0; i < target->params.size(); ++i) {
        Param& param = target->params[i];
        if (param.isVariadic && !expr->hasVariadicPack) {
            // A foreign procedure's "..T" parameter is a C variadic tail: the
            // arguments follow one another in the call, with C promotions.
            for (size_t a = 0; a < expr->args.size(); ++a) {
                if (used[a] || !expr->argNames[a].empty()) continue;
                used[a] = true;
                Expr* arg = expr->args[a].get();
                LLVMValueRef value = genExpr(arg);
                Type* type = arg->type;
                if (type && type->kind == TypeKind::Float && type->bits == 32) {
                    value = convert(value, type, types_.floatType(64));
                } else if (type && (type->kind == TypeKind::Bool ||
                                    (type->kind == TypeKind::Int && type->bits < 64))) {
                    value = convert(value, type, types_.intType(64, type->isSigned));
                }
                args.push_back(value);
                if (a < expr->argSpreads.size() && expr->argSpreads[a]) break;
            }
            continue;
        }
        if (param.isVariadic && expr->hasVariadicPack) {
            // The variadic tail arrives as one packed slice argument.
            for (size_t a = 0; a < expr->args.size(); ++a) {
                if (!used[a] && expr->argNames[a] == param.name) used[a] = true;
            }
            for (size_t a = 0; a < expr->args.size(); ++a) {
                if (used[a] || !expr->argNames[a].empty()) continue;
                used[a] = true;
                if (a < expr->argSpreads.size() && expr->argSpreads[a]) break;
            }
            Expr* pack = expr->variadicPack.get();
            LLVMValueRef value = nullptr;
            if (pack->type && (pack->type->kind == TypeKind::Slice ||
                               pack->type->kind == TypeKind::DynArray)) {
                value = convert(genExpr(pack), pack->type, param.type);
            } else {
                value = genArgValue(pack, param.type);
            }
            args.push_back(value);
            continue;
        }
        int argIndex = -1;
        std::string paramName = param.name;
        if (!paramName.empty() && paramName[0] == '$') paramName.erase(0, 1);
        for (size_t a = 0; a < expr->args.size(); ++a) {
            if (!used[a] && expr->argNames[a] == paramName) {
                argIndex = static_cast<int>(a);
                break;
            }
        }
        if (argIndex < 0) {
            while (positional < expr->args.size() &&
                   (used[positional] || !expr->argNames[positional].empty())) {
                ++positional;
            }
            if (positional < expr->args.size()) argIndex = static_cast<int>(positional++);
        }

        LLVMValueRef value = nullptr;
        if (argIndex >= 0) {
            used[static_cast<size_t>(argIndex)] = true;
            Expr* arg = expr->args[static_cast<size_t>(argIndex)].get();
            value = genArgValue(arg, param.type);
        } else if (param.defaultValue) {
            value = genArgValue(param.defaultValue, param.type);
        } else {
            throw CompileError(expr->loc, "missing argument '" + param.name + "'");
        }
        if (param.type && param.type->kind == TypeKind::String) {
            value = LLVMBuildExtractValue(builder_, value, 1, "cstr");
        }
        args.push_back(value);
    }

    if (target->isCVarargs) {
        for (size_t a = 0; a < expr->args.size(); ++a) {
            if (used[a]) continue;
            Expr* arg = expr->args[a].get();
            LLVMValueRef value = genExpr(arg);
            Type* type = arg->type;
            // C default argument promotions.
            if (type && type->kind == TypeKind::Float && type->bits == 32) {
                value = convert(value, type, types_.floatType(64));
            } else if (type && (type->kind == TypeKind::Bool ||
                                (type->kind == TypeKind::Int && type->bits < 64))) {
                value = convert(value, type, types_.intType(64, type->isSigned));
            }
            args.push_back(value);
        }
    }

    LLVMValueRef fn = procFunctions_[target];
    // Two "#foreign" declarations may share one C symbol with different Dai
    // parameter types (HANDLE as *void vs s64, LARGE_INTEGER as a union vs
    // s64). The module holds the first signature, so adapt the arguments to it.
    LLVMTypeRef fnType = LLVMGlobalGetValueType(fn);
    unsigned paramCount = LLVMCountParamTypes(fnType);
    std::vector<LLVMTypeRef> paramTypes(paramCount);
    if (paramCount) LLVMGetParamTypes(fnType, paramTypes.data());
    // Windows x64 passes an aggregate of another size than 1/2/4/8 bytes as a
    // pointer to a copy, and returns one through a hidden out-pointer.
    bool sret = target->returns.size() == 1 && cAbiIndirect(target->returns[0].type) &&
                paramCount == args.size() + 1 &&
                LLVMGetTypeKind(LLVMGetReturnType(fnType)) == LLVMVoidTypeKind;
    unsigned base = sret ? 1u : 0u;
    std::vector<LLVMValueRef> callArgs;
    std::vector<std::pair<unsigned, LLVMTypeRef>> byvalArgs;
    LLVMValueRef sretSlot = nullptr;
    if (sret) {
        sretSlot = entryAlloca(llvmType(target->returns[0].type), ".sret");
        LLVMSetAlignment(sretSlot, 8);
        callArgs.push_back(sretSlot);
    }
    for (size_t i = 0; i < args.size(); ++i) {
        LLVMValueRef value = args[i];
        if (!value) continue;
        LLVMTypeRef want = i + base < paramTypes.size() ? paramTypes[i + base] : nullptr;
        LLVMTypeRef have = LLVMTypeOf(value);
        LLVMTypeKind haveKind = LLVMGetTypeKind(have);
        if (want && LLVMGetTypeKind(want) == LLVMPointerTypeKind &&
            (haveKind == LLVMStructTypeKind || haveKind == LLVMArrayTypeKind) &&
            LLVMABISizeOfType(LLVMGetModuleDataLayout(module_), have) > 8) {
            LLVMValueRef slot = entryAlloca(have, ".c_byval");
            LLVMSetAlignment(slot, 8);
            LLVMBuildStore(builder_, value, slot);
            byvalArgs.push_back({static_cast<unsigned>(callArgs.size()), have});
            callArgs.push_back(slot);
            continue;
        }
        if (want && want != have) {
            LLVMTypeKind wantKind = LLVMGetTypeKind(want);
            if (wantKind == LLVMIntegerTypeKind && haveKind == LLVMPointerTypeKind) {
                value = LLVMBuildPtrToInt(builder_, value, want, "");
            } else if (wantKind == LLVMPointerTypeKind && haveKind == LLVMIntegerTypeKind) {
                value = LLVMBuildIntToPtr(builder_, value, want, "");
            } else if (LLVMABISizeOfType(LLVMGetModuleDataLayout(module_), want) ==
                       LLVMABISizeOfType(LLVMGetModuleDataLayout(module_), have)) {
                // Same-size but different representation (a union passed to the
                // "s64" variant of a C declaration): reinterpret through memory.
                LLVMValueRef slot = entryAlloca(have, ".cfnarg");
                LLVMBuildStore(builder_, value, slot);
                value = LLVMBuildLoad2(builder_, want, slot, "");
            }
        }
        callArgs.push_back(value);
    }
    LLVMValueRef call = LLVMBuildCall2(builder_, fnType, fn, callArgs.data(),
                                       static_cast<unsigned>(callArgs.size()), "");
    if (win64CAbi_) {
        auto typeAttr = [&](const char* name, LLVMTypeRef type) {
            unsigned kind = LLVMGetEnumAttributeKindForName(name, std::strlen(name));
            return LLVMCreateTypeAttribute(context_, kind, type);
        };
        auto alignAttr = [&]() {
            unsigned kind = LLVMGetEnumAttributeKindForName("align", 5);
            return LLVMCreateEnumAttribute(context_, kind, 8);
        };
        if (sret) {
            LLVMAddCallSiteAttribute(call, 1,
                                     typeAttr("sret", llvmType(target->returns[0].type)));
            LLVMAddCallSiteAttribute(call, 1, alignAttr());
        }
        for (auto& entry : byvalArgs) {
            LLVMAddCallSiteAttribute(call, entry.first + 1, typeAttr("byval", entry.second));
            LLVMAddCallSiteAttribute(call, entry.first + 1, alignAttr());
        }
    }
    if (sret) {
        return LLVMBuildLoad2(builder_, llvmType(target->returns[0].type), sretSlot, "");
    }
    if (target->returns.empty()) return nullptr;
    // The module keeps the first signature of a shared C symbol; when this
    // declaration names a different result type (CreateIoCompletionPort as
    // HANDLE and as s64), fold the call's result into the Jai type.
    Type* returnType = target->returns[0].type;
    if (returnType) {
        LLVMTypeRef want = llvmType(returnType);
        LLVMTypeRef have = LLVMTypeOf(call);
        if (have != want) {
            LLVMTypeKind wantKind = LLVMGetTypeKind(want);
            LLVMTypeKind haveKind = LLVMGetTypeKind(have);
            if (wantKind == LLVMIntegerTypeKind && haveKind == LLVMPointerTypeKind) {
                call = LLVMBuildPtrToInt(builder_, call, want, "");
            } else if (wantKind == LLVMPointerTypeKind && haveKind == LLVMIntegerTypeKind) {
                call = LLVMBuildIntToPtr(builder_, call, want, "");
            } else if (LLVMABISizeOfType(LLVMGetModuleDataLayout(module_), want) ==
                       LLVMABISizeOfType(LLVMGetModuleDataLayout(module_), have)) {
                LLVMValueRef slot = entryAlloca(have, ".cfnret");
                LLVMBuildStore(builder_, call, slot);
                call = LLVMBuildLoad2(builder_, want, slot, "");
            }
        }
    }
    return call;
}

// ---------------------------------------------------------------------------
// Builtins
// ---------------------------------------------------------------------------

void Codegen::emitPrintValue(Expr* arg) {
    Type* type = arg->type;
    if (!type) throw CompileError(arg->loc, "cannot print an untyped value");
    // "print" takes its values as Any, so a place argument ("p.*") is passed by
    // address; a null pointer therefore has no payload to format.
    if (auto* deref = dynamic_cast<UnaryExpr*>(arg);
        deref && deref->op == Tok::Shl && !deref->valueDeref && deref->operand &&
        deref->operand->type && deref->operand->type->kind == TypeKind::Pointer &&
        type->kind != TypeKind::Void) {
        LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
        LLVMValueRef pointer = genExpr(deref->operand.get());
        LLVMValueRef pointerNull = LLVMBuildICmp(
            builder_, LLVMIntEQ, pointer, LLVMConstPointerNull(ptrTy), "print.isnull");
        LLVMBasicBlockRef failBlock =
            LLVMAppendBasicBlockInContext(context_, fn_->fn, "print.missing");
        LLVMBasicBlockRef valueBlock =
            LLVMAppendBasicBlockInContext(context_, fn_->fn, "print.value");
        LLVMBuildCondBr(builder_, pointerNull, failBlock, valueBlock);
        LLVMPositionBuilderAtEnd(builder_, failBlock);
        LLVMValueRef message =
            LLVMBuildGlobalStringPtr(builder_, "cannot format an Any without payload storage",
                                     ".fmtfail");
        LLVMValueRef fn = runtimeFn("__dai_format_fail", LLVMVoidTypeInContext(context_),
                                    {ptrTy},
                                    reinterpret_cast<void*>(&__dai_format_fail));
        LLVMTypeRef params[1] = {ptrTy};
        LLVMValueRef args[1] = {message};
        LLVMBuildCall2(builder_, LLVMFunctionType(LLVMVoidTypeInContext(context_), params, 1, 0),
                       fn, args, 1, "");
        LLVMBuildUnreachable(builder_);
        LLVMPositionBuilderAtEnd(builder_, valueBlock);
    }
    emitPrintTyped(genExpr(arg), type, arg->loc);
}

void Codegen::emitPrintStyledInteger(LLVMValueRef value, bool isSigned) {
    LLVMTypeRef voidTy = LLVMVoidTypeInContext(context_);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef i32Ty = LLVMInt32TypeInContext(context_);
    LLVMTypeRef i16Ty = LLVMInt16TypeInContext(context_);
    LLVMTypeRef i8Ty = LLVMInt8TypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);

    auto printPlain = [&]() {
        const char* name = isSigned ? "__dai_print_i64" : "__dai_print_u64";
        void* address = isSigned ? reinterpret_cast<void*>(&__dai_print_i64)
                                 : reinterpret_cast<void*>(&__dai_print_u64);
        LLVMValueRef fn = runtimeFn(name, voidTy, {i64Ty}, address);
        LLVMValueRef args[1] = {value};
        LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, &i64Ty, 1, 0), fn, args, 1, "");
    };

    // "print" reads its integer defaults from
    // context.print_style.default_format_int, so a program that changes the
    // style sees the new base, padding and separators.
    StructDecl* styleDecl = findStructDecl("Print_Style");
    StructDecl* intDecl = findStructDecl("FormatInt");
    int64_t styleOffset = -1;
    if (StructDecl* contextDecl = findStructDecl("Context")) {
        for (auto& field : contextDecl->fields) {
            if (field.name != "print_style") continue;
            styleOffset = field.offset;
            if (field.type && field.type->structDecl) styleDecl = field.type->structDecl;
            break;
        }
    }
    int64_t styleBlock = -1;
    if (styleDecl) {
        styleBlock = fieldOffset(styleDecl, "default_format_int");
        for (auto& field : styleDecl->fields) {
            if (field.name == "default_format_int" && field.type && field.type->structDecl) {
                intDecl = field.type->structDecl;
            }
        }
    }
    int64_t baseOffset = fieldOffset(intDecl, "base");
    int64_t minimumOffset = fieldOffset(intDecl, "minimum_digits");
    int64_t paddingOffset = fieldOffset(intDecl, "padding");
    int64_t commaDigitsOffset = fieldOffset(intDecl, "digits_per_comma");
    int64_t commaStringOffset = fieldOffset(intDecl, "comma_string");
    if (styleOffset < 0 || styleBlock < 0 || baseOffset < 0 || minimumOffset < 0 ||
        paddingOffset < 0 || commaDigitsOffset < 0 || commaStringOffset < 0) {
        printPlain();
        return;
    }

    LLVMValueRef contextPtr = contextGlobal();
    int64_t base = styleOffset + styleBlock;
    auto loadAt = [&](int64_t offset, LLVMTypeRef type) {
        LLVMValueRef index = LLVMConstInt(i64Ty, static_cast<uint64_t>(offset), 0);
        LLVMValueRef address =
            LLVMBuildGEP2(builder_, i8Ty, contextPtr, &index, 1, ".print.style");
        return LLVMBuildLoad2(builder_, type, address, "");
    };
    LLVMValueRef baseValue = loadAt(base + baseOffset, i64Ty);
    LLVMValueRef minimumValue = loadAt(base + minimumOffset, i64Ty);
    LLVMValueRef paddingByte = loadAt(base + paddingOffset, i8Ty);
    LLVMValueRef padding = LLVMBuildZExt(builder_, paddingByte, i32Ty, "");
    LLVMValueRef commaDigits16 = loadAt(base + commaDigitsOffset, i16Ty);
    LLVMValueRef commaDigits = LLVMBuildZExt(builder_, commaDigits16, i64Ty, "");
    LLVMValueRef commaCount = loadAt(base + commaStringOffset, i64Ty);
    LLVMValueRef commaData = loadAt(base + commaStringOffset + 8, ptrTy);

    LLVMValueRef fn = runtimeFn("__dai_print_int_style", voidTy,
                                {i64Ty, i64Ty, i64Ty, i32Ty, i64Ty, i64Ty, ptrTy, i32Ty},
                                reinterpret_cast<void*>(&__dai_print_int_style));
    LLVMTypeRef params[8] = {i64Ty, i64Ty, i64Ty, i32Ty, i64Ty, i64Ty, ptrTy, i32Ty};
    LLVMValueRef args[8] = {value,          baseValue, minimumValue, padding,
                            commaDigits,    commaCount, commaData,
                            LLVMConstInt(i32Ty, isSigned ? 1 : 0, 0)};
    LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, params, 8, 0), fn, args, 8, "");
}

void Codegen::emitPrintTyped(LLVMValueRef value, Type* type, SourceLoc loc, bool inside) {
    LLVMTypeRef voidTy = LLVMVoidTypeInContext(context_);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef f64Ty = LLVMDoubleTypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    LLVMTypeRef i8Ty = LLVMInt8TypeInContext(context_);

    auto printLiteral = [&](const std::string& text) {
        LLVMValueRef data = LLVMBuildGlobalStringPtr(builder_, text.c_str(), ".fmt");
        LLVMValueRef fn = runtimeFn("__dai_print_bytes", voidTy, {ptrTy, i64Ty},
                                    reinterpret_cast<void*>(&__dai_print_bytes));
        LLVMTypeRef paramTypes[2] = {ptrTy, i64Ty};
        LLVMValueRef args[2] = {
            data, LLVMConstInt(i64Ty, static_cast<uint64_t>(text.size()), 0)};
        LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, paramTypes, 2, 0), fn, args, 2, "");
    };

    bool isComposite = type->kind == TypeKind::Struct ||
                       type->kind == TypeKind::Slice ||
                       type->kind == TypeKind::DynArray ||
                       type->kind == TypeKind::Array;
    static std::vector<Type*> printing;
    if (isComposite &&
        std::find(printing.begin(), printing.end(), type) != printing.end()) {
        // Self-referential types cannot be expanded; print a placeholder.
        printLiteral("...");
        return;
    }
    printing.push_back(type);
    struct PrintGuard {
        std::vector<Type*>* stack;
        ~PrintGuard() { stack->pop_back(); }
    } printGuard{&printing};

    if (type->kind == TypeKind::Void) {
        printLiteral("void");
        return;
    }

    if (type->kind == TypeKind::Any) {
        // Field 0 is the type descriptor address; dispatch on its tag.
        LLVMValueRef typeValue = LLVMBuildExtractValue(builder_, value, 0, "any.type");
        LLVMValueRef data = LLVMBuildExtractValue(builder_, value, 1, "any.data");
        LLVMBasicBlockRef endBlock =
            LLVMAppendBasicBlockInContext(context_, fn_->fn, "any.end");
        // A zero-initialized Any has no descriptor to read the tag from.
        LLVMBasicBlockRef nullBlock =
            LLVMAppendBasicBlockInContext(context_, fn_->fn, "any.null");
        LLVMBasicBlockRef descBlock =
            LLVMAppendBasicBlockInContext(context_, fn_->fn, "any.described");
        LLVMValueRef nullPtr = LLVMConstPointerNull(ptrTy);
        LLVMValueRef isNull =
            LLVMBuildICmp(builder_, LLVMIntEQ, typeValue, LLVMConstInt(i64Ty, 0, 0), "");
        LLVMBuildCondBr(builder_, isNull, nullBlock, descBlock);
        auto emitFormatFail = [&](const char* message) {
            LLVMValueRef text = LLVMBuildGlobalStringPtr(builder_, message, ".fmtfail");
            LLVMValueRef fn = runtimeFn("__dai_format_fail", voidTy, {ptrTy},
                                        reinterpret_cast<void*>(&__dai_format_fail));
            LLVMTypeRef params[1] = {ptrTy};
            LLVMValueRef args[1] = {text};
            LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, params, 1, 0), fn, args, 1, "");
        };

        // A descriptor with no payload is a fault when the type needs storage.
        LLVMPositionBuilderAtEnd(builder_, descBlock);
        LLVMValueRef desc = LLVMBuildIntToPtr(builder_, typeValue, ptrTy, "any.desc");
        LLVMValueRef sizeIndex = LLVMConstInt(i64Ty, 8, 0);
        LLVMValueRef sizeAddr = LLVMBuildGEP2(builder_, i8Ty, desc, &sizeIndex, 1, "");
        LLVMValueRef anySize = LLVMBuildLoad2(builder_, i64Ty, sizeAddr, "any.size");
        LLVMValueRef dataNull =
            LLVMBuildICmp(builder_, LLVMIntEQ, data, nullPtr, "any.datanull");
        LLVMValueRef hasSize = LLVMBuildICmp(builder_, LLVMIntSGT, anySize,
                                             LLVMConstInt(i64Ty, 0, 0), "");
        LLVMValueRef missingPayload = LLVMBuildAnd(builder_, dataNull, hasSize, "");
        LLVMBasicBlockRef missingBlock =
            LLVMAppendBasicBlockInContext(context_, fn_->fn, "any.missing");
        LLVMBasicBlockRef tagBlock =
            LLVMAppendBasicBlockInContext(context_, fn_->fn, "any.tag");
        LLVMBuildCondBr(builder_, missingPayload, missingBlock, tagBlock);
        LLVMPositionBuilderAtEnd(builder_, missingBlock);
        emitFormatFail("cannot format an Any without payload storage");
        LLVMBuildUnreachable(builder_);
        LLVMPositionBuilderAtEnd(builder_, tagBlock);
        LLVMValueRef tag = LLVMBuildLoad2(builder_, LLVMInt32TypeInContext(context_), desc,
                                         "any.tag");
        LLVMValueRef sw = LLVMBuildSwitch(builder_, tag, endBlock, 5);

        auto callVoid1 = [&](const char* name, LLVMTypeRef paramTy, LLVMValueRef arg,
                             void* address) {
            LLVMValueRef fn = runtimeFn(name, voidTy, {paramTy}, address);
            LLVMTypeRef params[1] = {paramTy};
            LLVMValueRef args[1] = {arg};
            LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, params, 1, 0), fn, args, 1, "");
        };
        auto emitCase = [&](int64_t caseValue, auto&& body) {
            LLVMBasicBlockRef block =
                LLVMAppendBasicBlockInContext(context_, fn_->fn, "any.case");
            LLVMAddCase(sw, LLVMConstInt(LLVMInt32TypeInContext(context_),
                                         static_cast<uint64_t>(caseValue), 0), block);
            LLVMPositionBuilderAtEnd(builder_, block);
            body();
            if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(builder_))) {
                LLVMBuildBr(builder_, endBlock);
            }
        };

        // Type_Info_Tag: INTEGER=0, FLOAT=1, BOOL=2, STRING=3, POINTER=4.
        emitCase(0, [&] {
            LLVMValueRef v = LLVMBuildLoad2(builder_, i64Ty, data, "");
            callVoid1("__dai_print_i64", i64Ty, v, reinterpret_cast<void*>(&__dai_print_i64));
        });
        emitCase(1, [&] {
            // The payload keeps the value's own width: load f32 or f64 based on
            // the descriptor's runtime_size.
            LLVMValueRef index8 = LLVMConstInt(i64Ty, 8, 0);
            LLVMValueRef sizeAddr = LLVMBuildGEP2(builder_, i8Ty, desc, &index8, 1, "");
            LLVMValueRef size = LLVMBuildLoad2(builder_, i64Ty, sizeAddr, "");
            LLVMValueRef narrow =
                LLVMBuildICmp(builder_, LLVMIntEQ, size, LLVMConstInt(i64Ty, 4, 0), "");
            LLVMBasicBlockRef f32Block =
                LLVMAppendBasicBlockInContext(context_, fn_->fn, "any.f32");
            LLVMBasicBlockRef f64Block =
                LLVMAppendBasicBlockInContext(context_, fn_->fn, "any.f64");
            LLVMBuildCondBr(builder_, narrow, f32Block, f64Block);
            LLVMPositionBuilderAtEnd(builder_, f32Block);
            LLVMValueRef small =
                LLVMBuildLoad2(builder_, LLVMFloatTypeInContext(context_), data, "");
            LLVMValueRef widened = LLVMBuildFPExt(builder_, small, f64Ty, "");
            callVoid1("__dai_print_f64", f64Ty, widened,
                      reinterpret_cast<void*>(&__dai_print_f64));
            LLVMBuildBr(builder_, endBlock);
            LLVMPositionBuilderAtEnd(builder_, f64Block);
            LLVMValueRef wide = LLVMBuildLoad2(builder_, f64Ty, data, "");
            callVoid1("__dai_print_f64", f64Ty, wide,
                      reinterpret_cast<void*>(&__dai_print_f64));
            LLVMBuildBr(builder_, endBlock);
        });
        emitCase(2, [&] {
            LLVMValueRef v = LLVMBuildLoad2(builder_, i8Ty, data, "");
            callVoid1("__dai_print_bool", i8Ty, v, reinterpret_cast<void*>(&__dai_print_bool));
        });
        emitCase(3, [&] {
            LLVMTypeRef strTy = llvmType(types_.stringType());
            LLVMValueRef count = LLVMBuildLoad2(builder_, i64Ty, data, "");
            LLVMValueRef dataField = LLVMBuildStructGEP2(builder_, strTy, data, 1, "");
            LLVMValueRef strData = LLVMBuildLoad2(builder_, ptrTy, dataField, "");
            LLVMValueRef fn = runtimeFn("__dai_print_str", voidTy, {i64Ty, ptrTy},
                                        reinterpret_cast<void*>(&__dai_print_str));
            LLVMTypeRef params[2] = {i64Ty, ptrTy};
            LLVMValueRef args[2] = {count, strData};
            LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, params, 2, 0), fn, args, 2, "");
        });
        emitCase(4, [&] {
            LLVMValueRef v = LLVMBuildLoad2(builder_, ptrTy, data, "");
            callVoid1("__dai_print_ptr", ptrTy, v,
                      reinterpret_cast<void*>(&__dai_print_ptr));
        });

        LLVMPositionBuilderAtEnd(builder_, nullBlock);
        LLVMValueRef nullData =
            LLVMBuildICmp(builder_, LLVMIntEQ, data, nullPtr, "any.nulldata");
        LLVMBasicBlockRef emptyBlock =
            LLVMAppendBasicBlockInContext(context_, fn_->fn, "any.empty");
        LLVMBasicBlockRef missingTypeBlock =
            LLVMAppendBasicBlockInContext(context_, fn_->fn, "any.missingtype");
        LLVMBuildCondBr(builder_, nullData, emptyBlock, missingTypeBlock);
        LLVMPositionBuilderAtEnd(builder_, emptyBlock);
        printLiteral("Any.{}");
        LLVMBuildBr(builder_, endBlock);
        LLVMPositionBuilderAtEnd(builder_, missingTypeBlock);
        emitFormatFail("cannot format an Any without type metadata");
        LLVMBuildUnreachable(builder_);

        LLVMPositionBuilderAtEnd(builder_, endBlock);
        return;
    }

    if (type->kind == TypeKind::Enum) {
        Type* integerType = type->enumDecl && type->enumDecl->underlyingType
                                ? type->enumDecl->underlyingType
                                : types_.intType(64, true);
        LLVMValueRef iv = convert(value, type, integerType);
        iv = convert(iv, integerType, types_.intType(64, true));

        if (type->enumDecl && type->enumDecl->isFlags) {
            // Print set flags as "A | B"; a zero value prints as 0.
            LLVMValueRef anySlot = entryAlloca(i8Ty, ".flags.any");
            LLVMBuildStore(builder_, LLVMConstInt(i8Ty, 0, 0), anySlot);
            for (auto& member : type->enumDecl->members) {
                LLVMValueRef mask =
                    LLVMConstInt(i64Ty, static_cast<uint64_t>(member.value), 1);
                LLVMValueRef set = LLVMBuildAnd(builder_, iv, mask, "");
                LLVMValueRef isSet =
                    LLVMBuildICmp(builder_, LLVMIntNE, set,
                                  LLVMConstInt(i64Ty, 0, 0), "");
                LLVMBasicBlockRef setBlock =
                    LLVMAppendBasicBlockInContext(context_, fn_->fn, "flags.print.set");
                LLVMBasicBlockRef skipBlock =
                    LLVMAppendBasicBlockInContext(context_, fn_->fn, "flags.print.skip");
                LLVMBuildCondBr(builder_, isSet, setBlock, skipBlock);
                LLVMPositionBuilderAtEnd(builder_, setBlock);
                LLVMValueRef any = LLVMBuildLoad2(builder_, i8Ty, anySlot, "");
                LLVMValueRef anySet =
                    LLVMBuildICmp(builder_, LLVMIntNE, any, LLVMConstInt(i8Ty, 0, 0), "");
                LLVMBasicBlockRef sepBlock =
                    LLVMAppendBasicBlockInContext(context_, fn_->fn, "flags.print.sep");
                LLVMBasicBlockRef nameBlock =
                    LLVMAppendBasicBlockInContext(context_, fn_->fn, "flags.print.name");
                LLVMBuildCondBr(builder_, anySet, sepBlock, nameBlock);
                LLVMPositionBuilderAtEnd(builder_, sepBlock);
                printLiteral(" | ");
                LLVMBuildBr(builder_, nameBlock);
                LLVMPositionBuilderAtEnd(builder_, nameBlock);
                printLiteral(member.name);
                LLVMBuildStore(builder_, LLVMConstInt(i8Ty, 1, 0), anySlot);
                LLVMBuildBr(builder_, skipBlock);
                LLVMPositionBuilderAtEnd(builder_, skipBlock);
            }
            LLVMValueRef any = LLVMBuildLoad2(builder_, i8Ty, anySlot, "");
            LLVMValueRef anySet =
                LLVMBuildICmp(builder_, LLVMIntNE, any, LLVMConstInt(i8Ty, 0, 0), "");
            LLVMBasicBlockRef emptyBlock =
                LLVMAppendBasicBlockInContext(context_, fn_->fn, "flags.print.empty");
            LLVMBasicBlockRef endBlock =
                LLVMAppendBasicBlockInContext(context_, fn_->fn, "flags.print.end");
            LLVMBuildCondBr(builder_, anySet, endBlock, emptyBlock);
            LLVMPositionBuilderAtEnd(builder_, emptyBlock);
            LLVMValueRef printFn = runtimeFn("__dai_print_i64", voidTy, {i64Ty},
                                             reinterpret_cast<void*>(&__dai_print_i64));
            LLVMValueRef printArgs[1] = {iv};
            LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, &i64Ty, 1, 0), printFn,
                           printArgs, 1, "");
            LLVMBuildBr(builder_, endBlock);
            LLVMPositionBuilderAtEnd(builder_, endBlock);
            return;
        }

        LLVMValueRef fn = runtimeFn("__dai_print_i64", voidTy, {i64Ty},
                                    reinterpret_cast<void*>(&__dai_print_i64));
        LLVMBasicBlockRef end = LLVMAppendBasicBlockInContext(context_, fn_->fn, "enum.print.end");
        LLVMBasicBlockRef otherwise =
            LLVMAppendBasicBlockInContext(context_, fn_->fn, "enum.print.other");
        LLVMBasicBlockRef current = LLVMGetInsertBlock(builder_);
        LLVMValueRef switchInst = LLVMBuildSwitch(builder_, iv, otherwise,
                                                  static_cast<unsigned>(
                                                      type->enumDecl ? type->enumDecl->members.size()
                                                                     : 0));
        (void)current;
        // Jai enums may list several names for the same value (aliases); LLVM
        // rejects duplicate switch cases, so only the first name is emitted.
        std::unordered_set<int64_t> emittedValues;
        for (auto& member : type->enumDecl->members) {
            if (!emittedValues.insert(member.value).second) continue;
            LLVMBasicBlockRef block =
                LLVMAppendBasicBlockInContext(context_, fn_->fn, "enum.print.case");
            LLVMAddCase(switchInst, LLVMConstInt(i64Ty, static_cast<uint64_t>(member.value), 1),
                        block);
            LLVMPositionBuilderAtEnd(builder_, block);
            printLiteral(member.name);
            LLVMBuildBr(builder_, end);
        }
        LLVMPositionBuilderAtEnd(builder_, otherwise);
        LLVMValueRef args[1] = {iv};
        LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, &i64Ty, 1, 0), fn, args, 1, "");
        LLVMBuildBr(builder_, end);
        LLVMPositionBuilderAtEnd(builder_, end);
        return;
    }
    if (type->kind == TypeKind::Array) {
        printLiteral("[");
        for (int64_t i = 0; i < type->count; ++i) {
            if (i > 0) printLiteral(", ");
            LLVMValueRef elem = LLVMBuildExtractValue(builder_, value, static_cast<unsigned>(i), "");
            emitPrintTyped(elem, type->elem, loc, true);
        }
        printLiteral("]");
        return;
    }
    if (type->kind == TypeKind::Slice || type->kind == TypeKind::DynArray) {
        LLVMValueRef count = LLVMBuildExtractValue(builder_, value, 0, "");
        LLVMValueRef data = LLVMBuildExtractValue(builder_, value, 1, "");
        LLVMValueRef ptr = LLVMBuildBitCast(builder_, data, LLVMPointerType(llvmType(type->elem), 0),
                                            "");
        LLVMBasicBlockRef condBlock =
            LLVMAppendBasicBlockInContext(context_, fn_->fn, "slice.print.cond");
        LLVMBasicBlockRef bodyBlock =
            LLVMAppendBasicBlockInContext(context_, fn_->fn, "slice.print.body");
        LLVMBasicBlockRef endBlock =
            LLVMAppendBasicBlockInContext(context_, fn_->fn, "slice.print.end");
        LLVMValueRef indexSlot = entryAlloca(i64Ty, ".idx");
        LLVMBuildStore(builder_, LLVMConstInt(i64Ty, 0, 1), indexSlot);
        printLiteral("[");
        LLVMBuildBr(builder_, condBlock);
        LLVMPositionBuilderAtEnd(builder_, condBlock);
        LLVMValueRef index = LLVMBuildLoad2(builder_, i64Ty, indexSlot, "");
        LLVMValueRef more = LLVMBuildICmp(builder_, LLVMIntSLT, index, count, "");
        LLVMBuildCondBr(builder_, more, bodyBlock, endBlock);

        LLVMPositionBuilderAtEnd(builder_, bodyBlock);
        LLVMValueRef notFirst = LLVMBuildICmp(builder_, LLVMIntSGT, index,
                                              LLVMConstInt(i64Ty, 0, 1), "");
        LLVMBasicBlockRef commaBlock =
            LLVMAppendBasicBlockInContext(context_, fn_->fn, "slice.print.comma");
        LLVMBasicBlockRef elemBlock =
            LLVMAppendBasicBlockInContext(context_, fn_->fn, "slice.print.elem");
        LLVMBuildCondBr(builder_, notFirst, commaBlock, elemBlock);
        LLVMPositionBuilderAtEnd(builder_, commaBlock);
        printLiteral(", ");
        LLVMBuildBr(builder_, elemBlock);
        LLVMPositionBuilderAtEnd(builder_, elemBlock);
        LLVMValueRef elemPtr = LLVMBuildGEP2(builder_, llvmType(type->elem), ptr, &index, 1, "");
        LLVMValueRef elem = LLVMBuildLoad2(builder_, llvmType(type->elem), elemPtr, "");
        emitPrintTyped(elem, type->elem, loc, true);
        LLVMBuildStore(builder_, LLVMBuildAdd(builder_, index, LLVMConstInt(i64Ty, 1, 1), ""),
                       indexSlot);
        LLVMBuildBr(builder_, condBlock);
        LLVMPositionBuilderAtEnd(builder_, endBlock);
        printLiteral("]");
        return;
    }
    if (type->kind == TypeKind::Struct && type->structDecl) {
        StructDecl* decl = type->structDecl;
        LLVMValueRef slot = entryAlloca(llvmType(type), ".print.struct");
        LLVMSetAlignment(slot,
                         static_cast<unsigned>(decl->align > 0 ? decl->align : 1));
        LLVMBuildStore(builder_, value, slot);
        // Format wrappers ("8 width 2" style values) carry their own options;
        // render them through the runtime instead of dumping their fields.
        std::string structName = decl->name;
        size_t separator = structName.find_last_of(".:");
        if (separator != std::string::npos) structName = structName.substr(separator + 1);
        if (structName == "FormatInt" || structName == "FormatFloat") {
            const char* helper = structName == "FormatInt" ? "__dai_print_format_int"
                                                           : "__dai_print_format_float";
            void* address = structName == "FormatInt"
                                ? reinterpret_cast<void*>(&__dai_print_format_int)
                                : reinterpret_cast<void*>(&__dai_print_format_float);
            LLVMValueRef formatFn = runtimeFn(helper, voidTy, {ptrTy}, address);
            LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, &ptrTy, 1, 0), formatFn, &slot,
                           1, "");
            return;
        }
        printLiteral("{");
        for (size_t i = 0; i < decl->fields.size(); ++i) {
            if (i > 0) printLiteral(", ");
            StructFieldDecl& field = decl->fields[i];
            LLVMValueRef indices[1] = {
                LLVMConstInt(i64Ty, static_cast<uint64_t>(field.offset), 0)};
            LLVMValueRef fieldAddr = LLVMBuildGEP2(builder_, i8Ty, slot, indices, 1, "");
            LLVMValueRef fieldValue =
                LLVMBuildLoad2(builder_, llvmType(field.type), fieldAddr, "");
            emitPrintTyped(fieldValue, field.type, loc, true);
        }
        printLiteral("}");
        return;
    }
    if (type->kind == TypeKind::TypeInfo) {
        // The runtime renders the descriptor following the prelude's
        // Type_Info_* layouts; a null Type value prints "unknown".
        LLVMValueRef descriptor = LLVMBuildIntToPtr(builder_, value, ptrTy, "");
        LLVMValueRef fn = runtimeFn("__dai_print_type_info", voidTy, {ptrTy},
                                    reinterpret_cast<void*>(&__dai_print_type_info));
        LLVMTypeRef params[1] = {ptrTy};
        LLVMValueRef args[1] = {descriptor};
        LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, params, 1, 0), fn, args, 1, "");
        return;
    }
    if (isInteger(type)) {
        bool isSigned = type->isSigned;
        Type* target = types_.intType(64, isSigned);
        LLVMValueRef converted = convert(value, type, target);
        emitPrintStyledInteger(converted, isSigned);
        return;
    }
    if (isFloat(type)) {
        LLVMValueRef converted = convert(value, type, types_.floatType(64));
        LLVMValueRef fn =
            runtimeFn("__dai_print_f64", voidTy, {f64Ty}, reinterpret_cast<void*>(&__dai_print_f64));
        LLVMValueRef args[1] = {converted};
        LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, &f64Ty, 1, 0), fn, args, 1, "");
        return;
    }
    if (type->kind == TypeKind::Bool) {
        LLVMValueRef fn =
            runtimeFn("__dai_print_bool", voidTy, {i8Ty}, reinterpret_cast<void*>(&__dai_print_bool));
        LLVMValueRef args[1] = {value};
        LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, &i8Ty, 1, 0), fn, args, 1, "");
        return;
    }
    if (type->kind == TypeKind::String) {
        LLVMValueRef count = LLVMBuildExtractValue(builder_, value, 0, "");
        LLVMValueRef data = LLVMBuildExtractValue(builder_, value, 1, "");
        const char* helper = inside ? "__dai_print_quoted_str" : "__dai_print_str";
        void* address = inside ? reinterpret_cast<void*>(&__dai_print_quoted_str)
                               : reinterpret_cast<void*>(&__dai_print_str);
        LLVMValueRef fn = runtimeFn(helper, voidTy, {i64Ty, ptrTy}, address);
        LLVMValueRef args[2] = {count, data};
        LLVMTypeRef paramTypes[2] = {i64Ty, ptrTy};
        LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, paramTypes, 2, 0), fn, args, 2, "");
        return;
    }
    if (type->kind == TypeKind::Pointer || type->kind == TypeKind::Proc) {
        LLVMValueRef fn = runtimeFn("__dai_print_ptr", voidTy, {ptrTy},
                                    reinterpret_cast<void*>(&__dai_print_ptr));
        LLVMValueRef args[1] = {value};
        LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, &ptrTy, 1, 0), fn, args, 1, "");
        return;
    }

    throw CompileError(loc, "print cannot format a value of type " + typeName(type));
}

// Emits the literal text and formatted values of a print-style call.
void Codegen::emitPrintFormat(CallExpr* call, size_t firstArg) {
    auto* format = dynamic_cast<StringLitExpr*>(call->args[firstArg].get());
    if (!format) throw CompileError(call->loc, "print needs a literal format string");

    LLVMTypeRef voidTy = LLVMVoidTypeInContext(context_);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    LLVMValueRef fn = runtimeFn("__dai_print_bytes", voidTy, {ptrTy, i64Ty},
                                reinterpret_cast<void*>(&__dai_print_bytes));
    LLVMTypeRef paramTypes[2] = {ptrTy, i64Ty};
    LLVMTypeRef printBytesType = LLVMFunctionType(voidTy, paramTypes, 2, 0);

    std::string literal;
    size_t argumentIndex = firstArg + 1;

    auto flush = [&]() {
        if (literal.empty()) return;
        LLVMValueRef data = LLVMBuildGlobalStringPtr(builder_, literal.c_str(), ".fmt");
        LLVMValueRef args[2] = {
            data,
            LLVMConstInt(i64Ty, static_cast<uint64_t>(literal.size()), 0),
        };
        LLVMBuildCall2(builder_, printBytesType, fn, args, 2, "");
        literal.clear();
    };

    const std::string& text = format->value;
    for (size_t i = 0; i < text.size();) {
        char c = text[i];
        // Byte 31 in a format string stands for a literal percent sign.
        if (static_cast<unsigned char>(c) == 31) {
            literal += '%';
            ++i;
            continue;
        }
        if (c != '%') {
            literal += c;
            ++i;
            continue;
        }
        if (c == '\\' && i + 1 < text.size() && text[i + 1] == '%') {
            // "\%" is one literal percent sign; "%%" is two placeholders.
            literal += '%';
            i += 2;
            continue;
        }
        flush();
        size_t argIndex = argumentIndex;
        size_t j = i + 1;
        bool skip = false;
        if (j < text.size() && std::isdigit(static_cast<unsigned char>(text[j]))) {
            // "%1", "%2", ... select an argument by position (1-based). "%00"
            // is an escaped form that prints nothing.
            size_t position = 0;
            size_t digits = 0;
            while (j < text.size() && std::isdigit(static_cast<unsigned char>(text[j]))) {
                position = position * 10 + static_cast<size_t>(text[j] - '0');
                ++j;
                ++digits;
            }
            if (position == 0 && digits >= 2) {
                skip = true;
            } else if (position != 0) {
                argIndex = firstArg + position;
            }
            i = j;
        } else {
            // Only "%" and "%N" are placeholders; any letter after a "%" is
            // ordinary text ("%s" prints the argument and then the "s").
            ++i;
        }
        if (!skip && argIndex < call->args.size()) {
            emitPrintValue(call->args[argIndex].get());
            // The next bare "%" continues right after the argument just used.
            argumentIndex = argIndex + 1;
        }
    }
    flush();
}

LLVMValueRef Codegen::emitPrint(CallExpr* call) {
    LLVMTypeRef voidTy = LLVMVoidTypeInContext(context_);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    // "print(..., to_standard_error = true)" sends the text to stderr.
    auto emitStream = [&](int64_t toStderr) {
        LLVMValueRef fn = runtimeFn("__dai_print_stream", voidTy, {i64Ty},
                                    reinterpret_cast<void*>(&__dai_print_stream));
        LLVMValueRef arg[1] = {LLVMConstInt(i64Ty, static_cast<uint64_t>(toStderr), 0)};
        LLVMTypeRef params[1] = {i64Ty};
        LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, params, 1, 0), fn, arg, 1, "");
    };
    bool toStderr = false;
    for (size_t i = 0; i < call->args.size() && i < call->argNames.size(); ++i) {
        if (call->argNames[i] != "to_standard_error") continue;
        if (auto* lit = dynamic_cast<BoolLitExpr*>(call->args[i].get())) {
            toStderr = lit->value;
        } else {
            toStderr = true;
        }
    }
    emitStream(toStderr ? 1 : 0);
    LLVMValueRef resetFn = runtimeFn("__dai_print_reset", voidTy, {},
                                     reinterpret_cast<void*>(&__dai_print_reset));
    LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, nullptr, 0, 0), resetFn, nullptr, 0, "");
    if (dynamic_cast<StringLitExpr*>(call->args[0].get())) {
        emitPrintFormat(call);
    } else {
        emitPrintValue(call->args[0].get());
    }
    LLVMValueRef totalFn = runtimeFn("__dai_print_total", i64Ty, {},
                                     reinterpret_cast<void*>(&__dai_print_total));
    LLVMValueRef written = LLVMBuildCall2(builder_, LLVMFunctionType(i64Ty, nullptr, 0, 0),
                                          totalFn, nullptr, 0, "");
    emitStream(0);
    return written;
}

LLVMValueRef Codegen::emitDynamicPrint(CallExpr* call) {
    LLVMTypeRef voidTy = LLVMVoidTypeInContext(context_);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef i8Ty = LLVMInt8TypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    LLVMValueRef resetFn = runtimeFn("__dai_print_reset", voidTy, {},
                                     reinterpret_cast<void*>(&__dai_print_reset));
    LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, nullptr, 0, 0), resetFn, nullptr, 0, "");
    // "tprint" with a run-time format captures the formatted text instead of
    // writing it to stdout.
    bool to_string = call->builtin == "tprint_dynamic";
    if (to_string) {
        LLVMValueRef beginFn = runtimeFn("__dai_capture_begin", voidTy, {},
                                         reinterpret_cast<void*>(&__dai_capture_begin));
        LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, nullptr, 0, 0), beginFn, nullptr, 0, "");
    }

    LLVMValueRef format = genExpr(call->args[0].get());
    LLVMValueRef fmtLength = LLVMBuildExtractValue(builder_, format, 0, "fmt.len");
    LLVMValueRef fmtData = LLVMBuildExtractValue(builder_, format, 1, "fmt.data");

    LLVMTypeRef anyTy = llvmType(types_.anyType());
    LLVMValueRef anyData = LLVMConstPointerNull(ptrTy);
    LLVMValueRef anyCount = LLVMConstInt(i64Ty, 0, 0);

    int spreadIndex = -1;
    std::vector<size_t> valueIndices;
    for (size_t i = 1; i < call->args.size(); ++i) {
        bool spread = i < call->argSpreads.size() && call->argSpreads[i];
        if (spread) {
            spreadIndex = static_cast<int>(i);
        } else {
            valueIndices.push_back(i);
        }
    }

    if (spreadIndex >= 0) {
        Expr* spreadArg = call->args[static_cast<size_t>(spreadIndex)].get();
        Type* spreadType = spreadArg->type;
        if (spreadType && spreadType->kind == TypeKind::Array) {
            LLVMValueRef value = genExpr(spreadArg);
            LLVMValueRef slot = entryAlloca(llvmType(spreadType), ".any.spread");
            LLVMBuildStore(builder_, value, slot);
            anyData = slot;
            anyCount = LLVMConstInt(i64Ty, static_cast<uint64_t>(spreadType->count), 0);
        } else {
            LLVMValueRef header = genExpr(spreadArg);
            anyCount = LLVMBuildExtractValue(builder_, header, 0, "any.count");
            anyData = LLVMBuildExtractValue(builder_, header, 1, "any.data");
        }
    } else if (!valueIndices.empty()) {
        LLVMTypeRef arrayTy = LLVMArrayType2(anyTy, valueIndices.size());
        LLVMValueRef storage = entryAlloca(arrayTy, ".any.args");
        for (size_t k = 0; k < valueIndices.size(); ++k) {
            Expr* arg = call->args[valueIndices[k]].get();
            LLVMValueRef index = LLVMConstInt(i64Ty, static_cast<uint64_t>(k), 0);
            LLVMValueRef slot = LLVMBuildGEP2(builder_, anyTy, storage, &index, 1, "");
            LLVMValueRef boxed = boxAny(genExpr(arg), arg->type);
            LLVMBuildStore(builder_, boxed, slot);
        }
        anyData = storage;
        anyCount = LLVMConstInt(i64Ty, static_cast<uint64_t>(valueIndices.size()), 0);
    }

    bool newline = call->builtin == "log_dynamic";
    LLVMTypeRef params[5] = {ptrTy, i64Ty, ptrTy, i64Ty, i8Ty};
    LLVMValueRef fn = runtimeFn("__dai_print_dynamic", voidTy,
                                {ptrTy, i64Ty, ptrTy, i64Ty, i8Ty},
                                reinterpret_cast<void*>(&__dai_print_dynamic));
    LLVMValueRef args[5] = {fmtData, fmtLength, anyData, anyCount,
                            LLVMConstInt(i8Ty, newline ? 1 : 0, 0)};
    LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, params, 5, 0), fn, args, 5, "");

    if (to_string) {
        LLVMValueRef lengthSlot = entryAlloca(i64Ty, ".tpqlen");
        LLVMBuildStore(builder_, LLVMConstInt(i64Ty, 0, 0), lengthSlot);
        LLVMValueRef endFn = runtimeFn("__dai_capture_end", ptrTy, {ptrTy},
                                       reinterpret_cast<void*>(&__dai_capture_end));
        LLVMValueRef endArgs[1] = {lengthSlot};
        LLVMTypeRef endParams[1] = {ptrTy};
        LLVMValueRef data = LLVMBuildCall2(builder_, LLVMFunctionType(ptrTy, endParams, 1, 0),
                                           endFn, endArgs, 1, "");
        LLVMValueRef length = LLVMBuildLoad2(builder_, i64Ty, lengthSlot, "");
        return finishTPrintCapture(data, length);
    }

    LLVMValueRef totalFn = runtimeFn("__dai_print_total", i64Ty, {},
                                     reinterpret_cast<void*>(&__dai_print_total));
    return LLVMBuildCall2(builder_, LLVMFunctionType(i64Ty, nullptr, 0, 0), totalFn,
                          nullptr, 0, "");
}

LLVMValueRef Codegen::emitTPrint(CallExpr* call) {
    LLVMTypeRef voidTy = LLVMVoidTypeInContext(context_);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    LLVMValueRef beginFn = runtimeFn("__dai_capture_begin", voidTy, {},
                                     reinterpret_cast<void*>(&__dai_capture_begin));
    LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, nullptr, 0, 0), beginFn, nullptr, 0, "");
    if (dynamic_cast<StringLitExpr*>(call->args[0].get())) {
        emitPrintFormat(call);
    } else {
        emitPrintValue(call->args[0].get());
    }

    LLVMValueRef lengthSlot = entryAlloca(i64Ty, ".tplen");
    LLVMBuildStore(builder_, LLVMConstInt(i64Ty, 0, 0), lengthSlot);
    LLVMValueRef endFn = runtimeFn("__dai_capture_end", ptrTy, {ptrTy},
                                   reinterpret_cast<void*>(&__dai_capture_end));
    LLVMValueRef args[1] = {lengthSlot};
    LLVMTypeRef endParams[1] = {ptrTy};
    LLVMValueRef data = LLVMBuildCall2(builder_, LLVMFunctionType(ptrTy, endParams, 1, 0), endFn,
                                      args, 1, "");
    LLVMValueRef length = LLVMBuildLoad2(builder_, i64Ty, lengthSlot, "");
    return finishTPrintCapture(data, length);
}

// Jai's "tprint" allocates its result in temporary storage. The policy (and
// the fallback when the program installed none) lives in the standard
// library's "talloc", so the captured bytes are copied through it when that
// procedure is present.
LLVMValueRef Codegen::finishTPrintCapture(LLVMValueRef data, LLVMValueRef length) {
    LLVMTypeRef voidTy = LLVMVoidTypeInContext(context_);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    ProcDecl* tallocProc = nullptr;
    for (auto& proc : program_.procs) {
        if (proc->name != "talloc" || proc->isForeign || proc->isMacro) continue;
        if (proc->params.size() != 1 || proc->returns.size() != 1) continue;
        if (!proc->params[0].type || proc->params[0].type->kind != TypeKind::Int ||
            proc->params[0].type->bits != 64) {
            continue;
        }
        if (!proc->returns[0].type || proc->returns[0].type->kind != TypeKind::Pointer) continue;
        tallocProc = proc.get();
        break;
    }
    if (tallocProc) {
        if (LLVMValueRef fn = functionFor(tallocProc)) {
            LLVMValueRef bytes =
                LLVMBuildAdd(builder_, length, LLVMConstInt(i64Ty, 1, 0), ".tprint_bytes");
            LLVMValueRef mem =
                LLVMBuildCall2(builder_, llvmProcFnType(tallocProc), fn, &bytes, 1, ".tprint_temp");
            LLVMBuildMemCpy(builder_, mem, 1, data, 1, bytes);
            LLVMValueRef releaseFn =
                runtimeFn("__dai_capture_release", voidTy, {ptrTy},
                          reinterpret_cast<void*>(&__dai_capture_release));
            LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, &ptrTy, 1, 0), releaseFn, &data, 1,
                           "");
            data = mem;
        }
    }
    LLVMValueRef result = LLVMGetUndef(llvmType(types_.stringType()));
    result = LLVMBuildInsertValue(builder_, result, length, 0, "");
    result = LLVMBuildInsertValue(builder_, result, data, 1, "");
    return result;
}

LLVMValueRef Codegen::emitFormatStruct(CallExpr* call) {
    LLVMTypeRef voidTy = LLVMVoidTypeInContext(context_);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef i8Ty = LLVMInt8TypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);

    Type* structType = call->args[0]->type;
    StructDecl* decl = structType->structDecl;

    // Optional flags: long-form threshold and whether long form uses newlines.
    LLVMValueRef threshold = LLVMConstInt(i64Ty, 5, 0);
    LLVMValueRef newlines = LLVMConstInt(i8Ty, 0, 0);
    for (size_t i = 1; i < call->args.size(); ++i) {
        const std::string& name =
            i < call->argNames.size() ? call->argNames[i] : std::string();
        if (name == "use_newlines_if_long_form") {
            newlines = genExpr(call->args[i].get());
        } else {
            threshold = convert(genExpr(call->args[i].get()), call->args[i]->type,
                                types_.intType(64, true));
        }
    }

    LLVMValueRef beginFn = runtimeFn("__dai_capture_begin", voidTy, {},
                                     reinterpret_cast<void*>(&__dai_capture_begin));
    LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, nullptr, 0, 0), beginFn, nullptr, 0, "");

    auto printLiteral = [&](const std::string& text) {
        LLVMValueRef data = LLVMBuildGlobalStringPtr(builder_, text.c_str(), ".fmtstruct");
        LLVMValueRef fn = runtimeFn("__dai_print_bytes", voidTy, {ptrTy, i64Ty},
                                    reinterpret_cast<void*>(&__dai_print_bytes));
        LLVMTypeRef paramTypes[2] = {ptrTy, i64Ty};
        LLVMValueRef args[2] = {
            data, LLVMConstInt(i64Ty, static_cast<uint64_t>(text.size()), 0)};
        LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, paramTypes, 2, 0), fn, args, 2, "");
    };
    auto printIf = [&](LLVMValueRef cond, const std::string& text) {
        LLVMBasicBlockRef thenBlock =
            LLVMAppendBasicBlockInContext(context_, fn_->fn, "fmtstruct.then");
        LLVMBasicBlockRef endBlock =
            LLVMAppendBasicBlockInContext(context_, fn_->fn, "fmtstruct.end");
        LLVMBuildCondBr(builder_, cond, thenBlock, endBlock);
        LLVMPositionBuilderAtEnd(builder_, thenBlock);
        printLiteral(text);
        LLVMBuildBr(builder_, endBlock);
        LLVMPositionBuilderAtEnd(builder_, endBlock);
    };

    printLiteral("{");
    if (!decl->fields.empty()) {
        LLVMValueRef memberCount = LLVMConstInt(i64Ty, decl->fields.size(), 0);
        LLVMValueRef longForm = LLVMBuildICmp(builder_, LLVMIntSGT, memberCount, threshold, "");
        LLVMValueRef shortForm = LLVMBuildICmp(builder_, LLVMIntSLE, memberCount, threshold, "");
        LLVMValueRef wantsNewlines =
            LLVMBuildICmp(builder_, LLVMIntNE, newlines, LLVMConstInt(i8Ty, 0, 0), "");
        LLVMValueRef noNewlines =
            LLVMBuildICmp(builder_, LLVMIntEQ, newlines, LLVMConstInt(i8Ty, 0, 0), "");
        LLVMValueRef newlineMode = LLVMBuildAnd(builder_, longForm, wantsNewlines, "");
        LLVMValueRef flatLongForm = LLVMBuildAnd(builder_, longForm, noNewlines, "");

        LLVMValueRef slot = entryAlloca(llvmType(structType), ".fmtstruct.value");
        LLVMSetAlignment(slot, static_cast<unsigned>(decl->align > 0 ? decl->align : 1));
        LLVMBuildStore(builder_, genExpr(call->args[0].get()), slot);

        for (size_t i = 0; i < decl->fields.size(); ++i) {
            StructFieldDecl& field = decl->fields[i];
            printIf(newlineMode, "\n    ");
            printLiteral(field.name);
            printLiteral(" = ");
            LLVMValueRef indices[1] = {
                LLVMConstInt(i64Ty, static_cast<uint64_t>(field.offset), 0)};
            LLVMValueRef fieldAddr = LLVMBuildGEP2(builder_, i8Ty, slot, indices, 1, "");
            LLVMValueRef fieldValue =
                LLVMBuildLoad2(builder_, llvmType(field.type), fieldAddr, "");
            emitPrintTyped(fieldValue, field.type, call->loc);
            printIf(longForm, ";");
            printIf(flatLongForm, " ");
            if (i + 1 < decl->fields.size()) printIf(shortForm, ", ");
        }
        printIf(newlineMode, "\n");
    }
    printLiteral("}");

    LLVMValueRef lengthSlot = entryAlloca(i64Ty, ".fmtstruct.len");
    LLVMBuildStore(builder_, LLVMConstInt(i64Ty, 0, 0), lengthSlot);
    LLVMValueRef endFn = runtimeFn("__dai_capture_end", ptrTy, {ptrTy},
                                   reinterpret_cast<void*>(&__dai_capture_end));
    LLVMTypeRef endParams[1] = {ptrTy};
    LLVMValueRef endArgs[1] = {lengthSlot};
    LLVMValueRef data = LLVMBuildCall2(builder_, LLVMFunctionType(ptrTy, endParams, 1, 0), endFn,
                                       endArgs, 1, "");
    LLVMValueRef length = LLVMBuildLoad2(builder_, i64Ty, lengthSlot, "");
    LLVMValueRef result = LLVMGetUndef(llvmType(types_.stringType()));
    result = LLVMBuildInsertValue(builder_, result, length, 0, "");
    result = LLVMBuildInsertValue(builder_, result, data, 1, "");
    return result;
}

LLVMValueRef Codegen::emitFree(CallExpr* call) {
    Type* type = call->args[0]->type;
    if (!type) return nullptr;
    if (type->kind == TypeKind::String) {
        LLVMValueRef value = genExpr(call->args[0].get());
        emitAllocatorFree(LLVMBuildExtractValue(builder_, value, 1, "data"));
        return nullptr;
    }
    if (type->kind == TypeKind::Pointer) {
        emitAllocatorFree(genExpr(call->args[0].get()));
    }
    return nullptr;
}

LLVMValueRef Codegen::emitDeinit(CallExpr* call) {
    Type* type = call->args[0]->type;
    if (!type) return nullptr;
    bool byPointer = type->kind == TypeKind::Pointer;
    Type* structType = byPointer ? type->elem : type;
    if (!structType || structType->kind != TypeKind::Struct || !structType->structDecl) {
        return nullptr;
    }
    StructFieldDecl* entries = nullptr;
    for (auto& field : structType->structDecl->fields) {
        if (field.name == "entries") entries = &field;
    }
    if (!entries || !entries->type ||
        (entries->type->kind != TypeKind::DynArray &&
         entries->type->kind != TypeKind::Slice)) {
        return nullptr;
    }
    LLVMValueRef base = byPointer ? genExpr(call->args[0].get())
                                  : genAddr(call->args[0].get());
    if (!base) return nullptr;
    LLVMTypeRef i8Ty = LLVMInt8TypeInContext(context_);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    LLVMValueRef entriesOffset =
        LLVMConstInt(i64Ty, static_cast<uint64_t>(entries->offset), 0);
    LLVMValueRef headerAddr = LLVMBuildGEP2(builder_, i8Ty, base, &entriesOffset, 1, "");
    // Dynamic array header: { count: i64, data: ptr, capacity: i64 }.
    LLVMValueRef dataOffset = LLVMConstInt(i64Ty, 8, 0);
    LLVMValueRef dataAddr = LLVMBuildGEP2(builder_, i8Ty, headerAddr, &dataOffset, 1, "");
    emitAllocatorFree(LLVMBuildLoad2(builder_, ptrTy, dataAddr, "data"));
    return nullptr;
}

std::pair<LLVMValueRef, LLVMValueRef> Codegen::boxFormatArgs(CallExpr* call,
                                                             size_t firstValueIndex) {
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    LLVMTypeRef anyTy = llvmType(types_.anyType());

    LLVMValueRef anyData = LLVMConstPointerNull(ptrTy);
    LLVMValueRef anyCount = LLVMConstInt(i64Ty, 0, 0);

    int spreadIndex = -1;
    std::vector<size_t> valueIndices;
    for (size_t i = firstValueIndex; i < call->args.size(); ++i) {
        bool spread = i < call->argSpreads.size() && call->argSpreads[i];
        if (spread) {
            spreadIndex = static_cast<int>(i);
        } else {
            valueIndices.push_back(i);
        }
    }

    if (spreadIndex >= 0) {
        Expr* spreadArg = call->args[static_cast<size_t>(spreadIndex)].get();
        Type* spreadType = spreadArg->type;
        if (spreadType && spreadType->kind == TypeKind::Array) {
            LLVMValueRef value = genExpr(spreadArg);
            LLVMValueRef slot = entryAlloca(llvmType(spreadType), ".any.spread");
            LLVMBuildStore(builder_, value, slot);
            anyData = slot;
            anyCount = LLVMConstInt(i64Ty, static_cast<uint64_t>(spreadType->count), 0);
        } else {
            LLVMValueRef header = genExpr(spreadArg);
            anyCount = LLVMBuildExtractValue(builder_, header, 0, "any.count");
            anyData = LLVMBuildExtractValue(builder_, header, 1, "any.data");
        }
    } else if (!valueIndices.empty()) {
        LLVMTypeRef arrayTy = LLVMArrayType2(anyTy, valueIndices.size());
        LLVMValueRef storage = entryAlloca(arrayTy, ".any.args");
        for (size_t k = 0; k < valueIndices.size(); ++k) {
            Expr* arg = call->args[valueIndices[k]].get();
            LLVMValueRef index = LLVMConstInt(i64Ty, static_cast<uint64_t>(k), 0);
            LLVMValueRef slot = LLVMBuildGEP2(builder_, anyTy, storage, &index, 1, "");
            LLVMValueRef boxed = boxAny(genExpr(arg), arg->type);
            LLVMBuildStore(builder_, boxed, slot);
        }
        anyData = storage;
        anyCount = LLVMConstInt(i64Ty, static_cast<uint64_t>(valueIndices.size()), 0);
    }

    return {anyData, anyCount};
}

void Codegen::emitBuilderAppend(LLVMValueRef builder, LLVMValueRef data, LLVMValueRef length,
                                Type* builderArgType) {
    LLVMTypeRef voidTy = LLVMVoidTypeInContext(context_);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef i8Ty = LLVMInt8TypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);

    // The builder's Buffer header and inline byte array follow the module's
    // "ENABLE_ASSERT" ("STRING_BUILDER_BUFFER_SIZE :: 4096 - size_of(Buffer)"),
    // so the runtime mirror is told the actual sizes.
    int64_t headerBytes = 32;
    int64_t inlineBytes = 4064;
    Type* builderElem = builderArgType && builderArgType->kind == TypeKind::Pointer
                            ? builderArgType->elem
                            : builderArgType;
    if (builderElem && builderElem->kind == TypeKind::Struct && builderElem->structDecl) {
        StructDecl& decl = *builderElem->structDecl;
        auto nested = decl.nestedTypes.find("Buffer");
        if (nested != decl.nestedTypes.end() && nested->second)
            headerBytes = sizeOfType(nested->second);
        for (auto& field : decl.fields) {
            if (field.name == "initial_bytes" && field.type) inlineBytes = sizeOfType(field.type);
        }
    }

    // The runtime mirror sets up the builder with the context allocator, like
    // "init_string_builder" does.
    LLVMValueRef ctx = contextGlobal();
    LLVMValueRef offset16 = LLVMConstInt(i64Ty, 16, 0);
    LLVMValueRef allocProc =
        LLVMBuildLoad2(builder_, ptrTy,
                       LLVMBuildGEP2(builder_, i8Ty, ctx, &offset16, 1, ".ctx_alloc"), "");
    LLVMValueRef offset24 = LLVMConstInt(i64Ty, 24, 0);
    LLVMValueRef allocData =
        LLVMBuildLoad2(builder_, ptrTy,
                       LLVMBuildGEP2(builder_, i8Ty, ctx, &offset24, 1, ".ctx_alloc_data"), "");

    LLVMTypeRef params[7] = {ptrTy, ptrTy, i64Ty, i64Ty, i64Ty, ptrTy, ptrTy};
    LLVMValueRef fn = runtimeFn("__dai_builder_append_bytes", voidTy,
                                {ptrTy, ptrTy, i64Ty, i64Ty, i64Ty, ptrTy, ptrTy},
                                reinterpret_cast<void*>(&__dai_builder_append_bytes));
    LLVMValueRef args[7] = {builder,
                            data,
                            length,
                            LLVMConstInt(i64Ty, static_cast<uint64_t>(headerBytes), 0),
                            LLVMConstInt(i64Ty, static_cast<uint64_t>(inlineBytes), 0),
                            allocProc,
                            allocData};
    LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, params, 7, 0), fn, args, 7, "");
}

LLVMValueRef Codegen::emitPrintToBuilder(CallExpr* call) {
    LLVMTypeRef voidTy = LLVMVoidTypeInContext(context_);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    LLVMValueRef builder = genExpr(call->args[0].get());

    LLVMValueRef beginFn = runtimeFn("__dai_capture_begin", voidTy, {},
                                     reinterpret_cast<void*>(&__dai_capture_begin));
    LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, nullptr, 0, 0), beginFn, nullptr, 0, "");
    if (dynamic_cast<StringLitExpr*>(call->args[1].get())) {
        emitPrintFormat(call, 1);
    } else {
        // Runtime format string: let the runtime expand the "%" specifiers over
        // the boxed argument values.
        auto [anyData, anyCount] = boxFormatArgs(call, 2);
        LLVMValueRef format = genExpr(call->args[1].get());
        LLVMValueRef fmtLength = LLVMBuildExtractValue(builder_, format, 0, "fmt.len");
        LLVMValueRef fmtData = LLVMBuildExtractValue(builder_, format, 1, "fmt.data");
        LLVMTypeRef i8Ty = LLVMInt8TypeInContext(context_);
        LLVMTypeRef params[5] = {ptrTy, i64Ty, ptrTy, i64Ty, i8Ty};
        LLVMValueRef fn = runtimeFn("__dai_print_dynamic", voidTy,
                                    {ptrTy, i64Ty, ptrTy, i64Ty, i8Ty},
                                    reinterpret_cast<void*>(&__dai_print_dynamic));
        LLVMValueRef args[5] = {fmtData, fmtLength, anyData, anyCount,
                                LLVMConstInt(i8Ty, 0, 0)};
        LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, params, 5, 0), fn, args, 5, "");
    }

    LLVMValueRef lengthSlot = entryAlloca(i64Ty, ".ptblen");
    LLVMBuildStore(builder_, LLVMConstInt(i64Ty, 0, 0), lengthSlot);
    LLVMValueRef endFn = runtimeFn("__dai_capture_end", ptrTy, {ptrTy},
                                   reinterpret_cast<void*>(&__dai_capture_end));
    LLVMTypeRef endParams[1] = {ptrTy};
    LLVMValueRef endArgs[1] = {lengthSlot};
    LLVMValueRef data = LLVMBuildCall2(builder_, LLVMFunctionType(ptrTy, endParams, 1, 0), endFn,
                                      endArgs, 1, "");
    LLVMValueRef length = LLVMBuildLoad2(builder_, i64Ty, lengthSlot, "");

    emitBuilderAppend(builder, data, length, call->args[0]->type);
    return length;
}

LLVMValueRef Codegen::emitPrintItemToBuilder(CallExpr* call) {
    LLVMTypeRef voidTy = LLVMVoidTypeInContext(context_);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    LLVMValueRef builder = genExpr(call->args[0].get());

    LLVMValueRef beginFn = runtimeFn("__dai_capture_begin", voidTy, {},
                                     reinterpret_cast<void*>(&__dai_capture_begin));
    LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, nullptr, 0, 0), beginFn, nullptr, 0, "");
    Type* valueType = call->args[1]->type;
    if (valueType && valueType->kind == TypeKind::Any) {
        // A boxed "Any" carries a type descriptor and a pointer to the value;
        // the runtime prints it according to the descriptor.
        LLVMValueRef boxed = genExpr(call->args[1].get());
        LLVMValueRef descriptorBits = LLVMBuildExtractValue(builder_, boxed, 0, "");
        LLVMValueRef valuePtr = LLVMBuildExtractValue(builder_, boxed, 1, "");
        LLVMValueRef descriptor =
            LLVMBuildIntToPtr(builder_, descriptorBits, ptrTy, "descriptor");
        LLVMTypeRef params[2] = {ptrTy, ptrTy};
        LLVMValueRef fn = runtimeFn("__dai_print_described_value", voidTy, {ptrTy, ptrTy},
                                    reinterpret_cast<void*>(&__dai_print_described_value));
        LLVMValueRef args[2] = {descriptor, valuePtr};
        LLVMBuildCall2(builder_, LLVMFunctionType(voidTy, params, 2, 0), fn, args, 2, "");
    } else {
        emitPrintValue(call->args[1].get());
    }

    LLVMValueRef lengthSlot = entryAlloca(i64Ty, ".pitblen");
    LLVMBuildStore(builder_, LLVMConstInt(i64Ty, 0, 0), lengthSlot);
    LLVMValueRef endFn = runtimeFn("__dai_capture_end", ptrTy, {ptrTy},
                                   reinterpret_cast<void*>(&__dai_capture_end));
    LLVMTypeRef endParams[1] = {ptrTy};
    LLVMValueRef endArgs[1] = {lengthSlot};
    LLVMValueRef data = LLVMBuildCall2(builder_, LLVMFunctionType(ptrTy, endParams, 1, 0), endFn,
                                       endArgs, 1, "");
    LLVMValueRef length = LLVMBuildLoad2(builder_, i64Ty, lengthSlot, "");

    emitBuilderAppend(builder, data, length, call->args[0]->type);
    return length;
}

LLVMValueRef Codegen::contextGlobal() {
    for (auto& var : program_.globals) {
        if (var->name == "context") {
            auto it = globals_.find(var.get());
            if (it != globals_.end()) return it->second;
        }
    }
    throw CompileError(SourceLoc{}, "internal: the built-in 'context' global is missing");
}

// Address of "context.stack_trace", or null when the program's Context has no
// such field (a program compiled without the runtime support module).
namespace {
bool findFieldOffset(Type* type, const std::string& name, int64_t base, int64_t& out);
}

LLVMValueRef Codegen::stackTraceSlotPtr() {
    if (!stackTraceFieldTried_) {
        stackTraceFieldTried_ = true;
        Type* contextType = nullptr;
        for (auto& var : program_.globals) {
            if (var->name == "context" && var->type) {
                contextType = var->type;
                break;
            }
        }
        if (contextType && contextType->kind == TypeKind::Struct && contextType->structDecl) {
            // "Context" is "struct { #as using base: Context_Base; }", so the
            // field is found through the base rather than among the direct
            // members.
            int64_t offset = 0;
            if (findFieldOffset(contextType, "stack_trace", 0, offset))
                stackTraceFieldOffset_ = offset;
        }
    }
    if (stackTraceFieldOffset_ < 0) return nullptr;
    // "context" is thread-local, so its address must be computed at run time
    // rather than folded into a constant expression.
    LLVMValueRef context = contextGlobal();
    LLVMValueRef index =
        LLVMConstInt(LLVMInt64TypeInContext(context_), stackTraceFieldOffset_, 0);
    return LLVMBuildGEP2(builder_, LLVMInt8TypeInContext(context_), context, &index, 1,
                         ".stack_trace_slot");
}

// The static "Stack_Trace_Procedure_Info" describing "proc".
LLVMValueRef Codegen::stackTraceInfo(ProcDecl* proc) {
    auto cached = stackTraceInfoGlobals_.find(proc);
    if (cached != stackTraceInfoGlobals_.end()) return cached->second;
    StructDecl* infoDecl = findStructDecl("Stack_Trace_Procedure_Info");
    StructDecl* locationDecl = findStructDecl("Source_Code_Location");
    if (!infoDecl || !infoDecl->type || !locationDecl || !locationDecl->type) return nullptr;
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    LLVMValueRef locationFields[3] = {
        stringConstant(proc->file),
        LLVMConstInt(i64Ty, static_cast<unsigned long long>(proc->loc.line), 0),
        LLVMConstInt(i64Ty, static_cast<unsigned long long>(proc->loc.column), 0),
    };
    // Struct values are laid out as byte arrays elsewhere, so the constant is
    // built from a literal struct whose layout matches the declared fields
    // (natural alignment: string, s64, s64).
    LLVMTypeRef stringTy = llvmType(types_.stringType());
    LLVMTypeRef locationFieldTypes[3] = {stringTy, i64Ty, i64Ty};
    LLVMTypeRef locationTy = LLVMStructTypeInContext(context_, locationFieldTypes, 3, 0);
    LLVMValueRef location = LLVMConstNamedStruct(locationTy, locationFields, 3);
    LLVMValueRef infoFields[3] = {
        stringConstant(proc->name),
        location,
        LLVMConstPointerNull(ptrTy),
    };
    LLVMTypeRef infoFieldTypes[3] = {stringTy, locationTy, ptrTy};
    LLVMTypeRef infoTy = LLVMStructTypeInContext(context_, infoFieldTypes, 3, 0);
    LLVMValueRef info = LLVMConstNamedStruct(infoTy, infoFields, 3);
    LLVMValueRef global = LLVMAddGlobal(module_, infoTy, ".stack_trace_info");
    LLVMSetInitializer(global, info);
    LLVMSetGlobalConstant(global, 1);
    LLVMSetUnnamedAddress(global, LLVMGlobalUnnamedAddr);
    stackTraceInfoGlobals_[proc] = global;
    return global;
}

void Codegen::emitStackTracePush(ProcDecl* proc) {
    if (!fn_ || !proc || proc->isForeign || proc->isMacro || proc->isNoDebug ||
        proc->isIntrinsic) {
        return;
    }
    LLVMValueRef slot = stackTraceSlotPtr();
    if (!slot) return;
    StructDecl* nodeDecl = findStructDecl("Stack_Trace_Node");
    LLVMValueRef info = stackTraceInfo(proc);
    if (!nodeDecl || !nodeDecl->type || !info) return;
    LLVMTypeRef i32Ty = LLVMInt32TypeInContext(context_);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    LLVMValueRef node = LLVMBuildAlloca(builder_, llvmType(nodeDecl->type), ".stack_trace");
    LLVMSetAlignment(node, static_cast<unsigned>(alignOfType(nodeDecl->type)));
    auto storeField = [&](const char* name, LLVMValueRef value) {
        int64_t offset = fieldOffset(nodeDecl, name);
        if (offset < 0) return;
        LLVMValueRef index = LLVMConstInt(i64Ty, static_cast<unsigned long long>(offset), 0);
        LLVMValueRef field = LLVMBuildGEP2(builder_, LLVMInt8TypeInContext(context_), node,
                                           &index, 1, name);
        LLVMBuildStore(builder_, value, field);
    };
    LLVMValueRef previous = LLVMBuildLoad2(builder_, ptrTy, slot, ".previous_trace");
    storeField("next", previous);
    storeField("info", info);
    storeField("hash", LLVMConstInt(i64Ty, 0, 0));
    storeField("call_depth", LLVMConstInt(i32Ty, 0, 0));
    storeField("line_number",
               LLVMConstInt(i32Ty, static_cast<unsigned long long>(proc->loc.line), 0));
    LLVMBuildStore(builder_, node, slot);
    fn_->stackTraceSlot = node;
}

void Codegen::emitStackTracePop() {
    if (!fn_ || !fn_->stackTraceSlot) return;
    LLVMValueRef slot = stackTraceSlotPtr();
    StructDecl* nodeDecl = findStructDecl("Stack_Trace_Node");
    if (!slot || !nodeDecl) return;
    int64_t offset = fieldOffset(nodeDecl, "next");
    if (offset < 0) return;
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMValueRef index = LLVMConstInt(i64Ty, static_cast<unsigned long long>(offset), 0);
    LLVMValueRef field = LLVMBuildGEP2(builder_, LLVMInt8TypeInContext(context_),
                                       fn_->stackTraceSlot, &index, 1, "next");
    LLVMValueRef previous =
        LLVMBuildLoad2(builder_, LLVMPointerTypeInContext(context_, 0), field, ".previous_trace");
    LLVMBuildStore(builder_, previous, slot);
    fn_->stackTraceSlot = nullptr;
}

void Codegen::emitStackTraceLine(const SourceLoc& loc) {
    if (!fn_ || !fn_->stackTraceSlot) return;
    StructDecl* nodeDecl = findStructDecl("Stack_Trace_Node");
    if (!nodeDecl) return;
    int64_t offset = fieldOffset(nodeDecl, "line_number");
    if (offset < 0) return;
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMValueRef index = LLVMConstInt(i64Ty, static_cast<unsigned long long>(offset), 0);
    LLVMValueRef field = LLVMBuildGEP2(builder_, LLVMInt8TypeInContext(context_),
                                       fn_->stackTraceSlot, &index, 1, "line_number");
    LLVMBuildStore(builder_,
                   LLVMConstInt(LLVMInt32TypeInContext(context_),
                                static_cast<unsigned long long>(loc.line), 0),
                   field);
}

// Routes allocation through context.allocator so array storage honors any
// allocator the program installs (including the arena temp allocator).
LLVMValueRef Codegen::emitAllocatorCall(LLVMValueRef size, LLVMValueRef alignment,
                                        LLVMValueRef oldMemory, LLVMValueRef oldSize) {
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    LLVMTypeRef paramTypes[5] = {ptrTy, ptrTy, i64Ty, i64Ty, i64Ty};
    LLVMTypeRef fnType = LLVMFunctionType(ptrTy, paramTypes, 5, 0);
    LLVMValueRef growFn = runtimeFn("__dai_array_grow", ptrTy,
                                    {ptrTy, ptrTy, i64Ty, i64Ty, i64Ty},
                                    reinterpret_cast<void*>(&__dai_array_grow));
    LLVMValueRef args[5] = {contextGlobal(), oldMemory, size, alignment, oldSize};
    return LLVMBuildCall2(builder_, fnType, growFn, args, 5, "alloc");
}

namespace {
// Finds a field's byte offset, looking through "using"/"#as using" bases the way
// the layout does.
bool findFieldOffset(Type* type, const std::string& name, int64_t base, int64_t& out) {
    if (!type || type->kind != TypeKind::Struct || !type->structDecl) return false;
    for (auto& field : type->structDecl->fields) {
        if (field.name == name) {
            out = base + field.offset;
            return true;
        }
    }
    for (auto& field : type->structDecl->fields) {
        if (!field.isUsing && !field.isAsUsing) continue;
        if (!field.type || field.type->kind != TypeKind::Struct) continue;
        int64_t inner = 0;
        if (findFieldOffset(field.type, name, 0, inner)) {
            out = base + field.offset + inner;
            return true;
        }
    }
    return false;
}

Type* findFieldType(Type* type, const std::string& name) {
    if (!type || type->kind != TypeKind::Struct || !type->structDecl) return nullptr;
    for (auto& field : type->structDecl->fields) {
        if (field.name == name) return field.type;
    }
    for (auto& field : type->structDecl->fields) {
        if (!field.isUsing && !field.isAsUsing) continue;
        if (Type* found = findFieldType(field.type, name)) return found;
    }
    return nullptr;
}
} // namespace

LLVMValueRef Codegen::beginContextOverride(CallExpr* expr) {
    if (!expr->context || !expr->context->type) return nullptr;
    VarDecl* contextVar = nullptr;
    for (auto& var : program_.globals) {
        if (var->name == "context") {
            contextVar = var.get();
            break;
        }
    }
    Type* contextType = contextVar ? contextVar->type : nullptr;
    Type* fieldType = findFieldType(contextType, "allocator");
    int64_t fieldOffset = 0;
    if (!fieldType || !findFieldOffset(contextType, "allocator", 0, fieldOffset)) return nullptr;
    // Only "temp" / another Allocator is understood as an override expression.
    if (expr->context->type != fieldType) return nullptr;

    LLVMTypeRef ctxTy = llvmType(contextType);
    LLVMValueRef saved = entryAlloca(ctxTy, ".ctx_override");
    LLVMBuildStore(builder_, LLVMBuildLoad2(builder_, ctxTy, contextGlobal(), ""), saved);

    LLVMValueRef value =
        convert(genExpr(expr->context.get()), expr->context->type, fieldType);
    LLVMValueRef ctxPtr = contextGlobal();
    LLVMValueRef index = LLVMConstInt(LLVMInt64TypeInContext(context_),
                                      static_cast<uint64_t>(fieldOffset), 0);
    LLVMValueRef bytePtr = LLVMBuildGEP2(builder_, LLVMInt8TypeInContext(context_), ctxPtr,
                                         &index, 1, "ctx.override");
    LLVMValueRef fieldPtr = LLVMBuildPointerCast(
        builder_, bytePtr, LLVMPointerTypeInContext(context_, 0), "ctx.allocator");
    LLVMBuildStore(builder_, value, fieldPtr);
    return saved;
}

void Codegen::endContextOverride(LLVMValueRef saved) {
    if (!saved || blockTerminated()) return;
    LLVMTypeRef ctxTy = LLVMGlobalGetValueType(contextGlobal());
    LLVMBuildStore(builder_, LLVMBuildLoad2(builder_, ctxTy, saved, ""), contextGlobal());
}

LLVMValueRef Codegen::emitNewArray(CallExpr* expr, LLVMValueRef* dataOut) {
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    Type* element = expr->allocationType;
    LLVMValueRef count = convert(genExpr(expr->args[0].get()), expr->args[0]->type,
                                 types_.intType(64, true));
    LLVMValueRef elementSize =
        LLVMConstInt(i64Ty, static_cast<uint64_t>(sizeOfType(element)), 0);
    LLVMValueRef total = LLVMBuildMul(builder_, count, elementSize, "bytes");
    unsigned alignment = static_cast<unsigned>(alignOfType(element));
    LLVMValueRef data = emitAllocatorCall(
        total, LLVMConstInt(i64Ty, alignment, 0), LLVMConstPointerNull(ptrTy),
        LLVMConstInt(i64Ty, 0, 0));
    // NewArray zeroes the new elements, as arrays are expected to start empty.
    LLVMBuildMemSet(builder_, data,
                    LLVMConstInt(LLVMInt8TypeInContext(context_), 0, 0), total,
                    alignment > 0 ? alignment : 1);
    *dataOut = data;
    return count;
}

void Codegen::emitAllocatorFree(LLVMValueRef memory) {
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    LLVMTypeRef voidTy = LLVMVoidTypeInContext(context_);
    LLVMTypeRef paramTypes[2] = {ptrTy, ptrTy};
    LLVMTypeRef fnType = LLVMFunctionType(voidTy, paramTypes, 2, 0);
    LLVMValueRef releaseFn = runtimeFn("__dai_array_release", voidTy, {ptrTy, ptrTy},
                                       reinterpret_cast<void*>(&__dai_array_release));
    LLVMValueRef args[2] = {contextGlobal(), memory};
    LLVMBuildCall2(builder_, fnType, releaseFn, args, 2, "");
}

// ---------------------------------------------------------------------------
// Statements
// ---------------------------------------------------------------------------

void Codegen::emitDefers(size_t fromDepth) {
    if (!fn_) return;
    // Collect first: emitting a deferred block pushes/pops defer scopes, which
    // can reallocate fn_->deferScopes and invalidate references into it.
    std::vector<DeferStmt*> pending;
    std::vector<LLVMValueRef> restores;
    for (size_t depth = fn_->deferScopes.size(); depth > fromDepth; --depth) {
        auto& defers = fn_->deferScopes[depth - 1].defers;
        for (auto it = defers.rbegin(); it != defers.rend(); ++it) pending.push_back(*it);
        auto& contexts = fn_->deferScopes[depth - 1].contextRestores;
        for (auto it = contexts.rbegin(); it != contexts.rend(); ++it) restores.push_back(*it);
    }
    for (DeferStmt* defer : pending) {
        if (auto* block = dynamic_cast<BlockStmt*>(defer->body.get())) {
            genBlock(block);
        } else {
            genStmt(defer->body.get());
        }
    }
    // "push_context, defer_pop" restores the context after the scope's own
    // deferred statements, matching the order the pushes were written in.
    if (!restores.empty() && !blockTerminated()) {
        Type* ctxType = nullptr;
        for (auto& var : program_.globals) {
            if (var->name == "context") { ctxType = var->type; break; }
        }
        if (ctxType) {
            LLVMTypeRef ctxTy = llvmType(ctxType);
            for (LLVMValueRef saved : restores) {
                LLVMBuildStore(builder_, LLVMBuildLoad2(builder_, ctxTy, saved, ""),
                               contextGlobal());
            }
        }
    }
}

void Codegen::genBlock(BlockStmt* block) {
    fn_->deferScopes.emplace_back();
    size_t depth = fn_->deferScopes.size() - 1;
    for (auto& stmt : block->stmts) {
        genStmt(stmt.get());
        if (blockTerminated() && depth + 1 == fn_->deferScopes.size()) {
            // Everything after an unconditional jump is unreachable; stop so we
            // do not emit dead code into a terminated block.
            break;
        }
    }
    emitDefers(depth);
    fn_->deferScopes.pop_back();
}

// One basic block per unrolled member iteration; "continue" jumps to the end
// of the current iteration and "break" skips the remaining ones.
void Codegen::genReflectionGroup(BlockStmt* block) {
    fn_->deferScopes.emplace_back();
    size_t depth = fn_->deferScopes.size() - 1;
    LLVMBasicBlockRef end = LLVMAppendBasicBlockInContext(context_, fn_->fn, "members_end");
    for (auto& child : block->stmts) {
        if (blockTerminated()) break;
        LLVMBasicBlockRef next = LLVMAppendBasicBlockInContext(context_, fn_->fn, "member_next");
        fn_->loops.push_back({end, next, fn_->deferScopes.size(), ""});
        genStmt(child.get());
        fn_->loops.pop_back();
        branchIfOpen(next);
        LLVMPositionBuilderAtEnd(builder_, next);
    }
    emitDefers(depth);
    fn_->deferScopes.pop_back();
    branchIfOpen(end);
    LLVMPositionBuilderAtEnd(builder_, end);
}

void Codegen::genDecl(DeclStmt* decl) {
    if (decl->initExprs.size() == 1 && decl->vars.size() > 1) {
        auto* call = dynamic_cast<CallExpr*>(decl->initExprs[0].get());
        if (call && call->resultTypes.size() >= decl->vars.size()) {
            // The call writes one result per return type, even when only the
            // first few are bound here; the extras go to scratch slots.
            std::vector<LLVMValueRef> slots;
            for (Type* type : call->resultTypes) {
                LLVMValueRef slot = entryAlloca(llvmType(type), ".ret");
                LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(type)));
                slots.push_back(slot);
            }
            genCallInto(call, slots);
            for (size_t i = 0; i < decl->vars.size(); ++i) {
                auto& var = decl->vars[i];
                if (!var->type || var->type->kind == TypeKind::Code ||
                    var->type->kind == TypeKind::TypeInfo ||
                    var->type->kind == TypeKind::Void) {
                    continue;
                }
                LLVMValueRef slot = entryAlloca(llvmType(var->type), var->name.c_str());
                LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(var->type)));
                fn_->vars[var.get()] = slot;
                LLVMValueRef value =
                    LLVMBuildLoad2(builder_, llvmType(call->resultTypes[i]), slots[i], "");
                LLVMBuildStore(builder_,
                               convert(value, call->resultTypes[i], var->type), slot);
            }
            return;
        }
        {
            // One value initializes every declared variable.
            LLVMValueRef value = genExpr(decl->initExprs[0].get());
            for (auto& var : decl->vars) {
                if (!var->type || var->type->kind == TypeKind::Code ||
                    var->type->kind == TypeKind::TypeInfo ||
                    var->type->kind == TypeKind::Void) {
                    continue;
                }
                LLVMValueRef slot = entryAlloca(llvmType(var->type), var->name.c_str());
                LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(var->type)));
                fn_->vars[var.get()] = slot;
                LLVMBuildStore(builder_, value, slot);
            }
            return;
        }
    }

    for (size_t i = 0; i < decl->vars.size(); ++i) {
        VarDecl* var = decl->vars[i].get();
        if (var->isConst) continue;
        if (var->type && var->type->kind == TypeKind::Code) continue; // compile-time only
        if (var->type && var->type->kind == TypeKind::Void) continue; // no storage
        if (!var->type) throw CompileError(var->loc, "variable '" + var->name + "' has no type");

        LLVMValueRef slot = entryAlloca(llvmType(var->type), var->name.c_str());
        LLVMSetAlignment(slot, static_cast<unsigned>(
                                   var->explicitAlign > 0 ? var->explicitAlign
                                                          : alignOfType(var->type)));
        fn_->vars[var] = slot;

        Expr* init = nullptr;
        if (decl->initExprs.size() == decl->vars.size()) {
            init = decl->initExprs[i].get();
        } else if (decl->initExprs.size() == 1) {
            init = decl->initExprs[0].get();
        } else if (var->init) {
            init = var->init.get();
        }
        if (init) {
            auto* multiCall = dynamic_cast<CallExpr*>(init);
            if (multiCall && multiCall->resultTypes.size() > 1) {
                // A multiple-return call assigned to one variable keeps the
                // first result and discards the rest.
                std::vector<LLVMValueRef> slotsForCall;
                for (size_t r = 0; r < multiCall->resultTypes.size(); ++r) {
                    LLVMValueRef out = entryAlloca(llvmType(multiCall->resultTypes[r]), "mr");
                    LLVMSetAlignment(out,
                                     static_cast<unsigned>(alignOfType(multiCall->resultTypes[r])));
                    slotsForCall.push_back(out);
                }
                genCallInto(multiCall, slotsForCall);
                LLVMValueRef value = LLVMBuildLoad2(builder_, llvmType(var->type),
                                                    slotsForCall[0], "");
                LLVMBuildStore(builder_, value, slot);
            } else if (init->type && init->type->kind == TypeKind::Array &&
                       var->type->kind == TypeKind::Slice &&
                       init->type->elem == var->type->elem && isAddressable(init)) {
                // "arrv: []int = static_array;" is a view over the array's own
                // storage, so writes through the slice are visible in the array.
                LLVMValueRef data = genAddr(init);
                LLVMValueRef value = LLVMGetUndef(llvmType(var->type));
                value = LLVMBuildInsertValue(
                    builder_, value,
                    LLVMConstInt(LLVMInt64TypeInContext(context_),
                                 static_cast<uint64_t>(init->type->count), 0),
                    0, "");
                value = LLVMBuildInsertValue(builder_, value, data, 1, "");
                LLVMBuildStore(builder_, value, slot);
            } else if (auto* literal = dynamic_cast<StructLitExpr*>(init);
                       literal && var->type->kind == TypeKind::Struct &&
                       literal->structType == var->type) {
                // Build the literal in the variable's own storage instead of
                // materializing an aggregate value and copying it.
                fillStructLiteral(literal, slot);
            } else if (var->type->kind == TypeKind::Any && init->type &&
                       init->type->kind != TypeKind::Any && isAddressable(init)) {
                // An lvalue stored in an "Any" is referenced, so the box keeps
                // naming the variable ("a: Any = local; a.value_pointer == *local").
                LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
                LLVMValueRef any = LLVMGetUndef(llvmType(var->type));
                any = LLVMBuildInsertValue(
                    builder_, any,
                    LLVMConstPtrToInt(typeDescriptor(init->type), i64Ty), 0, "");
                any = LLVMBuildInsertValue(builder_, any, genAddr(init), 1, "");
                LLVMBuildStore(builder_, any, slot);
            } else {
                LLVMValueRef value = genExpr(init);
                value = convert(value, init->type, var->type);
                LLVMBuildStore(builder_, value, slot);
            }
        } else if (var->type->kind == TypeKind::Struct &&
                   var->type->structDecl && var->type->structDecl->size > 0 &&
                   !hasStructDefaults(var->type)) {
            // Zero-initialize large structs in place: materializing the whole
            // aggregate as an SSA value makes the backend scalarize it.
            StructDecl* structDecl = var->type->structDecl;
            LLVMTypeRef i8Ty = LLVMInt8TypeInContext(context_);
            LLVMBuildMemSet(
                builder_, slot, LLVMConstInt(i8Ty, 0, 0),
                LLVMConstInt(LLVMInt64TypeInContext(context_),
                             static_cast<uint64_t>(
                                 structDecl && structDecl->size > 0 ? structDecl->size : 1),
                             0),
                static_cast<unsigned>(
                    structDecl && structDecl->align > 0 ? structDecl->align : 1));
        } else if (var->type->kind == TypeKind::Struct) {
            // Fill the declared defaults straight into the variable: a large
            // aggregate loaded and stored as one value is scalarized by the
            // back end into a byte-by-byte copy.
            defaultStructValue(var->type, slot);
        } else if (LLVMValueRef defaults = defaultValue(var->type)) {
            // Arrays of structs inherit their element defaults.
            LLVMBuildStore(builder_, defaults, slot);
        } else if (largeAggregate(var->type)) {
            // A "store [65536 x i8] zeroinitializer" makes the back end expand
            // one enormous store (and crash on very large arrays); fill the
            // variable's own memory instead.
            LLVMBuildMemSet(
                builder_, slot, LLVMConstInt(LLVMInt8TypeInContext(context_), 0, 0),
                LLVMConstInt(LLVMInt64TypeInContext(context_),
                             static_cast<uint64_t>(sizeOfType(var->type)), 0),
                static_cast<unsigned>(alignOfType(var->type)));
        } else {
            LLVMBuildStore(builder_, LLVMConstNull(llvmType(var->type)), slot);
        }
    }
}

void Codegen::genIf(IfStmt* stmt) {
    if (stmt->isCompileTime) {
        if (stmt->compileTimeValue) {
            genStmt(stmt->thenBranch.get());
        } else if (stmt->elseBranch) {
            genStmt(stmt->elseBranch.get());
        }
        return;
    }
    LLVMValueRef condition = truthy(genExpr(stmt->cond.get()), stmt->cond->type);

    LLVMValueRef fn = fn_->fn;
    LLVMBasicBlockRef thenBlock = LLVMAppendBasicBlockInContext(context_, fn, "if.then");
    LLVMBasicBlockRef elseBlock = LLVMAppendBasicBlockInContext(context_, fn, "if.else");
    LLVMBasicBlockRef endBlock = LLVMAppendBasicBlockInContext(context_, fn, "if.end");
    LLVMBuildCondBr(builder_, condition, thenBlock, elseBlock);

    LLVMPositionBuilderAtEnd(builder_, thenBlock);
    genStmt(stmt->thenBranch.get());
    branchIfOpen(endBlock);

    LLVMPositionBuilderAtEnd(builder_, elseBlock);
    if (stmt->elseBranch) genStmt(stmt->elseBranch.get());
    branchIfOpen(endBlock);

    LLVMPositionBuilderAtEnd(builder_, endBlock);
}

void Codegen::genWhile(WhileStmt* stmt) {
    LLVMValueRef fn = fn_->fn;
    LLVMBasicBlockRef condBlock = LLVMAppendBasicBlockInContext(context_, fn, "while.cond");
    LLVMBasicBlockRef bodyBlock = LLVMAppendBasicBlockInContext(context_, fn, "while.body");
    LLVMBasicBlockRef endBlock = LLVMAppendBasicBlockInContext(context_, fn, "while.end");

    LLVMValueRef condSlot = nullptr;
    if (stmt->condVar) {
        condSlot = entryAlloca(LLVMInt8TypeInContext(context_),
                               stmt->condVar->name.c_str());
        fn_->vars[stmt->condVar.get()] = condSlot;
    }

    LLVMBuildBr(builder_, condBlock);
    LLVMPositionBuilderAtEnd(builder_, condBlock);
    LLVMValueRef condition = truthy(genExpr(stmt->cond.get()), stmt->cond->type);
    if (condSlot) {
        LLVMBuildStore(builder_, LLVMBuildZExt(builder_, condition,
                                               LLVMInt8TypeInContext(context_), ""),
                       condSlot);
    }
    LLVMBuildCondBr(builder_, condition, bodyBlock, endBlock);

    fn_->loops.push_back({endBlock, condBlock, fn_->deferScopes.size(), stmt->condName});
    LLVMPositionBuilderAtEnd(builder_, bodyBlock);
    genStmt(stmt->body.get());
    branchIfOpen(condBlock);
    fn_->loops.pop_back();

    LLVMPositionBuilderAtEnd(builder_, endBlock);
}

void Codegen::genIfCase(IfCaseStmt* stmt) {
    LLVMValueRef fn = fn_->fn;
    LLVMTypeRef subjTy = llvmType(stmt->subject->type);
    LLVMValueRef subject = genExpr(stmt->subject.get());
    LLVMValueRef slot = entryAlloca(subjTy, ".ifcase");
    LLVMBuildStore(builder_, subject, slot);

    LLVMBasicBlockRef endBlock = LLVMAppendBasicBlockInContext(context_, fn, "ifcase.end");

    CaseClause* defaultClause = nullptr;
    std::vector<CaseClause*> cases;
    for (auto& clause : stmt->cases) {
        if (!clause.values.empty()) cases.push_back(&clause);
        else if (!defaultClause) defaultClause = &clause;
    }

    // One "subject == value" test, used for each value of a "case 1, 2;" list.
    auto emitEqual = [&](Expr* value) -> LLVMValueRef {
        LLVMValueRef lhs = LLVMBuildLoad2(builder_, subjTy, slot, "");
        LLVMValueRef rhs = convert(genExpr(value), value->type, stmt->subject->type);
        if (stmt->subject->type->kind == TypeKind::String) {
            LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
            LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
            LLVMValueRef eqFn = runtimeFn("__dai_string_eq", i64Ty, {i64Ty, ptrTy, i64Ty, ptrTy},
                                          reinterpret_cast<void*>(&__dai_string_eq));
            LLVMValueRef args[4] = {LLVMBuildExtractValue(builder_, lhs, 0, ""),
                                    LLVMBuildExtractValue(builder_, lhs, 1, ""),
                                    LLVMBuildExtractValue(builder_, rhs, 0, ""),
                                    LLVMBuildExtractValue(builder_, rhs, 1, "")};
            LLVMTypeRef paramTypes[4] = {i64Ty, ptrTy, i64Ty, ptrTy};
            LLVMValueRef result =
                LLVMBuildCall2(builder_, LLVMFunctionType(i64Ty, paramTypes, 4, 0), eqFn, args,
                               4, "");
            return LLVMBuildICmp(builder_, LLVMIntNE, result, LLVMConstInt(i64Ty, 0, 0), "");
        }
        return LLVMBuildICmp(builder_, LLVMIntEQ, lhs, rhs, "ifcase.cmp");
    };

    for (size_t i = 0; i < cases.size(); ++i) {
        CaseClause* clause = cases[i];
        LLVMBasicBlockRef bodyBlock =
            LLVMAppendBasicBlockInContext(context_, fn, "ifcase.body");
        LLVMBasicBlockRef nextBlock =
            LLVMAppendBasicBlockInContext(context_, fn, "ifcase.next");

        LLVMValueRef equal = nullptr;
        for (auto& value : clause->values) {
            LLVMValueRef test = emitEqual(value.get());
            equal = equal ? LLVMBuildOr(builder_, equal, test, "") : test;
        }
        LLVMBuildCondBr(builder_, equal, bodyBlock, nextBlock);

        LLVMPositionBuilderAtEnd(builder_, bodyBlock);
        // A case body is a scope of its own: a "defer" in it must not run on the
        // paths that enter another case (or fall out of the statement).
        fn_->deferScopes.emplace_back();
        size_t depth = fn_->deferScopes.size() - 1;
        for (auto& bodyStmt : clause->body) genStmt(bodyStmt.get());
        if (clause->through) {
            // "#through" falls into the following case's body (and further).
            for (size_t j = i + 1; j < cases.size(); ++j) {
                for (auto& bodyStmt : cases[j]->body) genStmt(bodyStmt.get());
                if (!cases[j]->through) break;
            }
        }
        emitDefers(depth);
        fn_->deferScopes.pop_back();
        branchIfOpen(endBlock);

        LLVMPositionBuilderAtEnd(builder_, nextBlock);
    }

    if (defaultClause) {
        fn_->deferScopes.emplace_back();
        size_t depth = fn_->deferScopes.size() - 1;
        for (auto& bodyStmt : defaultClause->body) genStmt(bodyStmt.get());
        emitDefers(depth);
        fn_->deferScopes.pop_back();
    }
    branchIfOpen(endBlock);
    LLVMPositionBuilderAtEnd(builder_, endBlock);
}


void Codegen::genFor(ForStmt* stmt) {
    LLVMValueRef fn = fn_->fn;
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMValueRef zero = LLVMConstInt(i64Ty, 0, 0);
    LLVMValueRef one = LLVMConstInt(i64Ty, 1, 0);

    LLVMBasicBlockRef condBlock = LLVMAppendBasicBlockInContext(context_, fn, "for.cond");
    LLVMBasicBlockRef bodyBlock = LLVMAppendBasicBlockInContext(context_, fn, "for.body");
    LLVMBasicBlockRef stepBlock = LLVMAppendBasicBlockInContext(context_, fn, "for.step");
    LLVMBasicBlockRef endBlock = LLVMAppendBasicBlockInContext(context_, fn, "for.end");

    std::string loopLabel = !stmt->indexName.empty() ? stmt->indexName : stmt->varName;
    if (stmt->mode == ForStmt::Mode::Range) {
        Type* varType = stmt->var->type;
        LLVMTypeRef varTy = llvmType(varType);
        LLVMValueRef slot = entryAlloca(varTy, stmt->var->name.c_str());
        LLVMSetAlignment(slot, static_cast<unsigned>(alignOfType(varType)));
        fn_->vars[stmt->var.get()] = slot;

        LLVMValueRef start = convert(genExpr(stmt->rangeStart.get()),
                                     stmt->rangeStart->type, varType);
        LLVMValueRef end = convert(genExpr(stmt->rangeEnd.get()),
                                   stmt->rangeEnd->type, varType);
        LLVMBuildStore(builder_, stmt->reverse ? end : start, slot);

        LLVMValueRef indexSlot = nullptr;
        if (stmt->indexVar) {
            indexSlot = entryAlloca(i64Ty, stmt->indexVar->name.c_str());
            LLVMSetAlignment(indexSlot, 8);
            fn_->vars[stmt->indexVar.get()] = indexSlot;
            LLVMBuildStore(builder_, zero, indexSlot);
        }

        LLVMBuildBr(builder_, condBlock);
        LLVMPositionBuilderAtEnd(builder_, condBlock);
        LLVMValueRef current = LLVMBuildLoad2(builder_, varTy, slot, "");
        LLVMValueRef bound = stmt->reverse ? start : end;
        LLVMValueRef condition = LLVMBuildICmp(
            builder_, stmt->reverse ? LLVMIntSGE : LLVMIntSLE, current, bound, "forcond");
        LLVMBuildCondBr(builder_, condition, bodyBlock, endBlock);

        fn_->loops.push_back({endBlock, stepBlock, fn_->deferScopes.size(), loopLabel});
        LLVMPositionBuilderAtEnd(builder_, bodyBlock);
        genStmt(stmt->body.get());
        branchIfOpen(stepBlock);

        LLVMPositionBuilderAtEnd(builder_, stepBlock);
        current = LLVMBuildLoad2(builder_, varTy, slot, "");
        LLVMValueRef delta = convert(one, types_.intType(64, true), varType);
        LLVMValueRef next = stmt->reverse ? LLVMBuildSub(builder_, current, delta, "")
                                          : LLVMBuildAdd(builder_, current, delta, "");
        LLVMBuildStore(builder_, next, slot);
        if (indexSlot) {
            LLVMValueRef index = LLVMBuildLoad2(builder_, i64Ty, indexSlot, "");
            LLVMBuildStore(builder_, LLVMBuildAdd(builder_, index, one, ""), indexSlot);
        }
        LLVMBuildBr(builder_, condBlock);
        fn_->loops.pop_back();

        LLVMPositionBuilderAtEnd(builder_, endBlock);
        return;
    }

    // Table iteration: walk the live entries of the backing array.
    if (stmt->tableIteration) {
        Expr* tb = stmt->arrayExpr.get();
        Type* baseType = tb->type;
        StructDecl* tableDecl = nullptr;
        LLVMValueRef tableAddr = nullptr;
        if (baseType->kind == TypeKind::Pointer) {
            tableAddr = genExpr(tb);
            tableDecl = baseType->elem->structDecl;
        } else if (isAddressable(tb)) {
            tableAddr = genAddr(tb);
            tableDecl = baseType->structDecl;
        } else {
            LLVMValueRef slot = entryAlloca(llvmType(baseType), ".fortable");
            LLVMBuildStore(builder_, genExpr(tb), slot);
            tableAddr = slot;
            tableDecl = baseType->structDecl;
        }
        LLVMTypeRef i8Ty = LLVMInt8TypeInContext(context_);
        LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
        auto fieldOf = [](StructDecl* decl, const char* name) -> StructFieldDecl* {
            for (auto& f : decl->fields) {
                if (f.name == name) return &f;
            }
            return nullptr;
        };
        StructFieldDecl* entriesField = (tableDecl && tableDecl->isResolved)
                                            ? fieldOf(tableDecl, "entries")
                                            : nullptr;
        StructDecl* entryDecl =
            entriesField && entriesField->type && entriesField->type->elem
                ? entriesField->type->elem->structDecl
                : nullptr;
        StructFieldDecl* keyField = entryDecl ? fieldOf(entryDecl, "key") : nullptr;
        StructFieldDecl* valueField = entryDecl ? fieldOf(entryDecl, "value") : nullptr;
        StructFieldDecl* usedField = entryDecl ? fieldOf(entryDecl, "used") : nullptr;
        if (!entriesField || !keyField || !valueField || !usedField) {
            throw CompileError(stmt->loc, "internal: Table layout is missing");
        }
        LLVMValueRef entriesOffset =
            LLVMConstInt(i64Ty, static_cast<uint64_t>(entriesField->offset), 0);
        LLVMValueRef headerAddr =
            LLVMBuildGEP2(builder_, i8Ty, tableAddr, &entriesOffset, 1, "");
        LLVMValueRef dataOffset = LLVMConstInt(i64Ty, 8, 0);
        LLVMValueRef dataAddr =
            LLVMBuildGEP2(builder_, i8Ty, headerAddr, &dataOffset, 1, "");

        LLVMValueRef indexSlot = entryAlloca(i64Ty, "#forindex");
        LLVMSetAlignment(indexSlot, 8);
        LLVMBuildStore(builder_, zero, indexSlot);
        LLVMValueRef valueSlot =
            entryAlloca(llvmType(stmt->var->type), stmt->var->name.c_str());
        LLVMSetAlignment(valueSlot, static_cast<unsigned>(alignOfType(stmt->var->type)));
        fn_->vars[stmt->var.get()] = valueSlot;
        LLVMValueRef keySlot = nullptr;
        if (stmt->indexVar) {
            keySlot = entryAlloca(llvmType(stmt->indexVar->type),
                                  stmt->indexVar->name.c_str());
            LLVMSetAlignment(keySlot, static_cast<unsigned>(alignOfType(stmt->indexVar->type)));
            fn_->vars[stmt->indexVar.get()] = keySlot;
        }

        LLVMValueRef i8Zero = LLVMConstInt(i8Ty, 0, 0);
        LLVMValueRef entrySize =
            LLVMConstInt(i64Ty, static_cast<uint64_t>(entryDecl->size > 0 ? entryDecl->size : 1),
                         0);
        LLVMBuildBr(builder_, condBlock);

        LLVMPositionBuilderAtEnd(builder_, condBlock);
        LLVMValueRef countValue = LLVMBuildLoad2(builder_, i64Ty, headerAddr, "count");
        LLVMValueRef indexValue = LLVMBuildLoad2(builder_, i64Ty, indexSlot, "");
        LLVMValueRef condition =
            LLVMBuildICmp(builder_, LLVMIntSLT, indexValue, countValue, "forcond");
        LLVMBuildCondBr(builder_, condition, bodyBlock, endBlock);

        fn_->loops.push_back({endBlock, stepBlock, fn_->deferScopes.size(), loopLabel});
        LLVMPositionBuilderAtEnd(builder_, bodyBlock);
        indexValue = LLVMBuildLoad2(builder_, i64Ty, indexSlot, "");
        LLVMValueRef dataPtr = LLVMBuildLoad2(builder_, ptrTy, dataAddr, "data");
        LLVMValueRef byteOffset = LLVMBuildMul(builder_, indexValue, entrySize, "");
        LLVMValueRef entryAddr =
            LLVMBuildGEP2(builder_, i8Ty, dataPtr, &byteOffset, 1, "entry");
        LLVMValueRef usedOffset =
            LLVMConstInt(i64Ty, static_cast<uint64_t>(usedField->offset), 0);
        LLVMValueRef usedAddr =
            LLVMBuildGEP2(builder_, i8Ty, entryAddr, &usedOffset, 1, "");
        LLVMValueRef used = LLVMBuildLoad2(builder_, i8Ty, usedAddr, "");

        LLVMBasicBlockRef entryBlock =
            LLVMAppendBasicBlockInContext(context_, fn, "for.entry");
        LLVMBasicBlockRef skipBlock =
            LLVMAppendBasicBlockInContext(context_, fn, "for.skip");
        LLVMBuildCondBr(builder_, LLVMBuildICmp(builder_, LLVMIntNE, used, i8Zero, ""),
                        entryBlock, skipBlock);

        LLVMPositionBuilderAtEnd(builder_, entryBlock);
        LLVMValueRef valueOffset =
            LLVMConstInt(i64Ty, static_cast<uint64_t>(valueField->offset), 0);
        LLVMValueRef valueAddr =
            LLVMBuildGEP2(builder_, i8Ty, entryAddr, &valueOffset, 1, "");
        if (stmt->byPointer) {
            LLVMBuildStore(builder_, valueAddr, valueSlot);
        } else {
            LLVMBuildStore(builder_,
                           LLVMBuildLoad2(builder_, llvmType(valueField->type), valueAddr, ""),
                           valueSlot);
        }
        if (keySlot) {
            LLVMValueRef keyOffset =
                LLVMConstInt(i64Ty, static_cast<uint64_t>(keyField->offset), 0);
            LLVMValueRef keyAddr =
                LLVMBuildGEP2(builder_, i8Ty, entryAddr, &keyOffset, 1, "");
            LLVMBuildStore(builder_,
                           LLVMBuildLoad2(builder_, llvmType(keyField->type), keyAddr, ""),
                           keySlot);
        }
        genStmt(stmt->body.get());
        branchIfOpen(stepBlock);

        LLVMPositionBuilderAtEnd(builder_, skipBlock);
        LLVMBuildBr(builder_, stepBlock);

        LLVMPositionBuilderAtEnd(builder_, stepBlock);
        indexValue = LLVMBuildLoad2(builder_, i64Ty, indexSlot, "");
        LLVMBuildStore(builder_, LLVMBuildAdd(builder_, indexValue, one, ""), indexSlot);
        LLVMBuildBr(builder_, condBlock);
        fn_->loops.pop_back();

        LLVMPositionBuilderAtEnd(builder_, endBlock);
        return;
    }

    // Array / slice / dynamic array iteration.
    Expr* base = stmt->arrayExpr.get();
    Type* baseType = base->type;
    LLVMValueRef dataPtr = nullptr;
    LLVMValueRef count = nullptr;
    LLVMValueRef countSlot = nullptr;
    Type* element = nullptr;

    if (baseType->kind == TypeKind::Array) {
        if (isAddressable(base)) {
            dataPtr = genAddr(base);
        } else {
            LLVMValueRef slot = entryAlloca(llvmType(baseType), ".forarray");
            LLVMBuildStore(builder_, genExpr(base), slot);
            dataPtr = slot;
        }
        count = LLVMConstInt(i64Ty, static_cast<uint64_t>(baseType->count), 0);
        element = baseType->elem;
    } else {
        if ((baseType->kind == TypeKind::DynArray || baseType->kind == TypeKind::Slice) &&
            isAddressable(base)) {
            // Keep the header address so "remove" can shrink the array and the
            // loop condition sees the updated count.
            countSlot = genAddr(base);
            LLVMValueRef dataOffset = LLVMConstInt(i64Ty, 8, 0);
            LLVMValueRef dataSlot =
                LLVMBuildGEP2(builder_, LLVMInt8TypeInContext(context_), countSlot,
                              &dataOffset, 1, "");
            dataPtr = LLVMBuildLoad2(builder_, LLVMPointerTypeInContext(context_, 0),
                                     dataSlot, "data");
            count = LLVMBuildLoad2(builder_, i64Ty, countSlot, "count");
        } else {
            LLVMValueRef aggregate = genExpr(base);
            dataPtr = LLVMBuildExtractValue(builder_, aggregate, 1, "data");
            count = LLVMBuildExtractValue(builder_, aggregate, 0, "count");
        }
        element = baseType->kind == TypeKind::String ? types_.intType(8, false) : baseType->elem;
    }

    LLVMValueRef indexSlot = entryAlloca(i64Ty, "#forindex");
    LLVMSetAlignment(indexSlot, 8);
    LLVMValueRef startIndex = stmt->reverse ? LLVMBuildSub(builder_, count, one, "") : zero;
    LLVMBuildStore(builder_, startIndex, indexSlot);

    LLVMValueRef valueSlot = entryAlloca(llvmType(stmt->var->type), stmt->var->name.c_str());
    LLVMSetAlignment(valueSlot, static_cast<unsigned>(alignOfType(stmt->var->type)));
    fn_->vars[stmt->var.get()] = valueSlot;
    if (stmt->indexVar) fn_->vars[stmt->indexVar.get()] = indexSlot;

    LLVMBuildBr(builder_, condBlock);
    LLVMPositionBuilderAtEnd(builder_, condBlock);
    LLVMValueRef index = LLVMBuildLoad2(builder_, i64Ty, indexSlot, "");
    if (countSlot) count = LLVMBuildLoad2(builder_, i64Ty, countSlot, "count");
    LLVMValueRef condition =
        stmt->reverse ? LLVMBuildICmp(builder_, LLVMIntSGE, index, zero, "forcond")
                      : LLVMBuildICmp(builder_, LLVMIntSLT, index, count, "forcond");
    LLVMBuildCondBr(builder_, condition, bodyBlock, endBlock);

    fn_->loops.push_back({endBlock, stepBlock, fn_->deferScopes.size(), loopLabel});
    LLVMPositionBuilderAtEnd(builder_, bodyBlock);
    index = LLVMBuildLoad2(builder_, i64Ty, indexSlot, "");
    LLVMValueRef elementAddr = LLVMBuildGEP2(builder_, llvmType(element), dataPtr, &index, 1, "");
    if (stmt->byPointer) {
        LLVMBuildStore(builder_, elementAddr, valueSlot);
    } else {
        LLVMValueRef elementValue = LLVMBuildLoad2(builder_, llvmType(element), elementAddr, "");
        LLVMBuildStore(builder_, elementValue, valueSlot);
    }
    bool removable = countSlot && (baseType->kind == TypeKind::DynArray ||
                                   baseType->kind == TypeKind::Slice);
    if (removable) {
        removeTargets_.push_back({countSlot, indexSlot,
                                  static_cast<int64_t>(sizeOfType(element))});
    }
    genStmt(stmt->body.get());
    if (removable) removeTargets_.pop_back();
    branchIfOpen(stepBlock);

    LLVMPositionBuilderAtEnd(builder_, stepBlock);
    index = LLVMBuildLoad2(builder_, i64Ty, indexSlot, "");
    LLVMValueRef nextIndex = stmt->reverse ? LLVMBuildSub(builder_, index, one, "")
                                           : LLVMBuildAdd(builder_, index, one, "");
    LLVMBuildStore(builder_, nextIndex, indexSlot);
    LLVMBuildBr(builder_, condBlock);
    fn_->loops.pop_back();

    LLVMPositionBuilderAtEnd(builder_, endBlock);
}

void Codegen::genReturn(ReturnStmt* stmt) {
    ProcDecl* proc = fn_->proc;
    if (stmt->values.size() == 1 && proc->returnVars.size() > 1) {
        // "return f();" forwards every result of a multiple-return call.
        if (auto* call = dynamic_cast<CallExpr*>(stmt->values[0].get())) {
            if (call->resultTypes.size() == proc->returnVars.size()) {
                std::vector<LLVMValueRef> slots;
                for (auto& rv : proc->returnVars) slots.push_back(fn_->vars[rv.get()]);
                genCallInto(call, slots);
                emitDefers(0);
                if (!blockTerminated()) LLVMBuildBr(builder_, fn_->returnBlock);
                return;
            }
        }
    }
    if (!stmt->values.empty()) {
        // Store each result into its return slot.
        for (size_t i = 0; i < stmt->values.size() && i < proc->returnVars.size(); ++i) {
            // "return second = "..."" assigns a named return value directly.
            if (auto* assign = dynamic_cast<AssignExpr*>(stmt->values[i].get())) {
                auto* target = dynamic_cast<IdentExpr*>(assign->target.get());
                bool namesReturn = target && [&] {
                    for (auto& rv : proc->returnVars) {
                        if (rv->name == target->name) return true;
                    }
                    return false;
                }();
                if (namesReturn) {
                    genExpr(stmt->values[i].get());
                    continue;
                }
            }
            LLVMValueRef value = genExpr(stmt->values[i].get());
            value = convert(value, stmt->values[i]->type, proc->returns[i].type);
            LLVMBuildStore(builder_, value, fn_->vars[proc->returnVars[i].get()]);
        }
    }
    emitDefers(0);
    if (!blockTerminated()) LLVMBuildBr(builder_, fn_->returnBlock);
}

void Codegen::genLocalProc(ProcDecl* proc) {
    if (procFunctions_.find(proc) == procFunctions_.end()) {
        // A nested procedure may share its name with a top-level one, so it
        // gets a name that cannot be confused with an existing function.
        std::string name = proc->name + ".local." + std::to_string(localProcCounter_++);
        LLVMValueRef fn = LLVMAddFunction(module_, name.c_str(), llvmProcFnType(proc));
        procFunctions_[proc] = fn;
    }
    // A nested procedure needs its body emitted like a top-level one; leaving
    // only the declaration produces an undefined symbol when linking.
    ensureFunction(proc);
}

void Codegen::genAsm(AsmStmt* stmt) {
    LLVMTypeRef i8Ty = LLVMInt8TypeInContext(context_);
    LLVMTypeRef i1Ty = LLVMInt1TypeInContext(context_);
    LLVMTypeRef i32Ty = LLVMInt32TypeInContext(context_);
    LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
    LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
    auto& slots = fn_->asmSlots;
    // Carry flag left by "rdrand"/"rdseed", consumed by a following "setc".
    LLVMValueRef asmCarry = nullptr;

    auto intType = [&](unsigned bits) { return LLVMIntTypeInContext(context_, bits); };

    auto bitsOfType = [](Type* t) -> unsigned {
        if (!t) return 64;
        switch (t->kind) {
        case TypeKind::Int: return static_cast<unsigned>(t->bits > 0 ? t->bits : 64);
        case TypeKind::Bool: return 8;
        case TypeKind::Float: return static_cast<unsigned>(t->bits > 0 ? t->bits : 32);
        case TypeKind::Enum: return static_cast<unsigned>(t->bits > 0 ? t->bits : 64);
        default: return 64;
        }
    };

    auto newSlot = [&](const std::string& name, LLVMTypeRef ty) -> LLVMValueRef {
        LLVMValueRef slot = entryAlloca(ty, name.c_str());
        LLVMBuildStore(builder_, LLVMConstNull(ty), slot);
        slots[name] = slot;
        return slot;
    };

    auto slotFor = [&](const AsmOperand& op) -> LLVMValueRef {
        if (!op.name.empty()) {
            auto it = slots.find(op.name);
            if (it != slots.end()) return it->second;
        }
        if (op.var) return varAddr(op.var);
        return newSlot(op.name, i64Ty);
    };

    // Registers without a program variable are 64 bits wide; variables keep
    // their declared width.
    auto regBits = [&](const AsmOperand& op) -> unsigned {
        if (!op.name.empty() && slots.count(op.name)) return 64;
        if (op.var && op.type) return bitsOfType(op.type);
        return 64;
    };

    auto readNameValue = [&](const std::string& name, VarDecl* var) -> LLVMValueRef {
        LLVMValueRef slot = nullptr;
        if (!name.empty()) {
            auto it = slots.find(name);
            if (it != slots.end()) slot = it->second;
        }
        if (!slot) {
            if (var) slot = varAddr(var);
            else slot = newSlot(name, i64Ty);
        }
        if (var && var->type &&
            (var->type->kind == TypeKind::Pointer || var->type->kind == TypeKind::Proc)) {
            LLVMValueRef value = LLVMBuildLoad2(builder_, llvmType(var->type), slot, "");
            return LLVMBuildPtrToInt(builder_, value, i64Ty, "");
        }
        unsigned bits = (var && var->type) ? bitsOfType(var->type) : 64;
        LLVMValueRef value = LLVMBuildLoad2(builder_, intType(bits), slot, "");
        if (bits < 64) value = LLVMBuildZExt(builder_, value, i64Ty, "");
        else if (bits > 64) value = LLVMBuildTrunc(builder_, value, i64Ty, "");
        return value;
    };

    auto addressOf = [&](const AsmOperand& op) -> LLVMValueRef {
        LLVMValueRef address = readNameValue(op.memBase, op.memBaseVar);
        if (!op.memIndex.empty()) {
            LLVMValueRef index = readNameValue(op.memIndex, op.memIndexVar);
            if (op.memScale != 1) {
                index = LLVMBuildMul(
                    builder_, index,
                    LLVMConstInt(i64Ty, static_cast<uint64_t>(op.memScale), 1), "");
            }
            address = LLVMBuildAdd(builder_, address, index, "");
        }
        if (op.memDisp != 0) {
            address = LLVMBuildAdd(
                builder_, address,
                LLVMConstInt(i64Ty, static_cast<uint64_t>(op.memDisp), 1), "");
        }
        return address;
    };

    auto addressPtr = [&](const AsmOperand& op) {
        return LLVMBuildIntToPtr(builder_, addressOf(op), ptrTy, "");
    };

    auto readInt = [&](const AsmOperand& op, unsigned width) -> LLVMValueRef {
        if (op.kind == AsmOperand::Kind::Immediate) {
            return LLVMConstInt(intType(width), static_cast<uint64_t>(op.intValue), 1);
        }
        if (op.kind == AsmOperand::Kind::Memory) {
            LLVMValueRef value = LLVMBuildLoad2(builder_, intType(width), addressPtr(op), "");
            // Assembly addresses are not guaranteed to be naturally aligned.
            LLVMSetAlignment(value, 1);
            return value;
        }
        unsigned own = regBits(op);
        LLVMValueRef value = LLVMBuildLoad2(builder_, intType(own), slotFor(op), "");
        if (own == width) return value;
        return own < width ? LLVMBuildZExt(builder_, value, intType(width), "")
                           : LLVMBuildTrunc(builder_, value, intType(width), "");
    };

    auto writeInt = [&](const AsmOperand& op, LLVMValueRef value, unsigned width) {
        if (op.kind == AsmOperand::Kind::Memory) {
            LLVMValueRef store = LLVMBuildStore(builder_, value, addressPtr(op));
            LLVMSetAlignment(store, 1);
            return;
        }
        unsigned own = regBits(op);
        LLVMValueRef slot = slotFor(op);
        if (own != width) {
            value = own > width ? LLVMBuildZExt(builder_, value, intType(own), "")
                                : LLVMBuildTrunc(builder_, value, intType(own), "");
        }
        LLVMBuildStore(builder_, value, slot);
    };

    auto vectorSlotFor = [&](const AsmOperand& op, unsigned bytes) -> LLVMValueRef {
        if (!op.name.empty()) {
            auto it = slots.find(op.name);
            if (it != slots.end()) return it->second;
        }
        // A register named by a program variable ("#asm { pxor h0:, h0; }")
        // needs its own storage when the variable is narrower than the vector.
        if (op.var && sizeOfType(op.var->type) >= static_cast<int64_t>(bytes)) {
            return varAddr(op.var);
        }
        return newSlot(op.name, LLVMVectorType(i8Ty, 32));
    };

    auto readVector = [&](const AsmOperand& op, unsigned bytes) -> LLVMValueRef {
        LLVMTypeRef vt = LLVMVectorType(i8Ty, bytes);
        if (op.kind == AsmOperand::Kind::Memory) {
            LLVMValueRef value = LLVMBuildLoad2(builder_, vt, addressPtr(op), "");
            LLVMSetAlignment(value, 1);
            return value;
        }
        if (op.kind == AsmOperand::Kind::Immediate) {
            LLVMValueRef value = LLVMConstNull(vt);
            return LLVMBuildInsertElement(
                builder_, value, LLVMConstInt(i8Ty, static_cast<uint64_t>(op.intValue), 1),
                LLVMConstInt(i32Ty, 0, 0), "");
        }
        return LLVMBuildLoad2(builder_, vt, vectorSlotFor(op, bytes), "");
    };

    auto writeVector = [&](const AsmOperand& op, LLVMValueRef value, unsigned bytes) {
        if (op.kind == AsmOperand::Kind::Memory) {
            LLVMValueRef store = LLVMBuildStore(builder_, value, addressPtr(op));
            LLVMSetAlignment(store, 1);
            return;
        }
        LLVMBuildStore(builder_, value, vectorSlotFor(op, bytes));
    };

    auto prepareDest = [&](AsmOperand& op) {
        if (!op.isDestDecl || !op.hasBind) return;
        if (op.bindIsImmediate) {
            LLVMValueRef slot = slotFor(op);
            unsigned own = regBits(op);
            LLVMBuildStore(
                builder_,
                LLVMConstInt(intType(own), static_cast<uint64_t>(op.bindInt), 1), slot);
        } else if (!op.var) {
            LLVMValueRef source = nullptr;
            if (!op.bindName.empty()) {
                auto it = slots.find(op.bindName);
                if (it != slots.end()) source = it->second;
                else source = newSlot(op.bindName, i64Ty);
            }
            if (source) slots[op.name] = source;
        }
    };

    struct WriteBack {
        VarDecl* var;
        LLVMValueRef slot;
    };
    std::vector<WriteBack> writeBacks;

    // A vector operand written without a ".x"/".y" suffix takes the widest
    // width its instructions need ("gatherdps" is 256-bit).
    std::unordered_map<std::string, unsigned> vecWidths;
    for (auto& instr : stmt->instrs) {
        if (instr.kind != AsmInstr::Kind::Instruction) continue;
        bool isVector =
            instr.mnemonic == "movups" || instr.mnemonic == "movdqu" ||
            instr.mnemonic == "pxor" || instr.mnemonic == "pcmpeqd" ||
            instr.mnemonic == "paddb" || instr.mnemonic == "addps" ||
            instr.mnemonic == "gatherdps";
        if (!isVector) continue;
        unsigned width = instr.mnemonic == "gatherdps" ? 32
                         : instr.suffix == "y" ? 32 : 16;
        for (auto& op : instr.operands) {
            std::string regName;
            if (op.kind == AsmOperand::Kind::Register) regName = op.name;
            else if (op.kind == AsmOperand::Kind::Memory) regName = op.memIndex;
            if (regName.empty()) continue;
            unsigned& slotWidth = vecWidths[regName];
            if (width > slotWidth) slotWidth = width;
        }
    }

    for (auto& instr : stmt->instrs) {
        if (instr.kind == AsmInstr::Kind::Declare) {
            bool isVec = instr.typeName == "vec";
            if (instr.var || slots.count(instr.name)) continue;
            LLVMTypeRef slotType = isVec ? LLVMVectorType(i8Ty, 32) : i64Ty;
            LLVMValueRef slot = newSlot(instr.name, slotType);
            if (!instr.operands.empty()) {
                AsmOperand& init = instr.operands[0];
                if (init.kind == AsmOperand::Kind::Immediate) {
                    if (isVec) {
                        LLVMValueRef value = LLVMConstNull(slotType);
                        value = LLVMBuildInsertElement(
                            builder_, value,
                            LLVMConstInt(i8Ty, static_cast<uint64_t>(init.intValue), 1),
                            LLVMConstInt(i32Ty, 0, 0), "");
                        LLVMBuildStore(builder_, value, slot);
                    } else {
                        LLVMBuildStore(
                            builder_,
                            LLVMConstInt(i64Ty, static_cast<uint64_t>(init.intValue), 1),
                            slot);
                    }
                } else if (init.kind == AsmOperand::Kind::Register) {
                    LLVMValueRef source = nullptr;
                    if (init.var) source = varAddr(init.var);
                    else {
                        auto it = slots.find(init.name);
                        source = it != slots.end() ? it->second : newSlot(init.name, i64Ty);
                    }
                    slots[instr.name] = source;
                }
            }
            continue;
        }
        if (instr.kind == AsmInstr::Kind::Bind) {
            if (instr.operands.empty()) continue;
            AsmOperand& source = instr.operands[0];
            LLVMValueRef sourceSlot = nullptr;
            if (source.kind == AsmOperand::Kind::Immediate) {
                sourceSlot = newSlot(instr.name, i64Ty);
                LLVMBuildStore(
                    builder_,
                    LLVMConstInt(i64Ty, static_cast<uint64_t>(source.intValue), 1),
                    sourceSlot);
            } else if (source.var) {
                sourceSlot = varAddr(source.var);
            } else {
                auto it = slots.find(source.name);
                sourceSlot = it != slots.end() ? it->second : newSlot(source.name, i64Ty);
            }
            slots[instr.name] = sourceSlot;
            if (instr.var) writeBacks.push_back({instr.var, sourceSlot});
            continue;
        }
        if (instr.operands.empty()) continue;
        AsmOperand& dst = instr.operands[0];
        prepareDest(dst);

        const std::string& mnemonic = instr.mnemonic;
        if (mnemonic == "rdtsc") {
            // rdtsc high, low: the 64-bit counter split like edx:eax.
            if (instr.operands.size() < 2) continue;
            LLVMValueRef fn = runtimeFn("__dai_rdtsc", i64Ty, {},
                                        reinterpret_cast<void*>(&__dai_rdtsc));
            LLVMValueRef value =
                LLVMBuildCall2(builder_, LLVMGlobalGetValueType(fn), fn, nullptr, 0, "");
            writeInt(instr.operands[0],
                     LLVMBuildLShr(builder_, value, LLVMConstInt(i64Ty, 32, 0), ""), 64);
            writeInt(instr.operands[1],
                     LLVMBuildAnd(builder_, value, LLVMConstInt(i64Ty, 0xffffffffu, 0), ""),
                     64);
            continue;
        }
        if (mnemonic == "rdtscp") {
            // rdtscp high, low, auxiliary.
            if (instr.operands.size() < 3) continue;
            LLVMValueRef auxSlot = entryAlloca(i32Ty, ".rdtscp.aux");
            LLVMValueRef fn = runtimeFn("__dai_rdtscp", i64Ty, {ptrTy},
                                        reinterpret_cast<void*>(&__dai_rdtscp));
            LLVMValueRef args[1] = {auxSlot};
            LLVMValueRef value =
                LLVMBuildCall2(builder_, LLVMGlobalGetValueType(fn), fn, args, 1, "");
            writeInt(instr.operands[0],
                     LLVMBuildLShr(builder_, value, LLVMConstInt(i64Ty, 32, 0), ""), 64);
            writeInt(instr.operands[1],
                     LLVMBuildAnd(builder_, value, LLVMConstInt(i64Ty, 0xffffffffu, 0), ""),
                     64);
            writeInt(instr.operands[2], LLVMBuildLoad2(builder_, i32Ty, auxSlot, ""), 32);
            continue;
        }
        if (mnemonic == "rdrand" || mnemonic == "rdseed") {
            // rdrand.q sample / rdseed.q sample: one attempt; the carry flag it
            // leaves behind feeds a following "setc".
            LLVMValueRef valueSlot = entryAlloca(i64Ty, ".rdattempt");
            bool seed = mnemonic == "rdseed";
            LLVMValueRef fn = seed
                                  ? runtimeFn("__dai_rdseed64", i32Ty, {ptrTy},
                                              reinterpret_cast<void*>(&__dai_rdseed64))
                                  : runtimeFn("__dai_rdrand64", i32Ty, {ptrTy},
                                              reinterpret_cast<void*>(&__dai_rdrand64));
            LLVMValueRef args[1] = {valueSlot};
            LLVMValueRef ok =
                LLVMBuildCall2(builder_, LLVMGlobalGetValueType(fn), fn, args, 1, "");
            asmCarry = LLVMBuildICmp(builder_, LLVMIntNE, ok, LLVMConstInt(i32Ty, 0, 0),
                                     "asm.carry");
            writeInt(dst, LLVMBuildLoad2(builder_, i64Ty, valueSlot, ""), 64);
            continue;
        }
        if (mnemonic == "setc") {
            LLVMValueRef bit = asmCarry ? asmCarry : LLVMConstInt(i1Ty, 0, 0);
            writeInt(dst, LLVMBuildZExt(builder_, bit, i64Ty, ""), 64);
            continue;
        }
        if (mnemonic == "cpuid") {
            // cpuid a, b, c, d: eax/ecx in and out, ebx/edx out. The runtime
            // helper runs the real instruction.
            if (instr.operands.size() < 4) continue;
            LLVMValueRef outA = entryAlloca(i32Ty, ".cpuid.a");
            LLVMValueRef outB = entryAlloca(i32Ty, ".cpuid.b");
            LLVMValueRef outC = entryAlloca(i32Ty, ".cpuid.c");
            LLVMValueRef outD = entryAlloca(i32Ty, ".cpuid.d");
            LLVMValueRef fn = runtimeFn("__dai_cpuid", LLVMVoidTypeInContext(context_),
                                        {i32Ty, i32Ty, ptrTy, ptrTy, ptrTy, ptrTy},
                                        reinterpret_cast<void*>(&__dai_cpuid));
            LLVMValueRef args[6] = {readInt(instr.operands[0], 32),
                                    readInt(instr.operands[2], 32),
                                    outA, outB, outC, outD};
            LLVMBuildCall2(builder_, LLVMGlobalGetValueType(fn), fn, args, 6, "");
            writeInt(instr.operands[0], LLVMBuildLoad2(builder_, i32Ty, outA, ""), 32);
            writeInt(instr.operands[1], LLVMBuildLoad2(builder_, i32Ty, outB, ""), 32);
            writeInt(instr.operands[2], LLVMBuildLoad2(builder_, i32Ty, outC, ""), 32);
            writeInt(instr.operands[3], LLVMBuildLoad2(builder_, i32Ty, outD, ""), 32);
            continue;
        }
        if (mnemonic == "movups" || mnemonic == "movdqu" || mnemonic == "pxor" ||
            mnemonic == "pcmpeqd" || mnemonic == "paddb" || mnemonic == "addps") {
            unsigned bytes = instr.suffix == "y" ? 32 : instr.suffix == "x" ? 16 : 0;
            if (bytes == 0) {
                bytes = 16;
                for (auto& op : instr.operands) {
                    if (op.kind != AsmOperand::Kind::Register) continue;
                    auto widthIt = vecWidths.find(op.name);
                    if (widthIt != vecWidths.end() && widthIt->second > bytes) {
                        bytes = widthIt->second;
                    }
                }
            }
            if (mnemonic == "movups" || mnemonic == "movdqu") {
                if (instr.operands.size() < 2) continue;
                writeVector(dst, readVector(instr.operands[1], bytes), bytes);
                continue;
            }
            const AsmOperand* a =
                instr.operands.size() >= 3 ? &instr.operands[1] : &dst;
            const AsmOperand* b =
                instr.operands.size() >= 3 ? &instr.operands[2] : &instr.operands[1];
            LLVMValueRef av = readVector(*a, bytes);
            LLVMValueRef bv = readVector(*b, bytes);
            LLVMValueRef result = nullptr;
            if (mnemonic == "pxor") {
                result = LLVMBuildXor(builder_, av, bv, "");
            } else if (mnemonic == "paddb") {
                result = LLVMBuildAdd(builder_, av, bv, "");
            } else if (mnemonic == "addps") {
                LLVMTypeRef ft =
                    LLVMVectorType(LLVMFloatTypeInContext(context_), bytes / 4);
                LLVMValueRef af = LLVMBuildBitCast(builder_, av, ft, "");
                LLVMValueRef bf = LLVMBuildBitCast(builder_, bv, ft, "");
                LLVMValueRef sum = LLVMBuildFAdd(builder_, af, bf, "");
                result = LLVMBuildBitCast(builder_, sum,
                                          LLVMVectorType(i8Ty, bytes), "");
            } else {
                LLVMTypeRef it = LLVMVectorType(i32Ty, bytes / 4);
                LLVMValueRef ai = LLVMBuildBitCast(builder_, av, it, "");
                LLVMValueRef bi = LLVMBuildBitCast(builder_, bv, it, "");
                LLVMValueRef cmp = LLVMBuildICmp(builder_, LLVMIntEQ, ai, bi, "");
                LLVMValueRef mask = LLVMBuildSExt(builder_, cmp, it, "");
                result = LLVMBuildBitCast(builder_, mask,
                                          LLVMVectorType(i8Ty, bytes), "");
            }
            if (result) writeVector(dst, result, bytes);
            continue;
        }

        if (mnemonic == "paddq" || mnemonic == "pand") {
            // Two-operand 128-bit lane arithmetic and bitwise and.
            if (instr.operands.size() < 2) continue;
            LLVMValueRef av = readVector(dst, 16);
            LLVMValueRef bv = readVector(instr.operands[1], 16);
            LLVMTypeRef lanes = LLVMVectorType(i64Ty, 2);
            LLVMValueRef ai = LLVMBuildBitCast(builder_, av, lanes, "");
            LLVMValueRef bi = LLVMBuildBitCast(builder_, bv, lanes, "");
            LLVMValueRef result = mnemonic == "paddq" ? LLVMBuildAdd(builder_, ai, bi, "")
                                                      : LLVMBuildAnd(builder_, ai, bi, "");
            writeVector(dst, LLVMBuildBitCast(builder_, result, LLVMVectorType(i8Ty, 16), ""),
                        16);
            continue;
        }
        if (mnemonic == "aesdec" || mnemonic == "pshufb") {
            // Real hardware semantics live in a runtime helper.
            if (instr.operands.size() < 2) continue;
            LLVMTypeRef v16 = LLVMVectorType(i8Ty, 16);
            LLVMValueRef aMem = entryAlloca(v16, ".vec.a");
            LLVMValueRef bMem = entryAlloca(v16, ".vec.b");
            LLVMValueRef outMem = entryAlloca(v16, ".vec.out");
            LLVMBuildStore(builder_, readVector(dst, 16), aMem);
            LLVMBuildStore(builder_, readVector(instr.operands[1], 16), bMem);
            bool aes = mnemonic == "aesdec";
            LLVMValueRef fn =
                runtimeFn(aes ? "__dai_aesdec128" : "__dai_pshufb128",
                          LLVMVoidTypeInContext(context_), {ptrTy, ptrTy, ptrTy},
                          aes ? reinterpret_cast<void*>(&__dai_aesdec128)
                              : reinterpret_cast<void*>(&__dai_pshufb128));
            LLVMValueRef args[3] = {aMem, bMem, outMem};
            LLVMBuildCall2(builder_, LLVMGlobalGetValueType(fn), fn, args, 3, "");
            writeVector(dst, LLVMBuildLoad2(builder_, v16, outMem, ""), 16);
            continue;
        }
        if (mnemonic == "palignr") {
            // "palignr dest, src, n": bytes n..n+15 of the concatenation
            // (dest high, src low).
            if (instr.operands.size() < 3) continue;
            uint64_t shift = 0;
            if (instr.operands[2].kind == AsmOperand::Kind::Immediate) {
                shift = static_cast<uint64_t>(instr.operands[2].intValue) & 0xff;
            }
            LLVMValueRef high = readVector(dst, 16);
            LLVMValueRef low = readVector(instr.operands[1], 16);
            LLVMValueRef mask[16];
            for (unsigned j = 0; j < 16; ++j) {
                mask[j] = LLVMConstInt(i32Ty, j + shift, 0);
            }
            LLVMValueRef shuffled = LLVMBuildShuffleVector(
                builder_, low, high, LLVMConstVector(mask, 16), "");
            writeVector(dst, shuffled, 16);
            continue;
        }
        if (mnemonic == "movq") {
            // "movq vec, scalar": the scalar in the vector's low 64-bit lane.
            if (instr.operands.size() < 2) continue;
            LLVMTypeRef lanes = LLVMVectorType(i64Ty, 2);
            LLVMValueRef vec = LLVMBuildInsertElement(
                builder_, LLVMConstNull(lanes), readInt(instr.operands[1], 64),
                LLVMConstInt(i32Ty, 0, 0), "");
            writeVector(dst, LLVMBuildBitCast(builder_, vec, LLVMVectorType(i8Ty, 16), ""),
                        16);
            continue;
        }
        if (mnemonic == "pextrq" || mnemonic == "pextrd") {
            // "pextrq result, hash, INDEX;": one lane of a vector register.
            if (instr.operands.size() < 3) continue;
            unsigned laneBits = mnemonic == "pextrq" ? 64 : 32;
            uint64_t lane = 0;
            if (instr.operands[2].kind == AsmOperand::Kind::Immediate) {
                lane = static_cast<uint64_t>(instr.operands[2].intValue);
            }
            LLVMValueRef vector = readVector(instr.operands[1], 16);
            LLVMTypeRef laneTy = intType(laneBits);
            LLVMValueRef lanes = LLVMBuildBitCast(
                builder_, vector, LLVMVectorType(laneTy, 128 / laneBits), "");
            LLVMValueRef value = LLVMBuildExtractElement(
                builder_, lanes,
                LLVMConstInt(i32Ty, lane % (128 / laneBits), 0), "pextr");
            writeInt(dst, value, laneBits);
            continue;
        }

        if (mnemonic == "gatherdps") {
            // AVX2 vgatherdps: eight 32-bit lanes selected by an index vector.
            if (instr.operands.size() < 3) continue;
            const AsmOperand& mem = instr.operands[1];
            const AsmOperand& maskOp = instr.operands[2];
            LLVMTypeRef f32Ty = LLVMFloatTypeInContext(context_);
            LLVMTypeRef floatVec = LLVMVectorType(f32Ty, 8);
            LLVMTypeRef i32Vec = LLVMVectorType(i32Ty, 8);
            AsmOperand indexOp;
            indexOp.kind = AsmOperand::Kind::Register;
            indexOp.name = mem.memIndex;
            indexOp.var = mem.memIndexVar;
            LLVMValueRef indexVec = LLVMBuildBitCast(builder_, readVector(indexOp, 32),
                                                     i32Vec, "");
            LLVMValueRef maskVec = LLVMBuildBitCast(builder_, readVector(maskOp, 32),
                                                    i32Vec, "");
            LLVMValueRef base = readNameValue(mem.memBase, mem.memBaseVar);
            if (mem.memDisp != 0) {
                base = LLVMBuildAdd(
                    builder_, base,
                    LLVMConstInt(i64Ty, static_cast<uint64_t>(mem.memDisp), 1), "");
            }
            LLVMValueRef result = LLVMConstNull(floatVec);
            for (unsigned lane = 0; lane < 8; ++lane) {
                LLVMValueRef laneIndex = LLVMConstInt(i32Ty, lane, 0);
                LLVMValueRef index =
                    LLVMBuildExtractElement(builder_, indexVec, laneIndex, "");
                LLVMValueRef offset = LLVMBuildZExt(builder_, index, i64Ty, "");
                if (mem.memScale != 1) {
                    offset = LLVMBuildMul(
                        builder_, offset,
                        LLVMConstInt(i64Ty, static_cast<uint64_t>(mem.memScale), 1), "");
                }
                LLVMValueRef address = LLVMBuildAdd(builder_, base, offset, "");
                LLVMValueRef pointer = LLVMBuildIntToPtr(builder_, address, ptrTy, "");
                LLVMValueRef element = LLVMBuildLoad2(builder_, f32Ty, pointer, "");
                LLVMSetAlignment(element, 1);
                LLVMValueRef maskLane =
                    LLVMBuildExtractElement(builder_, maskVec, laneIndex, "");
                LLVMValueRef active = LLVMBuildICmp(
                    builder_, LLVMIntSLT, maskLane, LLVMConstInt(i32Ty, 0, 0), "");
                LLVMValueRef value = LLVMBuildSelect(
                    builder_, active, element, LLVMConstReal(f32Ty, 0.0), "");
                result = LLVMBuildInsertElement(builder_, result, value, laneIndex, "");
            }
            writeVector(dst, LLVMBuildBitCast(builder_, result,
                                              LLVMVectorType(i8Ty, 32), ""), 32);
            continue;
        }

        unsigned width = 0;
        if (instr.suffix == "b") width = 8;
        else if (instr.suffix == "w") width = 16;
        else if (instr.suffix == "d") width = 32;
        else if (instr.suffix == "q") width = 64;
        if (width == 0) {
            width = regBits(dst);
            if (!dst.var && !dst.type && instr.operands.size() > 1) {
                width = regBits(instr.operands[1]);
            }
            if (width == 0) width = 64;
        }

        if (mnemonic == "lea") {
            if (instr.operands.size() < 2) continue;
            LLVMValueRef address = addressOf(instr.operands[1]);
            if (width != 64) {
                address = LLVMBuildTrunc(builder_, address, intType(width), "");
            }
            writeInt(dst, address, width);
            continue;
        }
        if (mnemonic == "bswap") {
            LLVMValueRef value = readInt(dst, width);
            unsigned id = LLVMLookupIntrinsicID("llvm.bswap", 10);
            LLVMTypeRef ty = intType(width);
            LLVMValueRef fn = LLVMGetIntrinsicDeclaration(module_, id, &ty, 1);
            LLVMTypeRef fnTy = LLVMIntrinsicGetType(context_, id, &ty, 1);
            LLVMValueRef swapped = LLVMBuildCall2(builder_, fnTy, fn, &value, 1, "");
            writeInt(dst, swapped, width);
            continue;
        }
        if (mnemonic == "lzcnt" || mnemonic == "tzcnt" || mnemonic == "popcnt") {
            // Bit-count instructions the SIMD module's leading_zeros /
            // trailing_zeros / bit_count use; lower to the LLVM intrinsics
            // (zero gives the operand width for ctlz/cttz, like the x86 forms).
            if (instr.operands.size() < 2) continue;
            LLVMValueRef value = readInt(instr.operands[1], width);
            LLVMTypeRef ty = intType(width);
            LLVMTypeRef boolTy = LLVMInt1TypeInContext(context_);
            const char* intrinsicName = mnemonic == "lzcnt"   ? "llvm.ctlz"
                                        : mnemonic == "tzcnt" ? "llvm.cttz"
                                                              : "llvm.ctpop";
            unsigned id = LLVMLookupIntrinsicID(intrinsicName,
                                                static_cast<unsigned>(std::strlen(intrinsicName)));
            LLVMValueRef args[2];
            unsigned argCount = 1;
            args[0] = value;
            if (mnemonic != "popcnt") {
                args[1] = LLVMConstInt(boolTy, 0, 0);
                argCount = 2;
            }
            // The overloaded part of the intrinsic's name is just the integer
            // type; the ctlz/cttz "is zero undefined" flag is not overloaded.
            LLVMTypeRef typeArgs[1] = {ty};
            LLVMTypeRef resultType = LLVMIntrinsicGetType(context_, id, typeArgs, 1);
            LLVMValueRef fn = LLVMGetIntrinsicDeclaration(module_, id, typeArgs, 1);
            LLVMValueRef counted = LLVMBuildCall2(builder_, resultType, fn, args, argCount, "");
            writeInt(dst, counted, width);
            continue;
        }
        if (mnemonic == "blsr") {
            LLVMValueRef value = readInt(dst, width);
            LLVMValueRef one = LLVMConstInt(intType(width), 1, 0);
            LLVMValueRef decremented = LLVMBuildSub(builder_, value, one, "");
            writeInt(dst, LLVMBuildAnd(builder_, value, decremented, ""), width);
            continue;
        }
        if (mnemonic == "xadd") {
            if (instr.operands.size() < 2) continue;
            AsmOperand& counter = instr.operands[1];
            LLVMValueRef old = readInt(dst, width);
            LLVMValueRef increment = readInt(counter, width);
            writeInt(dst, LLVMBuildAdd(builder_, old, increment, ""), width);
            writeInt(counter, old, width);
            continue;
        }
        if (mnemonic == "mov") {
            if (instr.operands.size() < 2) continue;
            AsmOperand& source = instr.operands[1];
            if (source.kind == AsmOperand::Kind::Immediate && source.isFloat) {
                double value = source.floatValue;
                uint64_t bits = 0;
                static_assert(sizeof(bits) == sizeof(value), "unexpected double size");
                std::memcpy(&bits, &value, sizeof(bits));
                writeInt(dst, LLVMConstInt(i64Ty, bits, 0), 64);
            } else {
                writeInt(dst, readInt(source, width), width);
            }
            continue;
        }
        bool isBinary = mnemonic == "add" || mnemonic == "sub" || mnemonic == "mul" ||
                        mnemonic == "and" || mnemonic == "or" || mnemonic == "xor" ||
                        mnemonic == "shl" || mnemonic == "shr";
        if (!isBinary) continue;
        const AsmOperand* a = instr.operands.size() >= 3 ? &instr.operands[1] : &dst;
        const AsmOperand* b = nullptr;
        if (instr.operands.size() >= 3) b = &instr.operands[2];
        else if (instr.operands.size() > 1) b = &instr.operands[1];
        LLVMValueRef left = readInt(*a, width);
        LLVMValueRef right = b ? readInt(*b, width) : LLVMConstInt(intType(width), 1, 0);
        LLVMValueRef result = nullptr;
        if (mnemonic == "add") result = LLVMBuildAdd(builder_, left, right, "");
        else if (mnemonic == "sub") result = LLVMBuildSub(builder_, left, right, "");
        else if (mnemonic == "mul") result = LLVMBuildMul(builder_, left, right, "");
        else if (mnemonic == "and") result = LLVMBuildAnd(builder_, left, right, "");
        else if (mnemonic == "or") result = LLVMBuildOr(builder_, left, right, "");
        else if (mnemonic == "xor") result = LLVMBuildXor(builder_, left, right, "");
        else if (mnemonic == "shl") result = LLVMBuildShl(builder_, left, right, "");
        else result = LLVMBuildLShr(builder_, left, right, "");
        writeInt(dst, result, width);
    }

    for (auto& writeBack : writeBacks) {
        if (!writeBack.var) continue;
        unsigned bits = bitsOfType(writeBack.var->type);
        LLVMValueRef value = LLVMBuildLoad2(builder_, i64Ty, writeBack.slot, "");
        if (bits < 64) value = LLVMBuildTrunc(builder_, value, intType(bits), "");
        LLVMBuildStore(builder_, value, varAddr(writeBack.var));
    }
}

void Codegen::genBytes(BytesStmt* stmt) {
    if (!stmt || stmt->bytes.empty()) return;
    std::string text = ".byte ";
    for (size_t i = 0; i < stmt->bytes.size(); ++i) {
        if (i) text += ",";
        char buffer[8];
        std::snprintf(buffer, sizeof(buffer), "0x%02x", stmt->bytes[i]);
        text += buffer;
    }
    LLVMTypeRef fnType = LLVMFunctionType(LLVMVoidTypeInContext(context_), nullptr, 0, 0);
    LLVMValueRef inlineAsm = LLVMGetInlineAsm(fnType, text.c_str(), text.size(), "", 0,
                                              1 /* side effects */, 0, LLVMInlineAsmDialectATT,
                                              0);
    LLVMBuildCall2(builder_, fnType, inlineAsm, nullptr, 0, "");
}

void Codegen::genStmt(Stmt* stmt) {
    if (!stmt) return;
    if (blockTerminated()) return;

    if (auto* asmStmt = dynamic_cast<AsmStmt*>(stmt)) {
        genAsm(asmStmt);
        return;
    }
    if (auto* bytesStmt = dynamic_cast<BytesStmt*>(stmt)) {
        genBytes(bytesStmt);
        return;
    }

    if (auto* code = dynamic_cast<CodeStmt*>(stmt)) {
        for (auto& inner : code->stmts) genStmt(inner.get());
        return;
    }
    if (auto* insert = dynamic_cast<InsertStmt*>(stmt)) {
        for (auto& inner : insert->stmts) genStmt(inner.get());
        return;
    }
    if (auto* insertRun = dynamic_cast<InsertRunStmt*>(stmt)) {
        throw CompileError(insertRun->loc,
                           "'#insert -> Type' must be a statement of a braced block");
    }
    if (auto* forExpansion = dynamic_cast<ForExpansionStmt*>(stmt)) {
        throw CompileError(forExpansion->loc,
                           "internal: 'for_expansion' was not expanded");
    }
    if (auto* forFields = dynamic_cast<ForFieldsStmt*>(stmt)) {
        throw CompileError(forFields->loc,
                           "internal: 'for_fields' was not expanded");
    }
    if (auto* push = dynamic_cast<PushContextStmt*>(stmt)) {
        genPushContext(push);
        return;
    }
    if (auto* block = dynamic_cast<BlockStmt*>(stmt)) {
        if (block->reflectionGroup) {
            genReflectionGroup(block);
            return;
        }
        if (!block->scoped) {
            for (auto& s : block->stmts) genStmt(s.get());
            return;
        }
        genBlock(block);
        return;
    }
    if (auto* exprStmt = dynamic_cast<ExprStmt*>(stmt)) {
        genExpr(exprStmt->expr.get());
        return;
    }
    if (auto* decl = dynamic_cast<DeclStmt*>(stmt)) {
        genDecl(decl);
        return;
    }
    if (auto* ifStmt = dynamic_cast<IfStmt*>(stmt)) {
        genIf(ifStmt);
        return;
    }
    if (auto* whileStmt = dynamic_cast<WhileStmt*>(stmt)) {
        genWhile(whileStmt);
        return;
    }
    if (auto* forStmt = dynamic_cast<ForStmt*>(stmt)) {
        genFor(forStmt);
        return;
    }
    if (auto* removeStmt = dynamic_cast<RemoveStmt*>(stmt)) {
        if (removeTargets_.empty()) {
            // A macro-expanded loop ("for *bucket") has no index header to
            // update; the element stays in place.
            return;
        }
        RemoveTarget target = removeTargets_.back();
        LLVMTypeRef i64Ty = LLVMInt64TypeInContext(context_);
        LLVMTypeRef i8Ty = LLVMInt8TypeInContext(context_);
        LLVMTypeRef ptrTy = LLVMPointerTypeInContext(context_, 0);
        LLVMValueRef fn = fn_->fn;

        LLVMValueRef count = LLVMBuildLoad2(builder_, i64Ty, target.headerAddr, "count");
        LLVMValueRef newCount =
            LLVMBuildSub(builder_, count, LLVMConstInt(i64Ty, 1, 0), "newcount");
        LLVMValueRef dataOffset = LLVMConstInt(i64Ty, 8, 0);
        LLVMValueRef dataSlot =
            LLVMBuildGEP2(builder_, i8Ty, target.headerAddr, &dataOffset, 1, "");
        LLVMValueRef data = LLVMBuildLoad2(builder_, ptrTy, dataSlot, "data");
        LLVMValueRef index = LLVMBuildLoad2(builder_, i64Ty, target.indexSlot, "index");

        // Shift the elements after "index" one slot to the left.
        LLVMValueRef shiftSlot = entryAlloca(i64Ty, ".remove.index");
        LLVMBuildStore(builder_, index, shiftSlot);
        LLVMBasicBlockRef condBlock =
            LLVMAppendBasicBlockInContext(context_, fn, "remove.cond");
        LLVMBasicBlockRef bodyBlock =
            LLVMAppendBasicBlockInContext(context_, fn, "remove.body");
        LLVMBasicBlockRef endBlock =
            LLVMAppendBasicBlockInContext(context_, fn, "remove.end");
        LLVMBuildBr(builder_, condBlock);
        LLVMPositionBuilderAtEnd(builder_, condBlock);
        LLVMValueRef shift = LLVMBuildLoad2(builder_, i64Ty, shiftSlot, "");
        LLVMValueRef inRange =
            LLVMBuildICmp(builder_, LLVMIntSLT, shift, newCount, "inrange");
        LLVMBuildCondBr(builder_, inRange, bodyBlock, endBlock);
        LLVMPositionBuilderAtEnd(builder_, bodyBlock);
        LLVMValueRef elementSize = LLVMConstInt(
            i64Ty, static_cast<uint64_t>(target.elementSize), 0);
        LLVMValueRef dstOffset = LLVMBuildMul(builder_, shift, elementSize, "");
        LLVMValueRef srcOffset =
            LLVMBuildMul(builder_, LLVMBuildAdd(builder_, shift, LLVMConstInt(i64Ty, 1, 0), ""),
                         elementSize, "");
        LLVMValueRef destination = LLVMBuildGEP2(builder_, i8Ty, data, &dstOffset, 1, "");
        LLVMValueRef source = LLVMBuildGEP2(builder_, i8Ty, data, &srcOffset, 1, "");
        LLVMBuildMemCpy(builder_, destination, 1, source, 1, elementSize);
        LLVMValueRef nextShift =
            LLVMBuildAdd(builder_, shift, LLVMConstInt(i64Ty, 1, 0), "");
        LLVMBuildStore(builder_, nextShift, shiftSlot);
        LLVMBuildBr(builder_, condBlock);
        LLVMPositionBuilderAtEnd(builder_, endBlock);
        LLVMBuildStore(builder_, newCount, target.headerAddr);
        // Re-examine the element that slid into the current position.
        LLVMBuildStore(
            builder_, LLVMBuildSub(builder_, index, LLVMConstInt(i64Ty, 1, 0), ""),
            target.indexSlot);
        return;
    }
    if (auto* ret = dynamic_cast<ReturnStmt*>(stmt)) {
        genReturn(ret);
        return;
    }
    if (auto* ifCase = dynamic_cast<IfCaseStmt*>(stmt)) {
        genIfCase(ifCase);
        return;
    }
    if (auto* br = dynamic_cast<BreakStmt*>(stmt)) {
        for (auto it = fn_->loops.rbegin(); it != fn_->loops.rend(); ++it) {
            if (!br->label.empty() && it->label != br->label) continue;
            emitDefers(it->deferDepth);
            if (!blockTerminated()) LLVMBuildBr(builder_, it->breakBlock);
            break;
        }
        return;
    }
    if (auto* cont = dynamic_cast<ContinueStmt*>(stmt)) {
        for (auto it = fn_->loops.rbegin(); it != fn_->loops.rend(); ++it) {
            if (!cont->label.empty() && it->label != cont->label) continue;
            emitDefers(it->deferDepth);
            if (!blockTerminated()) LLVMBuildBr(builder_, it->continueBlock);
            break;
        }
        return;
    }
    if (auto* defer = dynamic_cast<DeferStmt*>(stmt)) {
        if (fn_->deferScopes.empty()) fn_->deferScopes.emplace_back();
        fn_->deferScopes.back().defers.push_back(defer);
        return;
    }
    if (dynamic_cast<UsingStmt*>(stmt)) {
        return; // resolved statically by Sema
    }
    if (auto* local = dynamic_cast<ProcDeclStmt*>(stmt)) {
        genLocalProc(local->proc);
        return;
    }
}

void Codegen::genPushContext(PushContextStmt* stmt) {
    VarDecl* contextVar = nullptr;
    for (auto& var : program_.globals) {
        if (var->name == "context") {
            contextVar = var.get();
            break;
        }
    }
    Type* valueType = stmt->value ? stmt->value->type : nullptr;
    Type* contextType = contextVar ? contextVar->type : nullptr;
    // "push_context,defer_pop x;" keeps a copy of the context until the
    // enclosing block ends: remember the old value and restore it on scope exit
    // (a "defer" in Jai's sense, so early returns restore it too).
    if (stmt->deferPop && !stmt->body) {
        if (!contextType || !fn_ || fn_->deferScopes.empty()) return;
        LLVMTypeRef ctxTy = llvmType(contextType);
        LLVMValueRef saved = entryAlloca(ctxTy, ".pushed_context");
        LLVMBuildStore(builder_, LLVMBuildLoad2(builder_, ctxTy, contextGlobal(), ""), saved);
        fn_->deferScopes.back().contextRestores.push_back(saved);
        if (stmt->value && valueType &&
            (valueType == contextType ||
             (valueType->kind == TypeKind::Pointer && valueType->elem == contextType))) {
            LLVMValueRef value = genExpr(stmt->value.get());
            if (valueType->kind == TypeKind::Pointer) {
                value = LLVMBuildLoad2(builder_, ctxTy, value, "");
            }
            LLVMBuildStore(builder_, value, contextGlobal());
        }
        return;
    }
    // "push_context { ... }" pushes a copy of the current context, so updates
    // to "context" inside the block are undone when it ends.
    bool copyCurrent = stmt->value == nullptr && contextType && stmt->body;
    bool install = contextType && (copyCurrent ||
                                   (valueType &&
                                    (valueType == contextType ||
                                     (valueType->kind == TypeKind::Pointer &&
                                      valueType->elem == contextType))));
    if (!install) {
        // The old no-op behavior: run the block without touching the context.
        if (stmt->body) genStmt(stmt->body.get());
        return;
    }

    LLVMTypeRef ctxTy = llvmType(contextType);
    LLVMValueRef saved = entryAlloca(ctxTy, ".pushed_context");
    LLVMBuildStore(builder_, LLVMBuildLoad2(builder_, ctxTy, contextGlobal(), ""), saved);

    if (copyCurrent) {
        LLVMBuildStore(builder_, LLVMBuildLoad2(builder_, ctxTy, saved, ""), contextGlobal());
    } else {
        LLVMValueRef value = genExpr(stmt->value.get());
        if (valueType->kind == TypeKind::Pointer) {
            value = LLVMBuildLoad2(builder_, ctxTy, value, "");
        }
        LLVMBuildStore(builder_, value, contextGlobal());
    }

    if (stmt->body) genStmt(stmt->body.get());
    if (!blockTerminated()) {
        LLVMBuildStore(builder_, LLVMBuildLoad2(builder_, ctxTy, saved, ""), contextGlobal());
    }
}

int Codegen::structFieldIndex(Type* type, const std::string& name) {
    if (!type || type->kind != TypeKind::Struct || !type->structDecl) return -1;
    StructDecl* decl = type->structDecl;
    for (size_t i = 0; i < decl->fields.size(); ++i) {
        if (decl->fields[i].name == name) return static_cast<int>(i);
    }
    return -1;
}

} // namespace dai
