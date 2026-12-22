#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*BafGcMarkCb)(void* ptr, void* ctx);
typedef bool (*BafEqFn)(const void* a, const void* b);

typedef struct BafTypeDesc {
    const char* name;
    uint64_t size;
    uint64_t ptr_count;
    const uint64_t* ptr_offsets;
    BafEqFn eq_fn;
    /* (interface key, method table) pairs ended by a null key; see std/runtime/iface.baf. */
    const void* const* itabs;
} BafTypeDesc;

typedef struct BafGcFrame {
    struct BafGcFrame* prev;
    uint64_t root_count;
    void* roots[];
} BafGcFrame;

typedef struct BafString {
    const char* data;
    int64_t len;
} BafString;

typedef struct BafSlice {
    void* data;
    int64_t len;
    int64_t cap;
} BafSlice;

/* Appends n elements at src to s, growing it as needed. src may point into s's own backing array. */
// Returns s with room for at least n more elements, allocating exactly len + n if it has too little.
void baf_slice_grow_into(const BafSlice* s, const BafTypeDesc* elem_desc, int64_t n, BafSlice* out);
void baf_slice_append_slice_into(const BafSlice* s, const BafTypeDesc* elem_desc, const void* src, int64_t n,
                                 BafSlice* out);

/* Runtime lifecycle */
void baf_rt_init(void);
void baf_rt_shutdown(void);

/* Native tasks */
#define BAF_CANCEL_NONE           0
#define BAF_CANCEL_CANCELED       1
#define BAF_CANCEL_DEADLINE       2
#define BAF_ERR_CANCELED          (-10001)
#define BAF_ERR_DEADLINE_EXCEEDED (-10002)

typedef void (*BafTaskFn)(void* env);
typedef void (*BafTaskChildFn)(void* state, void* fn_ptr, void* env_ptr);
void baf_task_init(void* const* const* global_roots, uint64_t root_count);
void baf_task_spawn_scoped(BafTaskFn fn, void* env, uint64_t cancel_handle);
void baf_task_spawn_child(BafTaskChildFn runner, void* state, void* fn_ptr, void* env_ptr, uint64_t cancel_handle);
uint64_t baf_task_cancel_enter(int64_t deadline_ns, bool has_deadline, bool shielded, uint64_t* prev_out);
void baf_task_cancel_exit(uint64_t cancel_handle, uint64_t prev_handle);
void baf_task_cancel(uint64_t cancel_handle, int32_t reason);
int32_t baf_task_cancel_reason(uint64_t cancel_handle);
int32_t baf_task_current_cancel_reason(void);
/* The monotonic deadline of the current cancel scope in a program that never
   spawns tasks, whose system calls have to bound their own waits; 0 if there
   is none, or in a threaded program. */
int64_t baf_task_unthreaded_deadline(void);
int32_t baf_task_sleep_cancellable(int64_t ns);
/* The current task's task-local binding list, an immutable managed list that
   spawned children inherit by pointer. Null outside a threaded program, where
   std/task keeps the list itself. Stores need no barrier: the slot is a root. */
void* baf_task_locals(void);
void baf_task_set_locals(void* head);
void baf_task_drain(void);
void baf_task_safepoint(void);
void baf_task_block_begin(void);
void baf_task_block_end(void);
BafGcFrame** baf_gc_top_slot(void);

/* Freestanding OS syscalls, memory ops, and slab allocator */
int64_t baf_sys_write(int64_t fd, const void* buf, int64_t len);
void* baf_sys_mmap(uint64_t len);
void baf_sys_munmap(void* ptr, uint64_t len);
void baf_sys_exit(int64_t code);

/* The netpoller, for sockets in std/net. A descriptor of 0 means none. The
   wait functions park the task and return a BAF_CANCEL_* reason. */
bool baf_rt_is_threaded(void);
uint64_t baf_netpoll_open(int64_t fd, bool want_write);
bool baf_netpoll_enable_write(uint64_t pd, int64_t fd);
int32_t baf_netpoll_wait_read(uint64_t pd);
int32_t baf_netpoll_wait_write(uint64_t pd);
void baf_netpoll_close(uint64_t pd, int64_t fd);
void baf_netpoll_free(uint64_t pd);

/* Signal delivery, for std/os/signal. A mask holds signal n in bit n-1.
   Functions returning int64_t report failure as a negated errno. */
int64_t baf_signal_subscribe(uint64_t mask);
void baf_signal_unsubscribe(int64_t slot);
int64_t baf_signal_fd(int64_t slot);
uint64_t baf_signal_take(int64_t slot);
int64_t baf_signal_block(int64_t slot);
int64_t baf_signal_ignore(uint64_t mask);
int64_t baf_signal_reset(uint64_t mask);
bool baf_signal_ignored(int64_t sig);

void* baf_rt_memcpy(void* dst, const void* src, uint64_t n);
void* baf_rt_memmove(void* dst, const void* src, uint64_t n);
void* baf_rt_memset(void* dst, int32_t c, uint64_t n);
int32_t baf_rt_memcmp(const void* a, const void* b, uint64_t n);
int64_t baf_rt_count_trailing_zeros(uint64_t bits);
int64_t baf_rt_index_byte(uint64_t addr, int64_t len, uint8_t needle);
int64_t baf_rt_last_index_byte(uint64_t addr, int64_t len, uint8_t needle);
int64_t baf_rt_count_byte(uint64_t addr, int64_t len, uint8_t needle);
int64_t baf_rt_rare_pair(uint64_t addr, int64_t len);
int64_t baf_rt_index_pair(uint64_t haystack_addr, int64_t haystack_len, uint64_t needle_addr,
                          int64_t needle_len, int64_t pair);

void* baf_os_alloc(uint64_t size);
void baf_os_free(void* ptr);

/* Precise shadow-stack GC */
typedef struct BafGcFastAlloc {
    const BafTypeDesc* desc;
    uint8_t* cur;
    uint8_t* end;
} BafGcFastAlloc;

extern BafGcFastAlloc baf_gc_fast;
extern BafGcFrame* baf_gc_top;
void baf_gc_push_frame(BafGcFrame* frame);
void baf_gc_pop_frame(BafGcFrame* frame);
void* baf_gc_alloc(const BafTypeDesc* desc);
void* baf_gc_alloc_slow(const BafTypeDesc* desc);
void* baf_gc_alloc_array(const BafTypeDesc* elem_desc, int64_t count);
void* baf_gc_alloc_array_uninit(const BafTypeDesc* elem_desc, int64_t count);
/* The bytes of the slot that an allocation of `bytes` takes, counting any array header;
 * `bytes` itself when that is too large for a slot. */
int64_t baf_gc_slot_bytes(int64_t bytes);
void baf_gc_collect(void);

/* Snapshot write barrier. While baf_gc_marking is nonzero, call one of these
 * before overwriting memory that holds managed references. The first takes a
 * destination anywhere. The second takes reference storage outside the heap,
 * such as a map table. Neither collects. */
extern int32_t baf_gc_marking;
#ifdef __clang__
__attribute__((preserve_most))
#endif
void baf_gc_write_barrier(void* dst, uint64_t bytes);
void baf_gc_shade_words(const void* src, uint64_t bytes);

/* GC diagnostics & tuning */
int64_t baf_gc_live_objects(void);
int64_t baf_gc_bytes_allocated(void);
/* Cumulative heap allocations and bytes charged, including map backing tables. */
void baf_gc_allocation_totals(uint64_t* allocs_out, uint64_t* bytes_out);
int64_t baf_gc_collections(void);
typedef struct BafGcCycleStats {
    uint64_t collection;
    uint64_t pause_ns;
    uint64_t stop_ns;
    uint64_t prepare_ns;
    uint64_t roots_ns;
    uint64_t mark_ns;
    uint64_t sweep_ns;
    uint64_t large_sweep_ns;
    uint64_t mark_workers;
    uint64_t retired_bytes;
    uint64_t lazy_sweep_spans;
    uint64_t lazy_sweep_large_objects;
} BafGcCycleStats;
void baf_gc_last_cycle(BafGcCycleStats* out);
void baf_gc_set_threshold(int64_t bytes);

/* Where the collector's committed memory goes. Every byte of span_bytes and
 * large_mapped_bytes lands in exactly one of the categories under it.
 * Taken at the close of a cycle, before sweeping, an allocated object counts as
 * live if it was marked or allocated during the cycle, and as garbage otherwise.
 * Taken at any other time (classified == 0), there are no marks to read and
 * every allocated object counts as live. */
typedef struct BafGcFootprint {
    uint64_t collection; /* cycle that closed, or the cycle count when taken on demand */
    uint64_t classified;
    uint64_t heap_goal_bytes;

    uint64_t span_count;
    uint64_t span_bytes;          /* committed 16 KiB small-object spans */
    uint64_t small_live_bytes;    /* requested payload of live small objects */
    uint64_t small_garbage_bytes; /* slot bytes of unmarked small objects */
    uint64_t small_rounding_bytes; /* live slot bytes beyond the payload: size-class rounding, array headers;
                                      * a pointer-free array records no length, and counts its whole slot as live */
    uint64_t small_free_bytes;    /* unallocated slots in committed spans */
    uint64_t span_overhead_bytes; /* span headers and tails too small for a slot */

    uint64_t large_count;
    uint64_t large_mapped_bytes;
    uint64_t large_live_bytes;
    uint64_t large_garbage_bytes;   /* mapped bytes of unmarked large objects */
    uint64_t large_rounding_bytes;  /* live mapped bytes beyond the payload: header, page rounding */

    uint64_t empty_span_cache_bytes;
    uint64_t large_cache_bytes;     /* freed large mappings kept for reuse, global and per thread */
    uint64_t retired_bytes;         /* freed mappings not yet unmapped */
    uint64_t metadata_bytes;        /* type tables and an estimate of touched page-directory pages */
} BafGcFootprint;
void baf_gc_footprint(BafGcFootprint* out);

/* Pacing. The heap may grow by goal_percent of the live heap the last cycle
 * traced before the next cycle finishes (100 doubles it), or without bound when
 * it is -1 ("off"). A nonzero memory limit caps committed heap memory, softly:
 * a live heap larger than the limit still gets room to allocate.
 * The compiler calls baf_gc_configure at startup with the [gc] table of
 * baf.toml: goal_percent below -1 and memory_limit 0 leave the defaults.
 * BAF_GC_GOAL and BAF_MEMORY_LIMIT in the environment override both. The
 * setters return the previous value. */
void baf_gc_configure(int64_t goal_percent, int64_t memory_limit);
int64_t baf_gc_set_goal_percent(int64_t percent);
int64_t baf_gc_set_memory_limit(int64_t bytes);

/* Slices & bounds checks */
void baf_slice_make_into(const BafTypeDesc* elem_desc, int64_t len, int64_t cap, BafSlice* out);
void baf_slice_append_into(const BafSlice* s, const BafTypeDesc* elem_desc, const void* elem_ptr, BafSlice* out);
void baf_str_from_bytes_into(const BafSlice* bytes, const BafTypeDesc* u8_desc, BafString* out);
void baf_bytes_from_str_into(const BafString* s, const BafTypeDesc* u8_desc, BafSlice* out);
void baf_str_concat_into(const BafString* a, const BafString* b, const BafTypeDesc* u8_desc, BafString* out);
int64_t baf_slice_copy(const BafSlice* dst, const void* src_data, int64_t src_len, uint64_t elem_size);
bool baf_rt_iface_eq(const void* lhs_itab, const void* lhs_data,
                     const void* rhs_itab, const void* rhs_data,
                     bool is_any);
void baf_rt_uncomparable_panic(const char* type_name);

/* Low-level I/O & process hooks */
typedef enum BafFmtTag {
    BAF_FMT_I64  = 0,
    BAF_FMT_U64  = 1,
    BAF_FMT_F64  = 2,
    BAF_FMT_BOOL = 3,
    BAF_FMT_STR  = 4,
    BAF_FMT_NAME = 5, /* a value printf cannot format, shown as its type name in str_data */
} BafFmtTag;

typedef struct BafFmtArg {
    int64_t tag;          /* BafFmtTag */
    int64_t i64_val;      /* signed int, unsigned bits, bool (0/1), or str length */
    double f64_val;       /* f32/f64 promoted to double */
    const char* str_data; /* str data pointer (not guaranteed NUL-terminated) */
} BafFmtArg;

void baf_rt_printf(const char* fmt_data, int64_t fmt_len, const BafFmtArg* args, int64_t arg_count);
/* The caller roots the format and string arguments across this allocation. */
BafString baf_rt_sprintf(const char* fmt_data, int64_t fmt_len, const BafFmtArg* args, int64_t arg_count);
/* printf and sprintf with the boxed values of an []any as arguments. descs lists the descriptors of
   bool, i8, i16, i32, i64, u8, u16, u32, u64, f32, f64 and str. */
void baf_rt_printf_any(const char* fmt_data, int64_t fmt_len, const BafSlice* values, const BafTypeDesc* const* descs);
BafString baf_rt_sprintf_any(const char* fmt_data, int64_t fmt_len, const BafSlice* values,
                             const BafTypeDesc* const* descs);
int64_t baf_rt_format_f64(double val, uint8_t verb, int64_t prec, uint64_t dst_addr, int64_t dst_cap);
void baf_rt_write_stdout(BafString s, bool newline);
/* A source.Location. The compiler emits these as constants; loc may be null where no position is known. */
typedef struct BafLocation {
    BafString file;
    BafString function;
    int32_t line;
    int32_t column;
} BafLocation;

void baf_rt_panic_str(const char* data, int64_t len, const BafLocation* loc);
// Prints the stack below a panic, leaving out the frames down to loc, which the
// panic message already named. loc may be null.
void baf_rt_traceback(const BafLocation* loc);
// Names the input a fuzz target is running on, which a panic prints after its
// trace; a negative len clears it (std/testing/fuzz.baf).
void baf_rt_set_fuzz_input(const uint8_t* data, int64_t len);
void baf_rt_panic_arg(const BafFmtArg* arg, const BafLocation* loc);

/* Synchronization primitives (std/sync) */
void baf_task_futex_wait(int32_t* word, int32_t expected);
void baf_task_futex_wake(int32_t* word, int32_t count);
// A lifo waiter is the first to be released.
void baf_task_sem_acquire(uint32_t* sema, bool lifo);
void baf_task_sem_release(uint32_t* sema);
bool baf_task_can_spin(void);

/* Time (std/time) */
int64_t baf_time_monotonic_ns(void);
int64_t baf_time_realtime_ns(void);
void baf_time_sleep_ns(int64_t ns);

/* OS & filesystem (std/os) */
void baf_os_init_args(const void* init_sp);
int64_t baf_os_argc(void);
int64_t baf_os_arg_copy(int64_t index, uint8_t* dst, int64_t cap);
int64_t baf_os_envc(void);
int64_t baf_os_env_copy(int64_t index, uint8_t* dst, int64_t cap);
int64_t baf_os_spawn(BafString path, const BafString* argv, int64_t argc,
                     const BafString* envp, int64_t envc, BafString dir,
                     int64_t stdin_fd, int64_t stdout_fd, int64_t stderr_fd,
                     int64_t* pid_out);

/* Hardware-accelerated AES and AES-GCM (std/crypto/aes, x86-64 AES-NI/PCLMULQDQ) */
bool baf_crypto_has_aes_gcm(void);
void baf_crypto_aes_expand_enc_key(uint64_t key_addr, int64_t key_len, uint64_t enc_keys_addr);
void baf_crypto_aes_expand_dec_key(uint64_t enc_keys_addr, int64_t rounds, uint64_t dec_keys_addr);
void baf_crypto_aes_encrypt_block(uint64_t enc_keys_addr, int64_t rounds, uint64_t dst_addr, uint64_t src_addr);
void baf_crypto_aes_decrypt_block(uint64_t dec_keys_addr, int64_t rounds, uint64_t dst_addr, uint64_t src_addr);
void baf_crypto_aes_gcm_init(uint64_t enc_keys_addr, int64_t rounds, uint64_t h_powers_addr);
void baf_crypto_aes_gcm_seal(uint64_t enc_keys_addr, int64_t rounds, uint64_t h_powers_addr,
                             uint64_t nonce_addr, uint64_t aad_addr, int64_t aad_len,
                             uint64_t pt_addr, int64_t pt_len, uint64_t ct_addr, uint64_t tag_addr);
bool baf_crypto_aes_gcm_open(uint64_t enc_keys_addr, int64_t rounds, uint64_t h_powers_addr,
                             uint64_t nonce_addr, uint64_t aad_addr, int64_t aad_len,
                             uint64_t ct_addr, int64_t ct_len, uint64_t tag_addr, uint64_t pt_addr);

/* Hardware-accelerated SHA-256 and PBKDF2-HMAC-SHA256 (std/crypto/sha256,
   x86-64 SHA-NI / AArch64 SHA2 crypto extensions) */
bool baf_crypto_has_sha256(void);
void baf_crypto_sha256_blocks(uint32_t* state, const uint8_t* data, int64_t num_blocks);
void baf_crypto_sha256_pbkdf2(const uint8_t* password, int64_t password_len,
                              const uint8_t* salt, int64_t salt_len,
                              int64_t iterations,
                              uint8_t* out, int64_t out_len);

#ifdef __cplusplus
}
#endif
