#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*BafGcMarkCb)(void* ptr, void* ctx);
typedef void (*BafGcTraceFn)(void* obj, BafGcMarkCb mark_cb, void* ctx);
typedef void (*BafGcFinalizeFn)(void* obj);
typedef bool (*BafEqFn)(const void* a, const void* b);

typedef struct BafTypeDesc {
    const char* name;
    uint64_t size;
    uint64_t ptr_count;
    const uint64_t* ptr_offsets;
    BafGcTraceFn trace_fn;
    BafGcFinalizeFn finalize_fn;
    BafEqFn eq_fn;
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

typedef struct BafMap BafMap;

typedef struct BafMapIter {
    BafMap* map;
    int64_t index;
} BafMapIter;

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
void baf_task_spawn(BafTaskFn fn, void* env);
void baf_task_spawn_scoped(BafTaskFn fn, void* env, uint64_t cancel_handle);
void baf_task_spawn_child(BafTaskChildFn runner, void* state, void* fn_ptr, void* env_ptr, uint64_t cancel_handle);
uint64_t baf_task_cancel_enter(int64_t deadline_ns, bool has_deadline, bool shielded, uint64_t* prev_out);
void baf_task_cancel_exit(uint64_t cancel_handle, uint64_t prev_handle);
void baf_task_cancel(uint64_t cancel_handle, int32_t reason);
int32_t baf_task_cancel_reason(uint64_t cancel_handle);
int32_t baf_task_current_cancel_reason(void);
int32_t baf_task_sleep_cancellable(int64_t ns);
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

/* IPv4 TCP sockets. Addresses pack the host-order IPv4 number above the low 16 port bits. */
typedef struct BafSocket {
    int64_t fd;
    int32_t users;
    int32_t mutex;   /* Guards this socket's descriptor, users, and poll_desc. */
    void* poll_desc; /* Runtime netpoller descriptor (not traced by GC). */
} BafSocket;

int64_t baf_net_listen(uint64_t address);
int64_t baf_net_dial(uint64_t address);
int64_t baf_net_addr(int64_t fd, bool peer);
int64_t baf_net_accept(BafSocket* socket, int64_t* peer_addr_out);
int64_t baf_net_read(BafSocket* socket, uint8_t* buf, int64_t len);
int64_t baf_net_write(BafSocket* socket, const uint8_t* buf, int64_t len);
int64_t baf_net_close(BafSocket* socket);

void* baf_rt_memcpy(void* dst, const void* src, uint64_t n);
void* baf_rt_memmove(void* dst, const void* src, uint64_t n);
void* baf_rt_memset(void* dst, int32_t c, uint64_t n);
int32_t baf_rt_memcmp(const void* a, const void* b, uint64_t n);
int64_t baf_rt_compare_strings(BafString a, BafString b);
int64_t baf_rt_count_trailing_zeros(uint64_t bits);
int64_t baf_rt_index_byte(uint64_t addr, int64_t len, uint8_t needle);

typedef struct BafStrSwitchShortEntry {
    uint64_t key_bits;
    uint32_t len;
    int32_t case_id;
} BafStrSwitchShortEntry;

typedef struct BafStrSwitchLongEntry {
    const uint8_t* ptr;
    uint32_t len;
    int32_t case_id;
} BafStrSwitchLongEntry;

int32_t baf_str_switch_short(const uint8_t* ptr, int64_t len,
                             const BafStrSwitchShortEntry* table, uint64_t mask);
int32_t baf_str_switch_long(const uint8_t* ptr, int64_t len,
                            const BafStrSwitchLongEntry* table, uint64_t mask);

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
/* Last pause duration and, if requested, the completed collection count from the same snapshot. */
int64_t baf_gc_last_pause_ns(int64_t* collections_out);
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

/* Slices & bounds checks */
BafSlice baf_slice_make(const BafTypeDesc* elem_desc, int64_t len, int64_t cap);
void baf_slice_make_into(const BafTypeDesc* elem_desc, int64_t len, int64_t cap, BafSlice* out);
BafSlice baf_slice_append(BafSlice s, const BafTypeDesc* elem_desc, const void* elem_ptr);
void baf_slice_append_into(const BafSlice* s, const BafTypeDesc* elem_desc, const void* elem_ptr, BafSlice* out);
void baf_str_from_bytes_into(const BafSlice* bytes, const BafTypeDesc* u8_desc, BafString* out);
BafString baf_rt_ascii_lower(BafString s);
void baf_bytes_from_str_into(const BafString* s, const BafTypeDesc* u8_desc, BafSlice* out);
void baf_str_concat_into(const BafString* a, const BafString* b, const BafTypeDesc* u8_desc, BafString* out);
int64_t baf_slice_copy(const BafSlice* dst, const void* src_data, int64_t src_len, uint64_t elem_size);
void baf_rt_bounds_check(int64_t idx, int64_t len);
void baf_rt_bounds_panic(int64_t idx, int64_t len);
void baf_rt_slice_bounds_check(int64_t low, int64_t high, int64_t max_len);
void baf_rt_slice_bounds_panic(int64_t low, int64_t high, int64_t max_len);
void baf_rt_nil_iface_panic(void);
void baf_rt_nil_ptr_panic(void);
void baf_rt_div_zero_panic(void);
void baf_rt_neg_shift_panic(void);
bool baf_rt_ptr_eq(const void* a, const void* b);
bool baf_rt_iface_eq(const void* lhs_itab, const void* lhs_data,
                     const void* rhs_itab, const void* rhs_data,
                     bool is_any);
void baf_rt_uncomparable_panic(const char* type_name);

/* Maps */
BafMap* baf_map_make(const BafTypeDesc* key_desc, const BafTypeDesc* val_desc,
                   bool key_is_string, int64_t cap_hint);
int64_t baf_map_len(const BafMap* m);
/* If val_out is non-null, write the value or its zero value on a miss. */
bool baf_map_get(const BafMap* m, const void* key_ptr, void* val_out, uint64_t nil_val_size);
void baf_map_set(BafMap* m, const void* key_ptr, const void* val_ptr);
/* Returns a slot for immediate use, inserting a zero value when the key is absent.
 * The compiler must finish the update before any call or safepoint. */
void* baf_map_find_or_insert(BafMap* m, const void* key_ptr);
void baf_map_delete(BafMap* m, const void* key_ptr);
BafMapIter baf_map_iter_init(BafMap* m);
void baf_map_iter_init_into(BafMap* m, BafMapIter* out);
bool baf_map_iter_next(BafMapIter* it, void* key_out, void* val_out);

/* Testing runner hooks */
void baf_rt_test_begin(int64_t results_fd);
void baf_rt_test_start(const char* name);
void baf_rt_test_fail(BafString msg);
void baf_rt_test_end(const char* name, bool failed);
bool baf_rt_test_current_failed(void);
int32_t baf_rt_test_summary(void);

/* Low-level I/O & process hooks */
typedef enum BafFmtTag {
    BAF_FMT_I64  = 0,
    BAF_FMT_U64  = 1,
    BAF_FMT_F64  = 2,
    BAF_FMT_BOOL = 3,
    BAF_FMT_STR  = 4,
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
int64_t baf_rt_format_f64(double val, uint8_t verb, int64_t prec, uint64_t dst_addr, int64_t dst_cap);
void baf_rt_print_i64(int64_t v);
void baf_rt_print_f64(double v);
void baf_rt_print_bool(bool v);
void baf_rt_print_str(BafString s);
void baf_rt_write_stdout(BafString s, bool newline);
void baf_rt_panic_str(const char* data, int64_t len);
void baf_rt_panic_arg(const BafFmtArg* arg);
void baf_rt_exit(int64_t code);

/* Synchronization primitives (std/sync) */
typedef struct BafMutex {
    int32_t state;
    uint32_t sema;
} BafMutex;

typedef struct BafRWMutex {
    int32_t state;
    int32_t writer_waiters;
    int32_t reader_waiters;
    int32_t writer_sem;
    int32_t reader_sem;
    int32_t mutex;
} BafRWMutex;

typedef struct BafWaitGroup {
    uint64_t state;
    int32_t sem;
    int32_t pad;
} BafWaitGroup;

void baf_sync_mutex_lock(BafMutex* m);
bool baf_sync_mutex_lock_fast(BafMutex* m);
void baf_sync_mutex_lock_slow(BafMutex* m);
bool baf_sync_mutex_try_lock(BafMutex* m);
void baf_sync_mutex_unlock(BafMutex* m);

void baf_sync_rwmutex_rlock(BafRWMutex* rw);
void baf_sync_rwmutex_runlock(BafRWMutex* rw);
void baf_sync_rwmutex_lock(BafRWMutex* rw);
void baf_sync_rwmutex_unlock(BafRWMutex* rw);

void baf_sync_wg_add(BafWaitGroup* wg, int64_t delta);
void baf_sync_wg_wait(BafWaitGroup* wg);

int64_t baf_sync_atomic_load_i64(const int64_t* ptr);
void baf_sync_atomic_store_i64(int64_t* ptr, int64_t val);
int64_t baf_sync_atomic_add_i64(int64_t* ptr, int64_t delta);
int64_t baf_sync_atomic_swap_i64(int64_t* ptr, int64_t val);
bool baf_sync_atomic_cas_i64(int64_t* ptr, int64_t expected, int64_t desired);

uint64_t baf_sync_atomic_load_u64(const uint64_t* ptr);
void baf_sync_atomic_store_u64(uint64_t* ptr, uint64_t val);
uint64_t baf_sync_atomic_add_u64(uint64_t* ptr, uint64_t delta);
uint64_t baf_sync_atomic_swap_u64(uint64_t* ptr, uint64_t val);
bool baf_sync_atomic_cas_u64(uint64_t* ptr, uint64_t expected, uint64_t desired);

int32_t baf_sync_atomic_load_i32(const int32_t* ptr);
void baf_sync_atomic_store_i32(int32_t* ptr, int32_t val);
int32_t baf_sync_atomic_swap_i32(int32_t* ptr, int32_t val);
bool baf_sync_atomic_cas_i32(int32_t* ptr, int32_t expected, int32_t desired);

/* Time (std/time) */
int64_t baf_time_monotonic_ns(void);
void baf_time_realtime(int64_t* sec_out, int64_t* nsec_out);
void baf_time_sleep_ns(int64_t ns);

/* OS & filesystem (std/os) */
typedef struct BafFileStat {
    int64_t size;
    int64_t mod_time_sec;
    uint32_t mode;
    uint32_t is_dir;
} BafFileStat;

void baf_os_init_args(const void* init_sp);
int64_t baf_os_argc(void);
int64_t baf_os_arg_copy(int64_t index, uint8_t* dst, int64_t cap);
int64_t baf_os_envc(void);
int64_t baf_os_env_copy(int64_t index, uint8_t* dst, int64_t cap);
int64_t baf_os_getpid(void);
int64_t baf_os_getcwd(uint8_t* dst, int64_t cap);
int64_t baf_os_chdir(BafString path);
int64_t baf_os_getrandom(uint8_t* dst, int64_t len);
int64_t baf_os_open(BafString path, int64_t flags, uint32_t perm);
int64_t baf_os_close(int64_t fd);
int64_t baf_os_read(int64_t fd, uint8_t* buf, int64_t len);
int64_t baf_os_write(int64_t fd, const uint8_t* buf, int64_t len);
int64_t baf_os_lseek(int64_t fd, int64_t offset, int64_t whence);
int64_t baf_os_fsync(int64_t fd);
int64_t baf_os_stat(BafString path, BafFileStat* out);
int64_t baf_os_fstat(int64_t fd, BafFileStat* out);
int64_t baf_os_mkdir(BafString path, uint32_t perm);
int64_t baf_os_unlink(BafString path);
int64_t baf_os_rmdir(BafString path);
int64_t baf_os_rename(BafString oldpath, BafString newpath);
int64_t baf_os_getdents64(int64_t fd, uint8_t* buf, int64_t cap);
int64_t baf_os_dirent_copy(const uint8_t* buf, int64_t offset, int64_t* next_off_out,
                           uint8_t* kind_out, uint8_t* name_dst, int64_t name_cap);
int64_t baf_os_pipe(int64_t* read_fd_out, int64_t* write_fd_out);
int64_t baf_os_spawn(BafString path, const BafString* argv, int64_t argc,
                     const BafString* envp, int64_t envc, BafString dir,
                     int64_t stdin_fd, int64_t stdout_fd, int64_t stderr_fd,
                     int64_t* pid_out);
int64_t baf_os_waitpid(int64_t pid, int32_t* exit_code_out, int32_t* signal_out);
int64_t baf_os_kill(int64_t pid, int64_t sig);

#ifdef __cplusplus
}
#endif
