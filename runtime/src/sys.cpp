#include "baf_runtime.h"
#include "sys_internal.hpp"
#include "thread_internal.hpp"

#include <cstdint>

namespace {

constexpr uint64_t kPageSize = 4096;
constexpr uint64_t kProtReadWrite = 3;      // PROT_READ | PROT_WRITE
constexpr uint64_t kMapPrivAnon = 0x22;   // MAP_PRIVATE | MAP_ANONYMOUS
constexpr uint64_t kMapNoReserve = 0x4000; // MAP_NORESERVE

#if defined(__x86_64__)
constexpr int64_t kSysWrite = 1;
constexpr int64_t kSysMmap = 9;
constexpr int64_t kSysMprotect = 10;
constexpr int64_t kSysMunmap = 11;
constexpr int64_t kSysExitGroup = 231;
constexpr int64_t kSysExit = 60;
constexpr int64_t kSysFutex = 202;
constexpr int64_t kSysArchPrctl = 158;
constexpr int64_t kSysSchedGetAffinity = 204;

inline int64_t raw_syscall1(int64_t n, uint64_t a1) {
    int64_t ret;
    asm volatile("syscall"
                 : "=a"(ret)
                 : "a"(n), "D"(a1)
                 : "rcx", "r11", "memory");
    return ret;
}

inline int64_t raw_syscall2(int64_t n, uint64_t a1, uint64_t a2) {
    int64_t ret;
    asm volatile("syscall"
                 : "=a"(ret)
                 : "a"(n), "D"(a1), "S"(a2)
                 : "rcx", "r11", "memory");
    return ret;
}

inline int64_t raw_syscall3(int64_t n, uint64_t a1, uint64_t a2, uint64_t a3) {
    int64_t ret;
    asm volatile("syscall"
                 : "=a"(ret)
                 : "a"(n), "D"(a1), "S"(a2), "d"(a3)
                 : "rcx", "r11", "memory");
    return ret;
}

inline int64_t raw_syscall6(int64_t n, uint64_t a1, uint64_t a2, uint64_t a3,
                            uint64_t a4, uint64_t a5, uint64_t a6) {
    int64_t ret;
    register uint64_t r10 asm("r10") = a4;
    register uint64_t r8 asm("r8") = a5;
    register uint64_t r9 asm("r9") = a6;
    asm volatile("syscall"
                 : "=a"(ret)
                 : "a"(n), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
                 : "rcx", "r11", "memory");
    return ret;
}
#elif defined(__aarch64__)
constexpr int64_t kSysWrite = 64;
constexpr int64_t kSysMmap = 222;
constexpr int64_t kSysMprotect = 226;
constexpr int64_t kSysMunmap = 215;
constexpr int64_t kSysExitGroup = 94;
constexpr int64_t kSysExit = 93;
constexpr int64_t kSysFutex = 98;
constexpr int64_t kSysSchedGetAffinity = 123;

inline int64_t raw_syscall1(int64_t n, uint64_t a1) {
    register int64_t x8 asm("x8") = n;
    register uint64_t x0 asm("x0") = a1;
    asm volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return static_cast<int64_t>(x0);
}

inline int64_t raw_syscall2(int64_t n, uint64_t a1, uint64_t a2) {
    register int64_t x8 asm("x8") = n;
    register uint64_t x0 asm("x0") = a1;
    register uint64_t x1 asm("x1") = a2;
    asm volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1) : "memory");
    return static_cast<int64_t>(x0);
}

inline int64_t raw_syscall3(int64_t n, uint64_t a1, uint64_t a2, uint64_t a3) {
    register int64_t x8 asm("x8") = n;
    register uint64_t x0 asm("x0") = a1;
    register uint64_t x1 asm("x1") = a2;
    register uint64_t x2 asm("x2") = a3;
    asm volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return static_cast<int64_t>(x0);
}

inline int64_t raw_syscall6(int64_t n, uint64_t a1, uint64_t a2, uint64_t a3,
                            uint64_t a4, uint64_t a5, uint64_t a6) {
    register int64_t x8 asm("x8") = n;
    register uint64_t x0 asm("x0") = a1;
    register uint64_t x1 asm("x1") = a2;
    register uint64_t x2 asm("x2") = a3;
    register uint64_t x3 asm("x3") = a4;
    register uint64_t x4 asm("x4") = a5;
    register uint64_t x5 asm("x5") = a6;
    asm volatile("svc #0"
                 : "+r"(x0)
                 : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                 : "memory");
    return static_cast<int64_t>(x0);
}
#else
#error "Unsupported architecture for freestanding Linux syscalls"
#endif

uint64_t align_up_page(uint64_t n) {
    if (n == 0) return kPageSize;
    return (n + (kPageSize - 1)) & ~(kPageSize - 1);
}

} // namespace

int64_t baf_sys_detail::syscall(int64_t number, uint64_t a1, uint64_t a2, uint64_t a3,
                                uint64_t a4, uint64_t a5, uint64_t a6) {
    return raw_syscall6(number, a1, a2, a3, a4, a5, a6);
}

namespace baf_thread_detail {

void* map_stack(uint64_t size, uint64_t guard_size, bool lazy) {
    void* base = nullptr;
    if (lazy) {
        // The kernel backs a page only once it is touched, so a large stack
        // costs address space until a task recurses into it.
        const int64_t res = raw_syscall6(kSysMmap, 0, align_up_page(size), kProtReadWrite,
                                         kMapPrivAnon | kMapNoReserve, static_cast<uint64_t>(-1), 0);
        if (static_cast<uint64_t>(res) < static_cast<uint64_t>(-4095LL)) {
            base = reinterpret_cast<void*>(res);
        }
    } else {
        base = baf_sys_mmap(size);
    }
    if (base == nullptr) {
        return nullptr;
    }
    if (raw_syscall3(kSysMprotect, reinterpret_cast<uint64_t>(base), guard_size, 0) != 0) {
        baf_sys_munmap(base, size);
        return nullptr;
    }
    return base;
}

bool set_thread_pointer(void* ptr) {
#if defined(__x86_64__)
    constexpr uint64_t kArchSetFs = 0x1002;
    return raw_syscall2(kSysArchPrctl, kArchSetFs, reinterpret_cast<uint64_t>(ptr)) == 0;
#elif defined(__aarch64__)
    asm volatile("msr tpidr_el0, %0" : : "r"(ptr) : "memory");
    return true;
#endif
}

// The child resumes after the syscall with a new stack, so it must enter
// compiled code through a fresh call. Only the parent returns to the caller.
BAF_NO_SPLIT_STACK [[gnu::naked, gnu::noinline]] int64_t clone_thread(uint64_t, void*, int32_t*, void*, void (*)()) {
#if defined(__x86_64__)
    asm volatile(
        "mov %%r8, %%r9\n"
        "mov %%rcx, %%r8\n"
        "mov %%rdx, %%r10\n"
        "mov $56, %%eax\n"
        "syscall\n"
        "test %%rax, %%rax\n"
        "jnz 1f\n"
        "xor %%ebp, %%ebp\n"
        "call *%%r9\n"
        "ud2\n"
        "1: ret\n"
        ::: "memory");
#elif defined(__aarch64__)
    asm volatile(
        "mov x5, x4\n"
        "mov x4, x2\n"
        "mov x8, #220\n"
        "svc #0\n"
        "cbnz x0, 1f\n"
        "mov x29, xzr\n"
        "blr x5\n"
        "brk #0\n"
        "1: ret\n"
        ::: "memory");
#endif
}

BAF_NO_SPLIT_STACK [[gnu::naked, gnu::noinline]] void ctx_switch(void**, void*) {
#if defined(__x86_64__)
    asm volatile(
        "push %%rbp\n"
        "push %%rbx\n"
        "push %%r12\n"
        "push %%r13\n"
        "push %%r14\n"
        "push %%r15\n"
        "mov %%rsp, (%%rdi)\n"
        "mov %%rsi, %%rsp\n"
        "pop %%r15\n"
        "pop %%r14\n"
        "pop %%r13\n"
        "pop %%r12\n"
        "pop %%rbx\n"
        "pop %%rbp\n"
        "ret\n"
        ::: "memory");
#elif defined(__aarch64__)
    asm volatile(
        "sub sp, sp, #160\n"
        "stp x19, x20, [sp, #0]\n"
        "stp x21, x22, [sp, #16]\n"
        "stp x23, x24, [sp, #32]\n"
        "stp x25, x26, [sp, #48]\n"
        "stp x27, x28, [sp, #64]\n"
        "stp x29, x30, [sp, #80]\n"
        "stp d8,  d9,  [sp, #96]\n"
        "stp d10, d11, [sp, #112]\n"
        "stp d12, d13, [sp, #128]\n"
        "stp d14, d15, [sp, #144]\n"
        "mov x2, sp\n"
        "str x2, [x0]\n"
        "mov sp, x1\n"
        "ldp x19, x20, [sp, #0]\n"
        "ldp x21, x22, [sp, #16]\n"
        "ldp x23, x24, [sp, #32]\n"
        "ldp x25, x26, [sp, #48]\n"
        "ldp x27, x28, [sp, #64]\n"
        "ldp x29, x30, [sp, #80]\n"
        "ldp d8,  d9,  [sp, #96]\n"
        "ldp d10, d11, [sp, #112]\n"
        "ldp d12, d13, [sp, #128]\n"
        "ldp d14, d15, [sp, #144]\n"
        "add sp, sp, #160\n"
        "ret\n"
        ::: "memory");
#endif
}

void* init_context(void* stack_top, void (*entry)()) {
#if defined(__x86_64__)
    auto* sp = reinterpret_cast<uint64_t*>(reinterpret_cast<uintptr_t>(stack_top) & ~uintptr_t(15));
    *(--sp) = 0; // Align stack so entry sees rsp % 16 == 8.
    *(--sp) = reinterpret_cast<uint64_t>(entry);
    *(--sp) = 0; // rbp
    *(--sp) = 0; // rbx
    *(--sp) = 0; // r12
    *(--sp) = 0; // r13
    *(--sp) = 0; // r14
    *(--sp) = 0; // r15
    return sp;
#elif defined(__aarch64__)
    auto* sp = reinterpret_cast<uint64_t*>(reinterpret_cast<uintptr_t>(stack_top) & ~uintptr_t(15));
    sp -= 20;
    for (int i = 0; i < 20; ++i) {
        sp[i] = 0;
    }
    sp[11] = reinterpret_cast<uint64_t>(entry); // x30 (lr) at offset 88
    return sp;
#endif
}

uint32_t cpu_count() {
    uint64_t mask[16] = {};
    const int64_t rc = raw_syscall3(kSysSchedGetAffinity, 0, sizeof(mask),
                                    reinterpret_cast<uint64_t>(mask));
    uint32_t count = 0;
    if (rc > 0) {
        const uint64_t words = static_cast<uint64_t>(rc) / sizeof(uint64_t);
        for (uint64_t i = 0; i < words && i < 16; ++i) {
            count += static_cast<uint32_t>(__builtin_popcountll(mask[i]));
        }
    }
    if (count == 0) {
        count = 4;
    }
    if (count > 64) {
        count = 64;
    }
    return count;
}

void futex_wait(int32_t* word, int32_t expected, bool private_word) {
    constexpr uint64_t kFutexWait = 0;
    constexpr uint64_t kFutexPrivate = 128;
    const uint64_t op = private_word ? kFutexWait | kFutexPrivate : kFutexWait;
    (void)raw_syscall6(kSysFutex, reinterpret_cast<uint64_t>(word), op, expected, 0, 0, 0);
}

void futex_wake(int32_t* word, int32_t count) {
    constexpr uint64_t kFutexWakePrivate = 129;
    (void)raw_syscall3(kSysFutex, reinterpret_cast<uint64_t>(word), kFutexWakePrivate, count);
}

[[noreturn]] void exit_thread() {
    (void)raw_syscall1(kSysExit, 0);
    __builtin_trap();
}

[[noreturn]] void panic_errno(const char* msg, int64_t val, bool has_val) {
    int64_t len = 0;
    while (msg[len] != '\0') {
        ++len;
    }
    (void)baf_sys_write(2, msg, len);
    if (has_val) {
        char digits[24];
        int pos = sizeof(digits);
        do {
            digits[--pos] = static_cast<char>('0' + val % 10);
            val /= 10;
        } while (val > 0);
        (void)baf_sys_write(2, digits + pos, sizeof(digits) - pos);
    }
    (void)baf_sys_write(2, "\n", 1);
    baf_rt_traceback(nullptr);
    baf_sys_exit(1);
    __builtin_trap();
}

} // namespace baf_thread_detail

extern "C" {

int64_t baf_sys_write(int64_t fd, const void* buf, int64_t len) {
    if (buf == nullptr || len <= 0) {
        return 0;
    }
    const auto* p = static_cast<const uint8_t*>(buf);
    int64_t written = 0;
    while (written < len) {
        int64_t r = raw_syscall3(kSysWrite,
                                 static_cast<uint64_t>(fd),
                                 reinterpret_cast<uint64_t>(p + written),
                                 static_cast<uint64_t>(len - written));
        if (r == -4) { // EINTR
            continue;
        }
        if (r <= 0) {
            return (written > 0) ? written : r;
        }
        written += r;
    }
    return written;
}

void* baf_sys_mmap(uint64_t len) {
    const uint64_t aligned = align_up_page(len);
    const int64_t res = raw_syscall6(kSysMmap, 0, aligned, kProtReadWrite,
                                     kMapPrivAnon, static_cast<uint64_t>(-1), 0);
    const uint64_t ures = static_cast<uint64_t>(res);
    if (ures >= static_cast<uint64_t>(-4095LL)) {
        return nullptr;
    }
    return reinterpret_cast<void*>(ures);
}

void baf_sys_munmap(void* ptr, uint64_t len) {
    if (ptr == nullptr || len == 0) {
        return;
    }
    (void)raw_syscall2(kSysMunmap, reinterpret_cast<uint64_t>(ptr), align_up_page(len));
}

void baf_sys_exit(int64_t code) {
    (void)raw_syscall1(kSysExitGroup, static_cast<uint64_t>(code));
    for (;;) {
        (void)raw_syscall1(kSysExitGroup, static_cast<uint64_t>(code));
    }
}

} // extern "C"
