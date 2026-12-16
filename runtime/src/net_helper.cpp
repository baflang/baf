#include "baf_runtime.h"
#include "sys_internal.hpp"
#include "thread_internal.hpp"

#include <cerrno>
#include <fcntl.h>
#include <linux/memfd.h>
#include <linux/sched.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>

extern "C" const unsigned char baf_net_helper_start[];
extern "C" const unsigned char baf_net_helper_end[];
extern "C" const char* const* baf_os_initial_environment();

namespace {

using baf_sys_detail::syscall;

int64_t helper_fd = -1;

int64_t open_helper() {
    int64_t cached = __atomic_load_n(&helper_fd, __ATOMIC_ACQUIRE);
    if (cached >= 0) {
        return cached;
    }
    const int64_t fd = syscall(SYS_memfd_create, reinterpret_cast<uint64_t>("baf-net"), MFD_CLOEXEC);
    if (fd < 0) {
        return fd;
    }
    const auto size = reinterpret_cast<uintptr_t>(baf_net_helper_end) -
                      reinterpret_cast<uintptr_t>(baf_net_helper_start);
    uint64_t offset = 0;
    while (offset < size) {
        const int64_t n = syscall(SYS_write, fd,
                                  reinterpret_cast<uint64_t>(baf_net_helper_start + offset),
                                  size - offset);
        if (n == -EINTR) {
            continue;
        }
        if (n <= 0) {
            syscall(SYS_close, fd);
            return n < 0 ? n : -EIO;
        }
        offset += n;
    }
    if (!__atomic_compare_exchange_n(&helper_fd, &cached, fd, false,
                                     __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
        syscall(SYS_close, fd);
        return cached;
    }
    return fd;
}

bool copy_argument(char* dest, uint64_t capacity, BafString src) {
    if (src.len < 0 || static_cast<uint64_t>(src.len) >= capacity) {
        return false;
    }
    for (int64_t i = 0; i < src.len; ++i) {
        if (src.data[i] == '\0') {
            return false;
        }
        dest[i] = src.data[i];
    }
    dest[src.len] = '\0';
    return true;
}

const char* fd_arg(int fd, char (&buffer)[16]) {
    char* cursor = buffer + sizeof(buffer) - 1;
    *cursor = '\0';
    do {
        *--cursor = static_cast<char>('0' + fd % 10);
        fd /= 10;
    } while (fd != 0);
    return cursor;
}

void stop_helper(int64_t pidfd, bool graceful) {
    const bool threaded = baf_rt_threaded;
    if (threaded) {
        baf_thread_detail::task_block_begin();
    }
    int64_t ready = 0;
    if (graceful) {
        pollfd event{static_cast<int>(pidfd), POLLIN, 0};
        timespec limit{0, 100'000'000};
        ready = syscall(SYS_ppoll, reinterpret_cast<uint64_t>(&event), 1,
                        reinterpret_cast<uint64_t>(&limit), 0);
    }
    if (ready <= 0) {
        syscall(SYS_pidfd_send_signal, pidfd, SIGKILL, 0, 0);
    }
    siginfo_t status{};
    while (syscall(SYS_waitid, P_PIDFD, pidfd, reinterpret_cast<uint64_t>(&status),
                   WEXITED, 0) == -EINTR) {}
    syscall(SYS_close, pidfd);
    if (threaded) {
        baf_thread_detail::task_block_end();
    }
}

} // namespace

struct HelperArgs {
    BafString address;
    BafString name;
    BafString ca_file;
};

extern "C" int64_t baf_net_helper_open(bool tls, const HelperArgs* args_in, int64_t* pidfd_out) {
    char target[1024];
    char hostname[256];
    char ca_path[4096];
    if (!copy_argument(target, sizeof(target), args_in->address) ||
        !copy_argument(hostname, sizeof(hostname), args_in->name) ||
        !copy_argument(ca_path, sizeof(ca_path), args_in->ca_file)) {
        return -EINVAL;
    }
    const int64_t exec_fd = open_helper();
    if (exec_fd < 0) {
        return exec_fd;
    }
    int pair[2];
    const int64_t result = syscall(SYS_socketpair, AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0,
                                   reinterpret_cast<uint64_t>(pair));
    if (result < 0) {
        return result;
    }

    // Normal Baf launches inherit stdin/stdout/stderr, but a caller can close them.
    // Keep the relay descriptor separate from those streams in the child.
    const int64_t child_socket = syscall(SYS_fcntl, pair[1], F_DUPFD_CLOEXEC, 3);
    syscall(SYS_close, pair[1]);
    if (child_socket < 0) {
        syscall(SYS_close, pair[0]);
        return child_socket;
    }

    char descriptor[16];
    const char* args[] = {"baf-net", fd_arg(static_cast<int>(child_socket), descriptor),
                          tls ? "tls" : "lookup", target, hostname, ca_path, nullptr};
    const auto* env = baf_os_initial_environment();
    const int64_t parent = syscall(SYS_getpid, 0);
    int pidfd = -1;
    const int64_t pid = syscall(SYS_clone, SIGCHLD | CLONE_PIDFD, 0, reinterpret_cast<uint64_t>(&pidfd));
    if (pid == 0) {
        // The child shares the parent's kernel TLS state until exec. Use only
        // raw system calls here, and exit without returning into the scheduler.
        if (syscall(SYS_prctl, PR_SET_PDEATHSIG, SIGKILL) == 0 &&
            syscall(SYS_getppid, 0) == parent &&
            syscall(SYS_fcntl, child_socket, F_SETFD, 0) == 0) {
            syscall(SYS_execveat, exec_fd, reinterpret_cast<uint64_t>(""),
                    reinterpret_cast<uint64_t>(args), reinterpret_cast<uint64_t>(env),
                    AT_EMPTY_PATH);
        }
        syscall(SYS_exit, 126);
        __builtin_unreachable();
    }
    syscall(SYS_close, child_socket);
    if (pid < 0) {
        syscall(SYS_close, pair[0]);
        return pid;
    }
    *pidfd_out = pidfd;
    return pair[0];
}

extern "C" int64_t baf_net_helper_close(BafSocket* socket, int64_t pidfd, bool graceful) {
    const int64_t result = baf_net_close(socket);
    if (result == 0) {
        stop_helper(pidfd, graceful);
    }
    return result;
}
