#include "baf_runtime.h"

#include <cstdint>

extern "C" uint8_t baf_empty_slice_sentinel;

namespace {

struct LocalFrame1 {
    BafGcFrame* prev;
    uint64_t root_count;
    void* roots[1];
};

struct LocalFrame2 {
    BafGcFrame* prev;
    uint64_t root_count;
    void* roots[2];
};

inline void before_overwrite(void* dst, uint64_t bytes) {
    if (__builtin_expect(__atomic_load_n(&baf_gc_marking, __ATOMIC_RELAXED) != 0, 0) && bytes != 0) {
        baf_gc_write_barrier(dst, bytes);
    }
}

void write_cstr(int64_t fd, const char* s) {
    int64_t len = 0;
    while (s[len] != '\0') {
        ++len;
    }
    if (len > 0) {
        (void)baf_sys_write(fd, s, len);
    }
}

void write_i64(int64_t fd, int64_t v) {
    char buf[32];
    int pos = 32;
    bool neg = v < 0;
    uint64_t mag = neg ? (static_cast<uint64_t>(-(v + 1)) + 1ULL) : static_cast<uint64_t>(v);
    do {
        buf[--pos] = static_cast<char>('0' + (mag % 10));
        mag /= 10;
    } while (mag > 0);
    if (neg) {
        buf[--pos] = '-';
    }
    (void)baf_sys_write(fd, buf + pos, 32 - pos);
}

BafSlice slice_make(const BafTypeDesc* elem_desc, int64_t len, int64_t cap) {
    if (len < 0 || cap < len) {
        write_cstr(2, "panic: invalid slice make(len=");
        write_i64(2, len);
        write_cstr(2, ", cap=");
        write_i64(2, cap);
        write_cstr(2, ")\n");
        baf_rt_traceback(nullptr);
        baf_sys_exit(1);
    }
    if (cap == 0) {
        return BafSlice{&baf_empty_slice_sentinel, 0, 0};
    }
    void* data = baf_gc_alloc_array(elem_desc, cap);
    return BafSlice{data, len, cap};
}

BafSlice slice_append(BafSlice s, const BafTypeDesc* elem_desc, const void* elem_ptr) {
    const uint64_t elem_size = (elem_desc != nullptr) ? elem_desc->size : 0;
    if (s.len < s.cap && s.data != nullptr && s.data != &baf_empty_slice_sentinel) {
        if (elem_size > 0) {
            auto* dst = static_cast<uint8_t*>(s.data) + static_cast<uint64_t>(s.len) * elem_size;
            before_overwrite(dst, elem_desc->ptr_count != 0 ? elem_size : 0);
            baf_rt_memcpy(dst, elem_ptr, elem_size);
        }
        return BafSlice{s.data, s.len + 1, s.cap};
    }

    LocalFrame1 frame{nullptr, 1, {s.data}};
    baf_gc_push_frame(reinterpret_cast<BafGcFrame*>(&frame));

    int64_t new_cap = (s.cap > 0) ? (s.cap * 2) : 4;
    if (new_cap < s.len + 1) {
        new_cap = s.len + 1;
    }
    void* new_data = baf_gc_alloc_array(elem_desc, new_cap);
    if (s.len > 0 && s.data != nullptr && s.data != &baf_empty_slice_sentinel && elem_size > 0) {
        baf_rt_memcpy(new_data, s.data, static_cast<uint64_t>(s.len) * elem_size);
    }
    if (elem_size > 0) {
        auto* dst = static_cast<uint8_t*>(new_data) + static_cast<uint64_t>(s.len) * elem_size;
        baf_rt_memcpy(dst, elem_ptr, elem_size);
    }

    baf_gc_pop_frame(reinterpret_cast<BafGcFrame*>(&frame));
    return BafSlice{new_data, s.len + 1, new_cap};
}

} // namespace

extern "C" {

void baf_slice_make_into(const BafTypeDesc* elem_desc, int64_t len, int64_t cap, BafSlice* out) {
    *out = slice_make(elem_desc, len, cap);
}

void baf_slice_append_into(const BafSlice* s, const BafTypeDesc* elem_desc, const void* elem_ptr, BafSlice* out) {
    *out = slice_append(*s, elem_desc, elem_ptr);
}

void baf_slice_append_slice_into(const BafSlice* s, const BafTypeDesc* elem_desc, const void* src, int64_t n,
                                 BafSlice* out) {
    const BafSlice base = *s;
    const uint64_t elem_size = (elem_desc != nullptr) ? elem_desc->size : 0;
    if (n <= 0) {
        *out = base;
        return;
    }
    const uint64_t bytes = static_cast<uint64_t>(n) * elem_size;
    if (n <= base.cap - base.len && base.data != nullptr && base.data != &baf_empty_slice_sentinel) {
        auto* dst = static_cast<uint8_t*>(base.data) + static_cast<uint64_t>(base.len) * elem_size;
        before_overwrite(dst, elem_desc->ptr_count != 0 ? bytes : 0);
        baf_rt_memmove(dst, src, bytes);
        *out = BafSlice{base.data, base.len + n, base.cap};
        return;
    }

    // src may be part of the old backing array, so both stay alive across the allocation.
    LocalFrame2 frame{nullptr, 2, {base.data, const_cast<void*>(src)}};
    baf_gc_push_frame(reinterpret_cast<BafGcFrame*>(&frame));
    int64_t new_cap = (base.cap > 0) ? (base.cap * 2) : 4;
    if (new_cap < base.len + n) {
        new_cap = base.len + n;
    }
    void* new_data = baf_gc_alloc_array(elem_desc, new_cap);
    if (base.len > 0 && base.data != &baf_empty_slice_sentinel && elem_size > 0) {
        baf_rt_memcpy(new_data, base.data, static_cast<uint64_t>(base.len) * elem_size);
    }
    baf_rt_memcpy(static_cast<uint8_t*>(new_data) + static_cast<uint64_t>(base.len) * elem_size, src, bytes);
    baf_gc_pop_frame(reinterpret_cast<BafGcFrame*>(&frame));
    *out = BafSlice{new_data, base.len + n, new_cap};
}

void baf_slice_grow_into(const BafSlice* s, const BafTypeDesc* elem_desc, int64_t n, BafSlice* out) {
    const BafSlice base = *s;
    if (n < 0 || n > INT64_MAX - base.len) {
        write_cstr(2, "panic: invalid grow count ");
        write_i64(2, n);
        write_cstr(2, "\n");
        baf_rt_traceback(nullptr);
        baf_sys_exit(1);
    }
    if (n <= base.cap - base.len) {
        *out = base;
        return;
    }
    const uint64_t elem_size = (elem_desc != nullptr) ? elem_desc->size : 0;
    LocalFrame1 frame{nullptr, 1, {base.data}};
    baf_gc_push_frame(reinterpret_cast<BafGcFrame*>(&frame));
    void* new_data = baf_gc_alloc_array(elem_desc, base.len + n);
    if (base.len > 0 && base.data != &baf_empty_slice_sentinel && elem_size > 0) {
        baf_rt_memcpy(new_data, base.data, static_cast<uint64_t>(base.len) * elem_size);
    }
    baf_gc_pop_frame(reinterpret_cast<BafGcFrame*>(&frame));
    *out = BafSlice{new_data, base.len, base.len + n};
}

void baf_str_from_bytes_into(const BafSlice* bytes, const BafTypeDesc* u8_desc, BafString* out) {
    if (bytes == nullptr || bytes->len <= 0 || bytes->data == nullptr) {
        *out = BafString{"", 0};
        return;
    }
    LocalFrame1 frame{nullptr, 1, {bytes->data}};
    baf_gc_push_frame(reinterpret_cast<BafGcFrame*>(&frame));
    void* data = baf_gc_alloc_array_uninit(u8_desc, bytes->len);
    baf_rt_memcpy(data, bytes->data, static_cast<uint64_t>(bytes->len));
    baf_gc_pop_frame(reinterpret_cast<BafGcFrame*>(&frame));
    *out = BafString{static_cast<const char*>(data), bytes->len};
}

void baf_bytes_from_str_into(const BafString* s, const BafTypeDesc* u8_desc, BafSlice* out) {
    if (s == nullptr || s->len <= 0 || s->data == nullptr) {
        *out = slice_make(u8_desc, 0, 0);
        return;
    }
    LocalFrame1 frame{nullptr, 1, {const_cast<char*>(s->data)}};
    baf_gc_push_frame(reinterpret_cast<BafGcFrame*>(&frame));
    void* data = baf_gc_alloc_array_uninit(u8_desc, s->len);
    baf_rt_memcpy(data, s->data, static_cast<uint64_t>(s->len));
    baf_gc_pop_frame(reinterpret_cast<BafGcFrame*>(&frame));
    *out = BafSlice{data, s->len, s->len};
}

void baf_str_concat_into(const BafString* a, const BafString* b, const BafTypeDesc* u8_desc, BafString* out) {
    const int64_t alen = (a != nullptr && a->data != nullptr && a->len > 0) ? a->len : 0;
    const int64_t blen = (b != nullptr && b->data != nullptr && b->len > 0) ? b->len : 0;
    if (alen == 0 && blen == 0) {
        *out = BafString{"", 0};
        return;
    }
    if (alen == 0) {
        *out = *b;
        return;
    }
    if (blen == 0) {
        *out = *a;
        return;
    }
    LocalFrame2 frame{nullptr, 2, {const_cast<char*>(a->data), const_cast<char*>(b->data)}};
    baf_gc_push_frame(reinterpret_cast<BafGcFrame*>(&frame));
    const int64_t total = alen + blen;
    void* data = baf_gc_alloc_array_uninit(u8_desc, total);
    baf_rt_memcpy(data, a->data, static_cast<uint64_t>(alen));
    baf_rt_memcpy(static_cast<uint8_t*>(data) + alen, b->data, static_cast<uint64_t>(blen));
    baf_gc_pop_frame(reinterpret_cast<BafGcFrame*>(&frame));
    *out = BafString{static_cast<const char*>(data), total};
}

int64_t baf_slice_copy(const BafSlice* dst, const void* src_data, int64_t src_len, uint64_t elem_size) {
    if (dst == nullptr || src_data == nullptr || dst->data == nullptr || dst->len <= 0 || src_len <= 0) {
        return 0;
    }
    int64_t n = (dst->len < src_len) ? dst->len : src_len;
    if (n > 0 && elem_size > 0) {
        before_overwrite(dst->data, static_cast<uint64_t>(n) * elem_size);
        baf_rt_memmove(dst->data, src_data, static_cast<uint64_t>(n) * elem_size);
    }
    return n;
}

void baf_rt_uncomparable_panic(const char* type_name) {
    write_cstr(2, "panic: runtime error: comparing uncomparable type ");
    write_cstr(2, type_name != nullptr ? type_name : "<unknown>");
    write_cstr(2, "\n");
    baf_rt_traceback(nullptr);
    baf_sys_exit(1);
}

bool baf_rt_iface_eq(const void* lhs_itab, const void* lhs_data,
                     const void* rhs_itab, const void* rhs_data,
                     bool is_any) {
    if (lhs_itab == nullptr || rhs_itab == nullptr) {
        return lhs_itab == rhs_itab;
    }
    // Values of one type can hold different method tables for the same
    // interface, so compare the descriptors in slot 0 of the tables.
    const BafTypeDesc* desc = is_any
        ? static_cast<const BafTypeDesc*>(lhs_itab)
        : *static_cast<const BafTypeDesc* const*>(lhs_itab);
    const BafTypeDesc* rhs_desc = is_any
        ? static_cast<const BafTypeDesc*>(rhs_itab)
        : *static_cast<const BafTypeDesc* const*>(rhs_itab);
    if (desc != rhs_desc) {
        return false;
    }
    if (desc == nullptr || desc->eq_fn == nullptr) {
        baf_rt_uncomparable_panic(desc != nullptr ? desc->name : nullptr);
    }
    return desc->eq_fn(lhs_data, rhs_data);
}

} // extern "C"
