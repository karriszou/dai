#include "ast_clone.h"
#include "codegen.h"
#include "diagnostics.h"
#include "interpret.h"
#include "lexer.h"
#include "parser.h"
#include "runtime.h"
#include "sema.h"
#include "types.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <unistd.h>
#endif

// Virtual module instances: a module imported again with a different parameter
// set needs its own copy of the module's declarations and global state without
// copying its files. Every file read under
// "<temp>/dai-modinst-*/modules/__iN__/..." is redirected to the real modules
// tree, while the virtual path keeps its identity (module scope, symbols).
struct ModuleInstancePath {
    std::string virtualPrefix; // ".../modules/__iN__/"
    std::string realPrefix;    // ".../modules/"
};
static std::vector<ModuleInstancePath> g_moduleInstancePaths;

static std::string withForwardSlashes(std::string text) {
    for (char& c : text) {
        if (c == '\\') c = '/';
    }
    return text;
}

static bool mapModuleInstancePath(const std::string& path, std::string& mapped) {
    if (g_moduleInstancePaths.empty()) return false;
    std::string normalized = withForwardSlashes(path);
    for (auto& entry : g_moduleInstancePaths) {
        if (normalized.size() <= entry.virtualPrefix.size()) continue;
        if (normalized.compare(0, entry.virtualPrefix.size(), entry.virtualPrefix) != 0) continue;
        mapped = entry.realPrefix + normalized.substr(entry.virtualPrefix.size());
        return true;
    }
    return false;
}

static std::string readFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        std::string mapped;
        if (!mapModuleInstancePath(path, mapped)) return {};
        in.open(mapped, std::ios::binary);
        if (!in) return {};
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

namespace {

namespace fs = std::filesystem;

// Intermediate objects live in the system temp directory. Build tools compile
// several programs at once, so the name has to be unique per compilation and
// not just per source file: two concurrent "main.jai" builds would otherwise
// overwrite each other's object files.
fs::path tempCompileBase(const fs::path& source) {
#ifdef _WIN32
    const unsigned long process = GetCurrentProcessId();
#else
    const unsigned long process = static_cast<unsigned long>(getpid());
#endif
    static std::atomic<unsigned> sequence{0};
    return fs::temp_directory_path() /
           ("dai-" + std::to_string(process) + "-" +
            std::to_string(sequence.fetch_add(1)) + "-" + source.stem().string());
}


// Build-script API: available in addition to the prelude when running a
// "build.jai" script.
const char* kBuildApiSource = R"JAI(
__dai_build_add_executable :: (name_count: int, name_data: *u8, file_count: int, file_data: *u8) #foreign;

add_executable :: (name: string, file: string) {
    __dai_build_add_executable(name.count, name.data, file.count, file.data);
}
)JAI";

// Target platform, exposed to every program the way Jai provides "OS" and
// "CPU" in the preload scope. The numeric values are the members of
// "Operating_System_Tag" / "CPU_Tag" declared by "modules/prelude/platform.jai":
//   Operating_System_Tag: WINDOWS = 2, LINUX = 3, MACOS = 6
//   CPU_Tag:              X64 = 3, ARM64 = 4
#ifdef _WIN32
#define DAI_HOST_OS_TAG "2"
#elif defined(__APPLE__)
#define DAI_HOST_OS_TAG "6"
#else
#define DAI_HOST_OS_TAG "3"
#endif

#if defined(_M_ARM64) || defined(__aarch64__)
#define DAI_HOST_CPU_TAG "4"
#else
#define DAI_HOST_CPU_TAG "3"
#endif

const char* kHostPlatformSource =
    "OS :: cast(Operating_System_Tag) " DAI_HOST_OS_TAG ";\n"
    "BUILD_OS :: cast(Operating_System_Tag) " DAI_HOST_OS_TAG ";\n"
    "CPU :: cast(CPU_Tag) " DAI_HOST_CPU_TAG ";\n"
    "BUILD_CPU :: cast(CPU_Tag) " DAI_HOST_CPU_TAG ";\n"
    "IS_CROSS_COMPILING :: false;\n"
    "_STACK_TRACE :: true;\n"
    "MACHINE_OPTIONS_SIZE :: 44;\n"
    "LANGUAGE_VERSION_MAJOR :: 0;\n"
    "LANGUAGE_VERSION_MINOR :: 1;\n"
    "__DAI_HOST_OS :: " DAI_HOST_OS_TAG ";\n"
    // Jai's compiler builds "Context" from the "#add_context" declarations on
    // top of "Context_Base"; Dai has no context extension point, so the struct
    // is declared here with the base promoted into it.
    "Context :: struct {\n"
    "    #as using base: Context_Base;\n"
    "}\n"
    // Every procedure body may read the implicit "context" global.
    "context: Context;\n";

// Extra module search directories from "-I <dir>".
std::vector<fs::path> g_importDirs;

// "remap_import" pairs active while a compiler workspace builds: "#import
// "Windows"" then loads the file for "Win32", keeping "Windows" as the name
// used by the program.
std::vector<std::pair<std::string, std::string>> g_importRemaps;

std::string remapImportName(const std::string& name) {
    for (const auto& [from, to] : g_importRemaps) {
        if (from == name) return to;
    }
    return name;
}

// ---------------------------------------------------------------------------
// Compiler messages for build scripts.
//
// A build script that drives the "Compiler" workspace API observes progress
// through compiler_wait_for_message. Compilation is synchronous, so a
// workspace's messages are queued while it compiles and handed out one at a
// time afterwards. The numeric values mirror the enums in
// modules/Compiler/module.jai.
// ---------------------------------------------------------------------------

enum CompilerMessageKind : int64_t {
    kMsgFile = 0,
    kMsgImport = 1,
    kMsgPhase = 2,
    kMsgTypechecked = 3,
    kMsgDebugDump = 4,
    kMsgComplete = 5,
    kMsgError = 6,
};

enum CompilerPhase : int64_t {
    kPhaseParse = 0,
    kPhaseTypecheckAllWeCan = 1,
    kPhaseTypecheckedAllWeCan = 2,
    kPhaseCodeGen = 3,
    kPhaseWriteExecutable = 4,
    kPhasePostWriteExecutable = 5,
    kPhaseComplete = 6,
};

// Mirror Module_Type / Output_Type / Error_Code.
constexpr int64_t kModuleImported = 1;
constexpr int64_t kOutputNoOutput = 0;
constexpr int64_t kOutputExecutable = 1;
constexpr int64_t kOutputDynamicLibrary = 2;
constexpr int64_t kOutputStaticLibrary = 3;
constexpr int64_t kOutputObjectFile = 4;
constexpr int64_t kOutputLlvmIr = 5;
constexpr int64_t kOutputAssembly = 6;
constexpr int64_t kErrorNone = 0;
constexpr int64_t kErrorCompile = 2;

struct CompilerMessage {
    int64_t kind = 0;
    int64_t workspace = 0;
    int64_t errorCode = 0;
    int64_t phase = 0;
    int64_t extra = 0;
    std::string text;
    std::string text2; // IMPORT: the module's fully pathed filename
};

// Non-null while a workspace is compiling; collects the messages its build
// script will read.
std::deque<CompilerMessage>* g_messageSink = nullptr;
int64_t g_messageSinkWorkspace = 0;

void emitCompilerMessage(int64_t kind, std::string text = {}, int64_t phase = 0,
                         int64_t errorCode = 0, int64_t extra = 0,
                         std::string text2 = {}) {
    if (!g_messageSink) return;
    CompilerMessage message;
    message.kind = kind;
    message.workspace = g_messageSinkWorkspace;
    message.errorCode = errorCode;
    message.phase = phase;
    message.extra = extra;
    message.text = std::move(text);
    message.text2 = std::move(text2);
    g_messageSink->push_back(std::move(message));
}

void emitFileMessage(const std::string& path) {
    emitCompilerMessage(kMsgFile, path);
}

void emitImportMessage(const std::string& moduleName, const std::string& path) {
    emitCompilerMessage(kMsgImport, moduleName, 0, 0, kModuleImported, path);
}

void emitPhaseMessage(int64_t phase, const std::string& executable = "",
                      int64_t writeFailed = 0, int64_t linkerExitCode = 0) {
    emitCompilerMessage(kMsgPhase, executable, phase, writeFailed, linkerExitCode);
}

// Jai keeps exported declarations in one flat application scope, and the order
// of imports does not matter. Only two *exported* declarations of one name
// clash; module- and file-scoped names may repeat across modules, so they are
// kept and resolved inside their own file by the semantic pass.
struct DeclSite {
    const char* kind;
    std::string file;
    dai::SourceLoc loc;
    bool exported = false;
};

// Returns true when "name" may be added to the application scope.
bool checkDeclName(std::unordered_map<std::string, DeclSite>& scope,
                   const std::string& name, const char* kind,
                   const std::string& file, dai::SourceLoc loc, bool exported) {
    auto found = scope.find(name);
    if (found != scope.end()) {
        // The parser keeps the first of repeated declarations within one file;
        // only cross-file duplicates can break Jai's application scope.
        if (found->second.file == file) return false;
        // A module instance re-declares its module's exported names inside its
        // own scope; both copies stay, and the application scope keeps the
        // first ("Alias.name" resolves through the instance's own files).
        auto instanceFile = [](const std::string& path) {
            return path.find("/__i") != std::string::npos ||
                   path.find("\\__i") != std::string::npos;
        };
        if (instanceFile(file) || instanceFile(found->second.file)) return true;
        if (!exported || !found->second.exported) return true;
        throw dai::CompileError(
            file, loc,
            std::string("duplicate definition of ") + kind + " '" + name +
                "' (previously defined as " + found->second.kind + " at " +
                found->second.file + ":" + std::to_string(found->second.loc.line) + ":" +
                std::to_string(found->second.loc.column) + ")");
    }
    scope.emplace(name, DeclSite{kind, file, loc, exported});
    return true;
}

template <typename Decls>
void indexDecls(const Decls& decls, const char* kind, const std::string& defaultFile,
                std::unordered_map<std::string, DeclSite>& scope) {
    for (const auto& decl : decls) {
        if (!decl) continue;
        scope.emplace(decl->name, DeclSite{kind, decl->file.empty() ? defaultFile : decl->file,
                                           decl->loc, decl->isExported});
    }
}

void indexAliases(const std::vector<dai::TypeAliasDecl>& aliases, const std::string& defaultFile,
                  std::unordered_map<std::string, DeclSite>& scope) {
    for (const auto& alias : aliases) {
        scope.emplace(alias.name, DeclSite{"type alias",
                                           alias.file.empty() ? defaultFile : alias.file,
                                           alias.loc, alias.isExported});
    }
}

template <typename Decls>
void mergeDecls(Decls& into, Decls& from, const char* kind, const std::string& fromFile,
                std::unordered_map<std::string, DeclSite>& scope) {
    for (auto& decl : from) {
        if (!decl) continue;
        const std::string& file = decl->file.empty() ? fromFile : decl->file;
        if (!checkDeclName(scope, decl->name, kind, file, decl->loc, decl->isExported)) {
            continue;
        }
        into.push_back(std::move(decl));
    }
}

// Aliases are stored by value rather than through a unique_ptr.
void mergeAliases(std::vector<dai::TypeAliasDecl>& into, std::vector<dai::TypeAliasDecl>& from,
                  const std::string& fromFile,
                  std::unordered_map<std::string, DeclSite>& scope) {
    for (auto& alias : from) {
        const std::string& file = alias.file.empty() ? fromFile : alias.file;
        if (!checkDeclName(scope, alias.name, "type alias", file, alias.loc, alias.isExported)) {
            continue;
        }
        into.push_back(std::move(alias));
    }
}

// A canonical spelling of a parameter type, used to tell a real overload from
// a repeated definition. Value arguments of polymorphic types are compared
// only by shape ("<expr>"), which can merge distinct instantiations, but never
// splits identical signatures.
std::string typeExprKey(const dai::TypeExpr* expr) {
    if (!expr) return "?";
    switch (expr->kind) {
        case dai::TypeExpr::Kind::Named: {
            std::string key = expr->name;
            if (!expr->interfaceName.empty()) key += "/" + expr->interfaceName;
            if (!expr->args.empty()) {
                key += "(";
                for (size_t i = 0; i < expr->args.size(); ++i) {
                    if (i > 0) key += ",";
                    if (auto* typeArg = dynamic_cast<const dai::TypeOfExpr*>(expr->args[i].get())) {
                        key += typeArg->typeTarget ? typeExprKey(typeArg->typeTarget.get())
                                                   : typeArg->typeNameText;
                    } else {
                        key += "<expr>";
                    }
                }
                key += ")";
            }
            return key;
        }
        case dai::TypeExpr::Kind::Pointer:
            return "*" + typeExprKey(expr->elem.get());
        case dai::TypeExpr::Kind::Array: {
            std::string size = expr->arraySizeName.empty() ? std::to_string(expr->arraySize)
                                                           : expr->arraySizeName;
            return "[" + size + "]" + typeExprKey(expr->elem.get());
        }
        case dai::TypeExpr::Kind::Slice:
            return "[]" + typeExprKey(expr->elem.get());
        case dai::TypeExpr::Kind::DynArray:
            return "[..]" + typeExprKey(expr->elem.get());
        case dai::TypeExpr::Kind::Variadic:
            return ".." + typeExprKey(expr->elem.get());
        case dai::TypeExpr::Kind::Proc: {
            std::string key = "proc(";
            for (size_t i = 0; i < expr->procParams.size(); ++i) {
                if (i > 0) key += ",";
                key += typeExprKey(expr->procParams[i].get());
            }
            key += ")->(";
            for (size_t i = 0; i < expr->procReturns.size(); ++i) {
                if (i > 0) key += ",";
                key += typeExprKey(expr->procReturns[i].get());
            }
            key += ")";
            return key;
        }
    }
    return "?";
}

std::string procSignatureKey(const dai::ProcDecl& proc) {
    std::string key;
    for (const dai::Param& param : proc.params) {
        if (param.isCompileTime) key += "$";
        if (param.isVariadic) key += "..";
        if (param.isUsing) key += "using ";
        key += typeExprKey(param.typeExpr.get());
        key += ";";
    }
    return key;
}

struct ProcSite {
    std::string file;
    dai::SourceLoc loc;
    std::string signature;
    bool exported = false;
};

// Procedures overload by parameter types, and a procedure may share its name
// with a type (jai-shooter's "Bullet" struct and ImGui's "Bullet()" do). So
// only a repeated signature is a conflict here; procedures do not take part in
// the type/constant scope above.
void indexProcs(const std::vector<std::unique_ptr<dai::ProcDecl>>& procs,
                const std::string& defaultFile,
                std::unordered_map<std::string, std::vector<ProcSite>>& overloads) {
    for (const auto& proc : procs) {
        if (!proc) continue;
        if (!proc->isGlobal) continue; // locals are not callable by name at module scope
        const std::string& file = proc->file.empty() ? defaultFile : proc->file;
        overloads[proc->name].push_back(
            ProcSite{file, proc->loc, procSignatureKey(*proc), proc->isExported});
    }
}

void mergeProcs(std::vector<std::unique_ptr<dai::ProcDecl>>& into,
                std::vector<std::unique_ptr<dai::ProcDecl>>& from,
                const std::string& fromFile,
                std::unordered_map<std::string, std::vector<ProcSite>>& overloads) {
    auto directoryOf = [](const std::string& path) {
        size_t slash = path.find_last_of("/\\");
        return slash == std::string::npos ? std::string() : path.substr(0, slash);
    };
    for (auto& proc : from) {
        if (!proc) continue;
        // A procedure declared inside a body belongs to that body: its
        // declaration statement holds a raw pointer to it, so it has to move
        // through untouched even when another local shares its name.
        if (!proc->isGlobal) {
            into.push_back(std::move(proc));
            continue;
        }
        const std::string& file = proc->file.empty() ? fromFile : proc->file;
        const std::string signature = procSignatureKey(*proc);
        auto& sites = overloads[proc->name];
        bool sameFileDuplicate = false;
        for (const ProcSite& site : sites) {
            if (site.signature != signature) continue;
            // The parser keeps the first of repeated declarations within one file.
            if (site.file == file) {
                sameFileDuplicate = true;
                break;
            }
            // Module- and file-scoped procedures may repeat across files; the
            // semantic pass prefers the declaration from the caller's file.
            // Two *exported* procedures of one module still clash: a module is
            // one scope, and Jai reports the repeated definition there.
            if (!proc->isExported || !site.exported) continue;
            if (directoryOf(file) != directoryOf(site.file)) continue;
            throw dai::CompileError(
                file, proc->loc,
                "duplicate definition of procedure '" + proc->name +
                    "' with the same parameter types (previously defined at " + site.file + ":" +
                    std::to_string(site.loc.line) + ":" + std::to_string(site.loc.column) + ")");
        }
        if (sameFileDuplicate) continue;

        sites.push_back(ProcSite{file, proc->loc, signature});
        into.push_back(std::move(proc));
    }
}

void mergeProgram(dai::Program& into, dai::Program&& from, bool overwriteDuplicates = false,
                  bool loadsFirst = false) {
    if (overwriteDuplicates) {
        // The preload layer intentionally redefines a few names that the
        // bundled "Basic" module also provides; it is the innermost scope.
        for (auto& proc : from.procs) into.procs.push_back(std::move(proc));
        for (auto& decl : from.structs) into.structs.push_back(std::move(decl));
        for (auto& decl : from.enums) into.enums.push_back(std::move(decl));
        for (auto& var : from.globals) into.globals.push_back(std::move(var));
        for (auto& var : from.constants) into.constants.push_back(std::move(var));
        for (auto& alias : from.aliases) into.aliases.push_back(std::move(alias));
    } else {
        std::unordered_map<std::string, DeclSite> scope;
        std::unordered_map<std::string, std::vector<ProcSite>> overloads;
        indexDecls(into.structs, "struct", into.file, scope);
        indexDecls(into.enums, "enum", into.file, scope);
        indexDecls(into.globals, "global", into.file, scope);
        indexDecls(into.constants, "constant", into.file, scope);
        indexAliases(into.aliases, into.file, scope);
        indexProcs(into.procs, into.file, overloads);

        mergeProcs(into.procs, from.procs, from.file, overloads);
        mergeDecls(into.structs, from.structs, "struct", from.file, scope);
        mergeDecls(into.enums, from.enums, "enum", from.file, scope);
        mergeDecls(into.globals, from.globals, "global", from.file, scope);
        mergeDecls(into.constants, from.constants, "constant", from.file, scope);
        mergeAliases(into.aliases, from.aliases, from.file, scope);
    }
    for (auto& alias : from.moduleAliases) into.moduleAliases.push_back(alias);
    for (auto& import : from.dirImports) into.dirImports.push_back(std::move(import));
    for (auto& entry : from.dirImportScopes) into.dirImportScopes.push_back(std::move(entry));
    for (auto& entry : from.moduleAliasPaths) into.moduleAliasPaths[entry.first] = entry.second;
    for (auto& entry : from.moduleAliasModules)
        into.moduleAliasModules[entry.first] = entry.second;
    for (auto& entry : from.dirModuleAliasModules) {
        for (auto& alias : entry.second) {
            into.dirModuleAliasModules[entry.first][alias.first] = alias.second;
        }
    }
    if (loadsFirst) {
        // The preload's bootstrap files declare what every other "#load"ed file
        // tests (the platform tags), so they are merged ahead of the rest.
        std::vector<dai::Program::LoadDecl> staged = std::move(from.loads);
        from.loads.clear();
        into.loads.insert(into.loads.begin(),
                          std::make_move_iterator(staged.begin()),
                          std::make_move_iterator(staged.end()));
    } else {
        for (auto& load : from.loads) into.loads.push_back(std::move(load));
    }
    for (auto& param : from.importParams) into.importParams.push_back(std::move(param));
    for (auto& entry : from.moduleInstanceNames) {
        auto& names = into.moduleInstanceNames[entry.first];
        names.insert(entry.second.begin(), entry.second.end());
    }
    for (auto& baked : from.bakedArgs) into.bakedArgs.push_back(std::move(baked));
    // A module's top-level "#if"/"#assert" blocks are resolved once every
    // module has been merged, so conditionals declared in a module still take
    // effect when it is imported.
    for (auto& block : from.conditionals) into.conditionals.push_back(std::move(block));
    for (auto& decl : from.asserts) into.asserts.push_back(std::move(decl));
    for (auto& insert : from.inserts) into.inserts.push_back(std::move(insert));
    for (auto& field : from.addedContextFields) into.addedContextFields.push_back(std::move(field));
}

void mergeSource(dai::Program& program, const char* source, const std::string& origin) {
    dai::Lexer lexer(source, origin);
    auto tokens = lexer.tokenize();
    dai::Parser parser(std::move(tokens), origin);
    dai::Program parsed = parser.parseProgram();
    mergeProgram(program, std::move(parsed));
}

// Directory holding the running dai.exe; declared here because module lookup
// also searches for modules shipped next to the executable.
fs::path executableDir();

// Windows file systems match names case-insensitively, but Jai module names are
// case-sensitive: "#import "Render"" must not pick up a sibling "render.jai".
bool existsExactCase(const fs::path& candidate) {
    // A module instance path names a file in the real modules tree.
    std::string mapped;
    if (mapModuleInstancePath(candidate.string(), mapped)) {
        return existsExactCase(fs::path(mapped));
    }
    std::error_code ec;
    fs::path parent = candidate.parent_path();
    if (parent.empty()) parent = ".";
#ifdef _WIN32
    if (!fs::exists(parent, ec)) return false;
    const std::string name = candidate.filename().string();
    for (fs::directory_iterator it(parent, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().filename().string() == name) return true;
    }
    return false;
#else
    return fs::exists(candidate, ec);
#endif
}

bool equalIgnoringCase(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return true;
}

// Case-insensitive lookup of one directory entry. Returns an empty path when
// the directory has no entry whose name matches "name" in any casing.
fs::path childIgnoringCase(const fs::path& dir, const std::string& name) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return {};
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (equalIgnoringCase(it->path().filename().string(), name)) return it->path();
    }
    return {};
}

// Finds "name" in the importing file's directory, the compiler's module
// directories, the project's "modules"/"my_modules" folders, and the "-I"
// directories (which also carry a build script's "import_path"). Parent
// directories are not implicit module roots: Jai requires them in import_path.
// Modules may use either the ".jai" or the ".dai" extension.
fs::path findModule(const std::string& name, const fs::path& dir) {
    bool hasExtension = (name.size() > 4 && name.compare(name.size() - 4, 4, ".jai") == 0) ||
                        (name.size() > 4 && name.compare(name.size() - 4, 4, ".dai") == 0);
    std::vector<fs::path> candidates;
    std::vector<fs::path> bases;
    auto addFrom = [&](const fs::path& base) {
        bases.push_back(base);
        if (hasExtension) {
            candidates.push_back(base / name);
        } else {
            candidates.push_back(base / (name + ".jai"));
            candidates.push_back(base / (name + ".dai"));
            candidates.push_back(base / name / "module.jai");
            candidates.push_back(base / name / "module.dai");
        }
    };
    addFrom(dir);
    // Import paths from the build script (import_path) and "-I" take priority
    // over modules shipped with the compiler, so a project can use its own
    // version of a module.
    for (auto& extra : g_importDirs) addFrom(extra);
    // Jai's module layout: walk up from the file's directory looking for
    // "modules" and "my_modules" folders. A project's own copy of a module
    // shadows the one shipped with the compiler.
    for (fs::path base = dir; !base.empty();) {
        addFrom(base / "modules");
        addFrom(base / "my_modules");
        // Jai projects keep locally generated modules here.
        addFrom(base / "local_modules");
        fs::path parent = base.parent_path();
        if (parent == base) break;
        base = parent;
    }
    // Modules shipped with the compiler: <exe dir>/modules and <exe dir>/../modules.
    static const fs::path exeDir = executableDir();
    addFrom(exeDir / "modules");
    addFrom(exeDir.parent_path() / "modules");
    for (auto& candidate : candidates) {
        if (existsExactCase(candidate)) return candidate;
    }
    // Windows file systems cannot hold two paths that differ only in case, yet
    // projects spell shipped modules both ways: focus imports "Windows_Utf8"
    // while the directory here is "Windows_UTF8". Exact-case lookups are tried
    // first across every root, then names are matched without regard to case.
    for (auto& base : bases) {
        if (hasExtension) {
            fs::path entry = childIgnoringCase(base, name);
            if (!entry.empty() && fs::is_regular_file(entry)) return entry;
            continue;
        }
        fs::path file = childIgnoringCase(base, name + ".jai");
        if (file.empty() || !fs::is_regular_file(file)) {
            file = childIgnoringCase(base, name + ".dai");
        }
        if (!file.empty() && fs::is_regular_file(file)) return file;
        fs::path moduleDir = childIgnoringCase(base, name);
        if (!moduleDir.empty() && fs::is_directory(moduleDir)) {
            fs::path moduleFile = childIgnoringCase(moduleDir, "module.jai");
            if (moduleFile.empty()) moduleFile = childIgnoringCase(moduleDir, "module.dai");
            if (!moduleFile.empty() && fs::is_regular_file(moduleFile)) return moduleFile;
        }
    }
    return {};
}

// Loads "#import "name"" by looking for <dir>/name.jai, <dir>/name.dai,
// <dir>/name/module.jai or <dir>/name/module.dai.
// "#library "path"" strings are relative to the file that declares them, so a
// module can vendor its DLLs next to itself. Make them absolute while the
// declaring file's directory is still known.
void absolutizeLibraryPaths(dai::Program& program, const fs::path& fileDir) {
    for (auto& constant : program.constants) {
        auto* literal = dynamic_cast<dai::StringLitExpr*>(constant->init.get());
        if (!literal || !literal->libraryPath || literal->systemLibrary) continue;
        fs::path library(literal->value);
        if (library.is_absolute()) continue;
        literal->value = fs::absolute(fileDir / library).lexically_normal().string();
    }
}

// Imports written directly in this program. Imports inside a top-level "#if"
// branch are loaded later, when the semantic pass selects that branch: the
// condition often depends on module constants such as "OS", and a branch that
// is not selected must not be parsed at all.
void collectImportNames(const dai::Program& program, std::vector<std::string>& names) {
    for (const std::string& name : program.imports) names.push_back(name);
}

// Modules parsed so far for the program currently being loaded, shared by the
// entry file, its imports and files pulled in later by "#load", so every module
// is parsed exactly once. Each compile gets its own set: a build script may
// compile other programs inside one process.
std::shared_ptr<std::unordered_set<std::string>> g_activeModuleSet;

// Literal module-parameter values set by the entry program. Only the main
// program configures module parameters: a nested import ("Basic" importing
// "internal/basic") must not give a parameter a different value than the one
// the program already chose.
std::unordered_map<std::string, int64_t> g_programParamValues;

// The value the entry program gave each module parameter, so a second import
// that asks for a different one is rejected ("competing-main").
std::map<std::string, std::map<std::string, int64_t>> g_moduleParamChosen;

// Entry files of the compile currently being loaded; their imports are the
// main program's imports.
std::unordered_set<std::string> g_rootFiles;

// Identity of a source file in the "parsed once" set. A file can be reached
// through a relative or an absolute spelling and, on Windows, through either
// case of the drive letter, so the key is normalized before use.
std::string fileKey(const fs::path& path) {
    std::string key = fs::absolute(path).lexically_normal().string();
#ifdef _WIN32
    for (char& c : key) {
        // A path built from a forward-slash base keeps forward slashes; one
        // identity per file needs one separator spelling.
        if (c == '/') c = '\\';
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
#endif
    return key;
}

// The "Basic" module is provided by the preload source, so it is skipped here.
// Loads one module into "program": parsed once per compilation, its own imports
// resolved, then merged. The module becomes usable as a namespace ("Name.x").
void loadImports(dai::Program& program, const fs::path& dir,
                 std::unordered_set<std::string>& loaded);
fs::path preloadModulePath(const char* moduleName);

// Directory key for module aliases, defined below.
std::string aliasDirKeyOf(const fs::path& dir);

// Folds an import parameter value that is already a plain literal ("false",
// "3", "-1", "!true"). Values that name constants or run code are left to the
// semantic pass.
bool simpleConstantValue(const dai::Expr* expr, int64_t& out) {
    if (!expr) return false;
    if (auto* b = dynamic_cast<const dai::BoolLitExpr*>(expr)) {
        out = b->value ? 1 : 0;
        return true;
    }
    if (auto* i = dynamic_cast<const dai::IntLitExpr*>(expr)) {
        out = i->value;
        return true;
    }
    if (auto* id = dynamic_cast<const dai::IdentExpr*>(expr)) {
        if (id->name == "true") { out = 1; return true; }
        if (id->name == "false") { out = 0; return true; }
        return false;
    }
    if (auto* u = dynamic_cast<const dai::UnaryExpr*>(expr)) {
        int64_t v = 0;
        if (!simpleConstantValue(u->operand.get(), v)) return false;
        if (u->op == dai::Tok::Minus) { out = -v; return true; }
        if (u->op == dai::Tok::Bang) { out = v ? 0 : 1; return true; }
        return false;
    }
    return false;
}

// Evaluates a top-level "#if" condition from module parameter values: 0/1 when
// it is decidable, -1 when it depends on something else (platform tags, "#run"
// constants, ...).
int evalParamCondition(const dai::Expr* expr, const std::map<std::string, int64_t>& params) {
    if (!expr) return -1;
    if (auto* literal = dynamic_cast<const dai::BoolLitExpr*>(expr)) {
        return literal->value ? 1 : 0;
    }
    if (auto* literal = dynamic_cast<const dai::IntLitExpr*>(expr)) {
        return literal->value ? 1 : 0;
    }
    if (auto* ident = dynamic_cast<const dai::IdentExpr*>(expr)) {
        if (ident->name == "true") return 1;
        if (ident->name == "false") return 0;
        auto found = params.find(ident->name);
        if (found != params.end()) return found->second ? 1 : 0;
        return -1;
    }
    if (auto* unary = dynamic_cast<const dai::UnaryExpr*>(expr)) {
        int inner = evalParamCondition(unary->operand.get(), params);
        if (unary->op == dai::Tok::Bang) {
            return inner < 0 ? -1 : (inner ? 0 : 1);
        }
        return -1;
    }
    if (auto* binary = dynamic_cast<const dai::BinaryExpr*>(expr)) {
        int left = evalParamCondition(binary->lhs.get(), params);
        int right = evalParamCondition(binary->rhs.get(), params);
        switch (binary->op) {
        case dai::Tok::AmpAmp:
            if (left == 0 || right == 0) return 0;
            if (left < 0 || right < 0) return -1;
            return 1;
        case dai::Tok::PipePipe:
            if (left > 0 || right > 0) return 1;
            if (left < 0 || right < 0) return -1;
            return 0;
        case dai::Tok::EqEq:
            return (left < 0 || right < 0) ? -1 : (left == right ? 1 : 0);
        case dai::Tok::NotEq:
            return (left < 0 || right < 0) ? -1 : (left != right ? 1 : 0);
        default:
            return -1;
        }
    }
    return -1;
}

// Top-level names a program declares, used to answer "#exists(Alias.name)" per
// module-alias instance when one module is imported with several parameter
// sets. Top-level "#if" branches are followed with the instance's parameters;
// branches whose condition is not decidable contribute their names either way.
void collectDeclaredNames(const dai::Program& program,
                          const std::map<std::string, int64_t>& params,
                          std::unordered_set<std::string>& names) {
    for (auto& decl : program.structs) {
        if (decl && !decl->isNested && !decl->isLocal && !decl->name.empty()) {
            names.insert(decl->name);
        }
    }
    for (auto& decl : program.enums) {
        if (decl && !decl->name.empty()) names.insert(decl->name);
    }
    for (auto& alias : program.aliases) {
        if (!alias.name.empty()) names.insert(alias.name);
    }
    for (auto& global : program.globals) {
        if (global && !global->name.empty()) names.insert(global->name);
    }
    for (auto& constant : program.constants) {
        if (constant && !constant->name.empty()) names.insert(constant->name);
    }
    for (auto& proc : program.procs) {
        if (proc && !proc->name.empty()) names.insert(proc->name);
    }
    for (auto& block : program.conditionals) {
        if (!block) continue;
        int holds = evalParamCondition(block->condition.get(), params);
        if (holds != 0 && block->thenBody) {
            collectDeclaredNames(*block->thenBody, params, names);
        }
        if (holds != 1 && block->elseBody) {
            collectDeclaredNames(*block->elseBody, params, names);
        }
    }
}

// Parses one module file (and the files it "#load"s) with "params" in effect,
// collecting the declarations this parameter set produces. Nothing is merged
// into the program being built.
void parseInstanceNames(const fs::path& entry,
                        const std::map<std::string, int64_t>& params,
                        std::unordered_set<std::string>& names,
                        std::unordered_set<std::string>& visited) {
    std::string key = fs::absolute(entry).lexically_normal().string();
    if (!visited.insert(fileKey(key)).second) return;
    std::string source = readFile(key);
    if (source.empty()) return;
    dai::Lexer lexer(source, key);
    dai::Parser parser(lexer.tokenize(), key);
    for (auto& [paramName, value] : params) parser.defineConstant(paramName, value);
    dai::Program scratch = parser.parseProgram();
    // The module's own "#module_parameters" defaults apply to parameters the
    // alias did not override.
    std::map<std::string, int64_t> effective = params;
    for (auto& constant : scratch.constants) {
        if (!constant || !constant->isModuleParam || !constant->init) continue;
        if (effective.count(constant->name)) continue;
        if (auto* literal = dynamic_cast<dai::BoolLitExpr*>(constant->init.get())) {
            effective[constant->name] = literal->value ? 1 : 0;
        } else if (auto* literal = dynamic_cast<dai::IntLitExpr*>(constant->init.get())) {
            effective[constant->name] = literal->value;
        }
    }
    collectDeclaredNames(scratch, effective, names);
    for (auto& load : scratch.loads) {
        parseInstanceNames(load.path, effective, names, visited);
    }
}

// "ENABLE_ASSERT = ENABLE_ASSERT" forwards a parameter the importer itself
// received. Replace such a reference with the literal that is in effect in
// that program, so parse-time "#if PARAM" decisions see the final value.
void foldModuleParamReference(dai::Program& source, dai::ExprPtr& value) {
    auto* ident = dynamic_cast<dai::IdentExpr*>(value.get());
    if (!ident) return;
    for (auto& constant : source.constants) {
        if (!constant || constant->name != ident->name || !constant->init) continue;
        if (auto* b = dynamic_cast<dai::BoolLitExpr*>(constant->init.get())) {
            auto literal = std::make_unique<dai::BoolLitExpr>();
            literal->loc = constant->init->loc;
            literal->value = b->value;
            value = std::move(literal);
        } else if (auto* i = dynamic_cast<dai::IntLitExpr*>(constant->init.get())) {
            auto literal = std::make_unique<dai::IntLitExpr>();
            literal->loc = constant->init->loc;
            literal->value = i->value;
            value = std::move(literal);
        }
        break;
    }
}

// The integer a module-parameter override stands for. False for values that
// only fold later (a type or an enum member), which cannot key an instance.
bool moduleParamIntValue(const dai::Program::ImportParam& param, int64_t& value) {
    if (!simpleConstantValue(param.value.get(), value)) return false;
    auto forced = g_programParamValues.find(param.name);
    if (forced != g_programParamValues.end()) value = forced->second;
    return true;
}

// The values a module copy was parsed with, keyed by normalized module file.
std::map<std::string, std::map<std::string, int64_t>> g_moduleParamBaselines;

// The module-parameter values in effect for the files a source file "#load"s,
// keyed by fileKey of the file containing the directive.
std::map<std::string, std::map<std::string, int64_t>> g_fileParamValues;

// A "#load"ed file keeps the module scope of the file that loads it, so two
// modules sharing an internal file each get their own copy of its
// declarations (GetRect and GetRect_LeftHanded both load ui_geometry.jai).
// The first scope parses the file under its real path; every other scope gets
// a virtual copy whose path maps back to the same source.
std::map<std::string, std::string> g_loadFileFirstScope;
std::map<std::string, std::string> g_loadFileCopyPaths;
// One virtual module root per "#load" scope: every file copied for that scope
// lives under the same root, so the copies still form one module and share
// their globals (the memory debugger's records and its report code).
std::map<std::string, std::string> g_loadCopyPrefixes;
std::map<std::string, std::string> g_parsedFileScopes;

// The module directory a loader file belongs to ("modules/X/Y/file.jai" ->
// "x/y"), used to tell the copies apart. Empty for application files.
std::string moduleScopeOfFile(const std::string& file) {
    if (file.empty()) return {};
    std::string path =
        withForwardSlashes(fs::absolute(fs::path(file)).lexically_normal().string());
    size_t pos = path.rfind("/modules/");
    if (pos == std::string::npos) return {};
    size_t start = pos + 9;
    size_t slash = path.find_last_of('/');
    if (slash == std::string::npos || slash < start) return {};
    std::string module = path.substr(start, slash - start);
    for (char& c : module) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return module;
}

// The path a "#load" of "key" parses from when it comes from "scope": the real
// file for the first scope, a virtual copy for the others.
std::string pathForLoadCopy(const std::string& key, const std::string& scope) {
    std::string fileKeyStr = fileKey(key);
    auto first = g_loadFileFirstScope.find(fileKeyStr);
    if (first == g_loadFileFirstScope.end()) {
        g_loadFileFirstScope[fileKeyStr] = scope;
        return key;
    }
    if (first->second == scope) return key;
    std::string composite = fileKeyStr + "|" + scope;
    auto found = g_loadFileCopyPaths.find(composite);
    if (found != g_loadFileCopyPaths.end()) return found->second;
    std::string real = withForwardSlashes(fs::absolute(fs::path(key)).lexically_normal().string());
    size_t modulesPos = real.rfind("/modules/");
    if (modulesPos == std::string::npos) return key;
    std::string modulesRoot = real.substr(0, modulesPos + 9); // keeps trailing '/'
    std::string relative = real.substr(modulesPos + 9);
    std::string virtualPrefix;
    auto prefix = g_loadCopyPrefixes.find(scope);
    if (prefix != g_loadCopyPrefixes.end()) {
        virtualPrefix = prefix->second;
    } else {
        static int loadCopySerial = 0;
        int serial = loadCopySerial++;
        std::string tag = std::to_string(
            reinterpret_cast<unsigned long long>(&g_loadFileCopyPaths));
        fs::path root = fs::temp_directory_path() /
                        ("dai-loadcopy-" + tag + "-" + std::to_string(serial));
        virtualPrefix =
            withForwardSlashes(fs::absolute(root / "modules").lexically_normal().string()) +
            "/__s" + std::to_string(serial) + "/";
        g_moduleInstancePaths.push_back({virtualPrefix, modulesRoot});
        g_loadCopyPrefixes[scope] = virtualPrefix;
    }
    std::string virtualPath = virtualPrefix + relative;
    g_loadFileCopyPaths[composite] = virtualPath;
    return virtualPath;
}

// Gives the module parameters declared in "program" the "values" in effect.
template <typename Map>
void applyModuleParamValues(dai::Program& program, const Map& values) {
    if (values.empty()) return;
    for (auto& constant : program.constants) {
        if (!constant || !constant->isModuleParam) continue;
        auto found = values.find(constant->name);
        if (found == values.end()) continue;
        bool wasBool = dynamic_cast<dai::BoolLitExpr*>(constant->init.get()) != nullptr;
        if (!wasBool) {
            if (auto* ident = dynamic_cast<dai::IdentExpr*>(constant->init.get())) {
                wasBool = ident->name == "true" || ident->name == "false";
            }
        }
        if (wasBool) {
            auto literal = std::make_unique<dai::BoolLitExpr>();
            literal->loc = constant->loc;
            literal->value = found->second != 0;
            constant->init = std::move(literal);
        } else {
            auto literal = std::make_unique<dai::IntLitExpr>();
            literal->loc = constant->loc;
            literal->value = found->second;
            constant->init = std::move(literal);
        }
    }
}

struct ModuleInstanceInfo {
    std::string dir;        // virtual module directory
    std::string moduleFile; // virtual module file
};
std::map<std::string, ModuleInstanceInfo> g_moduleInstances;

// Creates (or reuses) the virtual identity of a module imported with a
// parameter set that differs from the copy already loaded. The instance's
// files are read from the real module through "g_moduleInstancePaths", but
// their paths keep a distinct module scope so the declarations and globals of
// each instance stay apart.
const ModuleInstanceInfo& moduleInstanceFor(
    const fs::path& realFound, const std::map<std::string, int64_t>& values) {
    std::string realKey = fileKey(realFound);
    std::string valueKey;
    for (auto& entry : values) {
        valueKey += entry.first;
        valueKey += '=';
        valueKey += std::to_string(entry.second);
        valueKey += ';';
    }
    std::string key = realKey + "|" + valueKey;
    auto existing = g_moduleInstances.find(key);
    if (existing != g_moduleInstances.end()) return existing->second;

    std::string real = withForwardSlashes(fs::absolute(realFound).lexically_normal().string());
    size_t modulesPos = real.rfind("/modules/");
    if (modulesPos == std::string::npos) {
        // Not a shipped module; fall back to loading it normally.
        static ModuleInstanceInfo empty;
        return empty;
    }
    std::string modulesRoot = real.substr(0, modulesPos + 9); // keeps trailing '/'
    std::string relative = real.substr(modulesPos + 9);
    static int instanceSerial = 0;
    int serial = instanceSerial++;
    std::string tag = std::to_string(
        reinterpret_cast<unsigned long long>(&g_moduleInstances));
    fs::path root = fs::temp_directory_path() /
                    ("dai-modinst-" + tag + "-" + std::to_string(serial));
    std::string virtualPrefix =
        withForwardSlashes(fs::absolute(root / "modules").lexically_normal().string()) +
        "/__i" + std::to_string(serial) + "/";
    g_moduleInstancePaths.push_back({virtualPrefix, modulesRoot});

    ModuleInstanceInfo info;
    size_t slash = relative.find_last_of('/');
    info.dir = virtualPrefix + (slash == std::string::npos ? std::string()
                                                           : relative.substr(0, slash));
    info.moduleFile = virtualPrefix + relative;
    g_moduleInstances[key] = info;
    return g_moduleInstances[key];
}


// "HOOKS: $I/interface Required = Required": a module parameter typed with an
// interface accepts only a type that provides every member the interface
// declares. The check runs at import time, even when the module never reads
// the parameter.
static void checkModuleParameterInterfaces(const dai::Program& importer,
                                           const dai::Program& module) {
    auto findStruct = [](const dai::Program& where,
                         const std::string& name) -> dai::StructDecl* {
        for (auto& decl : where.structs) {
            if (decl && decl->name == name) return decl.get();
        }
        return nullptr;
    };
    std::function<bool(dai::StructDecl*, const std::string&)> hasField =
        [&](dai::StructDecl* owner, const std::string& name) -> bool {
        if (!owner) return false;
        for (auto& field : owner->fields) {
            if (field.name == name) return true;
        }
        // A "using" member contributes its fields to the outer struct.
        for (auto& field : owner->fields) {
            if (!field.isUsing || !field.typeExpr) continue;
            const std::string& typeName = field.typeExpr->name;
            dai::StructDecl* inner = findStruct(module, typeName);
            if (!inner) inner = findStruct(importer, typeName);
            if (hasField(inner, name)) return true;
        }
        return false;
    };
    auto hasProc = [&](dai::StructDecl* owner, const std::string& name) -> bool {
        auto search = [&](const dai::Program& where) {
            for (auto& proc : where.procs) {
                if (proc && proc->ownerStruct == owner && proc->name == name) return true;
            }
            return false;
        };
        return search(module) || search(importer);
    };
    for (auto& constant : module.constants) {
        if (!constant || !constant->isModuleParam || !constant->typeExpr) continue;
        const std::string& ifaceName = constant->typeExpr->interfaceName;
        if (ifaceName.empty()) continue;
        dai::StructDecl* iface = findStruct(module, ifaceName);
        if (!iface) continue;
        // The argument names a type ("Broken" or "Module.Type").
        std::string typeName;
        if (auto* ident = dynamic_cast<dai::IdentExpr*>(constant->init.get())) {
            typeName = ident->name;
        } else if (auto* member = dynamic_cast<dai::MemberExpr*>(constant->init.get())) {
            typeName = member->name;
        }
        if (typeName.empty()) continue;
        // A default names the module's own declaration; an override takes the
        // importer's type, which may live in a module merged earlier.
        dai::StructDecl* supplied = findStruct(module, typeName);
        if (!supplied) supplied = findStruct(importer, typeName);
        if (!supplied) continue; // an unknown name is reported by Sema
        auto missing = [&](const std::string& member) {
            throw dai::CompileError(
                constant->file, constant->typeExpr->loc,
                typeName + " does not satisfy interface " + ifaceName +
                    ": missing member `" + member + "`",
                "interface-constraint");
        };
        for (auto& field : iface->fields) {
            if (!hasField(supplied, field.name)) missing(field.name);
        }
        for (auto& proc : module.procs) {
            if (!proc || proc->ownerStruct != iface) continue;
            if (!hasProc(supplied, proc->name)) missing(proc->name);
        }
    }
}

// Loads one module for the program being built, merging the first copy of it.
void importModule(dai::Program& program, const std::string& name, const fs::path& dir,
                  std::unordered_set<std::string>& loaded) {
    fs::path found = findModule(remapImportName(name), dir);
    if (found.empty()) {
        throw dai::CompileError(dai::SourceLoc{},
                                "cannot find module '" + name + "'");
    }

    std::string key = fs::absolute(found).lexically_normal().string();

    // Remember which module a directory imports, so unqualified calls in its
    // files prefer that module's procedures over same-named ones elsewhere
    // ("from_json" exists in both Json and Protobuf). Recorded even when the
    // module was already parsed for another import.
    {
        const std::string moduleName = fs::path(name).filename().string();
        if (!moduleName.empty()) {
            program.dirModuleAliasModules[aliasDirKeyOf(dir)][moduleName] =
                fs::absolute(found).parent_path().lexically_normal().string();
        }
    }

    if (!loaded.insert(fileKey(found)).second) return;

    // "#import,dir "path"": the loaded module's files count as part of the
    // importing program's module, so its declarations are visible unqualified
    // and shadow same-named ones from ordinary imported modules.
    if (std::find(program.dirImports.begin(), program.dirImports.end(), name) !=
        program.dirImports.end()) {
        program.dirImportScopes.emplace_back(
            key, fs::absolute(dir).lexically_normal().string());
    }

    std::string source = readFile(key);
    if (source.empty()) return;

    emitImportMessage(name, key);
    emitFileMessage(key);
    dai::setDiagnosticFile(key);

    dai::Lexer lexer(source, key);
    auto tokens = lexer.tokenize();
    dai::Parser parser(std::move(tokens), key);
    // Aliases in this program that name the module being loaded. One module can
    // be imported more than once with different parameters ("D :: #import
    // "Deep_Copy"(DC_DEBUG = true)" and "Plain :: #import "Deep_Copy""); the
    // first alias's values configure the single merged copy, and each alias's
    // declared names are recorded so "#exists(Plain.indent)" can tell them
    // apart.
    std::vector<std::string> moduleAliasList;
    for (auto& alias : program.moduleAliases) {
        auto pathIt = program.moduleAliasPaths.find(alias);
        if (pathIt != program.moduleAliasPaths.end() &&
            remapImportName(pathIt->second) == name) {
            moduleAliasList.push_back(alias);
        }
    }
    const std::string primaryAlias =
        moduleAliasList.empty() ? std::string() : moduleAliasList.front();
    // Only imports written beside the importer configure this copy: a merged
    // module's own "#import" parameters name that module's configuration and
    // must not be read as the importer's ("internal/basic" is imported both by
    // the program and by Basic with different values).
    auto paramFromImporter = [&](const dai::Program::ImportParam& param) {
        if (param.file.empty()) return true;
        auto fileDir = fs::path(param.file).parent_path();
        return aliasDirKeyOf(fileDir) == aliasDirKeyOf(dir);
    };
    auto paramAppliesToAlias = [&](const dai::Program::ImportParam& param,
                                   const std::string& alias) {
        if (param.module != name) return false;
        if (!paramFromImporter(param)) return false;
        // A program-wide parameter (second "(...)" group) configures the one
        // module instance every alias shares, whichever alias wrote it.
        if (param.programWide) return true;
        if (!param.alias.empty()) return param.alias == alias;
        // A parameter on a plain "#import" configures the first alias.
        return alias.empty() || alias == primaryAlias;
    };
    // Whether a parameter configures the module copy being parsed here.
    auto paramConfiguresCopy = [&](const dai::Program::ImportParam& param) {
        return paramAppliesToAlias(param, primaryAlias);
    };
    // Only the entry program configures module parameters; a value it set wins
    // over the same parameter set from a nested import.
    const bool rootImport = !program.file.empty() &&
                            g_rootFiles.count(fileKey(program.file)) > 0;
    if (rootImport) {
        for (auto& param : program.importParams) {
            // An alias's own parameters configure only that alias's module
            // instance; they must not leak into every module through the
            // program-wide value table. Program-wide parameters do apply to
            // every importer.
            if (!param.alias.empty() && !param.programWide) continue;
            if (!paramConfiguresCopy(param)) continue;
            int64_t value = 0;
            if (simpleConstantValue(param.value.get(), value)) {
                auto& chosen = g_moduleParamChosen[param.module];
                auto earlier = chosen.find(param.name);
                if (earlier == chosen.end()) {
                    chosen[param.name] = value;
                } else if (earlier->second != value) {
                    throw dai::CompileError(
                        param.file, param.loc,
                        "module parameter `" + param.name +
                            "` is set here after the module already used another value",
                        "module-parameter-invalid");
                }
                g_programParamValues.emplace(param.name, value);
            }
        }
    }
    // Values this copy is configured with, captured before the importer's
    // expressions move into the module's own parameter declarations.
    std::map<std::string, int64_t> primaryValues;
    for (auto& param : program.importParams) {
        if (!paramAppliesToAlias(param, primaryAlias)) continue;
        int64_t value = 0;
        if (moduleParamIntValue(param, value)) primaryValues[param.name] = value;
    }
    // The same per alias, for "#exists(Alias.name)" and instance selection.
    std::map<std::string, std::map<std::string, int64_t>> aliasValues;
    for (auto& alias : moduleAliasList) {
        auto& slot = aliasValues[alias];
        for (auto& param : program.importParams) {
            if (!paramAppliesToAlias(param, alias)) continue;
            int64_t value = 0;
            if (moduleParamIntValue(param, value)) slot[param.name] = value;
        }
    }
    // A "#if PARAM" inside a struct body is decided while parsing, so the
    // effective value must already be visible; the top-level "#if" is decided
    // later with the same value.
    for (auto& param : program.importParams) {
        if (!paramAppliesToAlias(param, primaryAlias)) continue;
        int64_t value = 0;
        if (simpleConstantValue(param.value.get(), value)) {
            auto forced = g_programParamValues.find(param.name);
            if (forced != g_programParamValues.end()) value = forced->second;
            parser.defineConstant(param.name, value);        } else if (param.value) {
            auto forced = g_programParamValues.find(param.name);
            if (forced != g_programParamValues.end()) {
                parser.defineConstant(param.name, forced->second);
            } else {
                // Values that are not plain literals ("render_api = .NONE")
                // fold once the module's own enums are declared.
                dai::AstCloner cloner;
                parser.setModuleParamOverride(param.name, cloner.expr(param.value.get()));
            }
        }
    }
    dai::Program module = parser.parseProgram();
    absolutizeLibraryPaths(module, fs::absolute(found).parent_path());

    // PROGRAM parameters ("#import "Mod"()(PARAM = ...)") are the entry
    // program's decision; only a main program may set them.
    if (!rootImport) {
        for (auto& param : program.importParams) {
            if (!param.programWide || !paramConfiguresCopy(param)) continue;
            throw dai::CompileError(
                param.file, param.loc,
                "PROGRAM parameters may only be supplied by the main program",
                "module-program-parameters");
        }
    }
    // An importer may only set parameters the module declares in its own
    // "#module_parameters" list. A module import with no such list has none.
    if (fs::path(found).filename() == "module.jai") {
        for (auto& param : program.importParams) {
            if (!paramConfiguresCopy(param)) continue;
            bool declared = false;
            for (auto& constant : module.constants) {
                if (constant && constant->isModuleParam &&
                    constant->name == param.name) {
                    declared = true;
                    break;
                }
            }
            if (declared) continue;
            throw dai::CompileError(
                param.file, param.loc,
                "argument `" + param.name + "` is not a parameter of this module",
                "module-parameter-invalid");
        }
    }

    // The compiler preloads Runtime_Support with the runtime instance it uses.
    // An import may name it again, but not with a different runtime shape.
    if (remapImportName(name) == "Runtime_Support") {
        static const std::map<std::string, int64_t> runtimeValues = {
            {"DEFINE_SYSTEM_ENTRY_POINT", 1},
            {"DEFINE_INITIALIZATION", 1},
            {"ENABLE_BACKTRACE_ON_CRASH", 0},
        };
        for (auto& param : program.importParams) {
            if (!paramConfiguresCopy(param)) continue;
            auto expected = runtimeValues.find(param.name);
            if (expected == runtimeValues.end()) continue;
            int64_t value = 0;
            if (!moduleParamIntValue(param, value)) continue;
            if (value == expected->second) continue;
            throw dai::CompileError(
                param.file, param.loc,
                "argument `" + param.name +
                    "` conflicts with the configured runtime instance",
                "module-parameter-invalid");
        }
    }

    // "ENABLE_ASSERT = ENABLE_ASSERT" forwards a parameter the importer itself
    // received; fold such a reference to the literal in effect (see
    // foldModuleParamReference).
    using FoldParamReference = void(dai::Program&, dai::ExprPtr&);
    FoldParamReference& foldParamReference = foldModuleParamReference;

    // Apply "#import "name" (PARAM := value)" overrides to the module's
    // "#module_parameters" declarations before its own imports are resolved:
    // a struct body's "#if PARAM" is decided while those modules are parsed,
    // so the effective value must already be visible then.
    for (auto& param : program.importParams) {
        if (!paramAppliesToAlias(param, primaryAlias)) continue;
        foldParamReference(program, param.value);
        for (auto& constant : module.constants) {
            if (constant->name == param.name && constant->isModuleParam) {
                // A bare ".MEMBER" override takes its enum type from the
                // parameter's default ("IMPORT_MODE := Import_Mode.METAPROGRAM"
                // overridden by ".CLIENT"); without it the literal has no type
                // to fold against. A combined override (".READ | .WRITE")
                // names several of them.
                std::string enumName;
                if (auto* def = dynamic_cast<dai::EnumValueExpr*>(constant->init.get())) {
                    enumName = def->enumName;
                } else if (auto* member =
                               dynamic_cast<dai::MemberExpr*>(constant->init.get())) {
                    if (auto* base = dynamic_cast<dai::IdentExpr*>(member->base.get())) {
                        enumName = base->name;
                    }
                }
                if (!enumName.empty()) {
                    auto nameBare = [&](auto&& self, dai::Expr* e) -> void {
                        if (!e) return;
                        if (auto* bare = dynamic_cast<dai::EnumValueExpr*>(e)) {
                            if (bare->enumName.empty()) bare->enumName = enumName;
                            return;
                        }
                        if (auto* binary = dynamic_cast<dai::BinaryExpr*>(e)) {
                            self(self, binary->lhs.get());
                            self(self, binary->rhs.get());
                            return;
                        }
                        if (auto* unary = dynamic_cast<dai::UnaryExpr*>(e)) {
                            self(self, unary->operand.get());
                            return;
                        }
                        if (auto* member = dynamic_cast<dai::MemberExpr*>(e)) {
                            self(self, member->base.get());
                        }
                    };
                    nameBare(nameBare, param.value.get());
                }
                constant->init = std::move(param.value);
                break;
            }
        }
    }

    // The program-level value applies to every importer, including a module
    // loaded through a nested import that passed no value of its own.
    applyModuleParamValues(module, g_programParamValues);

    // An interface-typed parameter must be given a type with the interface's
    // members, whether or not the module's code ever reads the parameter.
    checkModuleParameterInterfaces(program, module);

    // The module forwards its own parameters down ("#import "internal/basic"
    // (ENABLE_ASSERT = ENABLE_ASSERT)"); fold those references to the literals
    // now in effect before the imported modules are parsed.
    for (auto& param : module.importParams) foldParamReference(module, param.value);

    // A "#module_parameters" declaration may sit in one of the module's
    // "#load"ed files, which parse later; record the values in effect so those
    // files receive them too.
    {
        std::map<std::string, int64_t> values(g_programParamValues.begin(),
                                             g_programParamValues.end());
        for (auto& entry : primaryValues) values[entry.first] = entry.second;
        g_fileParamValues[fileKey(found)] = std::move(values);
    }

    // Values this copy was parsed with; another alias asking for different
    // ones gets a separate module instance (see loadImports).
    {
        g_moduleParamBaselines[fileKey(found)] = primaryValues;
    }

    loadImports(module, found.parent_path(), loaded);

    // Record what each alias's own parameter values declare. The program keeps
    // one merged copy of the module, but "#exists(Plain.name)" must answer for
    // that alias's configuration.
    if (moduleAliasList.size() > 1) {
        for (auto& alias : moduleAliasList) {
            auto slot = aliasValues.find(alias);
            if (slot == aliasValues.end()) continue;
            std::unordered_set<std::string> names;
            std::unordered_set<std::string> visited;
            parseInstanceNames(found, slot->second, names, visited);
            program.moduleInstanceNames[alias] = std::move(names);
        }
    }
    mergeProgram(program, std::move(module));
    // A plain "#import "Name";" also makes "Name" usable as the namespace
    // for the module's declarations ("Name.member").
    const std::string moduleName = fs::path(name).filename().string();
    if (!moduleName.empty()) {
        program.moduleAliases.push_back(moduleName);
        program.moduleAliasModules[moduleName] =
            fs::absolute(found).parent_path().lexically_normal().string();
    }
}

// Parses and merges a module instance: the module read again from a virtual
// path with "values" in effect, so its declarations and globals stay separate
// from the first copy.
void importModuleInstance(dai::Program& program, const std::string& name,
                          const ModuleInstanceInfo& instance,
                          const std::map<std::string, int64_t>& values,
                          std::unordered_set<std::string>& loaded) {
    if (instance.moduleFile.empty()) return;
    std::string key = fs::absolute(instance.moduleFile).lexically_normal().string();
    if (!loaded.insert(fileKey(key)).second) return;
    std::string source = readFile(key);
    if (source.empty()) return;
    emitImportMessage(name, key);
    emitFileMessage(key);
    dai::setDiagnosticFile(key);
    dai::Lexer lexer(source, key);
    dai::Parser parser(lexer.tokenize(), key);
    for (auto& entry : values) parser.defineConstant(entry.first, entry.second);
    dai::Program module = parser.parseProgram();
    // Give the module's own parameter declarations the instance's values, so
    // the parameters it forwards to its imports fold to them as well.
    applyModuleParamValues(module, values);
    // The module's "#load"ed files parse later, from the "#module_parameters"
    // they declare; hand them the same values.
    {
        std::map<std::string, int64_t> loadedValues(g_programParamValues.begin(),
                                                    g_programParamValues.end());
        for (auto& entry : values) loadedValues[entry.first] = entry.second;
        g_fileParamValues[fileKey(key)] = std::move(loadedValues);
    }
    fs::path instanceDir = fs::path(instance.moduleFile).parent_path();
    absolutizeLibraryPaths(module, instanceDir);
    for (auto& param : module.importParams) foldModuleParamReference(module, param.value);
    loadImports(module, instanceDir, loaded);
    mergeProgram(program, std::move(module));
}

// Directory key for module aliases: case- and separator-insensitive, so the
// loader and Sema agree on the scope a "Alias :: #import" declaration lives in.
std::string aliasDirKeyOf(const fs::path& dir) {    std::string key = dir.lexically_normal().string();
    for (char& c : key) {
        if (c == '/') c = '\\';
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    while (!key.empty() && key.back() == '\\') key.pop_back();
    return key;
}

// Resolves "Alias :: #import "path"" to the module's directory, so
// "Alias.Type" can find that module's own declarations.
void registerModuleAliases(dai::Program& program, const fs::path& dir) {
    const std::string dirKey = aliasDirKeyOf(dir);
    for (auto& entry : program.moduleAliasPaths) {
        // "Preload" is the compiler's implicit bootstrap module: it is always
        // merged, so only its namespace has to be recorded.
        if (entry.second == "Preload") {
            fs::path preload = preloadModulePath("prelude");
            if (!preload.empty()) {
                std::string resolved =
                    fs::absolute(preload).parent_path().lexically_normal().string();
                program.moduleAliasModules[entry.first] = resolved;
                program.dirModuleAliasModules[dirKey][entry.first] = resolved;
            }
            continue;
        }
        fs::path found = findModule(remapImportName(entry.second), dir);
        if (found.empty()) continue;
        std::string resolved =
            fs::absolute(found).parent_path().lexically_normal().string();
        program.moduleAliasModules[entry.first] = resolved;
        program.dirModuleAliasModules[dirKey][entry.first] = resolved;
    }
}

void instantiateModuleAliases(dai::Program& program, const fs::path& dir,
                              std::unordered_set<std::string>& loaded);

void loadImports(dai::Program& program, const fs::path& dir,
                 std::unordered_set<std::string>& loaded) {
    std::vector<std::string> imports;
    collectImportNames(program, imports);
    program.imports.clear();
    registerModuleAliases(program, dir);
    const std::string dirKey = aliasDirKeyOf(dir);
    for (const std::string& name : imports) {
        if (name == "Preload") {
            fs::path preload = preloadModulePath("prelude");
            if (!preload.empty()) {
                std::string resolved =
                    fs::absolute(preload).parent_path().lexically_normal().string();
                program.moduleAliases.push_back("Preload");
                program.moduleAliasModules["Preload"] = resolved;
                program.dirModuleAliasModules[dirKey]["Preload"] = resolved;
            }
            continue;
        }
        importModule(program, name, dir, loaded);
    }

    instantiateModuleAliases(program, dir, loaded);
}

// A module imported under several aliases with different parameter values
// gets one instance per parameter set. Each alias then names its own copy, so
// per-instance "#if" choices and global state stay apart.
void instantiateModuleAliases(dai::Program& program, const fs::path& dir,
                              std::unordered_set<std::string>& loaded) {
    const std::string dirKey = aliasDirKeyOf(dir);
    for (auto& entry : program.moduleAliasPaths) {
        const std::string& alias = entry.first;
        const std::string& modulePath = entry.second;
        if (modulePath == "Preload") continue;
        // The alias the first copy was configured for: only parameters written
        // without an alias configure that one.
        std::string primaryAlias;
        for (auto& name : program.moduleAliases) {
            auto path = program.moduleAliasPaths.find(name);
            if (path != program.moduleAliasPaths.end() && path->second == modulePath) {
                primaryAlias = name;
                break;
            }
        }
        fs::path real = findModule(remapImportName(modulePath), dir);
        if (real.empty()) continue;
        auto baseline = g_moduleParamBaselines.find(fileKey(real));
        if (baseline == g_moduleParamBaselines.end()) continue;
        std::map<std::string, int64_t> values;
        for (auto& param : program.importParams) {
            if (param.module != modulePath) continue;
            // Only parameters this module wrote itself configure its copy.
            if (!param.file.empty() &&
                aliasDirKeyOf(fs::path(param.file).parent_path()) != aliasDirKeyOf(dir)) {
                continue;
            }
            // Program-wide parameters belong to the shared copy every alias
            // uses, so they never distinguish an instance.
            if (param.programWide) continue;
            if (!param.alias.empty()) {
                if (param.alias != alias) continue;
            } else if (alias != primaryAlias) {
                continue;
            }
            int64_t value = 0;
            if (!moduleParamIntValue(param, value)) {
                // Type and enum-typed parameters cannot key an instance; the
                // first copy keeps its value for them.
                continue;
            }
            values[param.name] = value;
        }
        if (values.empty()) continue;
        bool differs = false;
        for (auto& kv : values) {
            auto known = baseline->second.find(kv.first);
            if (known == baseline->second.end() || known->second != kv.second) {
                differs = true;
                break;
            }
        }
        if (!differs) continue;
        const ModuleInstanceInfo& instance = moduleInstanceFor(real, values);
        if (instance.moduleFile.empty()) continue;
        importModuleInstance(program, modulePath, instance, values, loaded);
        program.moduleAliasModules[alias] = instance.dir;
        program.dirModuleAliasModules[dirKey][alias] = instance.dir;
        std::unordered_set<std::string> names;
        std::unordered_set<std::string> visited;
        parseInstanceNames(real, values, names, visited);
        program.moduleInstanceNames[alias] = std::move(names);
    }
}

// Parses one source file and everything it imports. "loaded" is shared by the
// files of one workspace so every module is parsed exactly once.
dai::Program loadFileProgram(const fs::path& path,
                             std::unordered_set<std::string>& loaded) {
    std::string key = fs::absolute(path).lexically_normal().string();
    g_rootFiles.insert(fileKey(path));
    std::string source = readFile(key);
    if (source.empty()) {
        // An empty file is a valid (empty) program: "#load" pulls in files that
        // only provide scoped declarations elsewhere.
        std::error_code ec;
        if (!fs::exists(key, ec)) {
            throw dai::CompileError(dai::SourceLoc{}, "cannot read '" + path.string() + "'");
        }
    }
    if (!loaded.insert(fileKey(path)).second) return {};

    emitFileMessage(key);
    dai::setDiagnosticFile(key);

    dai::Lexer lexer(source, key);
    auto tokens = lexer.tokenize();
    dai::Parser parser(std::move(tokens), key);
    dai::Program program = parser.parseProgram();
    absolutizeLibraryPaths(program, fs::absolute(path).parent_path());
    // Imports are resolved relative to the file itself, so a relative command
    // line path must still walk up from the file's real directory.
    loadImports(program, fs::absolute(path).parent_path(), loaded);
    return program;
}

// "PROGRAM parameters" ("#import "Mod"()(PARAM = ...)") are the main
// program's decision. A root file that declares no "main" is a module, so it
// may not set them.
void checkRootProgramParameters(const dai::Program& program) {
    bool hasMain = false;
    for (auto& proc : program.procs) {
        if (proc && proc->name == "main" && proc->isGlobal) {
            hasMain = true;
            break;
        }
    }
    if (hasMain) return;
    for (auto& param : program.importParams) {
        if (!param.programWide) continue;
        if (param.file.empty() || g_rootFiles.count(fileKey(param.file)) == 0) continue;
        throw dai::CompileError(param.file, param.loc,
                                "PROGRAM parameters may only be supplied by the main program",
                                "module-program-parameters");
    }
}

dai::Program loadProgram(const fs::path& path) {
    g_programParamValues.clear();
    g_moduleParamChosen.clear();
    g_rootFiles.clear();
    g_moduleInstancePaths.clear();
    g_moduleInstances.clear();
    g_moduleParamBaselines.clear();
    g_fileParamValues.clear();
    g_loadFileFirstScope.clear();
    g_loadFileCopyPaths.clear();
    g_loadCopyPrefixes.clear();
    g_parsedFileScopes.clear();
    dai::resetCompilerDataSegments();
    g_activeModuleSet = std::make_shared<std::unordered_set<std::string>>();
    dai::Program program = loadFileProgram(path, *g_activeModuleSet);
    checkRootProgramParameters(program);
    // Every program sees the host platform ("#if __DAI_HOST_OS == 2" etc.).
    mergeSource(program, kHostPlatformSource, "<platform>");
    return program;
}

// Loads every build file of a workspace into one program, the way Jai compiles
// all of a workspace's build files together.
dai::Program loadPrograms(const std::vector<fs::path>& roots) {
    g_programParamValues.clear();
    g_moduleParamChosen.clear();
    g_rootFiles.clear();
    g_moduleInstancePaths.clear();
    g_moduleInstances.clear();
    g_moduleParamBaselines.clear();
    g_fileParamValues.clear();
    g_loadFileFirstScope.clear();
    g_loadFileCopyPaths.clear();
    g_loadCopyPrefixes.clear();
    g_parsedFileScopes.clear();
    g_activeModuleSet = std::make_shared<std::unordered_set<std::string>>();
    dai::Program program;
    for (const fs::path& root : roots) {
        mergeProgram(program, loadFileProgram(root, *g_activeModuleSet));
    }
    checkRootProgramParameters(program);
    mergeSource(program, kHostPlatformSource, "<platform>");
    return program;
}

// Parses one "#load" file and everything it imports. Sema calls this after the
// top-level "#if" branches are resolved, so platform-specific files that no
// branch selected are never parsed.
dai::Program parseLoadFile(const std::string& path, const dai::SourceLoc& loc,
                           const std::string& loaderFile,
                           std::unordered_set<std::string>& loaded) {
    // "#load" paths are joined textually and may keep ".." segments; every
    // declaration in the file must still be tagged with the normalized path the
    // importer uses, or per-file symbol lookup misses it.
    std::string key = fs::absolute(path).lexically_normal().string();
    // A file loaded from another module is a copy scoped to that module.
    std::string scope;
    {
        auto known = g_parsedFileScopes.find(fileKey(loaderFile));
        if (known != g_parsedFileScopes.end()) scope = known->second;
        else scope = moduleScopeOfFile(loaderFile);
    }
    key = pathForLoadCopy(key, scope);
    if (!loaded.insert(fileKey(key)).second) return {};
    std::string source = readFile(key);
    if (source.empty()) {
        std::error_code ec;
        std::string mapped;
        if (!fs::exists(key, ec) &&
            !(mapModuleInstancePath(key, mapped) && fs::exists(mapped, ec))) {
            throw dai::CompileError(loc, "cannot open '#load' file '" + path + "'");
        }
    }
    emitFileMessage(key);
    dai::setDiagnosticFile(key);
    // Files this one "#load"s belong to this module and keep its scope.
    g_parsedFileScopes[fileKey(key)] = scope;
    // A module parameter declared in this file takes the value the loading
    // module was configured with ("#load"ing flat-pool.jai from Flat_Pool).
    std::map<std::string, int64_t> values;
    if (auto known = g_fileParamValues.find(fileKey(loaderFile));
        known != g_fileParamValues.end()) {
        values = known->second;
    }
    dai::Lexer lexer(source, key);
    dai::Parser parser(lexer.tokenize(), key);
    for (auto& entry : values) parser.defineConstant(entry.first, entry.second);
    dai::Program loaded_file = parser.parseProgram();
    applyModuleParamValues(loaded_file, values);
    // Files this one "#load"s belong to the same module and keep the values.
    if (!values.empty()) g_fileParamValues[fileKey(key)] = values;
    fs::path dir = fs::absolute(fs::path(key)).parent_path();
    absolutizeLibraryPaths(loaded_file, dir);
    loadImports(loaded_file, dir, loaded);
    return loaded_file;
}

// Installs the "#load" resolver on a semantic pass. The module set is captured
// so a nested compile started from this program cannot replace it.
void attachLoadSupport(dai::Sema& sema) {
    auto loaded = g_activeModuleSet;
    if (!loaded) {
        loaded = std::make_shared<std::unordered_set<std::string>>();
        g_activeModuleSet = loaded;
    }
    sema.loadFile = [loaded](const std::string& path, const dai::SourceLoc& loc,
                             const std::string& loaderFile) {
        return parseLoadFile(path, loc, loaderFile, *loaded);
    };
    // Imports inside a chosen top-level "#if" branch are resolved here, once the
    // branch is known to be selected.
    sema.importModule = [loaded](dai::Program& target, const std::string& name) {
        fs::path dir = target.file.empty() ? fs::current_path()
                                           : fs::absolute(target.file).parent_path();
        registerModuleAliases(target, dir);
        importModule(target, name, dir, *loaded);
        // An alias in the branch may name a differently configured copy of the
        // module just imported, exactly like a top-level import would.
        instantiateModuleAliases(target, dir, *loaded);
    };
}

// Locates a bootstrap module shipped with the compiler. Every program gets
// "prelude" and "Runtime_Support" merged, the way Jai preloads them.
fs::path preloadModulePath(const char* moduleName = "prelude") {
    static const fs::path exeDir = executableDir();
    std::vector<fs::path> bases = {exeDir / "modules", exeDir.parent_path() / "modules"};
    for (auto& extra : g_importDirs) bases.push_back(extra);
    for (auto& base : bases) {
        for (const char* suffix : {"module.jai", "module.dai"}) {
            fs::path candidate = base / moduleName / suffix;
            std::error_code ec;
            if (fs::exists(candidate, ec)) return candidate;
        }
    }
    return {};
}

// Merges the preload into the program. It is merged last so that its
// declarations win over same-named stubs from the imported modules.
void mergePreloadModule(dai::Program& program, const char* moduleName);

// Sets one "#module_parameters" value of a module the compiler loads itself.
// The top-level "#if" guards of a module are resolved by the semantic pass, so
// replacing the default initializer here selects the branches the compiler
// wants (for Runtime_Support: the system entry point and the initialization).
void setModuleParam(dai::Program& program, const char* name, bool value) {
    for (auto& constant : program.constants) {
        if (constant->name != name || !constant->isModuleParam) continue;
        auto literal = std::make_unique<dai::BoolLitExpr>();
        literal->loc = constant->loc;
        literal->value = value;
        constant->init = std::move(literal);
        return;
    }
}

void mergePreload(dai::Program& program) {
    // "prelude" declares the bootstrap types; "Runtime_Support" adds the
    // context and entry point built on top of them. Both are compiler-load
    // modules in Jai, so both are always present.
    for (const char* moduleName : {"prelude", "Runtime_Support"}) {
        mergePreloadModule(program, moduleName);
    }
}

void mergePreloadModule(dai::Program& program, const char* moduleName) {
    fs::path found = preloadModulePath(moduleName);
    if (found.empty()) {
        if (std::string(moduleName) == "prelude") {
            throw dai::CompileError(dai::SourceLoc{}, "cannot find module 'prelude'");
        }
        return;
    }
    std::string key = fs::absolute(found).lexically_normal().string();
    // Checking the preload itself must not merge a second copy of it.
    if (!program.file.empty()) {
        std::error_code ec;
        if (fs::absolute(program.file, ec).lexically_normal().string() == key && !ec) return;
    }
    std::string source = readFile(key);
    if (source.empty()) {
        throw dai::CompileError(dai::SourceLoc{}, "cannot read '" + key + "'");
    }
    dai::Lexer lexer(source, key);
    auto tokens = lexer.tokenize();
    dai::Parser parser(std::move(tokens), key);
    dai::Program preload = parser.parseProgram();
    if (!g_activeModuleSet) g_activeModuleSet = std::make_shared<std::unordered_set<std::string>>();
    std::unordered_set<std::string>& loaded = *g_activeModuleSet;
    loaded.insert(key);
    loadImports(preload, found.parent_path(), loaded);
    // The executable entry and its runtime initialization come from the module
    // itself: "runtime_entry" (exported as "main") calls "program_entry" after
    // "__jai_runtime_init" installed the program context.
    if (std::string(moduleName) == "Runtime_Support") {
        setModuleParam(preload, "DEFINE_SYSTEM_ENTRY_POINT", true);
        setModuleParam(preload, "DEFINE_INITIALIZATION", true);
        setModuleParam(preload, "ENABLE_BACKTRACE_ON_CRASH", false);
    }
    // The preload wins over same-named declarations in the imported modules.
    mergeProgram(program, std::move(preload), true, /*loadsFirst=*/true);
}

// Name of the runtime object linked into user executables. It is built beside
// dai.exe by build.bat / build.sh.
#ifdef _WIN32
constexpr const char* kRuntimeObjectName = "runtime.obj";
constexpr const char* kObjectExtension = ".obj";
constexpr const char* kExecutableExtension = ".exe";
constexpr const char* kAssemblyExtension = ".asm";
#else
constexpr const char* kRuntimeObjectName = "runtime.o";
constexpr const char* kObjectExtension = ".o";
constexpr const char* kExecutableExtension = "";
constexpr const char* kAssemblyExtension = ".s";
#endif

// Directory holding the running dai executable, used to locate its runtime
// object and the modules shipped next to it.
fs::path executableDir() {
#ifdef _WIN32
    char buffer[MAX_PATH];
    DWORD length = GetModuleFileNameA(nullptr, buffer, MAX_PATH);
    if (length > 0) return fs::path(std::string(buffer, length)).parent_path();
#else
    // Linux exposes the real executable path through /proc; argv[0] may be a
    // relative name or a shell path.
    char buffer[4096];
    ssize_t length = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
    if (length > 0) {
        buffer[length] = '\0';
        return fs::path(std::string(buffer, static_cast<size_t>(length))).parent_path();
    }
#endif
    return fs::current_path();
}

// The runtime support symbols (__dai_print_i64 and friends) are compiled into
// the runtime object next to dai; user executables link against that object.
fs::path runtimeObjectPath() {
    fs::path beside = executableDir() / kRuntimeObjectName;
    std::error_code ec;
    if (fs::exists(beside, ec)) return beside;
    fs::path local = fs::current_path() / "build" / kRuntimeObjectName;
    if (fs::exists(local, ec)) return local;
    return {};
}

// A "#library,no_dll" archive is usually built against the dynamic CRT
// ("/MD"), so linking it needs a runtime object compiled the same way. The
// regular runtime object uses the static CRT.
fs::path runtimeDynamicCrtObjectPath() {
#ifdef _WIN32
    fs::path beside = executableDir() / "runtime_md.obj";
    std::error_code ec;
    if (fs::exists(beside, ec)) return beside;
    fs::path local = fs::current_path() / "build" / "runtime_md.obj";
    if (fs::exists(local, ec)) return local;
#endif
    return {};
}

#ifdef _WIN32
std::string captureCommand(const std::string& command) {
    std::string result;
    FILE* pipe = _popen(command.c_str(), "r");
    if (!pipe) return result;
    char buffer[512];
    while (std::fgets(buffer, sizeof(buffer), pipe)) result += buffer;
    _pclose(pipe);
    while (!result.empty() &&
           (result.back() == '\n' || result.back() == '\r' || result.back() == ' ')) {
        result.pop_back();
    }
    return result;
}

std::string readRegistryString(HKEY root, const char* subKey, const char* value) {
    char buffer[MAX_PATH * 2];
    DWORD size = sizeof(buffer);
    if (RegGetValueA(root, subKey, value, RRF_RT_REG_SZ, nullptr, buffer, &size) ==
        ERROR_SUCCESS) {
        return std::string(buffer);
    }
    return {};
}

// Returns the lexicographically greatest subdirectory, which for the MSVC and
// Windows SDK layouts is also the newest version.
fs::path newestSubdirectory(const fs::path& root) {
    std::error_code ec;
    fs::path best;
    std::string bestName;
    if (!fs::exists(root, ec)) return best;
    for (const auto& entry : fs::directory_iterator(root, ec)) {
        if (!entry.is_directory(ec)) continue;
        std::string name = entry.path().filename().string();
        if (best.empty() || name > bestName) {
            best = entry.path();
            bestName = name;
        }
    }
    return best;
}

// lld-link is bundled next to dai.exe, mirroring how Odin ships its own linker.
fs::path findLldLink() {
    std::error_code ec;
    fs::path beside = executableDir() / "lld-link.exe";
    if (fs::exists(beside, ec)) return beside;
    if (const char* env = std::getenv("DAI_LLD_PATH")) {
        fs::path configured(env);
        if (fs::exists(configured, ec)) return configured;
    }
    char found[MAX_PATH];
    if (SearchPathA(nullptr, "lld-link.exe", nullptr, MAX_PATH, found, nullptr)) {
        return fs::path(found);
    }
    return {};
}

// The CRT archives and the system import libraries shipped with the compiler:
// "build/libs/win64" beside the executable first, then "libs/win64" in the
// directory above it. Linking then needs neither Visual Studio nor the Windows
// SDK installed; when neither directory exists dai falls back to an installed
// toolchain.
fs::path findVendoredLibDir() {
    std::error_code ec;
    fs::path exeDir = executableDir();
    if (exeDir.empty()) return {};
    for (const fs::path& candidate :
         {exeDir / "libs" / "win64", exeDir.parent_path() / "libs" / "win64"}) {
        if (fs::is_regular_file(candidate / "libcmt.lib", ec) &&
            fs::is_regular_file(candidate / "libucrt.lib", ec) &&
            fs::is_regular_file(candidate / "kernel32.lib", ec)) {
            return candidate;
        }
    }
    return {};
}

fs::path findMsvcLibDir() {
    std::error_code ec;
    const char* programFilesX86 = std::getenv("ProgramFiles(x86)");
    std::string root = programFilesX86 ? programFilesX86 : "C:\\Program Files (x86)";
    fs::path vswhere = fs::path(root) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe";
    if (!fs::exists(vswhere, ec)) return {};

    std::string install =
        captureCommand("\"" + vswhere.string() + "\" -latest -property installationPath");
    if (install.empty()) return {};

    fs::path tools = newestSubdirectory(fs::path(install) / "VC" / "Tools" / "MSVC");
    if (tools.empty()) return {};
    fs::path libs = tools / "lib" / "x64";
    if (!fs::exists(libs, ec)) return {};
    return libs;
}

// Locates the Windows SDK's UCRT and UM import libraries (ucrt.lib,
// kernel32.lib, ...) for x64.
std::vector<fs::path> findSdkLibDirs() {
    std::vector<fs::path> dirs;
    std::string kits =
        readRegistryString(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots",
                           "KitsRoot10");
    if (kits.empty()) return dirs;

    fs::path version = newestSubdirectory(fs::path(kits) / "Lib");
    if (version.empty()) return dirs;
    std::error_code ec;
    for (const char* part : {"ucrt", "um"}) {
        fs::path libs = version / part / "x64";
        if (fs::exists(libs, ec)) dirs.push_back(libs);
    }
    return dirs;
}
#endif // _WIN32

// Runs "commandLine" and returns its exit code. When "output" is non-null the
// child's stdout and stderr are captured into it instead of being discarded.
int runProcess(const std::string& commandLine, std::string* output = nullptr,
               bool inheritConsole = false) {
#ifdef _WIN32
    std::vector<char> mutableCommand(commandLine.begin(), commandLine.end());
    mutableCommand.push_back('\0');
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, TRUE};
    HANDLE readEnd = nullptr;
    HANDLE writeEnd = nullptr;
    bool capture = output != nullptr;
    if (capture) {
        if (!CreatePipe(&readEnd, &writeEnd, &attributes, 0)) return -1;
        // Only the write end may be inherited by the child.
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
    // CREATE_NO_WINDOW would leave a console program without usable standard
    // handles, so programs launched for the user keep their parent console.
    DWORD flags = (capture || !inheritConsole) ? CREATE_NO_WINDOW : 0;
    BOOL started = CreateProcessA(nullptr, mutableCommand.data(), nullptr, nullptr,
                                  capture ? TRUE : FALSE, flags, nullptr, nullptr,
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
    if (!output) return std::system(commandLine.c_str());
    FILE* pipe = popen((commandLine + " 2>&1").c_str(), "r");
    if (!pipe) return -1;
    char buffer[4096];
    size_t count = 0;
    while ((count = fread(buffer, 1, sizeof(buffer), pipe)) > 0) output->append(buffer, count);
    return pclose(pipe);
#endif
}

// Directories holding prebuilt native libraries: the "libs" folder beside
// dai.exe and the one in its parent directory.
std::vector<fs::path> nativeLibDirs() {
    std::vector<fs::path> dirs;
    fs::path exeDir = executableDir();
    if (!exeDir.empty()) {
        for (const fs::path& candidate : {exeDir / "libs", exeDir.parent_path() / "libs"}) {
            std::error_code ec;
            if (!fs::is_directory(candidate, ec)) continue;
            if (std::find(dirs.begin(), dirs.end(), candidate) == dirs.end()) {
                dirs.push_back(candidate);
            }
        }
    }
    return dirs;
}

// A DLL import library carries "__IMPORT_DESCRIPTOR_<dll>" records; a static
// archive does not. Prebuilt import libraries are small, so only the start of
// the file is scanned.
bool isImportLibrary(const fs::path& file) {
    const std::string marker = "__IMPORT_DESCRIPTOR_";
    const std::uintmax_t scanLimit = 4u << 20;
    std::ifstream in(file, std::ios::binary);
    if (!in) return false;
    std::string buffer(1 << 20, '\0');
    std::string carry;
    std::uintmax_t read = 0;
    while (in && read < scanLimit) {
        in.read(&buffer[0], static_cast<std::streamsize>(buffer.size()));
        std::streamsize got = in.gcount();
        if (got <= 0) break;
        read += static_cast<std::uintmax_t>(got);
        std::string data = carry;
        data.append(buffer.data(), static_cast<size_t>(got));
        if (data.find(marker) != std::string::npos) return true;
        carry = data.size() >= marker.size() ? data.substr(data.size() - (marker.size() - 1))
                                             : data;
    }
    return false;
}

// Resolves `names` (in priority order) across the native library directories.
// Like `jai`, a static archive wins over a DLL import library, so a vendored
// import library can never shadow a static build of the same name.
fs::path findNativeLibrary(const std::vector<fs::path>& dirs,
                           const std::vector<std::string>& names) {
    std::error_code ec;
    fs::path importLibrary;
    for (const std::string& name : names) {
        for (const fs::path& dir : dirs) {
            fs::path archive = dir / name;
            if (!fs::is_regular_file(archive, ec)) continue;
            if (!isImportLibrary(archive)) return archive;
            if (importLibrary.empty()) importLibrary = archive;
        }
    }
    return importLibrary;
}

// Links an emitted object with the Dai runtime into a console executable.
// On Windows this uses the bundled lld-link, without requiring a Visual Studio
// command prompt. On POSIX it invokes the system C compiler.
// "libraries" are the "#foreign" libraries the program uses: DLL paths become
// their import libraries, and plain names ("user32") become "user32.lib".
int linkExecutable(const std::vector<fs::path>& objects, const fs::path& output,
                   const std::vector<std::string>& libraries = {},
                   bool dynamicCrt = false) {
#ifdef _WIN32
    // A "#foreign" procedure from the dynamic CRT ("ucrt", "msvcrt") must be
    // linked against runtime_md.obj: mixing those import libraries with the
    // static CRT in runtime.obj produces duplicate UCRT symbols.
    for (const std::string& library : libraries) {
        std::string stem = fs::path(library).stem().string();
        if (stem == "ucrt" || stem == "msvcrt" || stem == "vcruntime") {
            dynamicCrt = true;
            break;
        }
    }
    fs::path runtime = dynamicCrt ? runtimeDynamicCrtObjectPath() : runtimeObjectPath();
    if (runtime.empty()) {
        if (dynamicCrt) {
            std::cerr << "dai: cannot find runtime_md.obj next to dai.exe; rebuild the "
                         "compiler to link static libraries\n";
        } else {
            std::cerr << "dai: cannot find runtime.obj next to dai.exe\n";
        }
        return 1;
    }

    fs::path lld = findLldLink();
    if (lld.empty()) {
        std::cerr << "dai: cannot find lld-link.exe (it should sit next to dai.exe)\n";
        return 1;
    }

    fs::path msvcLibs = findVendoredLibDir();
    std::vector<fs::path> sdkLibs;
    if (msvcLibs.empty()) {
        // Nothing shipped with the compiler: fall back to an installed Visual
        // Studio and Windows SDK.
        msvcLibs = findMsvcLibDir();
        if (msvcLibs.empty()) {
            std::cerr << "dai: cannot locate the MSVC libraries; install the Visual Studio "
                         "C++ build tools\n";
            return 1;
        }
        sdkLibs = findSdkLibDirs();
        if (sdkLibs.empty()) {
            std::cerr << "dai: cannot locate the Windows SDK import libraries\n";
            return 1;
        }
    }

    std::string command = "\"" + lld.string() + "\"" +
                          " /nologo /incremental:no /opt:ref /subsystem:console" +
                          " /entry:mainCRTStartup" +
                          " /out:\"" + output.string() + "\"";
    for (const fs::path& object : objects) {
        command += " \"" + object.string() + "\"";
    }
    command += " \"" + runtime.string() + "\" /libpath:\"" + msvcLibs.string() + "\"";
    for (const fs::path& dir : sdkLibs) {
        command += " /libpath:\"" + dir.string() + "\"";
    }
    // With the static CRT, printf and the other UCRT functions live in
    // libucrt.lib, which is not on the default list of every object file.
    if (!dynamicCrt) command += " /defaultlib:libucrt.lib";
    // The printf/scanf family is defined in legacy_stdio_definitions.lib, which
    // the MSVC headers ask for through a pragma; generated objects carry none.
    command += " legacy_stdio_definitions.lib";
    // The CRT has to resolve before the "#foreign" libraries. A prebuilt
    // import library can advertise CRT symbols as well (a DLL linked against
    // the CRT without exporting it), and pulling those in would make the
    // executable import e.g. "fclose" from that DLL, which fails at load time
    // with "the procedure entry point ... could not be located".
    // A static third-party archive built with the static CRT asks for
    // MSVCRT.lib too, which duplicates "__report_gsfailure" against
    // vcruntime.lib. The two definitions are equivalent, so let the first one
    // win instead of dropping the default CRT (and with it mainCRTStartup).
    if (dynamicCrt) command += " ucrt.lib vcruntime.lib /force:multiple";
    // Prebuilt third-party libraries live in JAIC_NATIVE_LIBS, not in the
    // module tree: add those directories to the linker's search path.
    std::vector<fs::path> nativeDirs = nativeLibDirs();
    for (const fs::path& dir : nativeDirs) {
        command += " /libpath:\"" + dir.string() + "\"";
    }
    for (const std::string& library : libraries) {
        std::error_code ec;
        std::string input = library;
        // "libc", "c" and "m" name the C runtime on POSIX. On Windows the
        // runtime object already links the static CRT (libcmt/libucrt), so
        // there is no "libc.lib" to add.
        {
            std::string stem = fs::path(input).stem().string();
            if (stem == "libc" || stem == "c" || stem == "m") continue;
            // Already linked ahead of the "#foreign" libraries above.
            if (dynamicCrt && (stem == "ucrt" || stem == "msvcrt" || stem == "vcruntime")) {
                continue;
            }
        }
        if (input.size() > 4 && input.compare(input.size() - 4, 4, ".dll") == 0) {
            input.resize(input.size() - 4);
        }
        if (!fs::path(input).has_extension()) input += ".lib";
        if (fs::path(input).is_absolute()) {
            if (fs::exists(input, ec)) {
                command += " \"" + input + "\"";
                continue;
            }
            // "#library "crash-native/..." names a library by path, but the
            // compiled one ships in JAIC_NATIVE_LIBS.
            std::string stem = fs::path(input).stem().string();
            std::vector<std::string> names = {stem + ".lib"};
            // Jai names a Windows library without the POSIX "lib" prefix.
            if (stem.rfind("lib", 0) == 0 && stem.size() > 3) {
                names.push_back(stem.substr(3) + ".lib");
            }
            fs::path archive = findNativeLibrary(nativeDirs, names);
            if (archive.empty()) continue;
            command += " \"" + archive.string() + "\"";
        } else if (input != library) {
            // A library from a native-libs directory: use its resolved path, and
            // accept the Jai spelling without the POSIX "lib" prefix
            // ("libwgpu_native" -> wgpu_native.lib).
            std::string stem = fs::path(input).stem().string();
            std::vector<std::string> names = {input};
            if (stem.rfind("lib", 0) == 0 && stem.size() > 3) {
                names.push_back(stem.substr(3) + ".lib");
            }
            fs::path archive = findNativeLibrary(nativeDirs, names);
            // Otherwise a bare system library name ("user32.lib").
            if (archive.empty()) {
                command += " " + input;
            } else {
                command += " \"" + archive.string() + "\"";
            }
        }
    }
#else
    fs::path runtime = runtimeObjectPath();
    if (runtime.empty()) {
        std::cerr << "dai: cannot find runtime.o next to dai; run build.sh to build it\n";
        return 1;
    }

    const char* configured = std::getenv("CC");
    std::string compiler = (configured && *configured) ? configured : "cc";
    std::string command = compiler + " -o \"" + output.string() + "\"";
    for (const fs::path& object : objects) {
        command += " \"" + object.string() + "\"";
    }
    command += " \"" + runtime.string() + "\" -lm -ldl -lpthread";
    // Prebuilt third-party libraries live in JAIC_NATIVE_LIBS.
    std::vector<fs::path> nativeDirs = nativeLibDirs();
    for (const fs::path& dir : nativeDirs) {
        command += " -L\"" + dir.string() + "\"";
    }
    for (const std::string& library : libraries) {
        std::error_code ec;
        std::string input = library;
        if (input.find('/') != std::string::npos) {
            // An explicit library path (already made absolute by the loader).
            // "#library,no_dll" paths omit the extension; static archives are ".a".
            if (!fs::exists(input, ec) && !fs::path(input).has_extension() &&
                fs::exists(input + ".a", ec)) {
                input += ".a";
            }
            if (!fs::exists(input, ec)) {
                // A library named by a module-relative path may be shipped
                // prebuilt in JAIC_NATIVE_LIBS instead.
                std::string stem = fs::path(input).stem().string();
                bool found = false;
                for (const fs::path& dir : nativeDirs) {
                    for (const std::string name :
                         {stem + ".a", "lib" + stem + ".a", stem + ".so"}) {
                        fs::path archive = dir / name;
                        if (fs::exists(archive, ec)) {
                            command += " \"" + archive.string() + "\"";
                            found = true;
                            break;
                        }
                    }
                    if (found) break;
                }
                if (!found) continue;
            } else {
                command += " \"" + input + "\"";
            }
            continue;
        }
        if (input.size() > 3 && input.compare(input.size() - 3, 3, ".so") == 0) {
            if (fs::exists(input, ec)) {
                command += " \"" + input + "\"";
                continue;
            }
            input.resize(input.size() - 3);
        }
        // "libfoo" and "foo.so" both become "-lfoo".
        if (input.compare(0, 3, "lib") == 0 && input.size() > 3) input = input.substr(3);
        command += " -l" + input;
    }
#endif

    std::string linkerOutput;
    int status = runProcess(command, &linkerOutput);
    if (status != 0) {
        if (!linkerOutput.empty()) {
            std::cerr << linkerOutput;
            if (linkerOutput.back() != '\n') std::cerr << '\n';
        }
        std::cerr << "dai: linking failed\n";
        return 1;
    }
    return 0;
}

// Libraries marked "#library,link_always" (or "#system_library,link_always")
// join every link, even when no "#foreign" procedure names them.
std::vector<std::string> linkAlwaysLibraries(const dai::Program& program) {
    std::vector<std::string> libraries;
    for (const auto& constant : program.constants) {
        auto* literal = dynamic_cast<dai::StringLitExpr*>(constant->init.get());
        if (!literal || !literal->linkAlways) continue;
        if (std::find(libraries.begin(), libraries.end(), literal->value) == libraries.end()) {
            libraries.push_back(literal->value);
        }
    }
    return libraries;
}

std::vector<std::string> linkLibraries(const dai::Program& program,
                                       const dai::Codegen& codegen) {
    std::vector<std::string> libraries = codegen.foreignLibraries();
    for (const std::string& library : linkAlwaysLibraries(program)) {
        if (std::find(libraries.begin(), libraries.end(), library) == libraries.end()) {
            libraries.push_back(library);
        }
    }
    return libraries;
}

// Compiles a single target file and links its executable into "outDir",
// keeping intermediate files in "intermediateDir".
int compileTarget(const fs::path& source, const fs::path& outDir,
                  const fs::path& intermediateDir, const std::string& outputName) {
    try {
        dai::Program program = loadProgram(source);
        mergePreload(program);

        dai::TypeContext types;
        dai::Sema sema(program, types);
        attachLoadSupport(sema);
        sema.analyze();

        dai::Codegen codegen(program, types);
        codegen.generateForExecutable();

        std::error_code ec;
        fs::create_directories(outDir, ec);
        fs::create_directories(intermediateDir, ec);
        fs::path object = (intermediateDir / (outputName + kObjectExtension)).lexically_normal();
        fs::path output = (outDir / (outputName + kExecutableExtension)).lexically_normal();

        codegen.emitObjectFile(object.string());
        // The target's "#foreign_library" declarations become linker inputs.
        if (linkExecutable({object}, output, linkLibraries(program, codegen),
                           dai::Codegen::needsStaticLink(program)) != 0) {
            return 1;
        }

        std::cout << "built " << outputName << " -> " << output.string() << "\n";
        return 0;
    } catch (const dai::CompileError& e) {
        std::cerr << dai::formatError(source.string(), e) << "\n";
        return 1;
    }
}

// Compiles one target registered by a build script and links its executable.
int buildJob(const fs::path& scriptDir, const dai::BuildJob& job) {
    fs::path source = fs::path(job.file);
    if (source.is_relative()) source = scriptDir / source;
    source = fs::absolute(source).lexically_normal();
    return compileTarget(source, scriptDir / "build", scriptDir / ".build", job.name);
}

// State backing the Jai "Compiler" workspace API used by build scripts.
struct CompilerWorkspaceState {
    std::string name;
    std::string outputName;
    std::string outputPath;
    std::string intermediatePath;
    std::string entryPoint;
    // Compiler.Output_Type; Jai's default is an executable.
    int64_t outputType = kOutputExecutable;
    // 0..3, mirroring Jai's optimization level (.NONE .. .AGGRESSIVE).
    int64_t optimizeLevel = 0;
    int64_t runtimeChecksLevel = -1;
    bool intercepting = false;
    std::vector<std::string> importPaths;
    // "remap_import" entries: import "from" as "to".
    std::vector<std::pair<std::string, std::string>> importRemaps;
    std::deque<std::string> pendingFiles;
    std::deque<std::string> pendingStrings;
    std::deque<CompilerMessage> messages;
};

std::unordered_map<int64_t, std::unique_ptr<CompilerWorkspaceState>> g_compilerWorkspaces;
std::vector<int64_t> g_workspaceOrder; // creation order, for deterministic message delivery
int64_t g_nextCompilerWorkspace = 1;
int64_t g_lastCompilerWorkspace = 0;

CompilerWorkspaceState* findWorkspace(int64_t id) {
    auto found = g_compilerWorkspaces.find(id);
    return found == g_compilerWorkspaces.end() ? nullptr : found->second.get();
}

// Compiles every queued build file of one workspace as a single program,
// following the workspace's target build options, and queues the messages its
// build script observes through compiler_wait_for_message.
void compileWorkspace(CompilerWorkspaceState& state, int64_t id) {
    // Where the target and its intermediate files go.
    fs::path outDir = state.outputPath.empty() ? fs::current_path() / "build"
                                               : fs::path(state.outputPath);
    if (outDir.is_relative()) outDir = fs::current_path() / outDir;
    outDir = outDir.lexically_normal();
    // Intermediate files (objects, IR, assembly) default to ".build".
    fs::path intermediateDir = state.intermediatePath.empty()
                                   ? fs::current_path() / ".build"
                                   : fs::path(state.intermediatePath);
    if (intermediateDir.is_relative()) intermediateDir = fs::current_path() / intermediateDir;
    intermediateDir = intermediateDir.lexically_normal();
    std::error_code mkdirError;
    fs::create_directories(outDir, mkdirError);
    fs::create_directories(intermediateDir, mkdirError);

    std::vector<fs::path> roots;
    for (const std::string& file : state.pendingFiles) {
        fs::path path(file);
        if (path.is_relative()) path = fs::current_path() / path;
        roots.push_back(path.lexically_normal());
    }
    state.pendingFiles.clear();

    // "add_build_string" text becomes generated source files next to the other
    // intermediate files, mirroring Jai's "write_added_strings" behaviour.
    size_t addedIndex = 0;
    for (const std::string& source : state.pendingStrings) {
        fs::path generated = intermediateDir /
                             ("added_string_" + std::to_string(id) + "_" +
                              std::to_string(addedIndex++) + ".jai");
        std::ofstream out(generated, std::ios::binary);
        out << source;
        out.close();
        roots.push_back(generated.lexically_normal());
    }
    state.pendingStrings.clear();

    std::deque<CompilerMessage>* savedSink = g_messageSink;
    const int64_t savedWorkspace = g_messageSinkWorkspace;
    g_messageSink = &state.messages;
    g_messageSinkWorkspace = id;

    int64_t errorCode = kErrorNone;
    std::string outputName = state.outputName;
    if (outputName.empty() && !roots.empty()) outputName = roots.front().stem().string();

    // The workspace's import_path entries are searched like "-I" directories.
    const size_t importBase = g_importDirs.size();
    for (const std::string& dir : state.importPaths) g_importDirs.emplace_back(dir);
    // "remap_import" only affects this workspace's build.
    std::vector<std::pair<std::string, std::string>> savedRemaps = g_importRemaps;
    g_importRemaps = state.importRemaps;

    try {
        emitPhaseMessage(kPhaseParse);
        dai::Program program = loadPrograms(roots);
        mergePreload(program);

        emitPhaseMessage(kPhaseTypecheckAllWeCan);
        dai::TypeContext types;
        dai::Sema sema(program, types);
        attachLoadSupport(sema);
        sema.analyze();
        emitPhaseMessage(kPhaseTypecheckedAllWeCan);

        if (state.outputType != kOutputNoOutput && !roots.empty()) {
            dai::Codegen codegen(program, types);
            emitPhaseMessage(kPhaseCodeGen);
            codegen.setOptimizationLevel(state.optimizeLevel);
            codegen.generateForExecutable(state.entryPoint.empty() ? "main" : state.entryPoint);

            if (state.outputType == kOutputExecutable) {
                fs::path executable = (outDir / (outputName + kExecutableExtension))
                                          .lexically_normal();
                fs::path object = (intermediateDir / (outputName + kObjectExtension))
                                      .lexically_normal();
                emitPhaseMessage(kPhaseWriteExecutable, executable.string());
                codegen.emitObjectFile(object.string());
                // The target's "#foreign_library" declarations become linker inputs.
                int linkerCode = linkExecutable({object}, executable,
                                                linkLibraries(program, codegen),
                                                dai::Codegen::needsStaticLink(program));
                emitPhaseMessage(kPhasePostWriteExecutable, executable.string(),
                                 linkerCode != 0 ? 1 : 0, linkerCode);
                if (linkerCode != 0) errorCode = kErrorCompile;
            } else if (state.outputType == kOutputObjectFile) {
                fs::path object = (intermediateDir / (outputName + kObjectExtension))
                                      .lexically_normal();
                emitPhaseMessage(kPhaseWriteExecutable, object.string());
                codegen.emitObjectFile(object.string());
                emitPhaseMessage(kPhasePostWriteExecutable, object.string());
            } else if (state.outputType == kOutputLlvmIr) {
                fs::path irFile = (intermediateDir / (outputName + ".ll")).lexically_normal();
                emitPhaseMessage(kPhaseWriteExecutable, irFile.string());
                std::ofstream out(irFile, std::ios::binary);
                out << codegen.dumpIR();
                emitPhaseMessage(kPhasePostWriteExecutable, irFile.string());
            } else if (state.outputType == kOutputAssembly) {
                fs::path asmFile =
                    (intermediateDir / (outputName + kAssemblyExtension)).lexically_normal();
                emitPhaseMessage(kPhaseWriteExecutable, asmFile.string());
                codegen.emitAssemblyFile(asmFile.string());
                emitPhaseMessage(kPhasePostWriteExecutable, asmFile.string());
            } else {
                throw dai::CompileError(
                    dai::SourceLoc{},
                    "output_type " + std::to_string(state.outputType) +
                        " is not supported by the Dai backend");
            }
        }
    } catch (const dai::CompileError& e) {
        std::string text =
            dai::formatError(roots.empty() ? std::string("<workspace>") : roots.front().string(), e);
        std::cerr << text << "\n";
        emitCompilerMessage(kMsgError, text, 0, kErrorCompile);
        errorCode = kErrorCompile;
    } catch (const std::exception& e) {
        std::string text = std::string("dai: ") + e.what();
        std::cerr << text << "\n";
        emitCompilerMessage(kMsgError, text, 0, kErrorCompile);
        errorCode = kErrorCompile;
    }

    emitCompilerMessage(kMsgComplete, "", 0, errorCode);

    g_importDirs.resize(importBase);
    g_importRemaps = std::move(savedRemaps);
    g_messageSink = savedSink;
    g_messageSinkWorkspace = savedWorkspace;
}

// Optimization cost is uneven across functions, so optimized builds use
// smaller shards; "requested" comes from "-shards" when the user set it.
int defaultShardCount(int requested, int optLevel) {
    if (requested > 0) return requested;
    unsigned cores = std::thread::hardware_concurrency();
    if (cores == 0) cores = 1;
    if (optLevel == 0) return static_cast<int>(std::min(4u, cores));
    return static_cast<int>(std::min(8u, cores * 2));
}

// Runs a build.jai script and then compiles every registered target.
int runBuildScript(const fs::path& path, int optLevel, int requestedShards) {
    dai::Program program = loadProgram(path);
    mergePreload(program);
    mergeSource(program, kBuildApiSource, "<build>");

    // Jai build scripts start with "#run build();". The parser turns that into
    // a global compile-time procedure, which would run through the interpreter
    // as well as the "build" entry below. Keep a single execution: the script
    // is compiled and its "build" procedure is called once. Other top-level
    // "#run" blocks (jacket-style output options) still run.
    auto isBuildRun = [](const dai::ProcDecl& proc) {
        auto* block = dynamic_cast<dai::BlockStmt*>(proc.body.get());
        if (!block || block->stmts.size() != 1) return false;
        auto* stmt = dynamic_cast<dai::ExprStmt*>(block->stmts[0].get());
        if (!stmt) return false;
        auto* call = dynamic_cast<dai::CallExpr*>(stmt->expr.get());
        if (!call || !call->args.empty()) return false;
        auto* ident = dynamic_cast<dai::IdentExpr*>(call->callee.get());
        return ident && ident->name == "build";
    };
    program.procs.erase(
        std::remove_if(program.procs.begin(), program.procs.end(),
                       [&](const std::unique_ptr<dai::ProcDecl>& proc) {
                           return proc->isCompileTime && proc->isGlobal &&
                                  proc->name.rfind("__run_", 0) == 0 && isBuildRun(*proc);
                       }),
        program.procs.end());

    dai::TypeContext types;
    dai::Sema sema(program, types);
        attachLoadSupport(sema);
    sema.analyze();

    dai::Codegen codegen(program, types);
    codegen.generate("build");
    codegen.run();

    const auto& jobs = dai::buildJobs();
    if (jobs.empty()) {
        // Scripts that drive the "Compiler" workspace API compile their
        // targets through the shims above, so no add_executable jobs exist.
        if (!dai::scriptBuildRequested()) return 0;
        // A jacket-style "build.jai" only "#loads" the program and sets the
        // output name/path; compile the loaded entry point with those.
        bool hasMain = false;
        for (const auto& proc : program.procs) {
            if (proc && proc->isGlobal && proc->name == "main") {
                hasMain = true;
                break;
            }
        }
        if (!hasMain) return 0;

        fs::path base = path.parent_path();
        if (base.empty()) base = fs::current_path();
        fs::path outDir = dai::scriptOutputPath().empty()
                              ? base
                              : (base / dai::scriptOutputPath()).lexically_normal();
        std::string name = dai::scriptOutputName();
        if (name.empty()) name = base.filename().string();
        std::error_code ec;
        fs::create_directories(outDir, ec);
        fs::path executable = outDir / name;
        if (executable.extension().empty()) executable += kExecutableExtension;

        dai::Codegen appCodegen(program, types);
        appCodegen.setOptimizationLevel(optLevel);
        appCodegen.generateForExecutable();
        std::string object =
            (fs::temp_directory_path() / (name + ".dai" + kObjectExtension)).string();
        std::vector<fs::path> objectPaths;
        for (const std::string& emitted :
             appCodegen.emitObjectFilesSharded(object, defaultShardCount(requestedShards, optLevel))) {
            objectPaths.push_back(emitted);
        }
        int status =
            linkExecutable(objectPaths, executable, linkLibraries(program, appCodegen), true);
        for (const fs::path& emitted : objectPaths) fs::remove(emitted, ec);
        if (status == 0) {
            std::cout << "built " << path.filename().string() << " -> " << executable.string()
                      << "\n";
        }
        return status;
    }

    int status = 0;
    for (const dai::BuildJob& job : jobs) {
        if (buildJob(path.parent_path(), job) != 0) status = 1;
    }
    return status;
}

} // namespace

// Source access for the rest of the compiler: module-instance paths read from
// the real modules tree while keeping their virtual identity.
namespace dai {

std::string readSourceFile(const std::string& path) {
    return readFile(path);
}

bool sourceFileExists(const std::string& path) {
    std::error_code ec;
    std::string key = fs::absolute(path).lexically_normal().string();
    if (fs::exists(key, ec)) return true;
    std::string mapped;
    return mapModuleInstancePath(key, mapped) && fs::exists(mapped, ec);
}

std::string mapVirtualSourcePath(const std::string& path) {
    std::string mapped;
    if (mapModuleInstancePath(path, mapped)) return mapped;
    return path;
}

} // namespace dai

// ---------------------------------------------------------------------------
// Jai "Compiler" workspace API used by build scripts (Compiler/module.jai).
// The Jai side owns the Build_Options value; these shims track the per
// workspace options the driver needs and compile the queued build files.
// ---------------------------------------------------------------------------

extern "C" int64_t __dai_compiler_create_workspace(int64_t count, const char* data) {
    auto state = std::make_unique<CompilerWorkspaceState>();
    if (data && count > 0) state->name.assign(data, static_cast<size_t>(count));
    int64_t id = g_nextCompilerWorkspace++;
    g_compilerWorkspaces[id] = std::move(state);
    g_workspaceOrder.push_back(id);
    g_lastCompilerWorkspace = id;
    return id;
}

extern "C" void __dai_compiler_destroy_workspace(int64_t workspace) {
    g_compilerWorkspaces.erase(workspace);
    auto found = std::find(g_workspaceOrder.begin(), g_workspaceOrder.end(), workspace);
    if (found != g_workspaceOrder.end()) g_workspaceOrder.erase(found);
    if (g_lastCompilerWorkspace == workspace)
        g_lastCompilerWorkspace = g_workspaceOrder.empty() ? 0 : g_workspaceOrder.back();
}

extern "C" void __dai_compiler_begin_intercept(int64_t workspace) {
    if (CompilerWorkspaceState* state = findWorkspace(workspace)) state->intercepting = true;
}

extern "C" void __dai_compiler_end_intercept(int64_t workspace) {
    CompilerWorkspaceState* state = findWorkspace(workspace);
    if (!state) return;
    state->intercepting = false;
    // A script may end the intercept before entering the message loop; start
    // the queued work now so its messages are ready for the first wait call.
    if (!state->pendingFiles.empty() && state->messages.empty()) {
        compileWorkspace(*state, workspace);
    }
}

extern "C" void __dai_compiler_set_output(int64_t workspace, int64_t outputType,
                                          int64_t count, const char* data) {
    if (CompilerWorkspaceState* state = findWorkspace(workspace)) {
        state->outputType = outputType;
        state->outputName =
            (data && count > 0) ? std::string(data, static_cast<size_t>(count)) : "";
    }
}

extern "C" void __dai_compiler_set_paths(int64_t workspace, int64_t outputCount,
                                         const char* outputData, int64_t intermediateCount,
                                         const char* intermediateData) {
    if (CompilerWorkspaceState* state = findWorkspace(workspace)) {
        state->outputPath = (outputData && outputCount > 0)
                                ? std::string(outputData, static_cast<size_t>(outputCount))
                                : "";
        state->intermediatePath =
            (intermediateData && intermediateCount > 0)
                ? std::string(intermediateData, static_cast<size_t>(intermediateCount))
                : "";
    }
}

extern "C" void __dai_compiler_clear_import_paths(int64_t workspace) {
    if (CompilerWorkspaceState* state = findWorkspace(workspace)) state->importPaths.clear();
}

extern "C" void __dai_compiler_remap_import(int64_t workspace, int64_t libraryCount,
                                           const char* libraryData, int64_t fromCount,
                                           const char* fromData, int64_t toCount,
                                           const char* toData) {
    CompilerWorkspaceState* state = findWorkspace(workspace);
    if (!state) return;
    (void)libraryCount;
    (void)libraryData; // "*" matches every library
    if (fromCount <= 0 || toCount <= 0) return;
    state->importRemaps.emplace_back(std::string(fromData, static_cast<size_t>(fromCount)),
                                     std::string(toData, static_cast<size_t>(toCount)));
}

extern "C" void __dai_compiler_add_import_path(int64_t workspace, int64_t count,
                                               const char* data) {
    if (CompilerWorkspaceState* state = findWorkspace(workspace)) {
        if (data && count > 0)
            state->importPaths.emplace_back(data, static_cast<size_t>(count));
    }
}

extern "C" void __dai_compiler_add_build_file(int64_t workspace, int64_t count,
                                              const char* data) {
    if (CompilerWorkspaceState* state = findWorkspace(workspace)) {
        if (data && count > 0)
            state->pendingFiles.emplace_back(data, static_cast<size_t>(count));
    }
}

extern "C" void __dai_compiler_add_build_string(int64_t workspace, int64_t count,
                                                const char* data) {
    if (CompilerWorkspaceState* state = findWorkspace(workspace)) {
        if (data && count > 0)
            state->pendingStrings.emplace_back(data, static_cast<size_t>(count));
    }
}

extern "C" void __dai_compiler_set_entry_point(int64_t workspace, int64_t count,
                                               const char* data) {
    if (CompilerWorkspaceState* state = findWorkspace(workspace)) {
        state->entryPoint =
            (data && count > 0) ? std::string(data, static_cast<size_t>(count)) : "";
    }
}

extern "C" void __dai_compiler_set_optimization(int64_t workspace, int64_t optimize,
                                                int64_t runtimeChecks) {
    if (CompilerWorkspaceState* state = findWorkspace(workspace)) {
        state->optimizeLevel = optimize;
        state->runtimeChecksLevel = runtimeChecks;
    }
}

extern "C" int64_t __dai_compiler_wait_message(int64_t* kind, int64_t* workspace,
                                               int64_t* errorCode, int64_t* phase,
                                               int64_t* extra, const char** text,
                                               int64_t* textCount, const char** text2,
                                               int64_t* text2Count) {
    // Storage for the message currently being handed to the build script. It
    // stays valid until the next call, which matches Jai's message lifetime.
    static CompilerMessage current;

    CompilerWorkspaceState* state = nullptr;
    int64_t active = 0;

    // Already-compiled work is delivered before starting anything new.
    for (int64_t id : g_workspaceOrder) {
        CompilerWorkspaceState* candidate = findWorkspace(id);
        if (candidate && !candidate->messages.empty()) {
            state = candidate;
            active = id;
            break;
        }
    }
    if (!state) {
        // Otherwise start the first workspace that has build files waiting.
        // This also runs while a workspace is intercepted, so the message loop
        // in the build script makes progress.
        for (int64_t id : g_workspaceOrder) {
            CompilerWorkspaceState* candidate = findWorkspace(id);
            if (candidate && !candidate->pendingFiles.empty()) {
                compileWorkspace(*candidate, id);
                state = candidate;
                active = id;
                break;
            }
        }
    }
    if (!state || state->messages.empty()) return 0;

    current = std::move(state->messages.front());
    state->messages.pop_front();
    g_lastCompilerWorkspace = active;

    if (kind) *kind = current.kind;
    if (workspace) *workspace = current.workspace;
    if (errorCode) *errorCode = current.errorCode;
    if (phase) *phase = current.phase;
    if (extra) *extra = current.extra;
    if (text) *text = current.text.c_str();
    if (textCount) *textCount = static_cast<int64_t>(current.text.size());
    if (text2) *text2 = current.text2.c_str();
    if (text2Count) *text2Count = static_cast<int64_t>(current.text2.size());
    return 1;
}

int main(int argc, char** argv) {
    std::vector<std::string> positional;
    bool emitIR = false;
    bool interp = false;
    bool checkOnly = false;
    int optLevel = 0;
    int requestedShards = 0; // 0: automatic (one per core for -O0)
    std::string exeName;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-emit-ir") {
            emitIR = true;
        } else if (arg == "-interp") {
            interp = true;
        } else if (arg == "-check") {
            checkOnly = true;
        } else if (arg == "-exe" && i + 1 < argc) {
            exeName = argv[++i];
        } else if (arg == "-shards" && i + 1 < argc) {
            requestedShards = std::max(1, std::atoi(argv[++i]));
        } else if (arg.size() == 3 && arg[0] == '-' && arg[1] == 'O' &&
                   arg[2] >= '0' && arg[2] <= '3') {
            optLevel = arg[2] - '0';
        } else if (arg == "-I" && i + 1 < argc) {
            g_importDirs.emplace_back(argv[++i]);
        } else if ((arg == "-import_dir" || arg == "-import-dir") && i + 1 < argc) {
            g_importDirs.emplace_back(argv[++i]);
        } else if (arg.compare(0, 12, "-import_dir=") == 0) {
            g_importDirs.emplace_back(arg.substr(12));
        } else if (arg.size() > 2 && arg.compare(0, 2, "-I") == 0) {
            g_importDirs.emplace_back(arg.substr(2));
        } else if (arg == "-h" || arg == "-help") {
            std::cout << "usage: dai <file.jai|file.dai> [-exe <name>] [-interp] [-emit-ir] "
                         "[-check] [-I <dir>] [-O0|-O1|-O2|-O3] [-shards <n>]\n"
                         "       dai build <build.jai|build.dai> [-I <dir>]\n"
                         "       no option builds an executable next to the file; -interp runs it in the JIT\n"
                         "       -exe names the executable, e.g. -exe build/app.exe; a bare name goes\n"
                         "       in the current directory\n"
                         "       -O0 (the default) builds without optimizing\n"
                         "       -shards splits code generation across n threads (default: up to 4 at -O0, 8 when optimizing)\n";
            return 0;
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "dai: unknown option '" << arg << "'\n";
            return 1;
        } else {
            positional.push_back(arg);
        }
    }

    bool buildMode = false;
    std::string path;
    if (positional.size() == 2 && positional[0] == "build") {
        buildMode = true;
        path = positional[1];
    } else if (positional.size() == 1) {
        path = positional[0];
        fs::path file(path);
        buildMode = file.filename() == "build.jai" || file.filename() == "build.dai";
    }

    if (path.empty()) {
        std::cerr << "usage: dai <file.jai|file.dai> [-exe <name>] [-interp] [-emit-ir] "
                     "[-check] [-I <dir>] [-O0|-O1|-O2|-O3] [-shards <n>]\n"
                     "       dai build <build.jai|build.dai> [-I <dir>]\n";
        return 1;
    }

    try {
        if (buildMode) {
            return runBuildScript(fs::path(path), optLevel, requestedShards);
        }

        // Programs see the script path as argv[0], matching Jai.
        std::vector<const char*> daiArgv;
        daiArgv.push_back(path.c_str());
        for (size_t i = 1; i < positional.size(); ++i) {
            daiArgv.push_back(positional[i].c_str());
        }
        __dai_set_command_line_arguments(static_cast<int>(daiArgv.size()), daiArgv.data());

        dai::Program program = loadProgram(fs::path(path));
        mergePreload(program);

        dai::TypeContext types;
        dai::Sema sema(program, types);
        attachLoadSupport(sema);
        sema.analyze();

        if (checkOnly) {
            std::cout << "ok: " << program.procs.size() << " procedures, "
                      << program.structs.size() << " structs, "
                      << program.enums.size() << " enums\n";
            return 0;
        }

        dai::Codegen codegen(program, types);
        codegen.setOptimizationLevel(optLevel);
        if (emitIR) {
            codegen.generate();
            std::cout << codegen.dumpIR();
            return 0;
        }

        if (interp) {
            // "#library,no_dll" names a static archive whose symbols only the
            // linker can resolve. Build a real executable for such a program and
            // run that instead of handing the module to the JIT.
            if (dai::Codegen::needsStaticLink(program)) {
                codegen.generateForExecutable();
                fs::path source = fs::path(path);
                fs::path object = tempCompileBase(source);
                object += kObjectExtension;
                fs::path executable = tempCompileBase(source);
                executable += "-run" + std::string(kExecutableExtension);
                codegen.emitObjectFile(object.string());
                if (linkExecutable({object}, executable, linkLibraries(program, codegen), true) != 0) {
                    std::error_code ec;
                    fs::remove(object, ec);
                    return 1;
                }
                std::string command = "\"" + executable.string() + "\"";
                for (size_t i = 1; i < positional.size(); ++i) {
                    command += " \"";
                    command += positional[i];
                    command += "\"";
                }
                int exitCode = runProcess(command, nullptr, true);
                std::error_code ec;
                fs::remove(object, ec);
                fs::remove(executable, ec);
                return exitCode;
            }

            codegen.generate();
            return codegen.run();
        }

        // Default: build a standalone executable next to the source. "-exe"
        // names the output itself; a bare name goes in the current directory.
        codegen.generateForExecutable();
        fs::path source = fs::path(path);
        fs::path output;
        if (exeName.empty()) {
            output = source;
            output.replace_extension(kExecutableExtension);
        } else {
            output = fs::path(exeName);
            if (output.extension().empty()) output += kExecutableExtension;
        }
        fs::path object = tempCompileBase(source);
        object += kObjectExtension;
        // Parallel code generation: split the module across shards. The shards
        // stay independent objects, so an optimized build loses cross-shard
        // inlining but each shard only optimizes its own functions.
        int shards = defaultShardCount(requestedShards, optLevel);
        std::vector<std::string> objects =
            codegen.emitObjectFilesSharded(object.string(), shards);
        std::vector<fs::path> objectPaths;
        objectPaths.reserve(objects.size());
        for (const std::string& emitted : objects) objectPaths.emplace_back(emitted);
        if (linkExecutable(objectPaths, output, linkLibraries(program, codegen),
                           dai::Codegen::needsStaticLink(program)) != 0) {
            return 1;
        }
        std::error_code ec;
        for (const fs::path& emitted : objectPaths) fs::remove(emitted, ec);
        std::cout << "built " << source.filename().string() << " -> "
                  << output.string() << "\n";
        return 0;
    } catch (const dai::CompileError& e) {
        std::cerr << dai::formatError(path, e) << "\n";
        return 1;
    } catch (const std::exception& e) {
        std::cerr << "dai: " << e.what() << "\n";
        return 1;
    }
}
