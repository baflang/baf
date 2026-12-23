#include "sema/comptime_evaluator.hpp"

#include "sema/typechecker_internal.hpp"

// Which bytes the runtime scans for is part of a compiled regexp.
#include "../../../runtime/src/rare_pair.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <deque>
#include <format>
#include <map>
#include <memory>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <variant>

namespace baf_lang::sema_detail {

namespace {

using CallKind = ResolvedCall::Kind;

struct Closure;
struct Map;
struct Value;

// The fields of a struct, the elements of an array or tuple, or the tag of an
// enum with payloads followed by the payload of its variant, if that has one.
using Fields = std::vector<Value>;

struct Slice {
    Value* data = nullptr; // null for nil
    int64_t len = 0;
    int64_t cap = 0;
};

struct Func {
    const FuncDecl* decl = nullptr;
    const Closure* closure = nullptr;
    bool operator==(const Func&) const = default;
};

// A value as the program holds it. Copying one copies structs and arrays, and shares what
// pointers, slices and maps refer to. Whatever is referred to lives until the evaluation ends.
struct Value {
    const Type* type = nullptr;
    // An integer is sign- or zero-extended to 64 bits. An interface or any points to its value,
    // which never changes, and is null for nil.
    std::variant<uint64_t, double, std::string_view, Fields, Slice, Value*, Map*, Func> data;

    [[nodiscard]] uint64_t bits() const { return std::get<uint64_t>(data); }
    [[nodiscard]] int64_t i64() const { return static_cast<int64_t>(bits()); }
    [[nodiscard]] double num() const { return std::get<double>(data); }
    [[nodiscard]] std::string_view str() const { return std::get<std::string_view>(data); }
    [[nodiscard]] Slice slice() const { return std::get<Slice>(data); }
    [[nodiscard]] Value* ptr() const { return std::get<Value*>(data); }
    [[nodiscard]] Fields& fields() { return std::get<Fields>(data); }
    [[nodiscard]] const Fields& fields() const { return std::get<Fields>(data); }
};

struct MapEntry {
    Value key;
    Value value;
    bool live = true;
};

// Iterates in the order of insertion.
struct Map {
    std::deque<MapEntry> entries;
    std::unordered_map<std::string, size_t> index; // by encoded key
};

enum class Flow { Next, Break, Continue, Return, Fail };

struct Frame;

// The body of a loop over a push iterator, which calls it with each item.
struct LoopBody {
    const Stmt* stmt = nullptr;
    const ForRangeStmt* node = nullptr;
    Frame* frame = nullptr;
    enum class State { Ready, Running, Stopped, Exited } state = State::Ready;
    Flow flow = Flow::Next;
};

// A function value that is not just a declared function.
struct Closure {
    const FuncLitExpr* lit = nullptr;
    const FuncDecl* declared_in = nullptr;
    const Type* return_type = nullptr;
    std::vector<std::pair<const void*, Value*>> captures; // by declaration
    const FuncDecl* method = nullptr;                     // for a method bound to receiver
    Value receiver;
    LoopBody* loop = nullptr;
};

struct Local {
    Value own;
    Value* at = nullptr; // own, or a cell on the heap for a variable that can outlive its scope
};

struct Call {
    Func func;
    Fields args; // the receiver of a method comes first
    SourceSpan span;
};

struct Frame {
    const FuncDecl* func = nullptr;
    const Type* return_type = nullptr;
    Frame* caller = nullptr;
    SourceSpan call_span; // in caller
    std::unordered_map<const void*, Local> locals; // by declaration
    std::vector<Call> defers;
    Value result;
};

bool is_boxed(const Type* type) { return type->is_interface() || type->is_any(); }

// The functions of the runtime that call_extern provides.
bool is_provided_extern(std::string_view name) {
    static const std::unordered_set<std::string_view> names{
        "baf_rt_count_trailing_zeros", "baf_rt_index_byte", "baf_rt_last_index_byte", "baf_rt_count_byte",
        "baf_rt_rare_pair",            "baf_rt_index_pair", "baf_rt_compare_strings",
    };
    return names.contains(name);
}

TokenKind binary_op(TokenKind assign) {
    switch (assign) {
    case TokenKind::PlusAssign: return TokenKind::Plus;
    case TokenKind::MinusAssign: return TokenKind::Minus;
    case TokenKind::StarAssign: return TokenKind::Star;
    case TokenKind::SlashAssign: return TokenKind::Slash;
    case TokenKind::PercentAssign: return TokenKind::Percent;
    case TokenKind::AmpAssign: return TokenKind::Amp;
    case TokenKind::PipeAssign: return TokenKind::Pipe;
    case TokenKind::CaretAssign: return TokenKind::Caret;
    case TokenKind::ShlAssign: return TokenKind::Shl;
    default: return TokenKind::Shr;
    }
}

template <typename T>
bool compare(TokenKind op, const T& a, const T& b) {
    switch (op) {
    case TokenKind::Lt: return a < b;
    case TokenKind::Le: return a <= b;
    case TokenKind::Gt: return a > b;
    default: return a >= b;
    }
}

// Wraps an integer to the width of type, as stored in a Value.
uint64_t wrap_int(const Type* type, uint64_t bits) {
    switch (type->bit_width()) {
    case 8: return type->is_signed() ? static_cast<uint64_t>(static_cast<int8_t>(bits)) : static_cast<uint8_t>(bits);
    case 16: return type->is_signed() ? static_cast<uint64_t>(static_cast<int16_t>(bits)) : static_cast<uint16_t>(bits);
    case 32: return type->is_signed() ? static_cast<uint64_t>(static_cast<int32_t>(bits)) : static_cast<uint32_t>(bits);
    default: return bits;
    }
}

Value make_int(const Type* type, uint64_t bits) { return {type, wrap_int(type, bits)}; }
Value make_bool(const Type* type, bool value) { return {type, static_cast<uint64_t>(value)}; }
Value make_float(const Type* type, double value) {
    return {type, type->bit_width() == 32 ? static_cast<double>(static_cast<float>(value)) : value};
}

std::string show_int(const Value& value) {
    return value.type->is_signed() ? std::to_string(value.i64()) : std::to_string(value.bits());
}

bool is_nil(const Value& value) {
    return std::visit([](const auto& data) {
        using T = std::decay_t<decltype(data)>;
        if constexpr (std::is_same_v<T, Slice>) return data.data == nullptr;
        else if constexpr (std::is_same_v<T, Value*> || std::is_same_v<T, Map*>) return data == nullptr;
        else if constexpr (std::is_same_v<T, Func>) return data == Func{};
        else return false;
    }, value.data);
}

// Assigns in place, so that pointers into a struct or an array stay valid.
void store(Value& to, Value&& from) {
    auto* const to_fields = std::get_if<Fields>(&to.data);
    auto* const from_fields = std::get_if<Fields>(&from.data);
    if (to_fields == nullptr || from_fields == nullptr || to_fields->size() != from_fields->size()) {
        to = std::move(from);
        return;
    }
    for (size_t i = 0; i < to_fields->size(); ++i) store((*to_fields)[i], std::move((*from_fields)[i]));
}

// How a formatting verb was written, as in the runtime's format.
struct FormatSpec {
    bool left_align = false;
    bool plus_sign = false;
    bool space_sign = false;
    bool alt_form = false;
    bool zero_pad = false;
    int width = -1;
    int prec = -1;
};

void pad(std::string& out, std::string_view text, const FormatSpec& spec) {
    const size_t width = spec.width > 0 ? static_cast<size_t>(spec.width) : 0;
    const size_t fill = width > text.size() ? width - text.size() : 0;
    if (!spec.left_align) out.append(fill, ' ');
    out += text;
    if (spec.left_align) out.append(fill, ' ');
}

void format_int(std::string& out, uint64_t magnitude, bool negative, char verb, FormatSpec spec) {
    const bool hex = verb == 'x' || verb == 'X';
    std::string digits;
    if (magnitude != 0 || spec.prec != 0) {
        digits = verb == 'x' ? std::format("{:x}", magnitude)
                             : verb == 'X' ? std::format("{:X}", magnitude) : std::to_string(magnitude);
    }
    std::string prefix;
    if (!hex) prefix = negative ? "-" : spec.plus_sign ? "+" : spec.space_sign ? " " : "";
    if (spec.alt_form && hex && !digits.empty() && digits != "0") prefix += verb == 'X' ? "0X" : "0x";
    if (spec.prec > static_cast<int>(digits.size())) {
        digits.insert(0, static_cast<size_t>(spec.prec) - digits.size(), '0');
    }
    const size_t len = prefix.size() + digits.size();
    if (spec.zero_pad && spec.prec < 0 && !spec.left_align && spec.width > static_cast<int>(len)) {
        digits.insert(0, static_cast<size_t>(spec.width) - len, '0');
    }
    pad(out, prefix + digits, spec);
}

class Evaluator {
public:
    Evaluator(SemaResult& res, const PrepareFunc& prepare) : res_(res), prepare_(prepare) {}

    ComptimeResult run(const Expr& expr) {
        stack_base_ = stack_position();
        ComptimeResult out;
        if (auto value = eval(expr)) out.value = to_constant(*value, expr.span);
        if (!out.value) {
            out.error = std::move(error_);
            out.panicked = panicked_;
            out.frames = std::move(error_frames_);
        }
        return out;
    }

private:
    static constexpr size_t kMaxSteps = 20'000'000;
    static constexpr size_t kMaxDepth = 1000;
    // Bounds the memory that the evaluation allocates, in values.
    static constexpr uint64_t kMaxCells = 1 << 22;
    static constexpr uint64_t kMaxStackBytes = 4 << 20;

    // Empty if evaluation cannot go on from here: it failed, or pending_ says where the statement continues.
    using Result = std::optional<Value>;

    // ---- Failure and limits

    std::nullopt_t fail(SourceSpan span, std::string message) {
        if (failed_) return std::nullopt;
        failed_ = true;
        error_ = std::move(message);
        for (const Frame* frame = frame_; frame != nullptr; frame = frame->caller) {
            error_frames_.push_back({frame->func, span});
            span = frame->call_span;
        }
        return std::nullopt;
    }

    Flow fail_stmt(SourceSpan span, std::string message) {
        fail(span, std::move(message));
        return Flow::Fail;
    }

    std::nullopt_t unsupported(SourceSpan span, std::string_view action) {
        return fail(span, std::format("it cannot {} at compile time", action));
    }

    // What a statement does when an expression in it has no value.
    Flow unwind() { return failed_ ? Flow::Fail : std::exchange(pending_, Flow::Next); }

    std::nullopt_t leave(Flow flow) {
        if (flow != Flow::Fail) pending_ = flow;
        return std::nullopt;
    }

    bool step(SourceSpan span, uint64_t count = 1) {
        if (failed_) return false;
        steps_ += count;
        if (steps_ <= kMaxSteps) return true;
        fail(span, "it takes too many steps");
        return false;
    }

    // Accounts for allocating count values.
    bool allocate(SourceSpan span, uint64_t count) {
        if (count <= kMaxCells && memory_ + count <= kMaxCells) {
            memory_ += count;
            return step(span, count / 8);
        }
        fail(span, "it uses too much memory");
        return false;
    }

    static uintptr_t stack_position() { return reinterpret_cast<uintptr_t>(__builtin_frame_address(0)); }

    [[nodiscard]] bool stack_is_full() const {
        const uintptr_t here = stack_position();
        return (here < stack_base_ ? stack_base_ - here : here - stack_base_) > kMaxStackBytes;
    }

    // How many values one of type holds, counting itself.
    uint64_t cells_of(const Type* type) {
        if (!type->is_struct() && !type->is_array() && !type->is_tuple()) return 1;
        if (const auto it = cells_.find(type); it != cells_.end()) return it->second;
        uint64_t cells = 1;
        if (type->is_payload_enum()) {
            cells = 2;
            for (const auto& variant : type->enum_info->variants) {
                if (variant.payload != nullptr) cells = std::max(cells, 2 + cells_of(variant.payload));
            }
        } else if (type->is_array()) {
            const uint64_t elem = cells_of(type->elem);
            cells = type->array_len > kMaxCells / elem ? kMaxCells + 1 : 1 + type->array_len * elem;
        } else if (type->is_tuple()) {
            for (const Type* elem : type->tuple_elems) cells += cells_of(elem);
        } else {
            for (const auto& field : type->struct_info->fields) cells += cells_of(field.type);
        }
        cells = std::min(cells, kMaxCells + 1);
        cells_.emplace(type, cells);
        return cells;
    }

    // ---- Values

    const Type* type_of(const Expr& expr) const {
        const auto it = res_.expr_types.find(&expr);
        return it != res_.expr_types.end() ? it->second : nullptr;
    }

    static Value make_enum(const Type* type, size_t variant, Result payload) {
        const EnumInfo& info = *type->enum_info;
        Fields fields;
        fields.push_back(make_int(info.backing, info.variants[variant].u64_val));
        if (const Type* payload_type = info.variants[variant].payload; payload_type != nullptr) {
            fields.push_back(payload ? std::move(*payload) : make_zero(payload_type));
        }
        return {type, std::move(fields)};
    }

    static size_t variant_of(const Value& value) { return value.fields()[0].bits(); }

    static Value make_zero(const Type* type) {
        if (type->is_payload_enum()) return make_enum(type, 0, std::nullopt);
        if (type->is_float()) return {type, 0.0};
        if (type->is_string()) return {type, std::string_view{}};
        if (type->is_slice()) return {type, Slice{}};
        if (type->is_map()) return {type, static_cast<Map*>(nullptr)};
        if (type->is_func()) return {type, Func{}};
        if (type->is_pointer() || type->is_nil() || is_boxed(type)) return {type, static_cast<Value*>(nullptr)};
        if (type->is_array()) return {type, Fields(type->array_len, make_zero(type->elem))};
        if (type->is_struct() || type->is_tuple()) {
            Fields fields;
            if (type->is_struct()) {
                for (const auto& field : type->struct_info->fields) fields.push_back(make_zero(field.type));
            } else {
                for (const Type* elem : type->tuple_elems) fields.push_back(make_zero(elem));
            }
            return {type, std::move(fields)};
        }
        return {type, uint64_t{0}};
    }

    Result zero(const Type* type, SourceSpan span) {
        const uint64_t cells = cells_of(type);
        if (cells > kMaxCells) return fail(span, "it uses too much memory");
        if (!step(span, cells / 8)) return std::nullopt;
        return make_zero(type);
    }

    // Reads a variable, which takes longer for a large one.
    Result load(const Value& value, SourceSpan span) {
        if (!step(span, cells_of(value.type) / 8)) return std::nullopt;
        return value;
    }

    Value* new_cell(Value value) { return &heap_.emplace_back(std::move(value)); }

    Result make_string(const Type* type, std::string text, SourceSpan span) {
        if (!allocate(span, 1 + text.size() / sizeof(Value))) return std::nullopt;
        return Value{type, std::string_view(strings_.emplace_back(std::move(text)))};
    }

    // The storage of a slice. An empty one that is not nil shares empty_.
    Value* new_array(const Type* elem, int64_t cap, SourceSpan span) {
        if (cap == 0) return &empty_;
        const uint64_t cells = cells_of(elem);
        const auto count = static_cast<uint64_t>(cap);
        if (!allocate(span, count > kMaxCells / cells ? kMaxCells + 1 : count * cells)) return nullptr;
        return arrays_.emplace_back(count, make_zero(elem)).data();
    }

    // Converts a value to the type of the place it goes to: to an interface, or from an untyped nil.
    Value adapt(Value value, const Type* to) {
        if (to == nullptr || value.type == to) return value;
        if (is_boxed(to)) {
            if (value.type->is_nil()) return make_zero(to);
            if (is_boxed(value.type)) return {to, value.ptr()};
            ++memory_;
            return {to, new_cell(std::move(value))};
        }
        return value.type->is_nil() ? make_zero(to) : value;
    }

    Value make_tuple(const Type* type, Fields fields) {
        for (size_t i = 0; i < fields.size(); ++i) fields[i] = adapt(std::move(fields[i]), type->tuple_elems[i]);
        return {type, std::move(fields)};
    }

    // The result of a function that returns values and then a bool or an error, without that.
    static Value drop_last(Value tuple, const Type* type) {
        Fields& fields = tuple.fields();
        if (fields.size() == 2) return std::move(fields[0]);
        fields.pop_back();
        return {type, std::move(fields)};
    }

    // Converts a constant of the program.
    Value from_constant(const ConstVal& value) {
        const Type* type = value.type;
        if (type->is_payload_enum()) {
            return make_enum(type, value.struct_fields[0].u64_val,
                             value.payload != nullptr ? Result(from_constant(*value.payload)) : std::nullopt);
        }
        if (type->is_bool()) return make_bool(type, value.bool_val);
        if (type->is_signed()) return {type, static_cast<uint64_t>(value.i64_val)};
        if (type->is_unsigned()) return {type, value.u64_val};
        if (type->is_float()) return {type, value.f64_val};
        if (type->is_string()) return {type, std::string_view(value.str_val)};
        Value out = make_zero(type);
        if (auto* fields = std::get_if<Fields>(&out.data)) {
            for (size_t i = 0; i < value.struct_fields.size(); ++i) (*fields)[i] = from_constant(value.struct_fields[i]);
        } else if (type->is_slice()) {
            if (value.object != nullptr) {
                out.data = Slice{resolve(value), value.i64_val, static_cast<int64_t>(value.u64_val)};
            } else if (value.bool_val) {
                out.data = Slice{&empty_, 0, 0};
            }
        } else if (type->is_map()) {
            if (value.object != nullptr) out.data = resolve_map(*value.object);
        } else if (is_boxed(type) && !value.struct_fields.empty()) {
            out.data = new_cell(from_constant(value.struct_fields[0]));
        } else if (value.object != nullptr) {
            out.data = resolve(value);
        } else if (value.func != nullptr) {
            out.data = Func{value.func, nullptr};
        }
        return out;
    }

    // What a constant pointer or slice refers to.
    Value* resolve(const ConstVal& value) {
        const auto known = objects_.find(value.object.get());
        Value* at = known != objects_.end() ? known->second : new_cell(from_constant(value.object->init));
        if (known == objects_.end()) objects_.emplace(value.object.get(), at);
        for (const uint32_t index : value.path) at = &at->fields()[index];
        return at;
    }

    Map* resolve_map(const StaticObject& object) {
        const auto [it, is_new] = map_objects_.try_emplace(&object, nullptr);
        if (!is_new) return it->second;
        Map* const map = &maps_.emplace_back();
        map_objects_[&object] = map;
        const auto& fields = object.init.struct_fields;
        for (size_t i = 0; i < fields.size(); i += 2) {
            MapEntry entry{from_constant(fields[i]), from_constant(fields[i + 1])};
            std::string key;
            encode_key(key, entry.key);
            const auto [slot, is_new_key] = map->index.try_emplace(std::move(key), map->entries.size());
            if (is_new_key) {
                map->entries.push_back(std::move(entry));
            } else {
                map->entries[slot->second].value = std::move(entry.value);
            }
        }
        return map;
    }

    // ---- Constants

    // Values that lie next to each other in memory that the evaluation allocated.
    struct Block {
        const Value* end = nullptr;
        const void* root = nullptr;    // the cell in heap_ or the array in arrays_ that it is a part of
        const Fields* array = nullptr; // root if that is an array
        std::vector<uint32_t> path;    // from root to the value that holds the block
    };

    // Adds the fields and elements inside value, which is at path in block.
    void add_inner_blocks(const Value& value, const Block& block, std::vector<uint32_t>& path) {
        const auto* fields = std::get_if<Fields>(&value.data);
        // Nothing points into the payload of an enum.
        if (fields == nullptr || fields->empty() || value.type->is_payload_enum()) return;
        blocks_[fields->data()] = Block{fields->data() + fields->size(), block.root, block.array, path};
        for (const Value& field : *fields) {
            path.push_back(static_cast<uint32_t>(&field - fields->data()));
            add_inner_blocks(field, block, path);
            path.pop_back();
        }
    }

    const Value* find_block(const Value* at) const {
        auto it = blocks_.upper_bound(at);
        if (it == blocks_.begin()) return nullptr;
        --it;
        return std::less<>{}(at, it->second.end) ? it->first : nullptr;
    }

    // Sets the object and path of out to those of the value at `at`.
    bool locate(const Value* at, StaticObject::Kind kind, ConstVal& out, SourceSpan span) {
        if (blocks_.empty()) {
            for (const Value& cell : heap_) blocks_[&cell] = Block{&cell + 1, &cell, nullptr, {}};
            for (const Fields& array : arrays_) {
                blocks_[array.data()] = Block{array.data() + array.size(), &array, &array, {}};
            }
        }
        const Value* begin = find_block(at);
        if (begin == nullptr) {
            // Few pointers refer to a part of a struct, so those parts are added once one does.
            std::vector<uint32_t> path;
            for (const Value& cell : heap_) add_inner_blocks(cell, Block{nullptr, &cell, nullptr, {}}, path);
            for (const Fields& array : arrays_) {
                for (size_t i = 0; i < array.size(); ++i) {
                    path.assign(1, static_cast<uint32_t>(i));
                    add_inner_blocks(array[i], Block{nullptr, &array, &array, {}}, path);
                }
                path.clear();
            }
            begin = find_block(at);
        }
        if (begin == nullptr) {
            fail(span, "");
            return false;
        }
        const Block& block = blocks_.at(begin);
        out.path = block.path;
        if (begin != block.root) out.path.push_back(static_cast<uint32_t>(at - begin));

        return add_object(block.root, kind, out, span, [&]() -> std::optional<ConstVal> {
            if (block.array == nullptr) return to_constant(*static_cast<const Value*>(block.root), span);
            ConstVal init;
            init.type = res_.types.array_of(block.array->front().type, block.array->size());
            return add_elements(*block.array, init, span) ? std::optional(std::move(init)) : std::nullopt;
        });
    }

    // Sets the object of out to the one for root, which convert returns the first time.
    bool add_object(const void* root, StaticObject::Kind kind, ConstVal& out, SourceSpan span,
                    const std::function<std::optional<ConstVal>()>& convert) {
        const auto [it, is_new] = static_objects_.try_emplace(root, nullptr);
        if (!is_new) {
            if (it->second == nullptr) fail(span, "attributes cannot store an object that points to itself");
            out.object = it->second;
            return out.object != nullptr;
        }
        // Later passes over the constant recurse as well.
        constexpr size_t kMaxNesting = 1000;
        if (++nesting_ > kMaxNesting || stack_is_full()) {
            fail(span, "attributes cannot store objects that nest this deeply");
            return false;
        }
        auto init = convert();
        if (!init) return false;
        --nesting_;
        out.object = std::make_shared<StaticObject>(StaticObject{std::move(*init), kind});
        static_objects_[root] = out.object;
        return true;
    }

    static bool is_zero(const Value& value) {
        if (const auto* fields = std::get_if<Fields>(&value.data)) return std::ranges::all_of(*fields, is_zero);
        if (const auto* bits = std::get_if<uint64_t>(&value.data)) return *bits == 0;
        if (const auto* num = std::get_if<double>(&value.data)) return std::bit_cast<uint64_t>(*num) == 0;
        if (const auto* text = std::get_if<std::string_view>(&value.data)) return text->empty();
        return is_nil(value);
    }

    // Adds the elements of an array up to the last one that is not zero.
    bool add_elements(const Fields& elements, ConstVal& out, SourceSpan span) {
        size_t count = elements.size();
        while (count > 0 && is_zero(elements[count - 1])) --count;
        out.struct_fields.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            auto converted = to_constant(elements[i], span);
            if (!converted) return false;
            out.struct_fields.push_back(std::move(*converted));
        }
        return true;
    }

    // Converts the result to a constant that code generation can store.
    std::optional<ConstVal> to_constant(const Value& value, SourceSpan span) {
        const Type* type = value.type;
        const auto cannot_store = [&](std::string_view what) -> std::optional<ConstVal> {
            fail(span, std::format("attributes cannot store {}", what));
            return std::nullopt;
        };
        ConstVal out;
        out.type = type;
        if (type->is_payload_enum()) {
            if (type->enum_info->variants[variant_of(value)].payload != nullptr) {
                auto payload = to_constant(value.fields()[1], span);
                if (!payload) return std::nullopt;
                out.payload = std::make_shared<ConstVal>(std::move(*payload));
            }
            const auto& slots = type->struct_info->fields;
            out.struct_fields.push_back(make_int_const(type->enum_info->backing, value.fields()[0].bits()));
            for (size_t i = 1; i < slots.size(); ++i) {
                auto slot = to_constant(make_zero(slots[i].type), span);
                if (!slot) return std::nullopt;
                out.struct_fields.push_back(std::move(*slot));
            }
        } else if (type->is_bool()) {
            out.bool_val = value.bits() != 0;
        } else if (type->is_integer()) {
            return make_int_const(type, value.bits());
        } else if (type->is_float()) {
            out.f64_val = value.num();
        } else if (type->is_string()) {
            out.str_val = value.str();
        } else if (type->is_slice()) {
            const Slice slice = value.slice();
            out.i64_val = slice.len;
            out.u64_val = static_cast<uint64_t>(slice.cap);
            out.bool_val = slice.data == &empty_;
            if (slice.data != nullptr && !out.bool_val && !locate(slice.data, StaticObject::Kind::Variable, out, span)) return std::nullopt;
        } else if (type->is_map()) {
            if (is_nil(value)) return out;
            const Map* const map = std::get<Map*>(value.data);
            const bool added = add_object(map, StaticObject::Kind::Map, out, span, [&]() -> std::optional<ConstVal> {
                ConstVal init;
                init.type = type;
                for (const MapEntry& entry : map->entries) {
                    if (!entry.live) continue;
                    for (const Value* part : {&entry.key, &entry.value}) {
                        auto converted = to_constant(*part, span);
                        if (!converted) return std::nullopt;
                        init.struct_fields.push_back(std::move(*converted));
                    }
                }
                return init;
            });
            if (!added) return std::nullopt;
        } else if (is_boxed(type)) {
            if (is_nil(value)) return out;
            if (value.ptr()->type->is_pointer()) {
                auto pointer = to_constant(*value.ptr(), span);
                if (!pointer) return std::nullopt;
                out.struct_fields.push_back(std::move(*pointer));
            } else if (!locate(value.ptr(), StaticObject::Kind::Boxed, out, span)) {
                return std::nullopt;
            }
        } else if (type->is_func()) {
            const Func func = std::get<Func>(value.data);
            if (func.closure != nullptr) return cannot_store("a closure that was made at compile time");
            out.func = func.decl;
        } else if (type->is_pointer()) {
            if (!is_nil(value) && !locate(value.ptr(), StaticObject::Kind::Variable, out, span)) return std::nullopt;
        } else if (type->is_array()) {
            if (!add_elements(value.fields(), out, span)) return std::nullopt;
        } else if (type->is_struct()) {
            for (const Value& field : value.fields()) {
                auto converted = to_constant(field, span);
                if (!converted) return std::nullopt;
                out.struct_fields.push_back(std::move(*converted));
            }
        }
        return out;
    }

    static bool equal(const Value& a, const Value& b) {
        const Type* type = a.type;
        // These are only compared with nil, which can have their type.
        if (type->is_slice() || type->is_map() || type->is_func() || is_boxed(type) || type->is_nil() ||
            b.type->is_nil()) {
            return is_nil(a) && is_nil(b);
        }
        if (type->is_float()) return a.num() == b.num();
        if (type->is_string()) return a.str() == b.str();
        if (type->is_pointer()) return a.ptr() == b.ptr();
        if (const auto* fields = std::get_if<Fields>(&a.data)) return std::ranges::equal(*fields, b.fields(), equal);
        return a.bits() == b.bits();
    }

    // How many steps it takes to compare a value like this one.
    uint64_t compare_steps(const Value& value) {
        return value.type->is_string() ? value.str().size() / 64 : cells_of(value.type) / 8;
    }

    // ---- Maps

    // Appends bytes that are equal for equal keys.
    void encode_key(std::string& out, const Value& key) {
        const auto append = [&](uint64_t bits) { out.append(reinterpret_cast<const char*>(&bits), sizeof(bits)); };
        const Type* type = key.type;
        if (type->is_float()) {
            // Maps compare floats by their bits, so a NaN is found and zeros of either sign differ.
            append(std::bit_cast<uint64_t>(key.num()));
        } else if (type->is_string()) {
            append(key.str().size());
            out += key.str();
        } else if (type->is_pointer()) {
            append(reinterpret_cast<uintptr_t>(key.ptr()));
        } else if (const auto* fields = std::get_if<Fields>(&key.data)) {
            for (const Value& field : *fields) encode_key(out, field);
        } else {
            append(key.bits());
        }
    }

    // The encoded key, or nothing on failure.
    std::optional<std::string> encode_key(const Value& key, const Type* map_type, SourceSpan span) {
        const Value converted = adapt(key, map_type->key);
        if (!step(span, 1 + compare_steps(converted))) return std::nullopt;
        std::string out;
        encode_key(out, converted);
        return out;
    }

    // The value in m[key], added as zero if it is not there.
    Value* map_slot(const Value& map, const Value& key, SourceSpan span) {
        Map* const to = std::get<Map*>(map.data);
        if (to == nullptr) {
            fail(span, "assignment to entry in nil map");
            return nullptr;
        }
        auto encoded = encode_key(key, map.type, span);
        if (!encoded) return nullptr;
        const auto [it, is_new] = to->index.try_emplace(std::move(*encoded), to->entries.size());
        if (is_new) {
            if (!allocate(span, cells_of(map.type->key) + cells_of(map.type->val) + 2)) return nullptr;
            to->entries.push_back({adapt(key, map.type->key), make_zero(map.type->val)});
        }
        return &to->entries[it->second].value;
    }

    // Evaluates m[key], and sets found.
    Result map_get(const Expr& base, const Expr& index, SourceSpan span, bool& found) {
        const auto map = eval(base);
        if (!map) return std::nullopt;
        const auto key = eval(index);
        if (!key) return std::nullopt;
        const auto encoded = encode_key(*key, map->type, span);
        if (!encoded) return std::nullopt;
        found = false;
        if (const Map* from = std::get<Map*>(map->data)) {
            if (const auto it = from->index.find(*encoded); it != from->index.end()) {
                found = true;
                return load(from->entries[it->second].value, span);
            }
        }
        return zero(map->type->val, span);
    }

    // ---- Addresses, which only read bytes

    uint64_t address_of(std::string_view bytes) {
        const uint64_t address = next_address_;
        next_address_ += (bytes.size() | 0xffff) + 1;
        addresses_.emplace(address, bytes);
        return address;
    }

    // The len bytes at address, or nothing if it did not come from address_of.
    std::optional<std::string_view> bytes_at(uint64_t address, int64_t len) const {
        if (len <= 0) return std::string_view{};
        auto it = addresses_.upper_bound(address);
        if (it == addresses_.begin()) return std::nullopt;
        --it;
        const uint64_t offset = address - it->first;
        if (offset > it->second.size() || static_cast<uint64_t>(len) > it->second.size() - offset) return std::nullopt;
        return it->second.substr(offset, static_cast<size_t>(len));
    }

    Result call_extern(const FuncDecl& func, const Fields& args, SourceSpan span) {
        const std::string_view name = func.name;
        const Type* type = res_.func_sigs.at(&func).return_type;
        const auto unknown = [&] { return unsupported(span, std::format("call '{}'", name)); };
        if (!is_provided_extern(name)) return unknown();
        const auto position = [&](size_t at) {
            return make_int(type, at == std::string_view::npos ? ~uint64_t{0} : at);
        };
        if (name == "baf_rt_count_trailing_zeros") {
            return make_int(type, static_cast<uint64_t>(std::countr_zero(args[0].bits())));
        }
        if (name == "baf_rt_compare_strings") {
            const int order = args[0].str().compare(args[1].str());
            return make_int(type, static_cast<uint64_t>(int64_t{order > 0} - int64_t{order < 0}));
        }
        const auto text = bytes_at(args[0].bits(), args[1].i64());
        if (!text) return unknown();
        if (!step(span, text->size() / 8)) return std::nullopt;
        if (name == "baf_rt_rare_pair") {
            return make_int(type, static_cast<uint64_t>(pick_rare_pair(
                                      reinterpret_cast<const uint8_t*>(text->data()),
                                      static_cast<int64_t>(text->size()))));
        }
        if (name == "baf_rt_index_pair") {
            const auto needle = bytes_at(args[2].bits(), args[3].i64());
            return needle ? Result(position(text->find(*needle))) : unknown();
        }
        const char byte = static_cast<char>(args[2].bits());
        if (name == "baf_rt_index_byte") return position(text->find(byte));
        if (name == "baf_rt_last_index_byte") return position(text->rfind(byte));
        return make_int(type, static_cast<uint64_t>(std::ranges::count(*text, byte)));
    }

    // ---- Variables

    void declare(const void* decl, Value value) {
        Local& local = frame_->locals[decl];
        if (res_.escaped_vars.contains(decl)) {
            ++memory_;
            local.at = new_cell(std::move(value));
        } else {
            local.own = std::move(value);
            local.at = &local.own;
        }
    }

    Value* find_local(const Expr& expr) const {
        if (frame_ == nullptr) return nullptr;
        const auto decl = res_.expr_var_decls.find(&expr);
        if (decl == res_.expr_var_decls.end() || decl->second == nullptr) return nullptr;
        const auto local = frame_->locals.find(decl->second);
        return local != frame_->locals.end() ? local->second.at : nullptr;
    }

    // Reports whether an element is in range, and fails if not.
    bool check_index(const Value& index, int64_t len, SourceSpan span) {
        // Also right for an unsigned index, and for a negative one.
        if (index.bits() < static_cast<uint64_t>(len)) return true;
        fail(span, std::format("index {} is out of range for length {}", show_int(index), len));
        return false;
    }

    Value* deref(const Expr& pointer) {
        const auto value = eval(pointer);
        if (!value) return nullptr;
        if (is_nil(*value)) {
            fail(pointer.span, "it uses a nil pointer");
            return nullptr;
        }
        return value->ptr();
    }

    // Where the value of expr is: a variable or a part of one if expr names one, and otherwise
    // temp, which then holds it. Null on failure.
    Value* place(const Expr& expr, Value& temp) {
        const bool is_converted = res_.iface_coercions.contains(&expr);
        if (std::holds_alternative<IdentExpr>(expr.node) && !is_converted) {
            if (Value* local = find_local(expr)) return local;
        } else if (is_converted || res_.comptime_expr_values.contains(&expr)) {
            // Not a variable.
        } else if (const auto* field = std::get_if<FieldExpr>(&expr.node)) {
            if (const auto it = res_.fields.find(field); it != res_.fields.end()) {
                const ResolvedField resolved = it->second;
                Value* const base = resolved.auto_deref ? deref(*field->base) : place(*field->base, temp);
                return base != nullptr ? &base->fields()[resolved.field_index] : nullptr;
            }
        } else if (const auto* index = std::get_if<IndexExpr>(&expr.node)) {
            const Type* base_type = type_of(*index->base);
            if (base_type != nullptr && (base_type->is_slice() || base_type->is_array())) {
                Value* const base = place(*index->base, temp);
                if (base == nullptr) return nullptr;
                Slice slice;
                if (base_type->is_slice()) {
                    slice = base->slice();
                } else {
                    slice = {base->fields().data(), static_cast<int64_t>(base_type->array_len), 0};
                }
                const auto at = eval(*index->index);
                if (!at || !check_index(*at, slice.len, expr.span)) return nullptr;
                return &slice.data[at->bits()];
            }
        } else if (const auto* unary = std::get_if<UnaryExpr>(&expr.node);
                   unary != nullptr && unary->op == TokenKind::Star) {
            return deref(*unary->operand);
        }
        auto value = eval(expr);
        if (!value) return nullptr;
        temp = std::move(*value);
        return &temp;
    }

    // ---- Expressions

    Result eval(const Expr& expr) {
        auto value = eval_unconverted(expr);
        if (!value) return std::nullopt;
        if (const auto to = res_.iface_coercions.find(&expr); to != res_.iface_coercions.end()) {
            return adapt(std::move(*value), to->second);
        }
        if (const auto to = res_.any_tuple_coercions.find(&expr); to != res_.any_tuple_coercions.end()) {
            return make_tuple(to->second, std::move(value->fields()));
        }
        return value;
    }

    Result eval_unconverted(const Expr& expr) {
        if (!step(expr.span)) return std::nullopt;
        // Locals come first: a constant one is also in comptime_expr_values.
        if (std::holds_alternative<IdentExpr>(expr.node)) {
            if (const Value* local = find_local(expr)) return load(*local, expr.span);
        }
        if (const auto known = res_.comptime_expr_values.find(&expr); known != res_.comptime_expr_values.end()) {
            if (known->second.type == nullptr) return fail(expr.span, "");
            return from_constant(known->second);
        }
        const Type* type = type_of(expr);
        if (type == nullptr) return fail(expr.span, "");
        if (const auto func = res_.func_values.find(&expr); func != res_.func_values.end()) {
            return Value{type, Func{func->second, nullptr}};
        }
        if (const auto access = res_.comptime_field_access.find(&expr); access != res_.comptime_field_access.end()) {
            const ComptimeFieldAccess field = access->second;
            const Expr& arg = *std::get<CallExpr>(expr.node).args[0];
            Value temp;
            Value* const base = field.auto_deref ? deref(arg) : place(arg, temp);
            if (base == nullptr) return std::nullopt;
            Value& at = base->fields()[field.field_index];
            return field.is_ptr_access ? Result(Value{type, &at}) : load(at, expr.span);
        }
        return std::visit([&](const auto& node) -> Result { return eval_node(expr, node, type); }, expr.node);
    }

    Result eval_node(const Expr&, const IntLitExpr& node, const Type* type) {
        if (type->is_float()) return make_float(type, static_cast<double>(node.value));
        return make_int(type, node.value);
    }
    Result eval_node(const Expr&, const FloatLitExpr& node, const Type* type) { return make_float(type, node.value); }
    Result eval_node(const Expr&, const BoolLitExpr& node, const Type* type) { return make_bool(type, node.value); }
    Result eval_node(const Expr&, const StringLitExpr& node, const Type* type) {
        return Value{type, std::string_view(node.value)};
    }
    Result eval_node(const Expr&, const NilExpr&, const Type* type) { return make_zero(type); }
    Result eval_node(const Expr& expr, const DotIdentExpr&, const Type*) { return fail(expr.span, ""); }

    Result eval_node(const Expr& expr, const IdentExpr& node, const Type*) {
        return unsupported(expr.span, std::format("use package-level variable '{}'", node.name));
    }

    Result eval_node(const Expr& expr, const FieldExpr& node, const Type* type) {
        if (const auto global = res_.qualified_globals.find(&node); global != res_.qualified_globals.end()) {
            const auto& consts = res_.packages[global->second.pkg_id].const_values;
            const auto value = consts.find(global->second.name);
            if (value != consts.end()) return from_constant(value->second);
            return unsupported(expr.span, std::format("use package-level variable '{}'", global->second.name));
        }
        if (res_.bound_methods.contains(&node)) return bind_method(node, type);
        if (!res_.fields.contains(&node)) return fail(expr.span, "");
        return read_place(expr);
    }

    Result read_place(const Expr& expr) {
        Value temp;
        const Value* const value = place(expr, temp);
        return value != nullptr ? load(*value, expr.span) : std::nullopt;
    }

    // The receiver that a method takes, from the expression it is called on.
    Result eval_receiver(const Expr& base, bool auto_addr, bool auto_deref, const Type* type) {
        if (auto_addr) {
            Value temp;
            Value* const at = place(base, temp);
            if (at == nullptr) return std::nullopt;
            // The type checker allows only a variable, so this never points to temp.
            return at == &temp ? Result(Value{type, new_cell(std::move(temp))}) : Result(Value{type, at});
        }
        if (auto_deref) {
            const Value* const at = deref(base);
            return at != nullptr ? load(*at, base.span) : std::nullopt;
        }
        return eval(base);
    }

    Result bind_method(const FieldExpr& node, const Type* type) {
        const BoundMethodInfo method = res_.bound_methods.at(&node);
        auto receiver = eval_receiver(*node.base, method.auto_addr, method.auto_deref,
                                      res_.func_sigs.at(method.func).receiver_type);
        if (!receiver) return std::nullopt;
        Closure& closure = closures_.emplace_back();
        closure.method = method.func;
        closure.receiver = std::move(*receiver);
        return Value{type, Func{nullptr, &closure}};
    }

    Result eval_node(const Expr& expr, const GenericInstExpr& node, const Type* type) {
        const auto* field = std::get_if<FieldExpr>(&node.target->node);
        if (field == nullptr || !res_.bound_methods.contains(field)) return fail(expr.span, "");
        return bind_method(*field, type);
    }

    Result eval_node(const Expr&, const FuncLitExpr& node, const Type* type) {
        Closure& closure = closures_.emplace_back();
        ++memory_;
        closure.lit = &node;
        closure.declared_in = frame_ != nullptr ? frame_->func : nullptr;
        closure.return_type = type->func_return;
        if (const auto captures = res_.closure_captures.find(&node); captures != res_.closure_captures.end()) {
            for (const ClosureCapture& capture : captures->second) {
                if (frame_ == nullptr) break;
                const auto local = frame_->locals.find(capture.decl_node);
                if (local != frame_->locals.end()) closure.captures.emplace_back(capture.decl_node, local->second.at);
            }
        }
        return Value{type, Func{nullptr, &closure}};
    }

    Result eval_node(const Expr& expr, const UnaryExpr& node, const Type* type) {
        if (node.op == TokenKind::Star) return read_place(expr);
        if (node.op == TokenKind::Amp) {
            Value temp;
            Value* const at = place(*node.operand, temp);
            if (at == nullptr) return std::nullopt;
            if (at != &temp) return Value{type, at};
            if (!allocate(expr.span, cells_of(temp.type))) return std::nullopt;
            return Value{type, new_cell(std::move(temp))};
        }
        auto value = eval(*node.operand);
        if (!value) return std::nullopt;
        if (node.op == TokenKind::Bang) return make_bool(type, value->bits() == 0);
        if (node.op != TokenKind::Minus) return value;
        return value->type->is_float() ? make_float(type, -value->num()) : make_int(type, 0 - value->bits());
    }

    Result eval_node(const Expr& expr, const BinaryExpr& node, const Type* type) {
        const auto lhs = eval(*node.lhs);
        if (!lhs) return std::nullopt;
        if (node.op == TokenKind::AndAnd || node.op == TokenKind::OrOr) {
            return (lhs->bits() != 0) == (node.op == TokenKind::OrOr) ? lhs : eval(*node.rhs);
        }
        const auto rhs = eval(*node.rhs);
        if (!rhs) return std::nullopt;
        switch (node.op) {
        case TokenKind::Eq:
        case TokenKind::Neq:
            if (!step(expr.span, compare_steps(*lhs))) return std::nullopt;
            return make_bool(type, equal(*lhs, *rhs) == (node.op == TokenKind::Eq));
        case TokenKind::Lt:
        case TokenKind::Le:
        case TokenKind::Gt:
        case TokenKind::Ge:
            if (lhs->type->is_string()) return make_bool(type, compare(node.op, lhs->str(), rhs->str()));
            if (lhs->type->is_float()) return make_bool(type, compare(node.op, lhs->num(), rhs->num()));
            if (lhs->type->is_signed()) return make_bool(type, compare(node.op, lhs->i64(), rhs->i64()));
            return make_bool(type, compare(node.op, lhs->bits(), rhs->bits()));
        default: return arithmetic(node.op, *lhs, *rhs, expr.span);
        }
    }

    Result arithmetic(TokenKind op, const Value& lhs, const Value& rhs, SourceSpan span) {
        const Type* type = lhs.type;
        if (type->is_string()) {
            std::string text;
            text.reserve(lhs.str().size() + rhs.str().size());
            text.append(lhs.str()).append(rhs.str());
            return make_string(type, std::move(text), span);
        }
        if (type->is_float()) {
            switch (op) {
            case TokenKind::Plus: return make_float(type, lhs.num() + rhs.num());
            case TokenKind::Minus: return make_float(type, lhs.num() - rhs.num());
            case TokenKind::Star: return make_float(type, lhs.num() * rhs.num());
            default: return make_float(type, lhs.num() / rhs.num());
            }
        }
        const uint64_t a = lhs.bits();
        const uint64_t b = rhs.bits();
        switch (op) {
        case TokenKind::Plus: return make_int(type, a + b);
        case TokenKind::Minus: return make_int(type, a - b);
        case TokenKind::Star: return make_int(type, a * b);
        case TokenKind::Amp: return make_int(type, a & b);
        case TokenKind::Pipe: return make_int(type, a | b);
        case TokenKind::Caret: return make_int(type, a ^ b);
        default: break;
        }
        std::string_view error;
        const auto folded = fold_int_binary(op, type, a, b, error);
        if (!folded) return fail(span, std::string(error));
        return Value{type, type->is_signed() ? static_cast<uint64_t>(folded->i64_val) : folded->u64_val};
    }

    Result eval_node(const Expr& expr, const StructLitExpr& node, const Type* type) {
        auto out = zero(type, expr.span);
        if (!out) return std::nullopt;
        const StructInfo& info = *type->struct_info;
        for (size_t i = 0; i < node.fields.size(); ++i) {
            const auto& field = node.fields[i];
            const size_t index = field.name ? info.field_map.at(*field.name) : i;
            auto value = eval(*field.value);
            if (!value) return std::nullopt;
            out->fields()[index] = adapt(std::move(*value), info.fields[index].type);
        }
        return out;
    }

    Result eval_node(const Expr& expr, const SliceLitExpr& node, const Type* type) {
        const auto len = static_cast<int64_t>(node.elems.size());
        Value* const data = new_array(type->elem, len, expr.span);
        if (data == nullptr) return std::nullopt;
        for (size_t i = 0; i < node.elems.size(); ++i) {
            auto value = eval(*node.elems[i]);
            if (!value) return std::nullopt;
            data[i] = adapt(std::move(*value), type->elem);
        }
        return Value{type, Slice{data, len, len}};
    }

    Result eval_node(const Expr& expr, const ArrayLitExpr& node, const Type* type) {
        auto out = zero(type, expr.span);
        if (!out) return std::nullopt;
        for (size_t i = 0; i < node.elems.size(); ++i) {
            auto value = eval(*node.elems[i]);
            if (!value) return std::nullopt;
            out->fields()[i] = adapt(std::move(*value), type->elem);
        }
        return out;
    }

    Result eval_node(const Expr& expr, const SliceConvExpr& node, const Type* type) {
        auto value = eval(*node.arg);
        if (!value || !value->type->is_string()) return value ? Result(adapt(std::move(*value), type)) : std::nullopt;
        const std::string_view text = value->str();
        Value* const data = new_array(type->elem, static_cast<int64_t>(text.size()), expr.span);
        if (data == nullptr) return std::nullopt;
        for (size_t i = 0; i < text.size(); ++i) data[i].data = uint64_t{static_cast<uint8_t>(text[i])};
        return Value{type, Slice{data, static_cast<int64_t>(text.size()), static_cast<int64_t>(text.size())}};
    }

    Result eval_node(const Expr& expr, const MapLitExpr& node, const Type* type) {
        Value map{type, &maps_.emplace_back()};
        ++memory_;
        for (const auto& entry : node.entries) {
            const auto key = eval(*entry.key);
            if (!key) return std::nullopt;
            auto value = eval(*entry.val);
            if (!value) return std::nullopt;
            Value* const slot = map_slot(map, *key, expr.span);
            if (slot == nullptr) return std::nullopt;
            store(*slot, adapt(std::move(*value), type->val));
        }
        return map;
    }

    Result eval_node(const Expr& expr, const NewExpr&, const Type* type) {
        if (!allocate(expr.span, cells_of(type->elem))) return std::nullopt;
        return Value{type, new_cell(make_zero(type->elem))};
    }

    Result eval_node(const Expr& expr, const MakeExpr& node, const Type* type) {
        std::vector<int64_t> sizes;
        for (const auto& arg : node.args) {
            const auto size = eval(*arg);
            if (!size) return std::nullopt;
            sizes.push_back(size->i64());
        }
        if (type->is_map()) {
            ++memory_;
            return Value{type, &maps_.emplace_back()};
        }
        const int64_t len = sizes[0];
        const int64_t cap = sizes.size() > 1 ? sizes[1] : len;
        if (len < 0 || cap < len) {
            return fail(expr.span, std::format("invalid slice make(len={}, cap={})", len, cap));
        }
        Value* const data = new_array(type->elem, cap, expr.span);
        return data != nullptr ? Result(Value{type, Slice{data, len, cap}}) : std::nullopt;
    }

    Result eval_node(const Expr& expr, const IndexExpr& node, const Type* type) {
        const Type* base_type = type_of(*node.base);
        if (base_type->is_map()) {
            bool found = false;
            return map_get(*node.base, *node.index, expr.span, found);
        }
        if (!base_type->is_string()) return read_place(expr);
        const auto base = eval(*node.base);
        if (!base) return std::nullopt;
        const auto index = eval(*node.index);
        if (!index || !check_index(*index, static_cast<int64_t>(base->str().size()), expr.span)) return std::nullopt;
        return make_int(type, static_cast<uint8_t>(base->str()[index->bits()]));
    }

    Result eval_node(const Expr& expr, const SliceExpr& node, const Type* type) {
        const Type* base_type = type_of(*node.base);
        std::string_view text;
        Slice slice;
        if (base_type->is_array()) {
            Value temp;
            Value* const base = place(*node.base, temp);
            if (base == nullptr) return std::nullopt;
            if (base == &temp) return fail(expr.span, "");
            const auto len = static_cast<int64_t>(base_type->array_len);
            slice = {len != 0 ? base->fields().data() : &empty_, len, len};
        } else {
            const auto base = eval(*node.base);
            if (!base) return std::nullopt;
            if (base_type->is_string()) {
                text = base->str();
                slice.len = slice.cap = static_cast<int64_t>(text.size());
            } else {
                slice = base->slice();
            }
        }
        int64_t low = 0;
        int64_t high = slice.len;
        for (const auto& [bound, out] : {std::pair{node.low.get(), &low}, std::pair{node.high.get(), &high}}) {
            if (bound == nullptr) continue;
            const auto value = eval(*bound);
            if (!value) return std::nullopt;
            *out = value->i64();
        }
        if (low < 0 || low > high || high > slice.cap) {
            return fail(expr.span, std::format("slice bounds are out of range for length {}", slice.cap));
        }
        if (base_type->is_string()) {
            return Value{type, text.substr(static_cast<size_t>(low), static_cast<size_t>(high - low))};
        }
        if (slice.data != nullptr) slice.data = slice.cap == low ? &empty_ : slice.data + low;
        return Value{type, Slice{slice.data, high - low, slice.cap - low}};
    }

    Result eval_node(const Expr&, const TryExpr& node, const Type* type) {
        auto value = eval(*node.operand);
        if (!value) return std::nullopt;
        const bool is_tuple = value->type->is_tuple();
        Value& error = is_tuple ? value->fields().back() : *value;
        if (!is_nil(error)) return leave(return_error(std::move(error)));
        return is_tuple ? drop_last(std::move(*value), type) : make_zero(res_.types.void_t());
    }

    Flow return_error(Value error) {
        const Type* type = frame_->return_type;
        Value result = make_zero(type);
        if (type->is_tuple()) {
            result.fields().back() = adapt(std::move(error), type->tuple_elems.back());
        } else {
            result = adapt(std::move(error), type);
        }
        frame_->result = std::move(result);
        return Flow::Return;
    }

    Result eval_node(const Expr& expr, const CatchExpr& node, const Type* type) {
        auto value = eval(*node.lhs);
        if (!value) return std::nullopt;
        const bool is_tuple = value->type->is_tuple();
        Value& error = is_tuple ? value->fields().back() : *value;
        if (!is_nil(error)) {
            declare(&expr, std::move(error));
            if (const Flow flow = exec(*node.handler); flow != Flow::Next) return leave(flow);
            return make_zero(type);
        }
        return is_tuple ? drop_last(std::move(*value), type) : make_zero(res_.types.void_t());
    }

    Result eval_node(const Expr& expr, const OrExpr& node, const Type* type) {
        const OrExprInfo info = res_.or_exprs.at(&expr);
        Result value;
        bool is_ok = false;
        if (info.kind == OrKind::MapLookup) {
            const auto& index = std::get<IndexExpr>(node.lhs->node);
            value = map_get(*index.base, *index.index, expr.span, is_ok);
        } else {
            value = eval(*node.lhs);
        }
        if (!value) return std::nullopt;
        if (info.kind == OrKind::Ptr) {
            is_ok = !is_nil(*value);
        } else if (info.kind == OrKind::Bool) {
            is_ok = (value->type->is_tuple() ? value->fields().back() : *value).bits() != 0;
        }
        if (is_ok) {
            return info.kind == OrKind::Bool && value->type->is_tuple() ? drop_last(std::move(*value), type) : value;
        }
        if (node.fallback_expr) {
            auto fallback = eval(*node.fallback_expr);
            return fallback ? Result(adapt(std::move(*fallback), type)) : std::nullopt;
        }
        if (const Flow flow = exec(*node.fallback_block); flow != Flow::Next) return leave(flow);
        return make_zero(type);
    }

    // ---- Calls

    Result eval_node(const Expr& expr, const CallExpr& call, const Type* type) {
        const auto it = res_.calls.find(&call);
        if (it == res_.calls.end()) return fail(expr.span, "");
        const ResolvedCall resolved = it->second;
        switch (resolved.kind) {
        case CallKind::DirectFunc:
        case CallKind::Method:
        case CallKind::InterfaceCall:
        case CallKind::ClosureCall: {
            auto prepared = prepare_call(expr, call, resolved);
            return prepared ? invoke(std::move(*prepared)) : std::nullopt;
        }
        case CallKind::BuiltinFmtSprintf: return eval_sprintf(expr, call, type);
        case CallKind::BuiltinPanic: return eval_panic(expr, call);
        default:
            if (!is_comptime_call(resolved)) {
                return unsupported(expr.span, std::format("call '{}'", called_name(call)));
            }
            return eval_builtin(expr, call, resolved, type);
        }
    }

    // Evaluates what a call needs, in the order a program does.
    std::optional<Call> prepare_call(const Expr& expr, const CallExpr& call, const ResolvedCall& resolved) {
        Call out;
        out.span = expr.span;
        const std::vector<const Type*>* params = nullptr;
        if (resolved.kind == CallKind::ClosureCall) {
            const auto callee = eval(*call.callee);
            if (!callee) return std::nullopt;
            out.func = std::get<Func>(callee->data);
            if (is_nil(*callee)) return fail(expr.span, "it calls a nil function");
            params = &callee->type->func_params;
        } else if (resolved.kind == CallKind::DirectFunc) {
            out.func.decl = resolved.func;
            params = &res_.func_sigs.at(resolved.func).params;
        } else {
            const Expr* callee = call.callee.get();
            if (const auto* generic = std::get_if<GenericInstExpr>(&callee->node)) callee = generic->target.get();
            const Expr& base = *std::get<FieldExpr>(callee->node).base;
            const bool is_method = resolved.kind == CallKind::Method;
            const Type* receiver_type = is_method ? res_.func_sigs.at(resolved.func).receiver_type : type_of(base);
            auto receiver = eval_receiver(base, resolved.receiver_auto_addr, resolved.receiver_auto_deref,
                                          receiver_type);
            if (!receiver) return std::nullopt;
            if (is_method) {
                out.func.decl = resolved.func;
                params = &res_.func_sigs.at(resolved.func).params;
                out.args.push_back(std::move(*receiver));
            } else {
                const InterfaceMethodSig& method = resolved.iface_type->interface_info->methods[resolved.iface_method_index];
                if (!bind_dynamic(*receiver, method.name, expr.span, out)) return std::nullopt;
                params = &method.params;
            }
        }

        if (call.args.size() == 1 && params->size() > 1 && type_of(*call.args[0])->is_tuple()) {
            auto tuple = eval(*call.args[0]);
            if (!tuple) return std::nullopt;
            for (size_t i = 0; i < params->size(); ++i) {
                out.args.push_back(adapt(std::move(tuple->fields()[i]), (*params)[i]));
            }
            return out;
        }
        for (size_t i = 0; i < call.args.size(); ++i) {
            auto arg = eval(*call.args[i]);
            if (!arg) return std::nullopt;
            out.args.push_back(adapt(std::move(*arg), i < params->size() ? (*params)[i] : nullptr));
        }
        return out;
    }

    // Sets the function and receiver of a call to a method of the value in an interface.
    bool bind_dynamic(const Value& interface, const std::string& method, SourceSpan span, Call& out) {
        if (is_nil(interface)) {
            fail(span, std::format("it calls method '{}' of a nil interface", method));
            return false;
        }
        const Value& value = *interface.ptr();
        const Type* base = value.type->is_pointer() ? value.type->elem : value.type;
        out.func.decl = base->type_methods().at(method);
        if (!value.type->is_pointer() || res_.func_sigs.at(out.func.decl).receiver_type->is_pointer()) {
            out.args.push_back(value);
            return true;
        }
        if (is_nil(value)) {
            fail(span, "it uses a nil pointer");
            return false;
        }
        out.args.push_back(*value.ptr());
        return true;
    }

    Result invoke(Call call) {
        const Closure* const closure = call.func.closure;
        if (closure != nullptr && closure->loop != nullptr) return run_loop_body(*closure->loop, std::move(call));
        const FuncDecl* func = call.func.decl;
        if (closure != nullptr && closure->method != nullptr) {
            func = closure->method;
            call.args.insert(call.args.begin(), closure->receiver);
        }

        Frame frame;
        frame.caller = frame_;
        frame.call_span = call.span;
        const std::vector<Param>* params = nullptr;
        const BlockStmt* body = nullptr;
        size_t next_arg = 0;
        const auto bind = [&](const void* decl) { declare(decl, std::move(call.args[next_arg++])); };
        if (func != nullptr) {
            if (func->is_extern) return call_extern(*func, call.args, call.span);
            if (func->is_intrinsic) return unsupported(call.span, std::format("call '{}'", func->name));
            if (auto problem = prepare_(*func)) return fail(call.span, std::move(*problem));
            frame.func = func;
            frame.return_type = res_.func_sigs.at(func).return_type;
            params = &func->params;
            body = func->body.get();
        } else {
            frame.func = closure->declared_in;
            frame.return_type = closure->return_type;
            for (const auto& [decl, cell] : closure->captures) frame.locals[decl].at = cell;
            params = &closure->lit->params;
            body = closure->lit->body.get();
        }
        const bool has_receiver = func != nullptr && func->receiver.has_value();
        if (call.args.size() != params->size() + (has_receiver ? 1 : 0)) return fail(call.span, "");
        if (depth_ == kMaxDepth || stack_is_full()) return fail(call.span, "its calls nest too deeply");

        ++depth_;
        frame_ = &frame;
        if (has_receiver) bind(&func->receiver.value());
        for (const Param& param : *params) bind(&param);
        Flow flow = Flow::Return;
        if (body != nullptr) {
            flow = exec(*body);
        } else if (func == nullptr) {
            auto value = eval(*closure->lit->body_expr);
            if (value) {
                frame.result = adapt(std::move(*value), frame.return_type);
            } else {
                flow = unwind();
            }
        }
        while (flow != Flow::Fail && !frame.defers.empty()) {
            Call deferred = std::move(frame.defers.back());
            frame.defers.pop_back();
            if (!invoke(std::move(deferred))) flow = Flow::Fail;
        }
        frame_ = frame.caller;
        --depth_;
        if (flow == Flow::Fail) return std::nullopt;
        if (frame.return_type == nullptr || frame.return_type->is_void()) return make_zero(res_.types.void_t());
        return std::move(frame.result);
    }

    Result run_loop_body(LoopBody& loop, Call call) {
        using State = LoopBody::State;
        if (loop.state != State::Ready) {
            return fail(call.span, loop.state == State::Running ? "an iterator calls its loop body from itself"
                                   : loop.state == State::Stopped ? "an iterator goes on after its loop ended"
                                                                  : "an iterator is used after its loop");
        }
        loop.state = State::Running;
        Frame* const caller = std::exchange(frame_, loop.frame);
        const ForRangeStmt& node = *loop.node;
        if (node.has_key && !call.args.empty()) declare(loop.stmt, std::move(call.args[0]));
        if (node.val_name && call.args.size() > 1) declare(&node.val_name, std::move(call.args[1]));
        const Flow flow = exec(*node.body);
        frame_ = caller;
        if (flow == Flow::Fail) return std::nullopt;
        const bool goes_on = flow == Flow::Next || flow == Flow::Continue;
        loop.state = goes_on ? State::Ready : State::Stopped;
        loop.flow = goes_on || flow == Flow::Break ? Flow::Next : flow;
        return make_bool(res_.types.bool_t(), goes_on);
    }

    Result eval_builtin(const Expr& expr, const CallExpr& call, const ResolvedCall& resolved, const Type* type) {
        if (resolved.kind == CallKind::BuiltinEnumName) {
            const Expr& base = *std::get<FieldExpr>(call.callee->node).base;
            const auto value = eval_receiver(base, false, resolved.receiver_auto_deref, nullptr);
            if (!value) return std::nullopt;
            const uint64_t tag = value->type->is_payload_enum() ? variant_of(*value) : value->bits();
            for (const EnumVariantInfo& variant : resolved.conversion_target->enum_info->variants) {
                const bool is_signed = value->type->is_signed();
                if ((is_signed ? static_cast<uint64_t>(variant.i64_val) : variant.u64_val) == tag) {
                    return Value{type, std::string_view(variant.name)};
                }
            }
            return make_zero(type);
        }
        if (resolved.kind == CallKind::BuiltinLen) {
            Value temp;
            const Value* const value = place(*call.args[0], temp);
            if (value == nullptr) return std::nullopt;
            uint64_t len = 0;
            if (value->type->is_string()) len = value->str().size();
            else if (value->type->is_slice()) len = static_cast<uint64_t>(value->slice().len);
            else if (value->type->is_array()) len = value->type->array_len;
            else if (const Map* map = std::get<Map*>(value->data)) len = map->index.size();
            return make_int(type, len);
        }

        Fields args;
        for (const auto& arg : call.args) {
            auto value = eval(*arg);
            if (!value) return std::nullopt;
            args.push_back(std::move(*value));
        }
        switch (resolved.kind) {
        case CallKind::BuiltinCap: return make_int(type, static_cast<uint64_t>(args[0].slice().cap));
        case CallKind::BuiltinAppend: return append(expr, call.spread, std::move(args), type);
        case CallKind::BuiltinGrow: {
            const int64_t count = args[1].i64();
            if (count < 0) return fail(expr.span, std::format("invalid grow count {}", count));
            if (args[0].type->is_map()) {
                if (is_nil(args[0])) return fail(expr.span, "grow of nil map");
                return make_zero(res_.types.void_t());
            }
            const Slice slice = args[0].slice();
            if (count <= slice.cap - slice.len) return std::move(args[0]);
            if (count > static_cast<int64_t>(kMaxCells)) return fail(expr.span, "it uses too much memory");
            return resize(slice, slice.len + count, type, expr.span);
        }
        case CallKind::BuiltinDelete: {
            Map* const map = std::get<Map*>(args[0].data);
            const auto key = encode_key(args[1], args[0].type, expr.span);
            if (!key) return std::nullopt;
            if (map != nullptr) {
                if (const auto it = map->index.find(*key); it != map->index.end()) {
                    map->entries[it->second].live = false;
                    map->index.erase(it);
                }
            }
            return make_zero(res_.types.void_t());
        }
        case CallKind::BuiltinCopy: {
            const Slice to = args[0].slice();
            const auto from = elements(args[1], to.len, expr.span);
            if (!from) return std::nullopt;
            for (size_t i = 0; i < from->size(); ++i) store(to.data[i], Value((*from)[i]));
            return make_int(type, from->size());
        }
        case CallKind::BuiltinUnbox: {
            const Type* target = resolved.conversion_target;
            const bool matches = holds(args[0], target);
            Fields out;
            out.push_back(matches ? unbox(args[0], target) : make_zero(target));
            out.push_back(make_bool(res_.types.bool_t(), matches));
            return Value{type, std::move(out)};
        }
        case CallKind::Conversion: return convert(std::move(args[0]), resolved.conversion_target, expr.span);
        case CallKind::EnumConstruct: {
            const Type* target = resolved.conversion_target;
            const size_t variant = resolved.iface_method_index;
            return make_enum(target, variant, adapt(std::move(args[0]), target->enum_info->variants[variant].payload));
        }
        case CallKind::BuiltinEnumFrom: {
            const Type* target = resolved.conversion_target;
            Fields out{make_zero(target), make_bool(res_.types.bool_t(), false)};
            const auto number = [](const Type* type, uint64_t bits) -> __int128 {
                return type->is_signed() ? static_cast<__int128>(static_cast<int64_t>(bits)) : static_cast<__int128>(bits);
            };
            for (const EnumVariantInfo& variant : target->enum_info->variants) {
                const uint64_t bits = target->is_signed() ? static_cast<uint64_t>(variant.i64_val) : variant.u64_val;
                if (number(target, bits) != number(args[0].type, args[0].bits())) continue;
                out[0] = Value{target, bits};
                out[1].data = uint64_t{1};
                break;
            }
            return Value{type, std::move(out)};
        }
        case CallKind::IntrinsicSqrtF64: return make_float(type, std::sqrt(args[0].num()));
        case CallKind::IntrinsicStrDataAddr: return make_int(type, address_of(args[0].str()));
        case CallKind::IntrinsicSliceDataAddr: {
            const auto bytes = to_string(args[0], expr.span);
            return bytes ? Result(make_int(type, address_of(bytes->str()))) : std::nullopt;
        }
        case CallKind::IntrinsicRawLoad:
        case CallKind::IntrinsicRawLoadUnaligned: {
            const int64_t size = static_cast<int64_t>(type->bit_width() / 8);
            const auto bytes = type->is_plain_integer() ? bytes_at(args[0].bits(), size) : std::nullopt;
            if (!bytes) return unsupported(expr.span, "read this address");
            uint64_t bits = 0; // every target is little-endian
            for (size_t i = 0; i < bytes->size(); ++i) bits |= uint64_t{static_cast<uint8_t>((*bytes)[i])} << (8 * i);
            return make_int(type, bits);
        }
        case CallKind::IntrinsicStrFromBytes: return to_string(args[0], expr.span);
        case CallKind::IntrinsicSizeOf:
        case CallKind::IntrinsicAlignOf: {
            const auto layout = layout_of(res_.func_sigs.at(resolved.func).type_args[0]);
            return make_int(type, resolved.kind == CallKind::IntrinsicSizeOf ? layout.size : layout.align);
        }
        case CallKind::IntrinsicLikely:
        case CallKind::IntrinsicUnlikely: return std::move(args[0]);
        // Nothing else runs at the same time, so these are ordinary accesses.
        case CallKind::IntrinsicAtomicLoad:
        case CallKind::IntrinsicAtomicStore:
        case CallKind::IntrinsicAtomicSwap:
        case CallKind::IntrinsicAtomicAdd:
        case CallKind::IntrinsicAtomicCompareAndSwap: {
            if (is_nil(args[0])) return fail(expr.span, "it uses a nil pointer");
            Value& at = *args[0].ptr();
            Value old = at;
            switch (resolved.kind) {
            case CallKind::IntrinsicAtomicLoad: return old;
            case CallKind::IntrinsicAtomicStore:
                at = adapt(std::move(args[1]), old.type);
                return make_zero(res_.types.void_t());
            case CallKind::IntrinsicAtomicSwap: at = adapt(std::move(args[1]), old.type); return old;
            case CallKind::IntrinsicAtomicAdd: at = make_int(old.type, old.bits() + args[1].bits()); return at;
            default: {
                const bool swaps = equal(old, args[1]);
                if (swaps) at = adapt(std::move(args[2]), old.type);
                return make_bool(type, swaps);
            }
            }
        }
        case CallKind::IntrinsicAtomicFence:
        case CallKind::IntrinsicAtomicSpinHint: return make_zero(res_.types.void_t());
        case CallKind::IntrinsicMulHigh:
            return make_int(type, static_cast<uint64_t>((static_cast<unsigned __int128>(args[0].bits()) * args[1].bits()) >> 64));
        case CallKind::IntrinsicAddHigh: return make_int(type, args[0].bits() + args[1].bits() < args[0].bits() ? 1 : 0);
        case CallKind::IntrinsicLeadingZeros: return make_int(type, static_cast<uint64_t>(std::countl_zero(args[0].bits())));
        case CallKind::IntrinsicTrailingZeros: return make_int(type, static_cast<uint64_t>(std::countr_zero(args[0].bits())));
        case CallKind::IntrinsicCountOnes: return make_int(type, static_cast<uint64_t>(std::popcount(args[0].bits())));
        case CallKind::IntrinsicBitCast: return bit_cast(args[0], type, expr.span);
        default: return fail(expr.span, "");
        }
    }

    // The first limit elements of a slice, or bytes of a string.
    std::optional<Fields> elements(const Value& from, int64_t limit, SourceSpan span) {
        Fields out;
        if (from.type->is_string()) {
            const std::string_view text = from.str().substr(0, static_cast<size_t>(std::max<int64_t>(limit, 0)));
            if (!step(span, text.size() / 8)) return std::nullopt;
            for (const char c : text) out.push_back({res_.types.u8_t(), uint64_t{static_cast<uint8_t>(c)}});
            return out;
        }
        const Slice slice = from.slice();
        const int64_t len = std::min(slice.len, limit);
        if (len <= 0) return out;
        if (!step(span, static_cast<uint64_t>(len) * cells_of(from.type->elem) / 8)) return std::nullopt;
        out.assign(slice.data, slice.data + len);
        return out;
    }

    Result resize(const Slice& slice, int64_t cap, const Type* type, SourceSpan span) {
        Value* const data = new_array(type->elem, cap, span);
        if (data == nullptr) return std::nullopt;
        std::copy(slice.data, slice.data + slice.len, data);
        return Value{type, Slice{data, slice.len, cap}};
    }

    Result append(const Expr& expr, bool spread, Fields args, const Type* type) {
        Fields added;
        if (spread) {
            auto from = elements(args[1], INT64_MAX, expr.span);
            if (!from) return std::nullopt;
            added = std::move(*from);
        } else {
            added.assign(std::make_move_iterator(args.begin() + 1), std::make_move_iterator(args.end()));
        }
        Slice slice = args[0].slice();
        // Grows as the runtime does, so that cap() is the same.
        const auto make_room = [&](size_t count) {
            const auto needed = static_cast<int64_t>(count);
            if (needed <= slice.cap - slice.len) return true;
            const int64_t cap = std::max(slice.cap > 0 ? slice.cap * 2 : 4, slice.len + needed);
            const auto grown = resize(slice, cap, type, expr.span);
            if (grown) slice = grown->slice();
            return grown.has_value();
        };
        if (spread && !make_room(added.size())) return std::nullopt;
        for (Value& value : added) {
            if (!make_room(1)) return std::nullopt;
            store(slice.data[slice.len++], adapt(std::move(value), type->elem));
        }
        return Value{type, slice};
    }

    Result to_string(const Value& bytes, SourceSpan span) {
        if (bytes.type->is_slice() && !bytes.type->elem->is_integer()) {
            return unsupported(span, "take the address of these elements");
        }
        const Slice slice = bytes.slice();
        std::string text;
        if (!step(span, static_cast<uint64_t>(slice.len) / 8)) return std::nullopt;
        for (int64_t i = 0; i < slice.len; ++i) text += static_cast<char>(slice.data[i].bits());
        return make_string(res_.types.string_t(), std::move(text), span);
    }

    Result convert(Value value, const Type* to, SourceSpan span) {
        const Type* from = value.type;
        if (from == to) return value;
        if (is_boxed(to)) return adapt(std::move(value), to);
        if (to->is_string() && from->is_slice()) return to_string(value, span);
        if (from->is_float() && to->is_integer()) {
            const double truncated = std::trunc(value.num());
            const int bits = static_cast<int>(to->bit_width()) - (to->is_signed() ? 1 : 0);
            const double limit = std::ldexp(1.0, bits);
            if (!(truncated < limit && truncated >= (to->is_signed() ? -limit : 0.0))) {
                return fail(span, std::format("a number is out of range for '{}'", to->name));
            }
            return Value{to, truncated < 0 ? static_cast<uint64_t>(static_cast<int64_t>(truncated))
                                           : static_cast<uint64_t>(truncated)};
        }
        if (from->is_float() && to->is_float()) return make_float(to, value.num());
        if (from->is_integer() && to->is_float()) {
            // Rounds once, also to a float of 32 bits.
            const bool is_signed = from->is_signed();
            if (to->bit_width() == 32) {
                return Value{to, static_cast<double>(is_signed ? static_cast<float>(value.i64())
                                                               : static_cast<float>(value.bits()))};
            }
            return Value{to, is_signed ? static_cast<double>(value.i64()) : static_cast<double>(value.bits())};
        }
        if (from->is_integer() && to->is_integer()) return make_int(to, value.bits());
        value.type = to;
        return value;
    }

    Result bit_cast(const Value& value, const Type* to, SourceSpan span) {
        const Type* from = value.type;
        if (!from->is_numeric() || !to->is_numeric()) {
            return unsupported(span, std::format("cast the bits of '{}' to '{}'", from->name, to->name));
        }
        const bool wide = from->bit_width() == 64;
        uint64_t bits = 0;
        if (from->is_integer()) bits = value.bits();
        else if (wide) bits = std::bit_cast<uint64_t>(value.num());
        else bits = std::bit_cast<uint32_t>(static_cast<float>(value.num()));
        if (to->is_integer()) return make_int(to, bits);
        return Value{to, wide ? std::bit_cast<double>(bits)
                              : static_cast<double>(std::bit_cast<float>(static_cast<uint32_t>(bits)))};
    }

    // Whether the value in an interface or any is of type target, or implements it.
    bool holds(const Value& boxed, const Type* target) const {
        if (is_nil(boxed)) return false;
        const Type* dynamic = boxed.ptr()->type;
        if (!target->is_interface()) return dynamic == target;
        const size_t pkg_id = frame_ != nullptr && frame_->func != nullptr ? res_.func_sigs.at(frame_->func).pkg_id
                                                                           : any_package_id;
        return type_satisfies_interface(dynamic, target, res_, pkg_id);
    }

    static Value unbox(const Value& boxed, const Type* target) {
        return is_boxed(target) ? Value{target, boxed.ptr()} : *boxed.ptr();
    }

    Result eval_panic(const Expr& expr, const CallExpr& call) {
        const auto value = eval(*call.args[0]);
        if (!value) return std::nullopt;
        std::string message;
        if (value->type->is_string()) {
            message = value->str();
        } else if (is_nil(*value)) {
            message = "nil";
        } else if (value->type->is_interface()) {
            Call method;
            method.span = expr.span;
            if (!bind_dynamic(*value, "error", expr.span, method)) return std::nullopt;
            const auto text = invoke(std::move(method));
            if (!text) return std::nullopt;
            message = text->str();
        } else if (!format_value(message, *value, 'v', {}, expr.span)) {
            return std::nullopt;
        }
        panicked_ = true;
        return fail(expr.span, std::move(message));
    }

    // ---- Formatting, as the runtime does it

    // Returns false on failure.
    bool format_value(std::string& out, const Value& value, char verb, const FormatSpec& spec, SourceSpan span) {
        const Type* type = value.type;
        if (type->is_float()) {
            unsupported(span, "format a float");
            return false;
        }
        const bool is_string = type->is_string();
        if (verb == 'v' || (verb == 's' && !is_string)) {
            if (is_string) out += value.str();
            else if (type->is_bool()) out += value.bits() != 0 ? "true" : "false";
            else if (type->is_integer()) out += show_int(value);
            else out += std::format("<{}>", is_nil(value) && !type->is_pointer() ? "nil" : type->name);
            return true;
        }
        if (verb == 's' || verb == 't') {
            if (verb == 't' && !type->is_bool()) {
                unsupported(span, std::format("format a value of type '{}' with '%t'", type->name));
                return false;
            }
            std::string_view text = is_string ? value.str() : value.bits() != 0 ? "true" : "false";
            if (spec.prec >= 0) text = text.substr(0, static_cast<size_t>(spec.prec));
            pad(out, text, spec);
            return true;
        }
        if (!type->is_integer() || verb == 'f' || verb == 'g') {
            unsupported(span, std::format("format a value of type '{}' with '%{}'", type->name, verb));
            return false;
        }
        const bool negative = verb == 'd' && type->is_signed() && value.i64() < 0;
        format_int(out, negative ? 0 - value.bits() : value.bits(), negative, verb, spec);
        return true;
    }

    Result eval_sprintf(const Expr& expr, const CallExpr& call, const Type* type) {
        Fields args;
        for (const auto& arg : call.args) {
            auto value = eval(*arg);
            if (!value) return std::nullopt;
            args.push_back(std::move(*value));
        }
        const std::string_view format = args[0].str();
        args.erase(args.begin());
        if (call.spread) {
            auto values = elements(args[0], INT64_MAX, expr.span);
            if (!values) return std::nullopt;
            args = std::move(*values);
        }
        for (Value& arg : args) {
            // Shown as nil if it holds nothing.
            if (is_boxed(arg.type) && !is_nil(arg)) arg = Value(*arg.ptr());
        }

        std::string out;
        size_t next = 0;
        for (size_t at = 0; at < format.size();) {
            if (format[at] != '%') {
                out += format[at++];
                continue;
            }
            const size_t start = at++;
            if (at == format.size() || format[at] == '%') {
                out += '%';
                at += at < format.size();
                continue;
            }
            const size_t modifiers = at;
            FormatSpec spec;
            for (; at < format.size() && std::string_view("-+ #0").contains(format[at]); ++at) {
                switch (format[at]) {
                case '-': spec.left_align = true; break;
                case '+': spec.plus_sign = true; break;
                case ' ': spec.space_sign = true; break;
                case '#': spec.alt_form = true; break;
                default: spec.zero_pad = true; break;
                }
            }
            const auto number = [&] {
                int value = 0;
                for (; at < format.size() && format[at] >= '0' && format[at] <= '9'; ++at) {
                    if (value < 1'000'000) value = value * 10 + (format[at] - '0');
                }
                return value;
            };
            if (at < format.size() && format[at] >= '0' && format[at] <= '9') spec.width = number();
            if (at < format.size() && format[at] == '.') {
                ++at;
                spec.prec = number();
            }
            if (at == format.size() || !std::string_view("sduxXfgtv").contains(format[at]) || at - modifiers > 32 ||
                next == args.size()) {
                at = std::min(at + 1, format.size());
                out += format.substr(start, at - start);
                continue;
            }
            if (!step(expr.span, static_cast<uint64_t>(std::max({spec.width, spec.prec, 0})) / 8)) return std::nullopt;
            if (!format_value(out, args[next++], format[at++], spec, expr.span)) return std::nullopt;
        }
        return make_string(type, std::move(out), expr.span);
    }

    // ---- Statements

    Flow exec(const BlockStmt& block) { return exec(block.stmts); }

    Flow exec(const std::vector<std::unique_ptr<Stmt>>& stmts) {
        for (const auto& stmt : stmts) {
            if (const Flow flow = exec(*stmt); flow != Flow::Next) return flow;
        }
        return Flow::Next;
    }

    Flow exec(const Stmt& stmt) {
        if (!step(stmt.span)) return Flow::Fail;
        return std::visit([&](const auto& node) -> Flow { return exec_node(stmt, node); }, stmt.node);
    }

    // Runs the body of a loop once. Returns nothing if the loop goes on.
    std::optional<Flow> exec_loop_body(const BlockStmt& body) {
        const Flow flow = exec(body);
        if (flow == Flow::Next || flow == Flow::Continue) return std::nullopt;
        return flow == Flow::Break ? Flow::Next : flow;
    }

    Flow exec_node(const Stmt&, const std::unique_ptr<BlockStmt>& node) { return exec(*node); }
    Flow exec_node(const Stmt&, const BreakStmt&) { return Flow::Break; }
    Flow exec_node(const Stmt&, const ContinueStmt&) { return Flow::Continue; }
    Flow exec_node(const Stmt&, const ExprStmt& node) { return eval(*node.expr) ? Flow::Next : unwind(); }

    Flow exec_declaration(const Stmt& stmt, const Expr* init) {
        const Type* type = res_.stmt_types.at(&stmt);
        auto value = init != nullptr ? eval(*init) : zero(type, stmt.span);
        if (!value) return unwind();
        declare(&stmt, adapt(std::move(*value), type));
        return Flow::Next;
    }

    Flow exec_node(const Stmt& stmt, const VarStmt& node) { return exec_declaration(stmt, node.init.get()); }
    Flow exec_node(const Stmt& stmt, const ConstStmt& node) { return exec_declaration(stmt, node.init.get()); }

    Flow exec_node(const Stmt& stmt, const ShortVarStmt& node) {
        const bool binds_payload = res_.enum_payload_bindings.contains(&stmt);
        const auto binding = res_.type_switch_bindings.find(&stmt);
        if (!binds_payload && binding == res_.type_switch_bindings.end()) return exec_declaration(stmt, node.init.get());
        const auto value = eval(*node.init);
        if (!value) return unwind();
        // The switch already matched the value against this case.
        declare(&stmt, binds_payload ? value->fields()[1] : unbox(*value, res_.stmt_types.at(&stmt)));
        return Flow::Next;
    }

    static bool is_blank(const Expr& expr) {
        const auto* id = std::get_if<IdentExpr>(&expr.node);
        return id != nullptr && id->name == "_";
    }

    // The map and key of an element that a statement assigns to, or nothing if target is not one.
    const IndexExpr* map_element(const Expr& target) const {
        const auto* index = std::get_if<IndexExpr>(&target.node);
        return index != nullptr && type_of(*index->base)->is_map() ? index : nullptr;
    }

    // The variable that target names, or null on failure.
    Value* assigned_place(const Expr& target, Value& temp) {
        Value* const at = place(target, temp);
        if (at != &temp) return at;
        fail(target.span, "");
        return nullptr;
    }

    // Assigns value, combined with the old value unless op is Assign.
    Flow assign_to(Value* to, TokenKind op, Value value, SourceSpan span) {
        if (to == nullptr) return unwind();
        if (op != TokenKind::Assign) {
            auto updated = arithmetic(binary_op(op), *to, value, span);
            if (!updated) return unwind();
            value = std::move(*updated);
        }
        const Type* type = to->type;
        store(*to, adapt(std::move(value), type));
        return Flow::Next;
    }

    Flow exec_node(const Stmt& stmt, const AssignStmt& node) {
        if (is_blank(*node.target)) return eval(*node.value) ? Flow::Next : unwind();
        if (const IndexExpr* element = map_element(*node.target)) {
            const auto map = eval(*element->base);
            if (!map) return unwind();
            const auto key = eval(*element->index);
            if (!key) return unwind();
            auto value = eval(*node.value);
            if (!value) return unwind();
            return assign_to(map_slot(*map, *key, stmt.span), node.op, std::move(*value), stmt.span);
        }
        Value temp;
        Value* const target = assigned_place(*node.target, temp);
        if (target == nullptr) return unwind();
        auto value = eval(*node.value);
        if (!value) return unwind();
        return assign_to(target, node.op, std::move(*value), stmt.span);
    }

    Flow exec_node(const Stmt& stmt, const IncDecStmt& node) {
        Value temp;
        Value* target = nullptr;
        if (const IndexExpr* element = map_element(*node.target)) {
            const auto map = eval(*element->base);
            if (!map) return unwind();
            const auto key = eval(*element->index);
            if (!key) return unwind();
            target = map_slot(*map, *key, stmt.span);
        } else {
            target = assigned_place(*node.target, temp);
        }
        if (target == nullptr) return unwind();
        const Type* type = target->type;
        return assign_to(target, node.op == TokenKind::PlusPlus ? TokenKind::PlusAssign : TokenKind::MinusAssign,
                         type->is_float() ? make_float(type, 1) : make_int(type, 1), stmt.span);
    }

    Flow exec_node(const Stmt& stmt, const CommaOkStmt& node) {
        bool found = false;
        auto value = map_get(*node.map_expr, *node.key_expr, stmt.span, found);
        if (!value) return unwind();
        Value ok = make_bool(res_.types.bool_t(), found);
        if (node.is_short_decl) {
            if (node.val_name != "_") declare(&stmt, std::move(*value));
            if (node.ok_name != "_") declare(&node.ok_name, std::move(ok));
            return Flow::Next;
        }
        const auto [value_decl, ok_decl] = res_.comma_ok_targets.at(&stmt);
        const auto assign = [&](const std::string& name, const void* decl, Value from) {
            if (name == "_") return true;
            const auto local = frame_->locals.find(decl);
            if (local == frame_->locals.end()) {
                unsupported(stmt.span, std::format("use package-level variable '{}'", name));
                return false;
            }
            store(*local->second.at, std::move(from));
            return true;
        };
        const bool assigned = assign(node.val_name, value_decl, std::move(*value)) &&
                              assign(node.ok_name, ok_decl, std::move(ok));
        return assigned ? Flow::Next : Flow::Fail;
    }

    Flow exec_node(const Stmt& stmt, const MultiAssignStmt& node) {
        Fields values;
        if (node.values.size() == 1 && type_of(*node.values[0])->is_tuple()) {
            auto tuple = eval(*node.values[0]);
            if (!tuple) return unwind();
            values = std::move(tuple->fields());
        } else {
            for (const auto& expr : node.values) {
                auto value = eval(*expr);
                if (!value) return unwind();
                values.push_back(std::move(*value));
            }
        }
        const auto& types = res_.multi_stmt_types.at(&stmt);
        for (size_t i = 0; i < node.targets.size(); ++i) {
            const Expr& target = *node.targets[i];
            if (is_blank(target)) continue;
            if (node.is_short_decl && !res_.multi_redecl_targets.contains(&target)) {
                declare(&target, adapt(std::move(values[i]), types[i]));
                continue;
            }
            Value temp;
            Value* to = nullptr;
            if (const IndexExpr* element = map_element(target)) {
                const auto map = eval(*element->base);
                if (!map) return unwind();
                const auto key = eval(*element->index);
                if (!key) return unwind();
                to = map_slot(*map, *key, stmt.span);
            } else {
                to = assigned_place(target, temp);
            }
            if (const Flow flow = assign_to(to, TokenKind::Assign, std::move(values[i]), stmt.span);
                flow != Flow::Next) {
                return flow;
            }
        }
        return Flow::Next;
    }

    Flow exec_node(const Stmt& stmt, const DeferStmt& node) {
        const auto& call = std::get<CallExpr>(node.call->node);
        const ResolvedCall resolved = res_.calls.at(&call);
        if (resolved.kind != CallKind::DirectFunc && resolved.kind != CallKind::Method &&
            resolved.kind != CallKind::InterfaceCall && resolved.kind != CallKind::ClosureCall) {
            return fail_stmt(stmt.span, std::format("it cannot defer '{}' at compile time", called_name(call)));
        }
        auto prepared = prepare_call(*node.call, call, resolved);
        if (!prepared) return unwind();
        frame_->defers.push_back(std::move(*prepared));
        return Flow::Next;
    }

    Flow exec_node(const Stmt&, const ReturnStmt& node) {
        const Type* type = frame_->return_type;
        if (node.values.size() == 1) {
            auto value = eval(*node.values[0]);
            if (!value) return unwind();
            frame_->result = value->type->is_tuple() && type->is_tuple() ? make_tuple(type, std::move(value->fields()))
                                                                         : adapt(std::move(*value), type);
        } else if (node.values.size() > 1) {
            Fields values;
            for (const auto& expr : node.values) {
                auto value = eval(*expr);
                if (!value) return unwind();
                values.push_back(std::move(*value));
            }
            frame_->result = make_tuple(type, std::move(values));
        }
        return Flow::Return;
    }

    Flow exec_node(const Stmt&, const IfStmt& node) {
        if (node.init) {
            if (const Flow flow = exec(*node.init); flow != Flow::Next) return flow;
        }
        const auto cond = eval(*node.cond);
        if (!cond) return unwind();
        if (cond->bits() != 0) return exec(*node.then_block);
        return node.else_stmt ? exec(*node.else_stmt) : Flow::Next;
    }

    Flow exec_node(const Stmt& stmt, const ForStmt& node) {
        if (node.init) {
            if (const Flow flow = exec(*node.init); flow != Flow::Next) return flow;
        }
        while (true) {
            if (!step(stmt.span)) return Flow::Fail;
            if (node.cond) {
                const auto cond = eval(*node.cond);
                if (!cond) return unwind();
                if (cond->bits() == 0) return Flow::Next;
            }
            if (const auto flow = exec_loop_body(*node.body)) return *flow;
            if (node.post) {
                if (const Flow flow = exec(*node.post); flow != Flow::Next) return flow;
            }
        }
    }

    Flow exec_node(const Stmt& stmt, const ForRangeStmt& node) {
        const auto iterable = eval(*node.iterable);
        if (!iterable) return unwind();
        const Type* type = iterable->type;
        if (type->is_func()) return exec_push_range(stmt, node, *iterable);
        // Runs the body with one item. Returns nothing if the loop goes on.
        const auto run_body = [&](const Value& key, const Value* value) -> std::optional<Flow> {
            if (!step(stmt.span)) return Flow::Fail;
            if (node.has_key) declare(&stmt, key);
            if (node.val_name && value != nullptr) declare(&node.val_name, *value);
            return exec_loop_body(*node.body);
        };
        if (type->is_map()) {
            const Map* const map = std::get<Map*>(iterable->data);
            // The body can add and delete entries.
            for (size_t i = 0; map != nullptr && i < map->entries.size(); ++i) {
                const MapEntry& entry = map->entries[i];
                if (!entry.live) continue;
                if (const auto flow = run_body(entry.key, &entry.value)) return *flow;
            }
            return Flow::Next;
        }
        if (type->is_plain_integer()) {
            const uint64_t count = type->is_signed() && iterable->i64() < 0 ? 0 : iterable->bits();
            for (uint64_t i = 0; i < count; ++i) {
                if (const auto flow = run_body(make_int(type, i), nullptr)) return *flow;
            }
            return Flow::Next;
        }
        const Type* index_type = res_.types.i64_t();
        if (type->is_string()) {
            const std::string_view text = iterable->str();
            for (size_t i = 0; i < text.size(); ++i) {
                const Value byte = make_int(res_.types.u8_t(), static_cast<uint8_t>(text[i]));
                if (const auto flow = run_body(make_int(index_type, i), &byte)) return *flow;
            }
            return Flow::Next;
        }
        const Value* const data = type->is_slice() ? iterable->slice().data : iterable->fields().data();
        const uint64_t len = type->is_slice() ? static_cast<uint64_t>(iterable->slice().len) : type->array_len;
        for (uint64_t i = 0; i < len; ++i) {
            if (const auto flow = run_body(make_int(index_type, i), &data[i])) return *flow;
        }
        return Flow::Next;
    }

    Flow exec_push_range(const Stmt& stmt, const ForRangeStmt& node, const Value& iterator) {
        if (is_nil(iterator)) return fail_stmt(node.iterable->span, "it ranges over a nil iterator");
        LoopBody& loop = loops_.emplace_back(LoopBody{&stmt, &node, frame_});
        Closure& yield = closures_.emplace_back();
        yield.loop = &loop;
        Call call;
        call.func = std::get<Func>(iterator.data);
        call.args.push_back(Value{iterator.type->func_params[0], Func{nullptr, &yield}});
        call.span = node.iterable->span;
        auto result = invoke(std::move(call));
        loop.state = LoopBody::State::Exited;
        if (!result) return unwind();
        if (loop.flow != Flow::Next) return loop.flow;
        return node.is_try && !is_nil(*result) ? return_error(std::move(*result)) : Flow::Next;
    }

    Flow exec_node(const Stmt& stmt, const SwitchStmt& node) {
        if (node.init) {
            if (const Flow flow = exec(*node.init); flow != Flow::Next) return flow;
        }
        Result tag;
        if (node.tag) {
            tag = eval(*node.tag);
            if (!tag) return unwind();
        }
        const SwitchCase* chosen = nullptr;
        for (const SwitchCase* sc : res_.resolved_switch_cases.at(&stmt).cases) {
            if (sc->is_default) {
                if (chosen == nullptr) chosen = sc;
                continue;
            }
            bool matches = false;
            if (node.is_type_switch) {
                matches = (sc->has_nil && is_nil(*tag)) ||
                          std::ranges::any_of(res_.type_switch_cases.at(sc), [&](const Type* t) { return holds(*tag, t); });
            }
            for (const auto& expr : sc->exprs) {
                if (tag && tag->type->is_payload_enum()) {
                    matches = res_.comptime_expr_values.at(expr.get()).struct_fields.at(0).u64_val == variant_of(*tag);
                } else {
                    const auto value = eval(*expr);
                    if (!value) return unwind();
                    if (!step(expr->span, compare_steps(*value))) return Flow::Fail;
                    matches = tag ? equal(*tag, *value) : value->bits() != 0;
                }
                if (matches) break;
            }
            if (matches) {
                chosen = sc;
                break;
            }
        }
        if (chosen == nullptr) return Flow::Next;
        const Flow flow = exec(chosen->body);
        return flow == Flow::Break ? Flow::Next : flow;
    }

    Flow exec_node(const Stmt& stmt, const ComptimeIfStmt& node) {
        if (res_.comptime_if_taken.at(&stmt)) return exec(*node.then_block);
        return node.else_stmt ? exec(*node.else_stmt) : Flow::Next;
    }

    Flow exec_node(const Stmt& stmt, const ComptimeForStmt&) {
        for (const auto& block : res_.comptime_unrolled_blocks.at(&stmt)) {
            if (const Flow flow = exec(*block); flow != Flow::Next) return flow;
        }
        return Flow::Next;
    }

    SemaResult& res_; // gains array types
    const PrepareFunc& prepare_;

    // What the evaluated code allocates. Deques, so that nothing in them moves.
    std::deque<Value> heap_;
    std::deque<Fields> arrays_;
    std::deque<std::string> strings_;
    std::deque<Map> maps_;
    std::deque<Closure> closures_;
    std::deque<LoopBody> loops_;
    Value empty_;

    std::unordered_map<const Type*, uint64_t> cells_;
    std::unordered_map<const StaticObject*, Value*> objects_;                               // by from_constant
    std::unordered_map<const StaticObject*, Map*> map_objects_;                            // by from_constant
    std::unordered_map<const void*, std::shared_ptr<const StaticObject>> static_objects_; // by the root of a block, or map
    std::map<const Value*, Block> blocks_; // by the first value
    size_t nesting_ = 0;
    std::map<uint64_t, std::string_view> addresses_;
    uint64_t next_address_ = 1 << 16;

    Frame* frame_ = nullptr;
    Flow pending_ = Flow::Next;
    uintptr_t stack_base_ = 0;
    size_t steps_ = 0;
    uint64_t memory_ = 0;
    size_t depth_ = 0;
    bool failed_ = false;
    bool panicked_ = false;
    std::string error_;
    std::vector<ComptimeFrame> error_frames_;
};

} // namespace

ComptimeResult evaluate_at_comptime(const Expr& expr, SemaResult& res, const PrepareFunc& prepare) {
    return std::make_unique<Evaluator>(res, prepare)->run(expr);
}

bool is_comptime_call(const ResolvedCall& call) {
    switch (call.kind) {
    case CallKind::DirectFunc:
        return !call.func->is_intrinsic && (!call.func->is_extern || is_provided_extern(call.func->name));
    case CallKind::Method:
    case CallKind::InterfaceCall:
    case CallKind::ClosureCall:
    case CallKind::BuiltinLen:
    case CallKind::BuiltinCap:
    case CallKind::BuiltinAppend:
    case CallKind::BuiltinGrow:
    case CallKind::BuiltinDelete:
    case CallKind::BuiltinCopy:
    case CallKind::BuiltinUnbox:
    case CallKind::BuiltinPanic:
    case CallKind::BuiltinFmtSprintf:
    case CallKind::BuiltinEnumFrom:
    case CallKind::BuiltinEnumName:
    case CallKind::Conversion:
    case CallKind::EnumConstruct:
    case CallKind::IntrinsicSqrtF64:
    case CallKind::IntrinsicStrDataAddr:
    case CallKind::IntrinsicSliceDataAddr:
    case CallKind::IntrinsicStrFromBytes:
    case CallKind::IntrinsicSizeOf:
    case CallKind::IntrinsicAlignOf:
    case CallKind::IntrinsicBitCast:
    case CallKind::IntrinsicRawLoad:
    case CallKind::IntrinsicRawLoadUnaligned:
    case CallKind::IntrinsicAtomicLoad:
    case CallKind::IntrinsicAtomicStore:
    case CallKind::IntrinsicAtomicSwap:
    case CallKind::IntrinsicAtomicAdd:
    case CallKind::IntrinsicAtomicCompareAndSwap:
    case CallKind::IntrinsicAtomicFence:
    case CallKind::IntrinsicAtomicSpinHint:
    case CallKind::IntrinsicMulHigh:
    case CallKind::IntrinsicAddHigh:
    case CallKind::IntrinsicLeadingZeros:
    case CallKind::IntrinsicTrailingZeros:
    case CallKind::IntrinsicCountOnes:
    case CallKind::IntrinsicLikely:
    case CallKind::IntrinsicUnlikely:
        return true;
    default:
        return false;
    }
}

std::string_view called_name(const CallExpr& call) {
    const Expr* callee = call.callee.get();
    if (const auto* generic = std::get_if<GenericInstExpr>(&callee->node)) callee = generic->target.get();
    if (const auto* id = std::get_if<IdentExpr>(&callee->node)) return id->name;
    if (const auto* field = std::get_if<FieldExpr>(&callee->node)) return field->field;
    return "a function";
}

} // namespace baf_lang::sema_detail
