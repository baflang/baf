#include "baf_runtime.h"
#include "format_internal.hpp"
#include "gc_internal.hpp"
#include "thread_internal.hpp"

#include <cstdint>

static_assert(sizeof(BafFmtArg) == 32, "BafFmtArg layout must match LLVM struct {i64, i64, double, ptr}");

namespace baf_format_detail {

class FmtOutput {
public:
    FmtOutput() : to_stdout_(true) {}
    // A null buffer counts bytes for the allocation pass.
    explicit FmtOutput(char* buffer) : buffer_(buffer) {}

    int64_t size() const { return size_; }

    void write(const char* data, int64_t len) {
        if (len <= 0) {
            return;
        }
        if (to_stdout_) {
            (void)baf_sys_write(1, data, len);
        } else {
            const int64_t start = advance(len);
            if (buffer_ != nullptr) {
                baf_rt_memcpy(buffer_ + start, data, len);
            }
        }
    }

    void repeat(char ch, int count) {
        if (count <= 0) {
            return;
        }
        if (to_stdout_) {
            char buf[64];
            baf_rt_memset(buf, ch, sizeof(buf));
            while (count > 0) {
                int chunk = (count > 64) ? 64 : count;
                (void)baf_sys_write(1, buf, chunk);
                count -= chunk;
            }
        } else {
            const int64_t start = advance(count);
            if (buffer_ != nullptr) {
                baf_rt_memset(buffer_ + start, ch, count);
            }
        }
    }

private:
    int64_t advance(int64_t len) {
        if (len > INT64_MAX - size_) {
            constexpr char msg[] = "formatted string is too large";
            baf_rt_panic_str(msg, sizeof(msg) - 1, nullptr);
        }
        const int64_t start = size_;
        size_ += len;
        return start;
    }

    bool to_stdout_ = false;
    char* buffer_ = nullptr;
    int64_t size_ = 0;
};

} // namespace baf_format_detail

namespace {

using baf_format_detail::FmtOutput;
using baf_format_detail::FmtSpec;
using baf_format_detail::emit_formatted_num;
using baf_format_detail::format_double;

baf_thread_detail::Mutex stdout_mutex;

class StdoutWrite {
public:
    StdoutWrite() {
        if (threaded_) {
            // Both waiting for stdout and writing to it can block.
            baf_thread_detail::task_block_begin();
            stdout_mutex.lock();
        }
    }

    ~StdoutWrite() {
        if (threaded_) {
            stdout_mutex.unlock();
            baf_thread_detail::task_block_end();
        }
    }

    StdoutWrite(const StdoutWrite&) = delete;
    StdoutWrite& operator=(const StdoutWrite&) = delete;

private:
    bool threaded_ = baf_rt_threaded;
};

uint64_t cstr_len(const char* s) {
    uint64_t n = 0;
    while (s[n] != '\0') {
        ++n;
    }
    return n;
}

void write_padded_str(FmtOutput& output, const char* data, uint64_t len, bool left_align, int width, int prec) {
    if (prec >= 0 && static_cast<uint64_t>(prec) < len) {
        len = static_cast<uint64_t>(prec);
    }
    int pad = (width > 0 && static_cast<uint64_t>(width) > len)
                  ? static_cast<int>(static_cast<uint64_t>(width) - len)
                  : 0;
    if (!left_align && pad > 0) {
        output.repeat(' ', pad);
    }
    if (data != nullptr && len > 0) {
        output.write(data, static_cast<int64_t>(len));
    }
    if (left_align && pad > 0) {
        output.repeat(' ', pad);
    }
}

} // namespace

namespace baf_format_detail {

void emit_formatted_num(FmtOutput& output, const char* prefix, int prefix_len,
                        const char* body, int body_len,
                        int zero_fill_before_body,
                        const FmtSpec& spec) {
    const int content_len = prefix_len + zero_fill_before_body + body_len;
    const int pad = (spec.width > content_len) ? (spec.width - content_len) : 0;

    if (!spec.left_align && !spec.zero_pad && pad > 0) {
        output.repeat(' ', pad);
    }
    if (prefix_len > 0) {
        output.write(prefix, prefix_len);
    }
    if (!spec.left_align && spec.zero_pad && pad > 0) {
        output.repeat('0', pad);
    }
    if (zero_fill_before_body > 0) {
        output.repeat('0', zero_fill_before_body);
    }
    if (body_len > 0) {
        output.write(body, body_len);
    }
    if (spec.left_align && pad > 0) {
        output.repeat(' ', pad);
    }
}

} // namespace baf_format_detail

namespace {

void format_uint(FmtOutput& output, uint64_t val, int base, bool upper,
                 const char* sign_prefix, int sign_len,
                 FmtSpec spec) {
    char digits[64];
    int dpos = 64;
    const char* alpha = upper ? "0123456789ABCDEF" : "0123456789abcdef";

    if (val == 0) {
        if (spec.prec != 0) {
            digits[--dpos] = '0';
        }
    } else {
        uint64_t ubase = static_cast<uint64_t>(base);
        while (val > 0) {
            digits[--dpos] = alpha[val % ubase];
            val /= ubase;
        }
    }

    int body_len = 64 - dpos;
    char prefix[4];
    int prefix_len = 0;
    for (int i = 0; i < sign_len && i < 2; ++i) {
        prefix[prefix_len++] = sign_prefix[i];
    }
    if (spec.alt_form && base == 16 && !(body_len == 1 && digits[dpos] == '0') && body_len > 0) {
        prefix[prefix_len++] = '0';
        prefix[prefix_len++] = upper ? 'X' : 'x';
    }

    int prec_zeros = 0;
    if (spec.prec >= 0) {
        spec.zero_pad = false; // explicit precision disables '0' flag
        if (spec.prec > body_len) {
            prec_zeros = spec.prec - body_len;
        }
    }
    if (spec.left_align) {
        spec.zero_pad = false;
    }

    emit_formatted_num(output, prefix, prefix_len, digits + dpos, body_len, prec_zeros, spec);
}

void format_i64(FmtOutput& output, int64_t v, const FmtSpec& spec) {
    char sign[2] = {};
    int sign_len = 0;
    uint64_t mag = 0;
    if (v < 0) {
        sign[sign_len++] = '-';
        mag = static_cast<uint64_t>(-(v + 1)) + 1ULL;
    } else {
        if (spec.plus_sign) {
            sign[sign_len++] = '+';
        } else if (spec.space_sign) {
            sign[sign_len++] = ' ';
        }
        mag = static_cast<uint64_t>(v);
    }
    format_uint(output, mag, 10, false, sign, sign_len, spec);
}

void format_u64_dec(FmtOutput& output, uint64_t v, const FmtSpec& spec) {
    char sign[2] = {};
    int sign_len = 0;
    if (spec.plus_sign) {
        sign[sign_len++] = '+';
    } else if (spec.space_sign) {
        sign[sign_len++] = ' ';
    }
    format_uint(output, v, 10, false, sign, sign_len, spec);
}

void write_value_v(FmtOutput& output, const BafFmtArg& arg) {
    FmtSpec plain;
    switch (arg.tag) {
    case BAF_FMT_I64:
        format_i64(output, arg.i64_val, plain);
        break;
    case BAF_FMT_U64:
        format_u64_dec(output, static_cast<uint64_t>(arg.i64_val), plain);
        break;
    case BAF_FMT_F64:
        format_double(output, arg.f64_val, 'g', plain);
        break;
    case BAF_FMT_BOOL: {
        const char* b = (arg.i64_val != 0) ? "true" : "false";
        output.write(b, static_cast<int64_t>(cstr_len(b)));
        break;
    }
    case BAF_FMT_STR:
        if (arg.str_data != nullptr && arg.i64_val > 0) {
            output.write(arg.str_data, arg.i64_val);
        }
        break;
    case BAF_FMT_NAME:
        output.write("<", 1);
        output.write(arg.str_data, static_cast<int64_t>(cstr_len(arg.str_data)));
        output.write(">", 1);
        break;
    default:
        break;
    }
}

// An `any` value: its type's descriptor and a pointer to the boxed value.
struct BoxedAny {
    const BafTypeDesc* type;
    const void* data;
};

template <typename T>
T load_boxed(const void* data) {
    T value;
    baf_rt_memcpy(&value, data, sizeof(T));
    return value;
}

// Converts one boxed value, whose type is descs[index] or none of them.
BafFmtArg fmt_arg_from_any(const BafTypeDesc* type, const void* data, const BafTypeDesc* const* descs) {
    BafFmtArg arg{BAF_FMT_NAME, 0, 0.0, "nil"};
    if (type == nullptr) {
        return arg;
    }
    arg.str_data = type->name;
    int index = 0;
    while (index < 12 && descs[index] != type) {
        ++index;
    }
    switch (index) {
    case 0: return BafFmtArg{BAF_FMT_BOOL, load_boxed<uint8_t>(data) != 0, 0.0, nullptr};
    case 1: return BafFmtArg{BAF_FMT_I64, load_boxed<int8_t>(data), 0.0, nullptr};
    case 2: return BafFmtArg{BAF_FMT_I64, load_boxed<int16_t>(data), 0.0, nullptr};
    case 3: return BafFmtArg{BAF_FMT_I64, load_boxed<int32_t>(data), 0.0, nullptr};
    case 4: return BafFmtArg{BAF_FMT_I64, load_boxed<int64_t>(data), 0.0, nullptr};
    case 5: return BafFmtArg{BAF_FMT_U64, load_boxed<uint8_t>(data), 0.0, nullptr};
    case 6: return BafFmtArg{BAF_FMT_U64, load_boxed<uint16_t>(data), 0.0, nullptr};
    case 7: return BafFmtArg{BAF_FMT_U64, load_boxed<uint32_t>(data), 0.0, nullptr};
    case 8: return BafFmtArg{BAF_FMT_U64, static_cast<int64_t>(load_boxed<uint64_t>(data)), 0.0, nullptr};
    case 9: return BafFmtArg{BAF_FMT_F64, 0, load_boxed<float>(data), nullptr};
    case 10: return BafFmtArg{BAF_FMT_F64, 0, load_boxed<double>(data), nullptr};
    case 11: {
        const auto s = load_boxed<BafString>(data);
        return BafFmtArg{BAF_FMT_STR, s.len, 0.0, s.data};
    }
    default: return arg;
    }
}

bool is_fmt_flag(char c) {
    return c == '-' || c == '+' || c == ' ' || c == '#' || c == '0';
}

bool is_ascii_digit(char c) {
    return c >= '0' && c <= '9';
}

bool is_known_verb(char c) {
    return c == 's' || c == 'd' || c == 'u' || c == 'x' || c == 'X' ||
           c == 'f' || c == 'g' || c == 't' || c == 'v';
}

void format(FmtOutput& output, const char* fmt_data, int64_t fmt_len, const BafFmtArg* args, int64_t arg_count) {
    if (fmt_data == nullptr || fmt_len <= 0) {
        return;
    }

    const uint64_t total = static_cast<uint64_t>(fmt_len);
    uint64_t pos = 0;
    uint64_t lit_start = 0;
    int64_t arg_idx = 0;

    auto flush_lit = [&](uint64_t end) {
        if (end > lit_start) {
            output.write(fmt_data + lit_start, static_cast<int64_t>(end - lit_start));
        }
    };

    while (pos < total) {
        if (fmt_data[pos] != '%') {
            ++pos;
            continue;
        }

        flush_lit(pos);
        const uint64_t spec_start = pos;
        ++pos; // consume '%'

        if (pos >= total) {
            output.write("%", 1);
            lit_start = pos;
            break;
        }

        if (fmt_data[pos] == '%') {
            output.write("%", 1);
            ++pos;
            lit_start = pos;
            continue;
        }

        const uint64_t mod_start = pos;
        FmtSpec spec;
        while (pos < total && is_fmt_flag(fmt_data[pos])) {
            switch (fmt_data[pos]) {
            case '-': spec.left_align = true; break;
            case '+': spec.plus_sign = true; break;
            case ' ': spec.space_sign = true; break;
            case '#': spec.alt_form = true; break;
            case '0': spec.zero_pad = true; break;
            default: break;
            }
            ++pos;
        }

        if (pos < total && is_ascii_digit(fmt_data[pos])) {
            spec.width = 0;
            while (pos < total && is_ascii_digit(fmt_data[pos])) {
                if (spec.width < 1000000) {
                    spec.width = spec.width * 10 + (fmt_data[pos] - '0');
                }
                ++pos;
            }
        }

        if (pos < total && fmt_data[pos] == '.') {
            ++pos;
            spec.prec = 0;
            while (pos < total && is_ascii_digit(fmt_data[pos])) {
                if (spec.prec < 1000000) {
                    spec.prec = spec.prec * 10 + (fmt_data[pos] - '0');
                }
                ++pos;
            }
        }

        const uint64_t mod_len = pos - mod_start;
        if (pos >= total || !is_known_verb(fmt_data[pos]) || mod_len > 32 ||
            args == nullptr || arg_idx >= arg_count) {
            const uint64_t end = (pos < total) ? pos + 1 : total;
            output.write(fmt_data + spec_start, static_cast<int64_t>(end - spec_start));
            pos = end;
            lit_start = pos;
            continue;
        }

        const char verb = fmt_data[pos++];
        lit_start = pos;
        const BafFmtArg& arg = args[arg_idx++];

        switch (verb) {
        case 's':
            if (arg.tag == BAF_FMT_STR) {
                const uint64_t slen = (arg.i64_val > 0) ? static_cast<uint64_t>(arg.i64_val) : 0;
                write_padded_str(output, arg.str_data, slen, spec.left_align, spec.width, spec.prec);
            } else {
                write_value_v(output, arg);
            }
            break;
        case 't': {
            const char* b = (arg.i64_val != 0) ? "true" : "false";
            write_padded_str(output, b, cstr_len(b), spec.left_align, spec.width, spec.prec);
            break;
        }
        case 'd':
            if (arg.tag == BAF_FMT_U64) {
                format_u64_dec(output, static_cast<uint64_t>(arg.i64_val), spec);
            } else {
                format_i64(output, arg.i64_val, spec);
            }
            break;
        case 'u':
            format_u64_dec(output, static_cast<uint64_t>(arg.i64_val), spec);
            break;
        case 'x':
            format_uint(output, static_cast<uint64_t>(arg.i64_val), 16, false, nullptr, 0, spec);
            break;
        case 'X':
            format_uint(output, static_cast<uint64_t>(arg.i64_val), 16, true, nullptr, 0, spec);
            break;
        case 'f':
        case 'g':
            format_double(output, arg.f64_val, verb, spec);
            break;
        case 'v':
            write_value_v(output, arg);
            break;
        default:
            break;
        }
    }

    flush_lit(total);
}

} // namespace

extern "C" {

void baf_rt_printf(const char* fmt_data, int64_t fmt_len, const BafFmtArg* args, int64_t arg_count) {
    if (fmt_data == nullptr || fmt_len <= 0) {
        return;
    }
    StdoutWrite write;
    FmtOutput output;
    format(output, fmt_data, fmt_len, args, arg_count);
}

BafString baf_rt_sprintf(const char* fmt_data, int64_t fmt_len, const BafFmtArg* args, int64_t arg_count) {
    FmtOutput counter(nullptr);
    format(counter, fmt_data, fmt_len, args, arg_count);
    const int64_t len = counter.size();
    if (len == 0) {
        return BafString{"", 0};
    }

    static constexpr BafTypeDesc byte_desc{"u8", 1, 0, nullptr, nullptr, nullptr};
    auto* data = static_cast<char*>(baf_gc_alloc_array_uninit(&byte_desc, len));
    FmtOutput output(data);
    format(output, fmt_data, fmt_len, args, arg_count);
    return BafString{data, len};
}

} // extern "C"

namespace {

// Converts the boxed values of an []any to format arguments and calls f with
// them: in a buffer on the stack for a few, else in one from the OS allocator.
template <typename F>
auto with_any_args(const BafSlice* values, const BafTypeDesc* const* descs, F f) {
    constexpr int64_t kStackArgs = 16;
    BafFmtArg local[kStackArgs] = {};
    const int64_t count = values->len;
    BafFmtArg* args = local;
    if (count > kStackArgs) {
        args = static_cast<BafFmtArg*>(baf_os_alloc(static_cast<uint64_t>(count) * sizeof(BafFmtArg)));
        if (args == nullptr) {
            baf_gc_detail::panic_gc("panic: out of memory formatting", 0, false);
        }
    }
    const auto* boxes = static_cast<const BoxedAny*>(values->data);
    for (int64_t i = 0; i < count; ++i) {
        args[i] = fmt_arg_from_any(boxes[i].type, boxes[i].data, descs);
    }
    auto result = f(args, count);
    if (args != local) {
        baf_os_free(args);
    }
    return result;
}

} // namespace

extern "C" {

void baf_rt_printf_any(const char* fmt_data, int64_t fmt_len, const BafSlice* values,
                       const BafTypeDesc* const* descs) {
    (void)with_any_args(values, descs, [&](const BafFmtArg* args, int64_t count) {
        baf_rt_printf(fmt_data, fmt_len, args, count);
        return 0;
    });
}

BafString baf_rt_sprintf_any(const char* fmt_data, int64_t fmt_len, const BafSlice* values,
                             const BafTypeDesc* const* descs) {
    return with_any_args(values, descs, [&](const BafFmtArg* args, int64_t count) {
        return baf_rt_sprintf(fmt_data, fmt_len, args, count);
    });
}

void baf_rt_write_stdout(BafString s, bool newline) {
    StdoutWrite write;
    if (s.data != nullptr && s.len > 0) {
        (void)baf_sys_write(1, s.data, s.len);
    }
    if (newline) {
        (void)baf_sys_write(1, "\n", 1);
    }
}

// Ends a panic message, then writes "    at file:line:column in function" for a known location.
static void finish_panic(const BafLocation* loc) {
    (void)baf_sys_write(2, "\n", 1);
    if (loc != nullptr) {
        const auto write_str = [](BafString s) {
            if (s.data != nullptr && s.len > 0) (void)baf_sys_write(2, s.data, s.len);
        };
        const auto write_num = [](int32_t n) {
            char buf[16];
            int pos = sizeof(buf);
            uint32_t mag = n < 0 ? 0 : static_cast<uint32_t>(n);
            do {
                buf[--pos] = static_cast<char>('0' + mag % 10);
                mag /= 10;
            } while (mag > 0);
            (void)baf_sys_write(2, buf + pos, sizeof(buf) - pos);
        };
        (void)baf_sys_write(2, "    at ", 7);
        write_str(loc->file);
        (void)baf_sys_write(2, ":", 1);
        write_num(loc->line);
        (void)baf_sys_write(2, ":", 1);
        write_num(loc->column);
        if (loc->function.len > 0) {
            (void)baf_sys_write(2, " in ", 4);
            write_str(loc->function);
        }
        (void)baf_sys_write(2, "\n", 1);
    }
    baf_rt_traceback(loc);
    baf_sys_exit(1);
}

void baf_rt_panic_str(const char* data, int64_t len, const BafLocation* loc) {
    (void)baf_sys_write(2, "panic: ", 7);
    if (data != nullptr && len > 0) {
        (void)baf_sys_write(2, data, len);
    }
    finish_panic(loc);
}

void baf_rt_panic_arg(const BafFmtArg* arg, const BafLocation* loc) {
    (void)baf_sys_write(2, "panic: ", 7);
    if (arg != nullptr) {
        switch (arg->tag) {
        case BAF_FMT_I64:
        case BAF_FMT_U64: {
            char buf[32];
            int pos = 32;
            bool neg = (arg->tag == BAF_FMT_I64) && (arg->i64_val < 0);
            uint64_t mag = neg ? (static_cast<uint64_t>(-(arg->i64_val + 1)) + 1ULL)
                               : static_cast<uint64_t>(arg->i64_val);
            do {
                buf[--pos] = static_cast<char>('0' + (mag % 10));
                mag /= 10;
            } while (mag > 0);
            if (neg) {
                buf[--pos] = '-';
            }
            (void)baf_sys_write(2, buf + pos, 32 - pos);
            break;
        }
        case BAF_FMT_F64: {
            char buf[64];
            int64_t n = baf_rt_format_f64(arg->f64_val, 'g', -1, reinterpret_cast<uint64_t>(buf), sizeof(buf));
            if (n > 0) {
                (void)baf_sys_write(2, buf, n);
            }
            break;
        }
        case BAF_FMT_BOOL: {
            if (arg->i64_val != 0) {
                (void)baf_sys_write(2, "true", 4);
            } else {
                (void)baf_sys_write(2, "false", 5);
            }
            break;
        }
        case BAF_FMT_STR:
            if (arg->str_data != nullptr && arg->i64_val > 0) {
                (void)baf_sys_write(2, arg->str_data, arg->i64_val);
            }
            break;
        default:
            break;
        }
    }
    finish_panic(loc);
}

} // extern "C"
