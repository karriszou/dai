#pragma once

#include "ast.h"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace dai {

enum class TypeKind {
    Error,
    Void,
    Bool,
    Int,
    Float,
    String,
    Pointer,
    Array,
    Slice,
    DynArray,
    Struct,
    Enum,
    Proc,
    Any,
    Code,
    TypeInfo,
};

struct Type {
    TypeKind kind = TypeKind::Error;
    std::string name; // display name for structs/enums

    int bits = 0;
    bool isSigned = false;

    Type* elem = nullptr;
    int64_t count = 0;

    StructDecl* structDecl = nullptr;
    EnumDecl* enumDecl = nullptr;

    std::vector<Type*> params;
    std::vector<Type*> returns;
    bool variadic = false;
    // A procedure type declared "#c_call": values of this type are C function
    // pointers, so a call through one uses the C ABI.
    bool cCallAbi = false;
    // "Name :: #type,isa T;" / "#type,distinct T;": a distinct type. The value
    // representation is its base type's; the runtime descriptor is a
    // Type_Info_Variant that names the declaration.
    Type* variantOf = nullptr;
    int variantFlags = 0; // Type_Info_Variant_Flags: DISTINCT 1, ISA 2
    // Parameter defaults recorded by the procedure type, aligned with "params".
    // A call through a procedure value may omit trailing parameters that have a
    // default ("fn(a, b, c, d, color)" for a type listing uv0..uv3 as well).
    std::vector<std::shared_ptr<Expr>> paramDefaults;
};

inline bool isInteger(const Type* t) { return t && t->kind == TypeKind::Int; }
inline bool isFloat(const Type* t) { return t && t->kind == TypeKind::Float; }
inline bool isNumeric(const Type* t) { return isInteger(t) || isFloat(t); }
inline bool isPointerLike(const Type* t) {
    return t && (t->kind == TypeKind::Pointer || t->kind == TypeKind::String ||
                 t->kind == TypeKind::DynArray || t->kind == TypeKind::Slice);
}

class TypeContext {
public:
    TypeContext();

    Type* errorType();
    Type* voidType();
    Type* boolType();
    Type* intType(int bits, bool isSigned);
    Type* floatType(int bits);
    Type* stringType();
    Type* anyType();
    Type* codeType();
    Type* typeInfoType();
    Type* pointerTo(Type* elem);
    Type* arrayOf(Type* elem, int64_t count);
    Type* sliceOf(Type* elem);
    Type* dynArrayOf(Type* elem);
    Type* procType(const std::vector<Type*>& params, const std::vector<Type*>& returns,
                   bool variadic = false, bool cCall = false);
    Type* makeStructType(StructDecl* decl);
    Type* makeEnumType(EnumDecl* decl);
    // A "#type,isa" / "#type,distinct" declaration: the representation stays
    // the base type's, but the "type_info" descriptor keeps the declared name.
    Type* distinctType(Type* base, const std::string& name, int flags = 0);

    const std::vector<std::unique_ptr<Type>>& allTypes() const { return owned_; }

private:
    Type* alloc();
    Type* builtin_ = nullptr;

    std::vector<std::unique_ptr<Type>> owned_;
    std::map<std::pair<int, bool>, Type*> ints_;
    std::map<int, Type*> floats_;
    std::map<Type*, Type*> pointers_;
    std::map<std::pair<Type*, int64_t>, Type*> arrays_;
    std::map<Type*, Type*> slices_;
    std::map<Type*, Type*> dynArrays_;
    std::map<std::pair<Type*, std::string>, Type*> distincts_;
    std::map<std::string, Type*> procs_;

    Type* void_ = nullptr;
    Type* bool_ = nullptr;
    Type* string_ = nullptr;
    Type* any_ = nullptr;
    Type* code_ = nullptr;
    Type* typeInfo_ = nullptr;
    Type* error_ = nullptr;
};

std::string typeName(const Type* type);
int64_t sizeOfType(const Type* type);
int64_t alignOfType(const Type* type);

} // namespace dai
