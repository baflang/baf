// Delivery of Unix signals to std/os/signal.
//
// Each Notifier owns a slot holding the signals it wants, the signals that
// arrived since it last looked, and an eventfd. The handler records a signal
// in the pending bits of every slot that wants it and bumps the slot's
// eventfd, so a task can wait for it on the netpoller.
//
// The handler may run on any thread while a slot changes. It counts itself in
// the slot's inflight word before it reads the mask, and a slot is torn down
// only after its mask is cleared and no handler is inside it.

#include "baf_runtime.h"
#include "sys_internal.hpp"
#include "thread_internal.hpp"

#include <cerrno>
#include <cstdint>
#include <sys/syscall.h>

namespace {

using baf_sys_detail::syscall;

constexpr int64_t kMaxSignal = 64;
constexpr int64_t kSlotCount = 128;

constexpr uint64_t kSigIgn = 1;
constexpr uint64_t kSaRestart = 0x10000000;
constexpr uint64_t kSaRestorer = 0x04000000;
constexpr uint64_t kSaOnstack = 0x08000000;
constexpr uint64_t kEfdNonblock = 04000;
constexpr uint64_t kEfdCloexec = 02000000;
constexpr int16_t kPollIn = 1;

// Signals that cannot be caught, or that report a fault in the instruction
// that raised them, so returning from a handler would only raise them again.
constexpr uint64_t bit(int64_t sig) {
    return uint64_t(1) << (sig - 1);
}
constexpr uint64_t kUnhandledMask = bit(4) | bit(7) | bit(8) | bit(9) | bit(11) | bit(19);

// The kernel's struct sigaction, which is the same on x86-64 and AArch64.
struct KernelSigaction {
    uint64_t handler;
    uint64_t flags;
    uint64_t restorer;
    uint64_t mask;
};

struct PollFd {
    int32_t fd;
    int16_t events;
    int16_t revents;
};

struct Slot {
    uint64_t mask;
    uint64_t pending;
    int64_t fd;
    uint32_t inflight;
    bool used;
};

Slot g_slots[kSlotCount];
baf_thread_detail::Mutex g_mutex;
// Signals set to be ignored by ignore().
uint64_t g_ignored = 0;
// Signals whose disposition at startup is saved in g_original.
uint64_t g_saved = 0;
KernelSigaction g_original[kMaxSignal];

extern "C" void baf_signal_restorer();

// Returns from a handler. Linux requires one on x86-64; AArch64 would fall
// back to the vDSO, which a static executable may lack.
#if defined(__x86_64__)
asm(".text\n"
    ".p2align 4\n"
    "baf_signal_restorer:\n"
    "    mov $15, %rax\n"
    "    syscall\n"
    "    ud2\n");
#elif defined(__aarch64__)
asm(".text\n"
    ".p2align 2\n"
    "baf_signal_restorer:\n"
    "    mov x8, #139\n"
    "    svc #0\n"
    "    brk #0\n");
#else
#error "unsupported architecture"
#endif

void handle_signal_body(int sig);

// Runs on the thread's alternate signal stack where it has one, so a signal
// frame never lands on a small task stack segment. The stack limit describes
// the interrupted stack, not this one, so it is cleared while the handler runs.
BAF_NO_SPLIT_STACK void handle_signal(int sig) {
#if defined(__x86_64__)
    uintptr_t guard;
    asm volatile("movq %%fs:112, %0" : "=r"(guard));
    baf_thread_detail::set_stack_guard(0);
    handle_signal_body(sig);
    baf_thread_detail::set_stack_guard(guard);
#else
    handle_signal_body(sig);
#endif
}

void handle_signal_body(int sig) {
    if (sig < 1 || sig > kMaxSignal) {
        return;
    }
    const uint64_t b = bit(sig);
    const uint64_t one = 1;
    for (int64_t i = 0; i < kSlotCount; ++i) {
        Slot& s = g_slots[i];
        __atomic_add_fetch(&s.inflight, 1, __ATOMIC_SEQ_CST);
        if ((__atomic_load_n(&s.mask, __ATOMIC_SEQ_CST) & b) != 0) {
            __atomic_or_fetch(&s.pending, b, __ATOMIC_SEQ_CST);
            const int64_t fd = __atomic_load_n(&s.fd, __ATOMIC_ACQUIRE);
            if (fd >= 0) {
                (void)syscall(SYS_write, static_cast<uint64_t>(fd),
                              reinterpret_cast<uint64_t>(&one), sizeof(one));
            }
        }
        __atomic_sub_fetch(&s.inflight, 1, __ATOMIC_SEQ_CST);
    }
}

int64_t set_action(int64_t sig, const KernelSigaction* act, KernelSigaction* old) {
    return syscall(SYS_rt_sigaction, static_cast<uint64_t>(sig), reinterpret_cast<uint64_t>(act),
                   reinterpret_cast<uint64_t>(old), sizeof(uint64_t));
}

bool valid_mask(uint64_t mask) {
    return mask != 0 && (mask & kUnhandledMask) == 0;
}

// Points each signal in mask at the handler, SIG_IGN or its startup
// disposition, according to the slots and the ignored set. Holds g_mutex.
int64_t update_dispositions_locked(uint64_t mask) {
    uint64_t wanted = 0;
    for (int64_t i = 0; i < kSlotCount; ++i) {
        wanted |= g_slots[i].mask;
    }
    int64_t first_error = 0;
    for (int64_t sig = 1; sig <= kMaxSignal; ++sig) {
        const uint64_t b = bit(sig);
        if ((mask & b) == 0) {
            continue;
        }
        KernelSigaction act{};
        if ((g_ignored & b) != 0) {
            act.handler = kSigIgn;
        } else if ((wanted & b) != 0) {
            act.handler = reinterpret_cast<uint64_t>(&handle_signal);
            act.flags = kSaRestart | kSaRestorer | kSaOnstack;
            act.restorer = reinterpret_cast<uint64_t>(&baf_signal_restorer);
            // Block every signal while the handler runs, so it never nests.
            act.mask = ~uint64_t(0);
        } else if ((g_saved & b) != 0) {
            act = g_original[sig - 1];
        } else {
            continue;
        }
        KernelSigaction old{};
        const int64_t rc = set_action(sig, &act, &old);
        if (rc < 0) {
            if (first_error == 0) {
                first_error = rc;
            }
            continue;
        }
        if ((g_saved & b) == 0) {
            g_original[sig - 1] = old;
            g_saved |= b;
        }
    }
    return first_error;
}

Slot* slot_at(int64_t index) {
    if (index < 0 || index >= kSlotCount) {
        return nullptr;
    }
    return &g_slots[index];
}

bool g_slots_ready = false;

void ensure_slots_locked() {
    if (!g_slots_ready) {
        for (int64_t i = 0; i < kSlotCount; ++i) {
            g_slots[i].fd = -1;
        }
        g_slots_ready = true;
    }
}

} // namespace

extern "C" {

// Starts delivering the signals in mask, where bit n-1 stands for signal n.
// Returns the slot, or a negated errno.
int64_t baf_signal_subscribe(uint64_t mask) {
    if (!valid_mask(mask)) {
        return -EINVAL;
    }
    baf_thread_detail::Lock lock(g_mutex);
    ensure_slots_locked();
    int64_t index = -1;
    for (int64_t i = 0; i < kSlotCount; ++i) {
        if (!g_slots[i].used) {
            index = i;
            break;
        }
    }
    if (index < 0) {
        return -ENOSPC;
    }
    const int64_t fd = syscall(SYS_eventfd2, 0, kEfdNonblock | kEfdCloexec);
    if (fd < 0) {
        return fd;
    }
    Slot& s = g_slots[index];
    s.used = true;
    __atomic_store_n(&s.pending, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&s.fd, fd, __ATOMIC_RELEASE);
    __atomic_store_n(&s.mask, mask, __ATOMIC_SEQ_CST);
    const int64_t rc = update_dispositions_locked(mask);
    if (rc < 0) {
        __atomic_store_n(&s.mask, 0, __ATOMIC_SEQ_CST);
        (void)update_dispositions_locked(mask);
        while (__atomic_load_n(&s.inflight, __ATOMIC_SEQ_CST) != 0) {
            baf_thread_detail::cpu_relax();
        }
        __atomic_store_n(&s.fd, -1, __ATOMIC_RELEASE);
        (void)syscall(SYS_close, static_cast<uint64_t>(fd));
        s.used = false;
        return rc;
    }
    return index;
}

// Stops delivery to a slot, closes its eventfd and frees it.
void baf_signal_unsubscribe(int64_t index) {
    Slot* s = slot_at(index);
    if (s == nullptr) {
        return;
    }
    baf_thread_detail::Lock lock(g_mutex);
    if (!s->used) {
        return;
    }
    const uint64_t mask = __atomic_exchange_n(&s->mask, 0, __ATOMIC_SEQ_CST);
    (void)update_dispositions_locked(mask);
    while (__atomic_load_n(&s->inflight, __ATOMIC_SEQ_CST) != 0) {
        baf_thread_detail::cpu_relax();
    }
    const int64_t fd = s->fd;
    __atomic_store_n(&s->fd, -1, __ATOMIC_RELEASE);
    if (fd >= 0) {
        (void)syscall(SYS_close, static_cast<uint64_t>(fd));
    }
    __atomic_store_n(&s->pending, 0, __ATOMIC_SEQ_CST);
    s->used = false;
}

// Returns the slot's eventfd, or -1.
int64_t baf_signal_fd(int64_t index) {
    Slot* s = slot_at(index);
    return s == nullptr ? -1 : __atomic_load_n(&s->fd, __ATOMIC_ACQUIRE);
}

// Clears the slot's eventfd and returns the signals that arrived since the
// last call.
uint64_t baf_signal_take(int64_t index) {
    Slot* s = slot_at(index);
    if (s == nullptr) {
        return 0;
    }
    const int64_t fd = __atomic_load_n(&s->fd, __ATOMIC_ACQUIRE);
    if (fd >= 0) {
        uint64_t count = 0;
        while (syscall(SYS_read, static_cast<uint64_t>(fd), reinterpret_cast<uint64_t>(&count),
                       sizeof(count)) == -EINTR) {
        }
    }
    return __atomic_exchange_n(&s->pending, 0, __ATOMIC_SEQ_CST);
}

// Blocks the thread until the slot's eventfd is readable. For programs that
// do not run tasks, which have no netpoller. Returns 0 or a negated errno.
int64_t baf_signal_block(int64_t index) {
    Slot* s = slot_at(index);
    if (s == nullptr) {
        return -EBADF;
    }
    const int64_t fd = __atomic_load_n(&s->fd, __ATOMIC_ACQUIRE);
    if (fd < 0) {
        return -EBADF;
    }
    PollFd p{static_cast<int32_t>(fd), kPollIn, 0};
    int64_t rc = 0;
    do {
        rc = syscall(SYS_ppoll, reinterpret_cast<uint64_t>(&p), 1, 0, 0, 0);
    } while (rc == -EINTR && __atomic_load_n(&s->pending, __ATOMIC_SEQ_CST) == 0);
    return rc < 0 && rc != -EINTR ? rc : 0;
}

// Sets the signals in mask to be ignored. Returns 0 or a negated errno.
int64_t baf_signal_ignore(uint64_t mask) {
    if (!valid_mask(mask)) {
        return -EINVAL;
    }
    baf_thread_detail::Lock lock(g_mutex);
    ensure_slots_locked();
    g_ignored |= mask;
    return update_dispositions_locked(mask);
}

// Stops delivering the signals in mask to every slot, ends ignoring them, and
// restores their startup dispositions. Returns 0 or a negated errno.
int64_t baf_signal_reset(uint64_t mask) {
    if (!valid_mask(mask)) {
        return -EINVAL;
    }
    baf_thread_detail::Lock lock(g_mutex);
    ensure_slots_locked();
    for (int64_t i = 0; i < kSlotCount; ++i) {
        __atomic_and_fetch(&g_slots[i].mask, ~mask, __ATOMIC_SEQ_CST);
    }
    g_ignored &= ~mask;
    return update_dispositions_locked(mask);
}

// Reports whether sig is currently ignored, by ignore() or since startup.
bool baf_signal_ignored(int64_t sig) {
    if (sig < 1 || sig > kMaxSignal) {
        return false;
    }
    KernelSigaction old{};
    if (set_action(sig, nullptr, &old) < 0) {
        return false;
    }
    return old.handler == kSigIgn;
}

} // extern "C"
