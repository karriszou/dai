#include "ast_clone.h"

#include "diagnostics.h"

namespace dai {

void AstCloner::pushScope() {
    renameScopes_.emplace_back();
    shadowScopes_.emplace_back();
}

void AstCloner::popScope() {
    renameScopes_.pop_back();
    shadowScopes_.pop_back();
}

std::string AstCloner::lookupRename(const std::string& name) const {
    for (auto it = renameScopes_.rbegin(); it != renameScopes_.rend(); ++it) {
        auto found = it->find(name);
        if (found != it->end()) return found->second;
    }
    return name;
}

bool AstCloner::isShadowed(const std::string& name) const {
    for (auto it = shadowScopes_.rbegin(); it != shadowScopes_.rend(); ++it) {
        if (it->count(name) != 0) return true;
    }
    return false;
}

void AstCloner::declareRename(const std::string& original, const std::string& renamed) {
    if (renameScopes_.empty()) pushScope();
    renameScopes_.back()[original] = renamed;
    shadowScopes_.back().insert(original);
}

TypeExprPtr AstCloner::type(const TypeExpr* t) {
    if (!t) return nullptr;
    auto r = std::make_unique<TypeExpr>();
    r->kind = t->kind;
    r->loc = t->loc;
    r->name = t->name;
    r->memberName = t->memberName;
    r->explicitArgs = t->explicitArgs;
    r->isThisType = t->isThisType;
    r->isContextType = t->isContextType;
    r->arraySize = t->arraySize;
    r->arraySizeName = t->arraySizeName;
    // A compile-time integer parameter used as an array size ("[BPP] u8")
    // becomes the literal it was called with.
    if (!t->arraySizeName.empty()) {
        std::string key = t->arraySizeName;
        if (key[0] == '$') key.erase(0, 1);
        auto found = ints.find(key);
        if (found != ints.end()) {
            r->arraySize = found->second;
            r->arraySizeName.clear();
        }
    }
    if (t->arraySizeExpr) {
        r->arraySizeExpr = std::shared_ptr<Expr>(expr(t->arraySizeExpr.get()).release());
    }
    if (t->runExpr) {
        r->runExpr = std::shared_ptr<Expr>(expr(t->runExpr.get()).release());
    }
    // A compile-time type parameter ("$T") used in type position becomes the
    // concrete type its argument carries ("result: T" in "byte_swap").
    if (t->kind == TypeExpr::Kind::Named && !t->isThisType && !t->isContextType &&
        !t->arraySizeExpr && t->args.empty() && t->memberName.empty()) {
        std::string key = t->name;
        if (!key.empty() && key[0] == '$') key.erase(0, 1);
        auto found = typeSubstitutes.find(key);
        if (found != typeSubstitutes.end()) r->resolved = found->second;
    }
    r->elem = type(t->elem.get());
    for (auto& p : t->procParams) r->procParams.push_back(type(p.get()));
    for (auto& d : t->procParamDefaults) {
        r->procParamDefaults.push_back(
            d ? std::shared_ptr<Expr>(expr(d.get()).release()) : nullptr);
    }
    for (auto& p : t->procReturns) r->procReturns.push_back(type(p.get()));
    for (auto& a : t->args) r->args.push_back(std::shared_ptr<Expr>(expr(a.get()).release()));
    // resolved/binding are intentionally left empty: they are recomputed
    // for every instantiation under its own type bindings.
    return r;
}

ExprPtr AstCloner::expr(const Expr* e) {
    ExprPtr result = exprInner(e);
    if (copyTypes && result && e && !result->type) result->type = e->type;
    return result;
}

ExprPtr AstCloner::exprInner(const Expr* e) {
    if (!e) return nullptr;
    if (auto* x = dynamic_cast<const IntLitExpr*>(e)) {
        auto r = std::make_unique<IntLitExpr>();
        r->loc = x->loc;
        r->value = x->value;
        r->isHex = x->isHex;
        r->isUnsigned = x->isUnsigned;
        return r;
    }
    if (auto* x = dynamic_cast<const FloatLitExpr*>(e)) {
        auto r = std::make_unique<FloatLitExpr>();
        r->loc = x->loc;
        r->value = x->value;
        r->isBits = x->isBits;
        r->bits = x->bits;
        return r;
    }
    if (auto* x = dynamic_cast<const StringLitExpr*>(e)) {
        auto r = std::make_unique<StringLitExpr>();
        r->loc = x->loc;
        r->value = x->value;
        r->libraryPath = x->libraryPath;
        r->systemLibrary = x->systemLibrary;
        r->noDll = x->noDll;
        r->linkAlways = x->linkAlways;
        return r;
    }
    if (auto* x = dynamic_cast<const BoolLitExpr*>(e)) {
        auto r = std::make_unique<BoolLitExpr>();
        r->loc = x->loc;
        r->value = x->value;
        r->compileTimeDirective = x->compileTimeDirective;
        return r;
    }
    if (auto* x = dynamic_cast<const NullLitExpr*>(e)) {
        auto r = std::make_unique<NullLitExpr>();
        r->loc = x->loc;
        return r;
    }
    if (auto* x = dynamic_cast<const UninitExpr*>(e)) {
        auto r = std::make_unique<UninitExpr>();
        r->loc = x->loc;
        return r;
    }
    if (auto* x = dynamic_cast<const ExistsExpr*>(e)) {
        auto r = std::make_unique<ExistsExpr>();
        r->loc = x->loc;
        r->name = x->name;
        r->value = x->value;
        r->resolved = x->resolved;
        return r;
    }
    if (auto* x = dynamic_cast<const MultiAssignExpr*>(e)) {
        auto r = std::make_unique<MultiAssignExpr>();
        r->loc = x->loc;
        for (auto& t : x->targets) r->targets.push_back(expr(t.get()));
        for (auto& v : x->values) r->values.push_back(expr(v.get()));
        return r;
    }
    if (auto* x = dynamic_cast<const TypeOfExpr*>(e)) {
        auto r = std::make_unique<TypeOfExpr>();
        r->loc = x->loc;
        r->target = expr(x->target.get());
        r->typeTarget = type(x->typeTarget.get());
        // A synthesized type value ("S" for "*$S/Soa") already knows its type.
        r->resolvedType = x->resolvedType;
        r->typeNameText = x->typeNameText;
        return r;
    }
    if (auto* x = dynamic_cast<const AnonProcExpr*>(e)) {
        auto r = std::make_unique<AnonProcExpr>();
        r->loc = x->loc;
        // A checked literal has handed its declaration to the program already;
        // the clone shares the resolved procedure instead of re-owning it.
        if (x->proc) {
            auto p = proc(x->proc.get());
            r->proc = std::move(p);
        } else {
            r->resolved = x->resolved;
        }
        r->type = x->type;
        return r;
    }
    if (auto* x = dynamic_cast<const ImportAliasExpr*>(e)) {
        auto r = std::make_unique<ImportAliasExpr>();
        r->loc = x->loc;
        r->module = x->module;
        return r;
    }
    if (auto* x = dynamic_cast<const IdentExpr*>(e)) {
        if (recordNames) recordNames->insert(x->name);
        auto found = ints.find(x->name);
        if (found != ints.end()) {
            auto lit = std::make_unique<IntLitExpr>();
            lit->loc = x->loc;
            lit->value = found->second;
            return lit;
        }
        auto foundBool = bools.find(x->name);
        if (foundBool != bools.end()) {
            auto lit = std::make_unique<BoolLitExpr>();
            lit->loc = x->loc;
            lit->value = foundBool->second;
            return lit;
        }
        if (!substitutes.empty() && !isShadowed(x->name)) {
            auto sub = substitutes.find(x->name);
            if (sub != substitutes.end()) {
                // The argument expression lives in the caller's scope: neither
                // this nor any other parameter substitution applies inside it.
                const Expr* replacement = sub->second;
                auto saved = std::move(substitutes);
                substitutes.clear();
                bool savedHygiene = hygienize;
                hygienize = false;
                auto savedMembers = std::move(memberSubstitutes);
                memberSubstitutes.clear();
                // The argument was already checked in the caller's scope, so
                // its node types travel with the clone; otherwise a nested
                // implicit conversion (for example into an "Any" parameter)
                // is lost.
                bool savedCopyTypes = copyTypes;
                copyTypes = true;
                bool savedCallerScopeArgument = callerScopeArgument;
                callerScopeArgument = true;
                ExprPtr cloned = expr(replacement);
                callerScopeArgument = savedCallerScopeArgument;
                copyTypes = savedCopyTypes;
                hygienize = savedHygiene;
                memberSubstitutes = std::move(savedMembers);
                substitutes = std::move(saved);
                return cloned;
            }
        }
        auto r = std::make_unique<IdentExpr>();
        r->loc = x->loc;
        r->callerScope = x->callerScope;
        // "`name" refers to the caller's scope, so it is normally not renamed.
        r->name = (hygienize && (renameCallerScopeNames || !x->callerScope))
                      ? lookupRename(x->name)
                      : x->name;
        // An already-checked identifier (for example a variadic argument cloned
        // by Sema after checking) keeps its resolved symbol so codegen can use
        // it directly.
        r->var = x->var;
        r->keepBinding = x->keepBinding || (callerScopeArgument && x->var != nullptr);
        r->proc = x->proc;
        r->enumValue = x->enumValue;
        r->isEnumValue = x->isEnumValue;
        r->isType = x->isType;
        r->isConstant = x->isConstant;
        r->constantIsFloat = x->constantIsFloat;
        r->constantIsString = x->constantIsString;
        r->constantInt = x->constantInt;
        r->constantFloat = x->constantFloat;
        r->constantString = x->constantString;
        r->typeValue = x->typeValue;
        r->typeNameText = x->typeNameText;
        r->usingBase = x->usingBase;
        r->usingPtr = x->usingPtr;
        r->usingMember = x->usingMember;
        r->usingPath = x->usingPath;
        r->isBakeArguments = x->isBakeArguments;
        for (auto& spec : x->bakeSpecs) {
            BakedArgSpec copy;
            copy.param = spec.param;
            copy.isInt = spec.isInt;
            copy.intValue = spec.intValue;
            copy.isBool = spec.isBool;
            copy.boolValue = spec.boolValue;
            copy.enumName = spec.enumName;
            if (spec.typeExpr) copy.typeExpr = type(spec.typeExpr.get());
            r->bakeSpecs.push_back(std::move(copy));
        }
        r->type = x->type;
        return r;
    }
    if (auto* x = dynamic_cast<const UnaryExpr*>(e)) {
        auto r = std::make_unique<UnaryExpr>();
        r->loc = x->loc;
        r->op = x->op;
        r->operand = expr(x->operand.get());
        r->pointerType = x->pointerType;
        r->type = x->type;
        return r;
    }
    if (auto* x = dynamic_cast<const BinaryExpr*>(e)) {
        auto r = std::make_unique<BinaryExpr>();
        r->loc = x->loc;
        r->op = x->op;
        r->lhs = expr(x->lhs.get());
        r->rhs = expr(x->rhs.get());
        return r;
    }
    if (auto* x = dynamic_cast<const AssignExpr*>(e)) {
        auto r = std::make_unique<AssignExpr>();
        r->loc = x->loc;
        r->op = x->op;
        r->target = expr(x->target.get());
        r->value = expr(x->value.get());
        return r;
    }
    if (auto* x = dynamic_cast<const CallExpr*>(e)) {
        auto r = std::make_unique<CallExpr>();
        r->loc = x->loc;
        r->callee = expr(x->callee.get());
        for (auto& a : x->args) r->args.push_back(expr(a.get()));
        r->argNames = x->argNames;
        r->argOmitted = x->argOmitted;
        r->argSpreads = x->argSpreads;
        r->context = expr(x->context.get());
        // A call already resolved by Sema (for example while building a
        // variadic pack) keeps its target procedure and folded results.
        r->target = x->target;
        r->builtin = x->builtin;
        r->allocationType = x->allocationType;
        r->resultTypes = x->resultTypes;
        r->isMacroCall = x->isMacroCall;
        r->macroCode = x->macroCode;
        r->isBake = x->isBake;
        r->bakeIsInt = x->bakeIsInt;
        r->bakeInt = x->bakeInt;
        r->bakeFloat = x->bakeFloat;
        r->bakeString = x->bakeString;
        r->reflectStruct = x->reflectStruct;
        r->reflectField = x->reflectField;
        r->hasVariadicPack = x->hasVariadicPack;
        if (x->variadicPack) r->variadicPack = expr(x->variadicPack.get());
        return r;
    }
    if (auto* x = dynamic_cast<const IndexExpr*>(e)) {
        auto r = std::make_unique<IndexExpr>();
        r->loc = x->loc;
        r->base = expr(x->base.get());
        r->index = expr(x->index.get());
        return r;
    }
    if (auto* x = dynamic_cast<const SliceExpr*>(e)) {
        auto r = std::make_unique<SliceExpr>();
        r->loc = x->loc;
        r->base = expr(x->base.get());
        r->start = expr(x->start.get());
        r->end = expr(x->end.get());
        return r;
    }
    if (auto* x = dynamic_cast<const MemberExpr*>(e)) {
        if (!memberSubstitutes.empty()) {
            if (auto* base = dynamic_cast<const IdentExpr*>(x->base.get())) {
                if (!isShadowed(base->name)) {
                    auto sub = memberSubstitutes.find(base->name + "." + x->name);
                    if (sub != memberSubstitutes.end()) return expr(sub->second);
                }
            }
        }
        auto r = std::make_unique<MemberExpr>();
        r->loc = x->loc;
        r->base = expr(x->base.get());
        r->name = x->name;
        // A member already resolved by Sema (for example while building a
        // variadic pack) keeps its field index, folded constants and type.
        r->fieldIndex = x->fieldIndex;
        r->fieldPath = x->fieldPath;
        r->isCount = x->isCount;
        r->isData = x->isData;
        r->isAllocated = x->isAllocated;
        r->isDynAllocator = x->isDynAllocator;
        r->isEnumValue = x->isEnumValue;
        r->enumValue = x->enumValue;
        r->isReflection = x->isReflection;
        r->reflectionIsString = x->reflectionIsString;
        r->reflectionString = x->reflectionString;
        r->reflectionInt = x->reflectionInt;
        r->reflectionType = x->reflectionType;
        r->reflectionMembers = x->reflectionMembers;
        r->isNotesList = x->isNotesList;
        r->notes = x->notes;
        r->valueArray = x->valueArray;
        r->isType = x->isType;
        r->typeValue = x->typeValue;
        r->typeNameText = x->typeNameText;
        r->moduleProc = x->moduleProc;
        r->moduleVar = x->moduleVar;
        r->isConstant = x->isConstant;
        r->constantIsFloat = x->constantIsFloat;
        r->constantIsString = x->constantIsString;
        r->constantInt = x->constantInt;
        r->constantFloat = x->constantFloat;
        r->constantString = x->constantString;
        r->type = x->type;
        return r;
    }
    if (auto* x = dynamic_cast<const StructLitExpr*>(e)) {
        auto r = std::make_unique<StructLitExpr>();
        r->loc = x->loc;
        r->typeName = x->typeName;
        r->typeOfExpr = expr(x->typeOfExpr.get());
        r->typeExpr = type(x->typeExpr.get());
        r->callerLocation = x->callerLocation;
        r->structType = x->structType;
        r->type = x->type;
        for (auto& f : x->fields) {
            FieldInit init;
            init.name = f.name;
            for (auto& index : f.indices) init.indices.push_back(expr(index.get()));
            init.value = expr(f.value.get());
            init.fieldPath = f.fieldPath;
            r->fields.push_back(std::move(init));
        }
        return r;
    }
    if (auto* x = dynamic_cast<const ArrayLitExpr*>(e)) {
        auto r = std::make_unique<ArrayLitExpr>();
        r->loc = x->loc;
        r->elemTypeName = x->elemTypeName;
        r->elemTypeExpr = type(x->elemTypeExpr.get());
        // A literal already checked by Sema (for example a spread argument
        // cloned while building a variadic pack) keeps its inferred types.
        r->elemType = x->elemType;
        r->type = x->type;
        for (auto& a : x->elements) {
            ExprPtr elem = expr(a.get());
            // The literal keeps its type, so its elements must keep theirs:
            // codegen converts each element to the array's element type.
            if (elem && !elem->type) elem->type = a->type;
            r->elements.push_back(std::move(elem));
        }
        return r;
    }
    if (auto* x = dynamic_cast<const CastExpr*>(e)) {
        auto r = std::make_unique<CastExpr>();
        r->loc = x->loc;
        r->targetExpr = type(x->targetExpr.get());
        r->target = x->target;
        r->value = expr(x->value.get());
        r->isAutoCast = x->isAutoCast;
        r->typeValueCast = x->typeValueCast;
        r->typeValue = x->typeValue;
        r->addressOfCast = x->addressOfCast;
        r->noCheck = x->noCheck;
        r->force = x->force;
        return r;
    }
    if (auto* x = dynamic_cast<const EnumValueExpr*>(e)) {
        auto r = std::make_unique<EnumValueExpr>();
        r->loc = x->loc;
        r->enumName = x->enumName;
        r->member = x->member;
        // An enum type is concrete, so a resolved value keeps it when the node
        // is cloned into a macro expansion (the flat name may find another
        // same-named enum there).
        r->type = x->type;
        return r;
    }
    if (auto* x = dynamic_cast<const RunExpr*>(e)) {
        auto r = std::make_unique<RunExpr>();
        r->loc = x->loc;
        r->expr = expr(x->expr.get());
        r->resultType = type(x->resultType.get());
        r->isBlock = x->isBlock;
        r->stallable = x->stallable;
        for (auto& s : x->body) r->body.push_back(stmt(s.get()));
        return r;
    }
    if (auto* x = dynamic_cast<const DataRefExpr*>(e)) {
        auto r = std::make_unique<DataRefExpr>();
        r->loc = x->loc;
        r->block = x->block;
        r->type = x->type;
        return r;
    }
    if (auto* x = dynamic_cast<const IfxExpr*>(e)) {
        auto r = std::make_unique<IfxExpr>();
        r->loc = x->loc;
        r->cond = expr(x->cond.get());
        r->thenExpr = expr(x->thenExpr.get());
        r->elseExpr = expr(x->elseExpr.get());
        return r;
    }
    if (auto* x = dynamic_cast<const SizeOfExpr*>(e)) {
        auto r = std::make_unique<SizeOfExpr>();
        r->loc = x->loc;
        r->targetExpr = type(x->targetExpr.get());
        r->value = expr(x->value.get());
        r->isAlign = x->isAlign;
        return r;
    }
    if (auto* x = dynamic_cast<const TypeInfoExpr*>(e)) {
        auto r = std::make_unique<TypeInfoExpr>();
        r->loc = x->loc;
        r->target = expr(x->target.get());
        r->reflected = x->reflected;
        r->runtimeTypeValue = x->runtimeTypeValue;
        return r;
    }
    if (auto* x = dynamic_cast<const FieldNameExpr*>(e)) {
        auto r = std::make_unique<FieldNameExpr>();
        r->loc = x->loc;
        r->base = expr(x->base.get());
        return r;
    }
    if (auto* x = dynamic_cast<const CodeExpr*>(e)) {
        auto r = std::make_unique<CodeExpr>();
        r->loc = x->loc;
        r->source = x->source;
        if (x->fragment) {
            r->fragment = std::make_shared<CodeFragment>();
            r->fragment->file = x->fragment->file;
            pushScope();
            for (auto& s : x->fragment->stmts) r->fragment->stmts.push_back(stmt(s.get()));
            popScope();
        }
        return r;
    }
    if (auto* x = dynamic_cast<const InsertExpr*>(e)) {
        auto r = std::make_unique<InsertExpr>();
        r->loc = x->loc;
        r->code = expr(x->code.get());
        if (x->parsed) r->parsed = expr(x->parsed.get());
        return r;
    }
    if (auto* x = dynamic_cast<const BlockExpr*>(e)) {
        auto r = std::make_unique<BlockExpr>();
        r->loc = x->loc;
        for (auto& s : x->stmts) r->stmts.push_back(stmt(s.get()));
        r->value = expr(x->value.get());
        return r;
    }
    if (auto* x = dynamic_cast<const TupleExpr*>(e)) {
        auto r = std::make_unique<TupleExpr>();
        r->loc = x->loc;
        for (auto& v : x->values) r->values.push_back(expr(v.get()));
        return r;
    }
    if (auto* x = dynamic_cast<const ProcedureOfCallExpr*>(e)) {
        auto r = std::make_unique<ProcedureOfCallExpr>();
        r->loc = x->loc;
        r->call = expr(x->call.get());
        return r;
    }
    if (auto* x = dynamic_cast<const CallerCodeExpr*>(e)) {
        auto r = std::make_unique<CallerCodeExpr>();
        r->loc = x->loc;
        r->type = x->type;
        return r;
    }
    throw CompileError(e->loc, "cannot clone this expression");
}

std::unique_ptr<VarDecl> AstCloner::var(const VarDecl* v) {
    auto r = std::make_unique<VarDecl>();
    r->loc = v->loc;
    r->typeExpr = type(v->typeExpr.get());
    r->init = expr(v->init.get());
    r->isConst = v->isConst;
    r->tupleIndex = v->tupleIndex;
    r->callerScope = v->callerScope;
    r->isGlobal = v->isGlobal;
    r->typeIsExplicit = v->typeIsExplicit;
    r->isAsmRegister = v->isAsmRegister;
    r->reflectedMemberOf = v->reflectedMemberOf;
    r->reflectedMemberIndex = v->reflectedMemberIndex;
    r->name = v->name;
    r->callerScope = v->callerScope;
    if (hygienize && (renameCallerScopeNames || !v->callerScope) &&
        (onlyNames.empty() || onlyNames.count(v->name))) {
        std::string renamed = v->name + "__h" + std::to_string(++uniqueCounter);
        declareRename(v->name, renamed);
        r->name = renamed;
    }
    return r;
}

StmtPtr AstCloner::stmt(const Stmt* s) {
    if (!s) return nullptr;
    if (hygienize && renameScopes_.empty()) pushScope();
    if (auto* x = dynamic_cast<const BlockStmt*>(s)) {
        auto r = std::make_unique<BlockStmt>();
        r->loc = x->loc;
        r->scoped = x->scoped;
        pushScope();
        for (auto& q : x->stmts) r->stmts.push_back(stmt(q.get()));
        popScope();
        return r;
    }
    if (auto* x = dynamic_cast<const ExprStmt*>(s)) {
        auto r = std::make_unique<ExprStmt>();
        r->loc = x->loc;
        r->expr = expr(x->expr.get());
        return r;
    }
    if (auto* x = dynamic_cast<const AssertStmt*>(s)) {
        auto r = std::make_unique<AssertStmt>();
        r->loc = x->loc;
        r->condition = expr(x->condition.get());
        r->message = expr(x->message.get());
        return r;
    }
    if (auto* x = dynamic_cast<const DeclStmt*>(s)) {
        auto r = std::make_unique<DeclStmt>();
        r->loc = x->loc;
        for (auto& i : x->initExprs) r->initExprs.push_back(expr(i.get()));
        for (auto& v : x->vars) r->vars.push_back(var(v.get()));
        return r;
    }
    if (auto* x = dynamic_cast<const IfStmt*>(s)) {
        auto r = std::make_unique<IfStmt>();
        r->loc = x->loc;
        r->isCompileTime = x->isCompileTime;
        r->cond = expr(x->cond.get());
        pushScope();
        r->thenBranch = stmt(x->thenBranch.get());
        popScope();
        pushScope();
        r->elseBranch = stmt(x->elseBranch.get());
        popScope();
        return r;
    }
    if (auto* x = dynamic_cast<const WhileStmt*>(s)) {
        auto r = std::make_unique<WhileStmt>();
        r->loc = x->loc;
        r->cond = expr(x->cond.get());
        r->condName = x->condName;
        pushScope();
        r->body = stmt(x->body.get());
        popScope();
        return r;
    }
    if (auto* x = dynamic_cast<const IfCaseStmt*>(s)) {
        auto r = std::make_unique<IfCaseStmt>();
        r->loc = x->loc;
        r->subject = expr(x->subject.get());
        for (auto& c : x->cases) {
            CaseClause clause;
            for (auto& v : c.values) clause.values.push_back(expr(v.get()));
            clause.through = c.through;
            pushScope();
            for (auto& q : c.body) clause.body.push_back(stmt(q.get()));
            popScope();
            r->cases.push_back(std::move(clause));
        }
        return r;
    }
    if (auto* x = dynamic_cast<const ForStmt*>(s)) {
        auto r = std::make_unique<ForStmt>();
        r->loc = x->loc;
        r->mode = x->mode;
        r->macroName = x->macroName;
        r->fromMacroBody = x->fromMacroBody;
        r->byPointer = x->byPointer;
        r->reverse = x->reverse;
        r->tableIteration = x->tableIteration;
        r->rangeStart = expr(x->rangeStart.get());
        r->rangeEnd = expr(x->rangeEnd.get());
        r->arrayExpr = expr(x->arrayExpr.get());
        pushScope();
        r->varName = x->varName;
        r->indexName = x->indexName;
        if (hygienize) {
            // Every loop binds "it" (when its element is unnamed) and
            // "it_index" (when its index is unnamed) in its body, so a
            // reference written inside this loop is that loop's, not the
            // enclosing for_expansion's.
            if (x->varName.empty()) declareRename("it", "it");
            if (x->indexName.empty()) declareRename("it_index", "it_index");
        }
        if (hygienize && (onlyNames.empty() || onlyNames.count(r->varName))) {
            if (!r->varName.empty()) {
                std::string renamed = r->varName + "__h" + std::to_string(++uniqueCounter);
                declareRename(r->varName, renamed);
                r->varName = renamed;
            }
            if (!r->indexName.empty()) {
                std::string renamed = r->indexName + "__h" + std::to_string(++uniqueCounter);
                declareRename(r->indexName, renamed);
                r->indexName = renamed;
            }
        }
        // A nested loop provides its own "remove" target; a bare "remove;"
        // inside it belongs to that loop, not to the enclosing "#insert".
        auto savedBindings = std::move(codeBindings);
        codeBindings.clear();
        r->body = stmt(x->body.get());
        codeBindings = std::move(savedBindings);
        popScope();
        return r;
    }
    if (auto* x = dynamic_cast<const ReturnStmt*>(s)) {
        auto r = std::make_unique<ReturnStmt>();
        r->loc = x->loc;
        r->callerScope = x->callerScope;
        for (auto& v : x->values) r->values.push_back(expr(v.get()));
        return r;
    }
    if (auto* x = dynamic_cast<const BreakStmt*>(s)) {
        auto r = std::make_unique<BreakStmt>();
        r->loc = x->loc;
        r->label = x->label;
        return r;
    }
    if (auto* x = dynamic_cast<const ContinueStmt*>(s)) {
        auto r = std::make_unique<ContinueStmt>();
        r->loc = x->loc;
        r->label = x->label;
        return r;
    }
    if (auto* x = dynamic_cast<const DeferStmt*>(s)) {
        auto r = std::make_unique<DeferStmt>();
        r->loc = x->loc;
        r->callerScope = x->callerScope;
        pushScope();
        r->body = stmt(x->body.get());
        popScope();
        return r;
    }
    if (auto* x = dynamic_cast<const PushContextStmt*>(s)) {
        auto r = std::make_unique<PushContextStmt>();
        r->loc = x->loc;
        r->deferPop = x->deferPop;
        r->value = expr(x->value.get());
        pushScope();
        r->body = stmt(x->body.get());
        popScope();
        return r;
    }
    if (auto* x = dynamic_cast<const RemoveStmt*>(s)) {
        // "remove;" / "remove it;" inside code bound by "#insert (remove = ...)"
        // calls that fragment (a for_expansion's per-element removal) instead of
        // removing from a native loop.
        auto found = codeBindings.find("remove");
        if (found != codeBindings.end() && found->second) {
            std::shared_ptr<CodeFragment> fragment = found->second;
            auto r = std::make_unique<BlockStmt>();
            r->loc = x->loc;
            // The bound fragment can itself contain the binding name only
            // through nested expansion, so keep the map while cloning it.
            for (auto& q : fragment->stmts) r->stmts.push_back(stmt(q.get()));
            return r;
        }
        auto r = std::make_unique<RemoveStmt>();
        r->loc = x->loc;
        r->value = expr(x->value.get());
        return r;
    }
    if (auto* x = dynamic_cast<const UsingStmt*>(s)) {
        auto r = std::make_unique<UsingStmt>();
        r->loc = x->loc;
        r->expr = expr(x->expr.get());
        r->filterType = x->filterType;
        r->filterExpr = expr(x->filterExpr.get());
        return r;
    }
    if (auto* x = dynamic_cast<const ProcDeclStmt*>(s)) {
        auto r = std::make_unique<ProcDeclStmt>();
        r->loc = x->loc;
        auto p = proc(x->proc);
        r->proc = p.get();
        if (sink) {
            sink->push_back(std::move(p));
        } else {
            localProcs.push_back(std::move(p));
        }
        return r;
    }
    if (auto* x = dynamic_cast<const CodeStmt*>(s)) {
        auto r = std::make_unique<CodeStmt>();
        r->loc = x->loc;
        r->source = x->source;
        if (x->parsed) {
            for (auto& q : x->stmts) r->stmts.push_back(stmt(q.get()));
            r->parsed = true;
        }
        return r;
    }
    if (auto* x = dynamic_cast<const InsertStmt*>(s)) {
        auto r = std::make_unique<InsertStmt>();
        r->loc = x->loc;
        r->code = expr(x->code.get());
        for (auto& binding : x->bindings) {
            r->bindings.emplace_back(binding.first, expr(binding.second.get()));
        }
        for (auto& q : x->stmts) r->stmts.push_back(stmt(q.get()));
        // Same as InsertRunStmt: generated code spliced at the call site names
        // the enclosing procedure's parameters.
        for (auto& kv : x->macroSubstitutes) {
            r->macroSubstitutes.emplace_back(kv.first, AstCloner().expr(kv.second.get()));
        }
        if (!substitutes.empty()) {
            AstCloner sub;
            sub.copyTypes = true;
            for (auto& kv : substitutes) {
                bool present = false;
                for (auto& existing : r->macroSubstitutes) {
                    if (existing.first == kv.first) {
                        present = true;
                        break;
                    }
                }
                if (!present) r->macroSubstitutes.emplace_back(kv.first, sub.expr(kv.second));
            }
        }
        return r;
    }
    if (auto* x = dynamic_cast<const InsertRunStmt*>(s)) {
        auto r = std::make_unique<InsertRunStmt>();
        r->loc = x->loc;
        r->resultType = type(x->resultType.get());
        pushScope();
        for (auto& q : x->body) r->body.push_back(stmt(q.get()));
        popScope();
        // A macro-like expansion splices this statement at the call site; the
        // code it generates names the enclosing procedure's parameters, so keep
        // those argument substitutions with the statement. Entries copied from
        // an earlier clone ("args" already replaced by its pack) win.
        for (auto& kv : x->macroSubstitutes) {
            r->macroSubstitutes.emplace_back(kv.first, AstCloner().expr(kv.second.get()));
        }
        if (!substitutes.empty()) {
            AstCloner sub;
            sub.copyTypes = true;
            for (auto& kv : substitutes) {
                bool present = false;
                for (auto& existing : r->macroSubstitutes) {
                    if (existing.first == kv.first) {
                        present = true;
                        break;
                    }
                }
                if (!present) r->macroSubstitutes.emplace_back(kv.first, sub.expr(kv.second));
            }
        }
        return r;
    }
    if (auto* x = dynamic_cast<const ForExpansionStmt*>(s)) {
        auto r = std::make_unique<ForExpansionStmt>();
        r->loc = x->loc;
        r->varName = x->varName;
        r->indexName = x->indexName;
        r->reverse = x->reverse;
        r->isRange = x->isRange;
        r->rangeStart = expr(x->rangeStart.get());
        r->rangeEnd = expr(x->rangeEnd.get());
        r->arrayExpr = expr(x->arrayExpr.get());
        pushScope();
        // As with "for", the nested expansion owns its own "remove".
        auto savedBindings = std::move(codeBindings);
        codeBindings.clear();
        r->body = stmt(x->body.get());
        codeBindings = std::move(savedBindings);
        popScope();
        return r;
    }
    if (auto* x = dynamic_cast<const ForFieldsStmt*>(s)) {
        auto r = std::make_unique<ForFieldsStmt>();
        r->loc = x->loc;
        r->varName = x->varName;
        r->infoExpr = expr(x->infoExpr.get());
        pushScope();
        r->body = stmt(x->body.get());
        popScope();
        return r;
    }
    if (auto* x = dynamic_cast<const AsmStmt*>(s)) {
        auto r = std::make_unique<AsmStmt>();
        r->loc = x->loc;
        r->features = x->features;
        auto rename = [&](const std::string& name) {
            auto it = asmRenames.find(name);
            if (it != asmRenames.end()) return it->second;
            // A body local that hygiene renamed keeps its new spelling in the
            // operands too ("[source + 15]" in MEOW_MIX).
            std::string hygienic = lookupRename(name);
            if (hygienic != name) return hygienic;
            // A register the body declares ("movdqu.x a:, ...") is renamed on a
            // collision with a caller variable, like any other local.
            if (hygienize && asmDeclNames.count(name) &&
                (onlyNames.empty() || onlyNames.count(name))) {
                std::string renamed = name + "__h" + std::to_string(++uniqueCounter);
                declareRename(name, renamed);
                return renamed;
            }
            return name;
        };
        for (auto& instr : x->instrs) {
            AsmInstr copy = instr;
            copy.name = rename(copy.name);
            for (auto& op : copy.operands) {
                op.name = rename(op.name);
                op.memBase = rename(op.memBase);
                op.memIndex = rename(op.memIndex);
                op.bindName = rename(op.bindName);
                // A compile-time integer parameter used as an operand is a
                // value, not a register ("pextrq result, Hash, INDEX;").
                if (op.kind == AsmOperand::Kind::Register && !op.name.empty()) {
                    auto it = ints.find(op.name);
                    if (it != ints.end()) {
                        op.kind = AsmOperand::Kind::Immediate;
                        op.isFloat = false;
                        op.intValue = it->second;
                        op.name.clear();
                    }
                }
            }
            r->instrs.push_back(std::move(copy));
        }
        return r;
    }
    if (auto* x = dynamic_cast<const BytesStmt*>(s)) {
        auto r = std::make_unique<BytesStmt>();
        r->loc = x->loc;
        r->bytes = x->bytes;
        return r;
    }
    throw CompileError(s->loc, "cannot clone this statement");
}

std::unique_ptr<ProcDecl> AstCloner::proc(const ProcDecl* p) {
    if (!p) return nullptr;
    auto r = std::make_unique<ProcDecl>();
    r->name = p->name;
    r->loc = p->loc;
    r->file = p->file;
    r->isGlobal = p->isGlobal;
    r->isFileScoped = p->isFileScoped;
    r->isModuleScoped = p->isModuleScoped;
    r->isInline = p->isInline;
    r->noInline = p->noInline;
    r->isMacro = p->isMacro;
    r->isInlineMacro = p->isInlineMacro;
    r->isMust = p->isMust;
    r->isOperator = p->isOperator;
    r->operatorOp = p->operatorOp;
    r->isSymmetric = p->isSymmetric;
    r->isCompileTime = p->isCompileTime;
    r->deferToRuntime = p->deferToRuntime;
    r->hasBody = p->hasBody;
    r->isForeign = p->isForeign;
    r->isIntrinsic = p->isIntrinsic;
    r->isProcTypeAlias = p->isProcTypeAlias;
    r->isCVarargs = p->isCVarargs;
    r->isCCall = p->isCCall;
    r->foreignLibrary = p->foreignLibrary;
    r->foreignName = p->foreignName;
    r->isProgramExport = p->isProgramExport;
    r->exportName = p->exportName;
    r->isEntryPointDecl = p->isEntryPointDecl;
    r->notes = p->notes;

    for (auto& d : p->defaultExprs) r->defaultExprs.push_back(expr(d.get()));

    auto cloneParam = [&](const Param& src) {
        Param dst;
        dst.name = src.name;
        dst.typeExpr = type(src.typeExpr.get());
        dst.isVariadic = src.isVariadic;
        dst.isUsing = src.isUsing;
        dst.isCompileTime = src.isCompileTime;
        dst.isModify = src.isModify;
        dst.isUsingByRef = src.isUsingByRef;
        dst.usingFilterType = src.usingFilterType;
        dst.usingFilterExpr = expr(src.usingFilterExpr.get());
        if (src.defaultValue) {
            for (size_t i = 0; i < p->defaultExprs.size(); ++i) {
                if (p->defaultExprs[i].get() == src.defaultValue) {
                    dst.defaultValue = r->defaultExprs[i].get();
                    break;
                }
            }
        }
        return dst;
    };
    for (auto& param : p->params) r->params.push_back(cloneParam(param));
    for (auto& ret : p->returns) r->returns.push_back(cloneParam(ret));

    r->body = stmt(p->body.get());
    r->exprBody = expr(p->exprBody.get());
    r->constraint = expr(p->constraint.get());
    // A statement-form "#modify { ... }" block filters which instantiations are
    // applicable; a specialized copy must keep it, or the instance can be reused
    // for argument types the template rejects.
    r->modifyBody = stmt(p->modifyBody.get());
    return r;
}

} // namespace dai
