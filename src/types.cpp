#include "types.h"

#include <sstream>

namespace dai {

TypeContext::TypeContext() {
    error_ = alloc();
    error_->kind = TypeKind::Error;
    error_->name = "<error>";

    void_ = alloc();
    void_->kind = TypeKind::Void;
    void_->name = "void";

    bool_ = alloc();
    bool_->kind = TypeKind::Bool;
    bool_->name = "bool";
    bool_->bits = 8;

    string_ = alloc();
    string_->kind = TypeKind::String;
    string_->name = "string";

    any_ = alloc();
    any_->kind = TypeKind::Any;
    any_->name = "Any";

    code_ = alloc();
    code_->kind = TypeKind::Code;
    code_->name = "Code";

    typeInfo_ = alloc();
    typeInfo_->kind = TypeKind::TypeInfo;
    typeInfo_->name = "Type_Info";
}

Type* TypeContext::alloc() {
    owned_.push_back(std::make_unique<Type>());
    return owned_.back().get();
}

Type* TypeContext::errorType() { return error_; }
Type* TypeContext::voidType() { return void_; }
Type* TypeContext::boolType() { return bool_; }
Type* TypeContext::stringType() { return string_; }
Type* TypeContext::anyType() { return any_; }
Type* TypeContext::codeType() { return code_; }
Type* TypeContext::typeInfoType() { return typeInfo_; }

Type* TypeContext::intType(int bits, bool isSigned) {
    auto key = std::make_pair(bits, isSigned);
    auto it = ints_.find(key);
    if (it != ints_.end()) return it->second;
    Type* t = alloc();
    t->kind = TypeKind::Int;
    t->bits = bits;
    t->isSigned = isSigned;
    t->name = (isSigned ? "s" : "u") + std::to_string(bits);
    ints_[key] = t;
    return t;
}

Type* TypeContext::floatType(int bits) {
    auto it = floats_.find(bits);
    if (it != floats_.end()) return it->second;
    Type* t = alloc();
    t->kind = TypeKind::Float;
    t->bits = bits;
    t->name = bits == 32 ? "float32" : "float64";
    floats_[bits] = t;
    return t;
}

Type* TypeContext::pointerTo(Type* elem) {
    auto it = pointers_.find(elem);
    if (it != pointers_.end()) return it->second;
    Type* t = alloc();
    t->kind = TypeKind::Pointer;
    t->elem = elem;
    t->name = "*" + typeName(elem);
    pointers_[elem] = t;
    return t;
}

Type* TypeContext::arrayOf(Type* elem, int64_t count) {
    auto key = std::make_pair(elem, count);
    auto it = arrays_.find(key);
    if (it != arrays_.end()) return it->second;
    Type* t = alloc();
    t->kind = TypeKind::Array;
    t->elem = elem;
    t->count = count;
    t->name = "[" + std::to_string(count) + "]" + typeName(elem);
    arrays_[key] = t;
    return t;
}

Type* TypeContext::sliceOf(Type* elem) {
    auto it = slices_.find(elem);
    if (it != slices_.end()) return it->second;
    Type* t = alloc();
    t->kind = TypeKind::Slice;
    t->elem = elem;
    t->name = "[]" + typeName(elem);
    slices_[elem] = t;
    return t;
}

Type* TypeContext::dynArrayOf(Type* elem) {
    auto it = dynArrays_.find(elem);
    if (it != dynArrays_.end()) return it->second;
    Type* t = alloc();
    t->kind = TypeKind::DynArray;
    t->elem = elem;
    t->name = "[..]" + typeName(elem);
    dynArrays_[elem] = t;
    return t;
}

Type* TypeContext::procType(const std::vector<Type*>& params,
                            const std::vector<Type*>& returns, bool variadic, bool cCall) {
    std::ostringstream key;
    for (Type* p : params) key << typeName(p) << ",";
    key << "->";
    for (Type* r : returns) key << typeName(r) << ",";
    key << (variadic ? "..." : "");
    // A "#c_call" type is a different type from the same signature in the Jai
    // ABI: values of it hold C function pointers.
    if (cCall) key << "#c";
    auto it = procs_.find(key.str());
    if (it != procs_.end()) return it->second;

    Type* t = alloc();
    t->kind = TypeKind::Proc;
    t->params = params;
    t->returns = returns;
    t->variadic = variadic;
    t->cCallAbi = cCall;
    std::string name = "(";
    for (size_t i = 0; i < params.size(); ++i) {
        if (i) name += ", ";
        name += typeName(params[i]);
    }
    name += ")";
    if (!returns.empty()) {
        name += " -> ";
        for (size_t i = 0; i < returns.size(); ++i) {
            if (i) name += ", ";
            name += typeName(returns[i]);
        }
    }
    t->name = name;
    procs_[key.str()] = t;
    return t;
}

Type* TypeContext::makeStructType(StructDecl* decl) {
    Type* t = alloc();
    t->kind = TypeKind::Struct;
    t->structDecl = decl;
    t->name = decl->name;
    decl->type = t;
    return t;
}

Type* TypeContext::distinctType(Type* base, const std::string& name, int flags) {
    if (!base) base = error_;
    auto key = std::make_pair(base, name);
    auto it = distincts_.find(key);
    if (it != distincts_.end()) return it->second;
    Type* t = alloc();
    // The distinct declaration has the base type's representation, size and
    // conversions; only its displayed name and descriptor differ.
    *t = *base;
    t->name = name;
    t->variantOf = base;
    t->variantFlags = flags;
    distincts_[key] = t;
    return t;
}

Type* TypeContext::makeEnumType(EnumDecl* decl) {
    Type* t = alloc();
    t->kind = TypeKind::Enum;
    t->enumDecl = decl;
    t->name = decl->name;
    t->bits = decl->underlyingType ? decl->underlyingType->bits : 64;
    t->isSigned = decl->underlyingType ? decl->underlyingType->isSigned : true;
    decl->type = t;
    return t;
}

std::string typeName(const Type* type) {
    if (!type) return "<null>";
    return type->name.empty() ? "<?>" : type->name;
}

int64_t sizeOfType(const Type* type) {
    if (!type) return 0;
    switch (type->kind) {
    case TypeKind::Error:
    case TypeKind::Void:
        return 0;
    case TypeKind::Bool:
        return 1;
    case TypeKind::Int:
        return type->bits / 8;
    case TypeKind::Float:
        return type->bits / 8;
    case TypeKind::Pointer:
        return 8;
    case TypeKind::String:
        return 16;
    case TypeKind::Slice:
        return 16;
    case TypeKind::DynArray:
        // {count, data, allocated, allocator}: the header mirrors
        // Basic's "Resizable_Array", whose allocator sits after "allocated".
        return 40;
    case TypeKind::Array:
        return type->count * sizeOfType(type->elem);
    case TypeKind::Enum:
        return type->bits / 8;
    case TypeKind::Struct:
        return type->structDecl ? type->structDecl->size : 0;
    case TypeKind::Proc:
        return 8;
    case TypeKind::Any:
        return 16;
    case TypeKind::Code:
        return 8;
    case TypeKind::TypeInfo:
        return 8;
    }
    return 0;
}

int64_t alignOfType(const Type* type) {
    if (!type) return 1;
    switch (type->kind) {
    case TypeKind::Array:
        return alignOfType(type->elem);
    case TypeKind::Struct:
        return type->structDecl ? type->structDecl->align : 1;
    case TypeKind::Enum:
        return sizeOfType(type);
    case TypeKind::Pointer:
    case TypeKind::String:
    case TypeKind::Slice:
    case TypeKind::DynArray:
    case TypeKind::Proc:
    case TypeKind::Any:
    case TypeKind::Code:
    case TypeKind::TypeInfo:
        return 8;
    default:
        return sizeOfType(type) > 0 ? sizeOfType(type) : 1;
    }
}

} // namespace dai
