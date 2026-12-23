#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace baf_lang {

struct FuncDecl;

// Codegen puts a local variable larger than this on the heap, since task stacks are small.
inline constexpr uint64_t kMaxStackValueBytes = 16 * 1024;
// A local value keeps a root slot in its frame for each reference it holds, and
// copies them all there whenever it changes. Above this many, when some are in
// an array, codegen keeps the variable in a box instead, which needs one slot.
inline constexpr uint64_t kMaxMirroredRefs = 16;
// Temporaries are still mirrored word by word, which bounds the references an
// array value may hold.
inline constexpr uint64_t kMaxArrayRefs = 4096;

enum class TypeKind {
    Void,
    Bool,
    I8,
    I16,
    I32,
    I64,
    U8,
    U16,
    U32,
    U64,
    F32,
    F64,
    String,
    Nil,
    Pointer,
    Slice,
    Array,
    Map,
    Struct,
    Interface,
    Func,
    Tuple,
    Any,
};

struct Type;

struct StaticObject;

struct ConstVal {
    const Type* type = nullptr;
    bool bool_val = false;
    int64_t i64_val = 0;
    uint64_t u64_val = 0;
    double f64_val = 0.0;
    std::string str_val;
    // The fields of a struct, or the leading elements of an array, whose other elements are zero.
    // For the object of a map, the key and value of each entry in turn.
    std::vector<ConstVal> struct_fields;
    const FuncDecl* func = nullptr; // null for a nil function value
    // What a pointer points into, the array of a slice, or a map, whose object has the type of the
    // map itself; null for nil. A slice has its length in
    // i64_val and its capacity in u64_val, and one that is empty but not nil sets bool_val. An
    // interface or any holds its value here if that is no pointer, and otherwise in struct_fields.
    std::shared_ptr<const StaticObject> object;
    // The field or element at each level that leads from object to what a pointer points to, or to
    // the first element of a slice. Empty for object itself.
    std::vector<uint32_t> path;
    std::shared_ptr<const ConstVal> payload; // of an enum value, whose slots in struct_fields stay zero
};

// A variable that an attribute makes, such as with `&T{...}`. It exists once per annotation, for
// the whole run of the program, and starts out as init.
struct StaticObject {
    enum class Kind {
        Variable,
        Boxed, // the value of an interface, which never changes
        Map,   // a map itself, with its entries in init; not a variable that holds a map
    };
    ConstVal init;
    Kind kind = Kind::Variable;
};

struct AttrInstance {
    const Type* type = nullptr;
    ConstVal value;
};

struct StructFieldInfo {
    std::string name;
    const Type* type = nullptr;
    bool is_public = false;
    size_t index = 0;
    std::vector<AttrInstance> attrs;
};

struct StructInfo {
    size_t owner_pkg_id = 0;
    std::string name;
    bool is_public = false;
    bool is_attr = false;
    bool is_packed = false; // set by @unsafe.Packed
    bool is_vector = false; // simd.V128, which codegen keeps in a vector register
    std::vector<StructFieldInfo> fields;
    std::unordered_map<std::string, size_t> field_map;
    std::unordered_map<std::string, const FuncDecl*> methods;
    std::vector<AttrInstance> attrs;
    size_t generic_template_pkg = 0;
    std::string generic_template_name;
    std::vector<const Type*> generic_type_args;
};

struct InterfaceMethodSig {
    std::string name;
    std::vector<const Type*> params;
    const Type* return_type = nullptr;
    bool is_variadic = false; // the last parameter is `...T`, held as `[]T`
};

struct InterfaceInfo {
    size_t owner_pkg_id = 0;
    std::string name;
    bool is_public = false;
    std::vector<InterfaceMethodSig> methods;
    std::unordered_map<std::string, size_t> method_map;
    size_t generic_template_pkg = 0;
    std::string generic_template_name;
    std::vector<const Type*> generic_type_args;
};

struct EnumVariantInfo {
    std::string name;
    int64_t i64_val = 0;  // the value, when the backing type is signed
    uint64_t u64_val = 0; // the value, when the backing type is unsigned
    const Type* payload = nullptr; // the type of the value it carries, if any
};

// An enum without payloads shares the kind, and so the representation, of its
// backing integer type, but is a distinct type: sema rejects arithmetic and
// mixing with integers.
//
// An enum whose variants carry payloads is a struct: its tag (the backing type),
// then ptr_slots pointer words and scalar_slots 8-byte scalar words. A payload is
// stored word by word, its pointer words in the pointer slots and its other words
// in the scalar slots, both from the start, so every word of the struct holds a
// pointer whatever the tag, or never does, as the collector's descriptor says.
struct EnumInfo {
    size_t owner_pkg_id = 0;
    std::string name;
    bool is_public = false;
    const Type* backing = nullptr;
    std::vector<EnumVariantInfo> variants;
    std::unordered_map<std::string, size_t> variant_map;
    std::unordered_map<std::string, const FuncDecl*> methods;
    std::vector<AttrInstance> attrs;
    bool has_payloads = false;
    uint64_t ptr_slots = 0;
    uint64_t scalar_slots = 0;
    size_t generic_template_pkg = 0;
    std::string generic_template_name;
    std::vector<const Type*> generic_type_args;
};

struct Type {
    TypeKind kind = TypeKind::Void;
    std::string name;
    const Type* elem = nullptr;         // for Pointer, Slice and Array
    uint64_t array_len = 0;             // for Array
    const Type* key = nullptr;          // for Map
    const Type* val = nullptr;          // for Map
    StructInfo* struct_info = nullptr;  // for Struct
    InterfaceInfo* interface_info = nullptr; // for Interface
    EnumInfo* enum_info = nullptr;      // for an enum, whose kind is its backing integer's
    std::vector<const Type*> func_params;
    const Type* func_return = nullptr;  // for Func (void_t(), single, or Tuple)
    bool func_variadic = false;         // for Func: the last parameter is `...T`, held as `[]T`
    std::vector<const Type*> tuple_elems; // for Tuple

    [[nodiscard]] bool is_void() const noexcept { return kind == TypeKind::Void; }
    [[nodiscard]] bool is_bool() const noexcept { return kind == TypeKind::Bool; }
    [[nodiscard]] bool is_string() const noexcept { return kind == TypeKind::String; }
    [[nodiscard]] bool is_nil() const noexcept { return kind == TypeKind::Nil; }
    [[nodiscard]] bool is_pointer() const noexcept { return kind == TypeKind::Pointer; }
    [[nodiscard]] bool is_slice() const noexcept { return kind == TypeKind::Slice; }
    [[nodiscard]] bool is_array() const noexcept { return kind == TypeKind::Array; }
    [[nodiscard]] bool is_map() const noexcept { return kind == TypeKind::Map; }
    [[nodiscard]] bool is_struct() const noexcept { return kind == TypeKind::Struct; }
    [[nodiscard]] bool is_interface() const noexcept { return kind == TypeKind::Interface; }
    [[nodiscard]] bool is_func() const noexcept { return kind == TypeKind::Func; }
    [[nodiscard]] bool is_tuple() const noexcept { return kind == TypeKind::Tuple; }
    [[nodiscard]] bool is_any() const noexcept { return kind == TypeKind::Any; }
    [[nodiscard]] bool is_enum() const noexcept { return enum_info != nullptr; }
    [[nodiscard]] bool is_payload_enum() const noexcept { return enum_info != nullptr && enum_info->has_payloads; }
    // A struct the program declares, not an enum with payloads represented as one.
    [[nodiscard]] bool is_user_struct() const noexcept { return kind == TypeKind::Struct && enum_info == nullptr; }
    // A user-defined struct or enum type, which may declare methods.
    [[nodiscard]] bool can_have_methods() const noexcept { return is_user_struct() || is_enum(); }
    [[nodiscard]] size_t type_owner_pkg_id() const noexcept {
        return is_enum() ? enum_info->owner_pkg_id : struct_info->owner_pkg_id;
    }
    [[nodiscard]] const std::unordered_map<std::string, const FuncDecl*>& type_methods() const noexcept {
        return is_enum() ? enum_info->methods : struct_info->methods;
    }
    [[nodiscard]] std::unordered_map<std::string, const FuncDecl*>& type_methods() noexcept {
        return is_enum() ? enum_info->methods : struct_info->methods;
    }
    [[nodiscard]] const std::vector<const Type*>& type_generic_args() const noexcept {
        return is_enum() ? enum_info->generic_type_args : struct_info->generic_type_args;
    }

    [[nodiscard]] bool is_signed() const noexcept {
        return kind == TypeKind::I8 || kind == TypeKind::I16 ||
               kind == TypeKind::I32 || kind == TypeKind::I64;
    }

    [[nodiscard]] bool is_unsigned() const noexcept {
        return kind == TypeKind::U8 || kind == TypeKind::U16 ||
               kind == TypeKind::U32 || kind == TypeKind::U64;
    }

    [[nodiscard]] bool is_integer() const noexcept {
        return is_signed() || is_unsigned();
    }

    [[nodiscard]] bool is_float() const noexcept {
        return kind == TypeKind::F32 || kind == TypeKind::F64;
    }

    [[nodiscard]] bool is_numeric() const noexcept {
        return is_integer() || is_float();
    }

    // An integer or float that arithmetic applies to: not an enum.
    [[nodiscard]] bool is_plain_integer() const noexcept { return is_integer() && !is_enum(); }
    [[nodiscard]] bool is_plain_numeric() const noexcept { return is_numeric() && !is_enum(); }

    [[nodiscard]] bool is_comparable() const noexcept;

    [[nodiscard]] unsigned bit_width() const noexcept {
        switch (kind) {
        case TypeKind::Bool:
        case TypeKind::I8:
        case TypeKind::U8: return 8;
        case TypeKind::I16:
        case TypeKind::U16: return 16;
        case TypeKind::I32:
        case TypeKind::U32:
        case TypeKind::F32: return 32;
        case TypeKind::I64:
        case TypeKind::U64:
        case TypeKind::F64: return 64;
        default: return 0;
        }
    }
};

namespace sema_detail {
// The 8-byte words of a value of type ty, which an enum with payloads stores it
// in: true for each word the collector traces as a pointer.
std::vector<bool> payload_words(const Type* ty);
} // namespace sema_detail

class TypeRegistry {
public:
    TypeRegistry() {
        void_ty_ = make_prim(TypeKind::Void, "void");
        bool_ty_ = make_prim(TypeKind::Bool, "bool");
        i8_ty_ = make_prim(TypeKind::I8, "i8");
        i16_ty_ = make_prim(TypeKind::I16, "i16");
        i32_ty_ = make_prim(TypeKind::I32, "i32");
        i64_ty_ = make_prim(TypeKind::I64, "i64");
        u8_ty_ = make_prim(TypeKind::U8, "u8");
        u16_ty_ = make_prim(TypeKind::U16, "u16");
        u32_ty_ = make_prim(TypeKind::U32, "u32");
        u64_ty_ = make_prim(TypeKind::U64, "u64");
        f32_ty_ = make_prim(TypeKind::F32, "f32");
        f64_ty_ = make_prim(TypeKind::F64, "f64");
        string_ty_ = make_prim(TypeKind::String, "str");
        nil_ty_ = make_prim(TypeKind::Nil, "nil");
        any_ty_ = make_prim(TypeKind::Any, "any");

        error_ty_ = make_interface(static_cast<size_t>(-1), "error", true);
        error_ty_->interface_info->methods.push_back(InterfaceMethodSig{"error", {}, string_ty_});
        error_ty_->interface_info->method_map.emplace("error", 0);
    }

    [[nodiscard]] const Type* void_t() const noexcept { return void_ty_; }
    [[nodiscard]] const Type* bool_t() const noexcept { return bool_ty_; }
    [[nodiscard]] const Type* i8_t() const noexcept { return i8_ty_; }
    [[nodiscard]] const Type* i16_t() const noexcept { return i16_ty_; }
    [[nodiscard]] const Type* i32_t() const noexcept { return i32_ty_; }
    [[nodiscard]] const Type* i64_t() const noexcept { return i64_ty_; }
    [[nodiscard]] const Type* u8_t() const noexcept { return u8_ty_; }
    [[nodiscard]] const Type* u16_t() const noexcept { return u16_ty_; }
    [[nodiscard]] const Type* u32_t() const noexcept { return u32_ty_; }
    [[nodiscard]] const Type* u64_t() const noexcept { return u64_ty_; }
    [[nodiscard]] const Type* f32_t() const noexcept { return f32_ty_; }
    [[nodiscard]] const Type* f64_t() const noexcept { return f64_ty_; }
    [[nodiscard]] const Type* string_t() const noexcept { return string_ty_; }
    [[nodiscard]] const Type* nil_t() const noexcept { return nil_ty_; }
    [[nodiscard]] const Type* any_t() const noexcept { return any_ty_; }
    [[nodiscard]] const Type* error_t() const noexcept { return error_ty_; }

    [[nodiscard]] const Type* lookup_builtin(std::string_view name) const noexcept {
        if (name == "void") return void_ty_;
        if (name == "bool") return bool_ty_;
        if (name == "i8") return i8_ty_;
        if (name == "i16") return i16_ty_;
        if (name == "i32") return i32_ty_;
        if (name == "i64") return i64_ty_;
        if (name == "u8") return u8_ty_;
        if (name == "u16") return u16_ty_;
        if (name == "u32") return u32_ty_;
        if (name == "u64") return u64_ty_;
        if (name == "f32") return f32_ty_;
        if (name == "f64") return f64_ty_;
        if (name == "str") return string_ty_;
        if (name == "any") return any_ty_;
        if (name == "error") return error_ty_;
        return nullptr;
    }

    [[nodiscard]] const Type* ptr_to(const Type* elem) {
        if (auto it = ptr_cache_.find(elem); it != ptr_cache_.end()) {
            return it->second;
        }
        auto ty = std::make_unique<Type>();
        ty->kind = TypeKind::Pointer;
        ty->name = "*" + elem->name;
        ty->elem = elem;
        const Type* raw = ty.get();
        owned_types_.push_back(std::move(ty));
        ptr_cache_.emplace(elem, raw);
        return raw;
    }

    [[nodiscard]] const Type* slice_of(const Type* elem) {
        if (auto it = slice_cache_.find(elem); it != slice_cache_.end()) {
            return it->second;
        }
        auto ty = std::make_unique<Type>();
        ty->kind = TypeKind::Slice;
        ty->name = "[]" + elem->name;
        ty->elem = elem;
        const Type* raw = ty.get();
        owned_types_.push_back(std::move(ty));
        slice_cache_.emplace(elem, raw);
        return raw;
    }

    [[nodiscard]] const Type* array_of(const Type* elem, uint64_t len) {
        const auto key = std::make_pair(elem, len);
        if (auto it = array_cache_.find(key); it != array_cache_.end()) {
            return it->second;
        }
        auto ty = std::make_unique<Type>();
        ty->kind = TypeKind::Array;
        ty->name = "[" + std::to_string(len) + "]" + elem->name;
        ty->elem = elem;
        ty->array_len = len;
        const Type* raw = ty.get();
        owned_types_.push_back(std::move(ty));
        array_cache_.emplace(key, raw);
        return raw;
    }

    // In the order in which the program mentions them.
    [[nodiscard]] const std::vector<const Type*>& map_types() const noexcept { return map_types_; }

    [[nodiscard]] const Type* map_of(const Type* key, const Type* val) {
        auto& inner = map_cache_[key];
        if (auto it = inner.find(val); it != inner.end()) {
            return it->second;
        }
        auto ty = std::make_unique<Type>();
        ty->kind = TypeKind::Map;
        ty->name = "map[" + key->name + "]" + val->name;
        ty->key = key;
        ty->val = val;
        const Type* raw = ty.get();
        owned_types_.push_back(std::move(ty));
        inner.emplace(val, raw);
        map_types_.push_back(raw);
        return raw;
    }

    [[nodiscard]] Type* make_struct(size_t owner_pkg_id, std::string name, bool is_public, bool is_attr = false) {
        auto info = std::make_unique<StructInfo>();
        info->owner_pkg_id = owner_pkg_id;
        info->name = name;
        info->is_public = is_public;
        info->is_attr = is_attr;
        auto ty = std::make_unique<Type>();
        ty->kind = TypeKind::Struct;
        ty->name = std::move(name);
        ty->struct_info = info.get();
        Type* raw = ty.get();
        owned_structs_.push_back(std::move(info));
        owned_types_.push_back(std::move(ty));
        return raw;
    }

    [[nodiscard]] Type* make_interface(size_t owner_pkg_id, std::string name, bool is_public) {
        auto info = std::make_unique<InterfaceInfo>();
        info->owner_pkg_id = owner_pkg_id;
        info->name = name;
        info->is_public = is_public;
        auto ty = std::make_unique<Type>();
        ty->kind = TypeKind::Interface;
        ty->name = std::move(name);
        ty->interface_info = info.get();
        Type* raw = ty.get();
        owned_interfaces_.push_back(std::move(info));
        owned_types_.push_back(std::move(ty));
        return raw;
    }

    [[nodiscard]] Type* make_enum(size_t owner_pkg_id, std::string name, bool is_public) {
        auto info = std::make_unique<EnumInfo>();
        info->owner_pkg_id = owner_pkg_id;
        info->name = name;
        info->is_public = is_public;
        auto ty = std::make_unique<Type>();
        ty->kind = TypeKind::U8; // until the backing type is resolved
        ty->name = std::move(name);
        ty->enum_info = info.get();
        Type* raw = ty.get();
        owned_enums_.push_back(std::move(info));
        owned_types_.push_back(std::move(ty));
        return raw;
    }

    // Represents an enum with payloads as a struct, whose fields are set later.
    StructInfo* make_enum_struct(Type* ty) {
        auto info = std::make_unique<StructInfo>();
        info->owner_pkg_id = ty->enum_info->owner_pkg_id;
        info->name = ty->enum_info->name;
        info->is_public = ty->enum_info->is_public;
        ty->kind = TypeKind::Struct;
        ty->struct_info = info.get();
        owned_structs_.push_back(std::move(info));
        return ty->struct_info;
    }

    [[nodiscard]] const Type* tuple_of(std::vector<const Type*> elems) {
        if (elems.empty()) {
            return void_ty_;
        }
        if (elems.size() == 1) {
            return elems[0];
        }
        if (auto it = tuple_cache_.find(elems); it != tuple_cache_.end()) {
            return it->second;
        }
        auto ty = std::make_unique<Type>();
        ty->kind = TypeKind::Tuple;
        std::string nm = "(";
        for (size_t i = 0; i < elems.size(); ++i) {
            if (i > 0) nm += ", ";
            nm += elems[i] ? elems[i]->name : "<err>";
        }
        nm += ")";
        ty->name = std::move(nm);
        ty->tuple_elems = std::move(elems);
        const Type* raw = ty.get();
        tuple_cache_.emplace(raw->tuple_elems, raw);
        owned_types_.push_back(std::move(ty));
        return raw;
    }

    // A variadic function type holds its last parameter as a slice `[]T`.
    [[nodiscard]] const Type* func_of(std::vector<const Type*> params, const Type* ret, bool variadic = false) {
        const Type* effective_ret = ret ? ret : void_ty_;
        variadic = variadic && !params.empty();
        auto key = std::make_tuple(params, effective_ret, variadic);
        if (auto it = func_cache_.find(key); it != func_cache_.end()) {
            return it->second;
        }
        auto ty = std::make_unique<Type>();
        ty->kind = TypeKind::Func;
        std::string nm = "fn(";
        for (size_t i = 0; i < params.size(); ++i) {
            if (i > 0) nm += ", ";
            const bool rest = variadic && i + 1 == params.size() && params[i] && params[i]->is_slice();
            if (rest) nm += "...";
            const Type* shown = rest ? params[i]->elem : params[i];
            nm += shown ? shown->name : "<err>";
        }
        nm += ")";
        if (!effective_ret->is_void()) {
            nm += " ";
            nm += effective_ret->name;
        }
        ty->name = std::move(nm);
        ty->func_params = std::move(params);
        ty->func_return = effective_ret;
        ty->func_variadic = variadic;
        const Type* raw = ty.get();
        func_cache_.emplace(std::make_tuple(raw->func_params, raw->func_return, variadic), raw);
        owned_types_.push_back(std::move(ty));
        return raw;
    }

private:
    const Type* make_prim(TypeKind k, std::string name) {
        auto ty = std::make_unique<Type>();
        ty->kind = k;
        ty->name = std::move(name);
        const Type* raw = ty.get();
        owned_types_.push_back(std::move(ty));
        return raw;
    }

    std::vector<std::unique_ptr<Type>> owned_types_;
    std::vector<std::unique_ptr<StructInfo>> owned_structs_;
    std::vector<std::unique_ptr<InterfaceInfo>> owned_interfaces_;
    std::vector<std::unique_ptr<EnumInfo>> owned_enums_;
    std::unordered_map<const Type*, const Type*> ptr_cache_;
    std::unordered_map<const Type*, const Type*> slice_cache_;
    std::map<std::pair<const Type*, uint64_t>, const Type*> array_cache_;
    std::unordered_map<const Type*, std::unordered_map<const Type*, const Type*>> map_cache_;
    std::vector<const Type*> map_types_;
    std::map<std::vector<const Type*>, const Type*> tuple_cache_;
    std::map<std::tuple<std::vector<const Type*>, const Type*, bool>, const Type*> func_cache_;

    const Type* void_ty_ = nullptr;
    const Type* bool_ty_ = nullptr;
    const Type* i8_ty_ = nullptr;
    const Type* i16_ty_ = nullptr;
    const Type* i32_ty_ = nullptr;
    const Type* i64_ty_ = nullptr;
    const Type* u8_ty_ = nullptr;
    const Type* u16_ty_ = nullptr;
    const Type* u32_ty_ = nullptr;
    const Type* u64_ty_ = nullptr;
    const Type* f32_ty_ = nullptr;
    const Type* f64_ty_ = nullptr;
    const Type* string_ty_ = nullptr;
    const Type* nil_ty_ = nullptr;
    const Type* any_ty_ = nullptr;
    Type* error_ty_ = nullptr;
};

} // namespace baf_lang
