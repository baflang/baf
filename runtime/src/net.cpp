#include "baf_runtime.h"
#include "sys_internal.hpp"
#include "thread_internal.hpp"

#include <bit>
#include <cerrno>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/syscall.h>

static_assert(sizeof(BafSocket) == 24, "BafSocket size must match Baf Socket struct layout");

namespace {

using baf_thread_detail::Lock;
using baf_thread_detail::PollDesc;
using baf_sys_detail::syscall;

constexpr int32_t kSocketClosing = 1 << 30;

// The stored descriptor is biased by one so a zero-initialized socket is closed.
// While operations hold references, close shuts the socket down and negates the
// stored descriptor. The last operation releases the descriptor to the kernel.
class SocketOperation {
public:
    explicit SocketOperation(BafSocket* socket) : socket_(socket) {
        int32_t u = __atomic_load_n(&socket_->users, __ATOMIC_RELAXED);
        for (;;) {
            if ((u & kSocketClosing) != 0) {
                return;
            }
            if (__atomic_compare_exchange_n(&socket_->users, &u, u + 1, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                break;
            }
        }
        const int64_t stored = __atomic_load_n(&socket_->fd, __ATOMIC_ACQUIRE);
        if (stored > 0) {
            fd = stored - 1;
            return;
        }
        release_ref();
    }

    ~SocketOperation() {
        if (fd < 0) {
            return;
        }
        release_ref();
    }

    PollDesc* ensure_poller(bool* newly_registered, bool want_write = false) {
        *newly_registered = false;
        auto* pd = static_cast<PollDesc*>(__atomic_load_n(&socket_->poll_desc, __ATOMIC_ACQUIRE));
        if (pd != nullptr) {
            return pd;
        }
        Lock lock(socket_->mutex);
        if (socket_->fd <= 0) {
            return nullptr;
        }
        pd = static_cast<PollDesc*>(socket_->poll_desc);
        if (pd != nullptr) {
            return pd;
        }
        pd = baf_thread_detail::netpoll_open(fd, want_write);
        if (pd != nullptr) {
            __atomic_store_n(&socket_->poll_desc, pd, __ATOMIC_RELEASE);
            *newly_registered = true;
        }
        return pd;
    }

    bool closed() const {
        return (__atomic_load_n(&socket_->users, __ATOMIC_ACQUIRE) & kSocketClosing) != 0 ||
               __atomic_load_n(&socket_->fd, __ATOMIC_ACQUIRE) <= 0;
    }

    SocketOperation(const SocketOperation&) = delete;
    SocketOperation& operator=(const SocketOperation&) = delete;

    int64_t fd = -EBADF;

private:
    void release_ref() {
        const int32_t prev = __atomic_fetch_sub(&socket_->users, 1, __ATOMIC_ACQ_REL);
        if (prev != (kSocketClosing | 1)) {
            return;
        }
        int64_t close_fd = -1;
        PollDesc* free_pd = nullptr;
        {
            Lock lock(socket_->mutex);
            if ((__atomic_load_n(&socket_->users, __ATOMIC_RELAXED) & ~kSocketClosing) == 0 &&
                socket_->fd < 0) {
                close_fd = -socket_->fd - 1;
                __atomic_store_n(&socket_->fd, 0, __ATOMIC_RELEASE);
                free_pd = static_cast<PollDesc*>(socket_->poll_desc);
                __atomic_store_n(&socket_->poll_desc, nullptr, __ATOMIC_RELEASE);
            }
        }
        if (close_fd >= 0) {
            syscall(SYS_close, close_fd);
            if (free_pd != nullptr) {
                baf_thread_detail::netpoll_free(free_pd);
            }
        }
    }

    BafSocket* socket_;
};

int64_t blocking_syscall(int64_t number, uint64_t a1, uint64_t a2,
                         uint64_t a3, uint64_t a4 = 0) {
    const bool threaded = baf_rt_threaded;
    if (threaded) {
        baf_thread_detail::task_block_begin();
    }
    int64_t result;
    do {
        result = syscall(number, a1, a2, a3, a4);
    } while (result == -EINTR && number != SYS_connect);
    if (threaded) {
        baf_thread_detail::task_block_end();
    }
    return result;
}

template <typename T>
T network_order(T value) {
    if constexpr (std::endian::native == std::endian::little) {
        return std::byteswap(value);
    }
    return value;
}

sockaddr_in ipv4_address(uint64_t address) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = network_order(static_cast<uint16_t>(address));
    addr.sin_addr.s_addr = network_order(static_cast<uint32_t>(address >> 16));
    return addr;
}

int64_t open_socket(int family) {
    const uint64_t flags = SOCK_STREAM | SOCK_CLOEXEC |
                           (baf_rt_threaded ? static_cast<uint64_t>(SOCK_NONBLOCK) : 0ULL);
    return syscall(SYS_socket, family, flags);
}

void set_tcp_nodelay(int64_t fd) {
    const int one = 1;
    (void)syscall(SYS_setsockopt, static_cast<uint64_t>(fd), IPPROTO_TCP, TCP_NODELAY,
                  reinterpret_cast<uint64_t>(&one), sizeof(one));
}

int64_t cancel_to_net_err(int32_t cancel) {
    return (cancel == BAF_CANCEL_DEADLINE) ? BAF_ERR_DEADLINE_EXCEEDED : BAF_ERR_CANCELED;
}

int64_t finish_open(int64_t fd, int64_t result) {
    if (result < 0) {
        syscall(SYS_close, fd);
        return result;
    }
    return fd;
}

int64_t listen_tcp(const sockaddr* addr, socklen_t size) {
    const int64_t fd = open_socket(addr->sa_family);
    if (fd < 0) {
        return fd;
    }
    const int one = 1;
    int64_t result = syscall(SYS_setsockopt, fd, SOL_SOCKET, SO_REUSEADDR,
                             reinterpret_cast<uint64_t>(&one), sizeof(one));
    if (result == 0 && addr->sa_family == AF_INET6) {
        result = syscall(SYS_setsockopt, fd, IPPROTO_IPV6, IPV6_V6ONLY,
                         reinterpret_cast<uint64_t>(&one), sizeof(one));
    }
    if (result == 0) {
        result = syscall(SYS_bind, fd, reinterpret_cast<uint64_t>(addr), size);
    }
    if (result == 0) {
        result = syscall(SYS_listen, fd, SOMAXCONN);
    }
    return finish_open(fd, result);
}

int64_t dial_tcp(const sockaddr* addr, socklen_t size) {
    if (baf_rt_threaded) {
        const int32_t cancel = baf_thread_detail::task_check_cancel();
        if (cancel != BAF_CANCEL_NONE) {
            return cancel_to_net_err(cancel);
        }
    }
    const int64_t fd = open_socket(addr->sa_family);
    if (fd < 0) {
        return fd;
    }
    if (!baf_rt_threaded) {
        const int64_t rc = blocking_syscall(SYS_connect, fd,
                                            reinterpret_cast<uint64_t>(addr), size);
        if (rc == 0) {
            set_tcp_nodelay(fd);
        }
        return finish_open(fd, rc);
    }

    int64_t rc = syscall(SYS_connect, fd, reinterpret_cast<uint64_t>(addr), size);
    if (rc == 0) {
        set_tcp_nodelay(fd);
        return fd;
    }
    if (rc != -EINPROGRESS) {
        return finish_open(fd, rc);
    }

    PollDesc* pd = baf_thread_detail::netpoll_open(fd, true);
    if (pd == nullptr) {
        return finish_open(fd, -ENOMEM);
    }
    int so_err = 0;
    socklen_t len = sizeof(so_err);
    for (;;) {
        const int32_t cancel = baf_thread_detail::netpoll_wait_write(pd);
        if (cancel != BAF_CANCEL_NONE) {
            rc = cancel_to_net_err(cancel);
            break;
        }
        so_err = 0;
        len = sizeof(so_err);
        const int64_t gso = syscall(SYS_getsockopt, static_cast<uint64_t>(fd), SOL_SOCKET, SO_ERROR,
                                    reinterpret_cast<uint64_t>(&so_err),
                                    reinterpret_cast<uint64_t>(&len));
        if (gso < 0) {
            rc = gso;
            break;
        }
        if (so_err == 0) {
            rc = 0;
            break;
        }
        if (so_err != EINPROGRESS) {
            rc = -static_cast<int64_t>(so_err);
            break;
        }
    }
    baf_thread_detail::netpoll_close(pd, fd);
    baf_thread_detail::netpoll_free(pd);
    if (rc == 0) {
        set_tcp_nodelay(fd);
    }
    return finish_open(fd, rc);
}

template <typename Address>
const sockaddr* socket_address(const Address& addr) {
    return reinterpret_cast<const sockaddr*>(&addr);
}

sockaddr_in6 ipv6_address(const uint8_t* ip, uint16_t port, uint32_t scope) {
    sockaddr_in6 addr{};
    addr.sin6_family = AF_INET6;
    addr.sin6_port = network_order(port);
    addr.sin6_scope_id = scope;
    for (unsigned i = 0; i < 16; ++i) {
        addr.sin6_addr.s6_addr[i] = ip[i];
    }
    return addr;
}

} // namespace

int64_t baf_net_listen(uint64_t address) {
    const auto addr = ipv4_address(address);
    return listen_tcp(socket_address(addr), sizeof(addr));
}

int64_t baf_net_dial(uint64_t address) {
    const auto addr = ipv4_address(address);
    return dial_tcp(socket_address(addr), sizeof(addr));
}

extern "C" int64_t baf_net_listen6(const uint8_t* ip, uint16_t port, uint32_t scope) {
    const auto addr = ipv6_address(ip, port, scope);
    return listen_tcp(socket_address(addr), sizeof(addr));
}

extern "C" int64_t baf_net_dial6(const uint8_t* ip, uint16_t port, uint32_t scope) {
    const auto addr = ipv6_address(ip, port, scope);
    return dial_tcp(socket_address(addr), sizeof(addr));
}

extern "C" int64_t baf_net_addr6(int64_t fd, bool peer, uint8_t* ip, uint32_t* scope) {
    sockaddr_in6 addr{};
    socklen_t size = sizeof(addr);
    const int64_t result = syscall(peer ? SYS_getpeername : SYS_getsockname, fd,
                                   reinterpret_cast<uint64_t>(&addr),
                                   reinterpret_cast<uint64_t>(&size));
    if (result < 0) {
        return result;
    }
    if (addr.sin6_family != AF_INET6 || size < sizeof(addr)) {
        return -EAFNOSUPPORT;
    }
    for (unsigned i = 0; i < 16; ++i) {
        ip[i] = addr.sin6_addr.s6_addr[i];
    }
    *scope = addr.sin6_scope_id;
    return network_order(addr.sin6_port);
}

static int64_t pack_ipv4(const sockaddr_in& addr) {
    return (static_cast<int64_t>(network_order(addr.sin_addr.s_addr)) << 16) |
           network_order(addr.sin_port);
}

int64_t baf_net_addr(int64_t fd, bool peer) {
    sockaddr_in addr{};
    socklen_t size = sizeof(addr);
    const int64_t result = syscall(peer ? SYS_getpeername : SYS_getsockname, fd,
                                  reinterpret_cast<uint64_t>(&addr),
                                  reinterpret_cast<uint64_t>(&size));
    if (result < 0) {
        return result;
    }
    return pack_ipv4(addr);
}

int64_t baf_net_accept(BafSocket* socket, int64_t* peer_addr_out) {
    SocketOperation op(socket);
    if (op.fd < 0) {
        return op.fd;
    }
    sockaddr_in peer{};
    socklen_t peer_len = sizeof(peer);
    const uint64_t peer_ptr = (peer_addr_out != nullptr) ? reinterpret_cast<uint64_t>(&peer) : 0;
    const uint64_t peer_len_ptr = (peer_addr_out != nullptr) ? reinterpret_cast<uint64_t>(&peer_len) : 0;

    if (!baf_rt_threaded) {
        int64_t fd;
        do {
            peer_len = sizeof(peer);
            fd = blocking_syscall(SYS_accept4, op.fd, peer_ptr, peer_len_ptr, SOCK_CLOEXEC);
        } while (fd == -ECONNABORTED);
        if (op.closed()) {
            if (fd >= 0) {
                syscall(SYS_close, fd);
            }
            return -EBADF;
        }
        if (fd >= 0) {
            set_tcp_nodelay(fd);
            if (peer_addr_out != nullptr) {
                *peer_addr_out = (peer_len >= sizeof(peer)) ? pack_ipv4(peer) : baf_net_addr(fd, true);
            }
        }
        return fd;
    }

    const int32_t pre_cancel = baf_thread_detail::task_check_cancel();
    if (pre_cancel != BAF_CANCEL_NONE) {
        return cancel_to_net_err(pre_cancel);
    }

    for (;;) {
        peer_len = sizeof(peer);
        const int64_t fd = syscall(SYS_accept4, op.fd, peer_ptr, peer_len_ptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (fd >= 0) {
            if (op.closed()) {
                syscall(SYS_close, fd);
                return -EBADF;
            }
            set_tcp_nodelay(fd);
            if (peer_addr_out != nullptr) {
                *peer_addr_out = (peer_len >= sizeof(peer)) ? pack_ipv4(peer) : baf_net_addr(fd, true);
            }
            return fd;
        }
        if (fd == -EINTR || fd == -ECONNABORTED) {
            if (op.closed()) {
                return -EBADF;
            }
            continue;
        }
        if (fd != -EAGAIN) {
            return op.closed() ? -EBADF : fd;
        }
        if (op.closed()) {
            return -EBADF;
        }
        bool newly_registered = false;
        PollDesc* pd = op.ensure_poller(&newly_registered);
        if (pd == nullptr) {
            return -EBADF;
        }
        if (newly_registered) {
            continue;
        }
        const int32_t cancel = baf_thread_detail::netpoll_wait_read(pd);
        if (op.closed()) {
            return -EBADF;
        }
        if (cancel != BAF_CANCEL_NONE) {
            return cancel_to_net_err(cancel);
        }
    }
}

int64_t baf_net_read(BafSocket* socket, uint8_t* buf, int64_t len) {
    SocketOperation op(socket);
    if (op.fd < 0 || len == 0) {
        return op.fd < 0 ? op.fd : 0;
    }
    const auto address = reinterpret_cast<uint64_t>(buf);
    if (!baf_rt_threaded) {
        int64_t result = syscall(SYS_recvfrom, op.fd, address, len, MSG_DONTWAIT);
        if (result == -EAGAIN || result == -EINTR) {
            result = blocking_syscall(SYS_recvfrom, op.fd, address, len, 0);
        }
        return result <= 0 && op.closed() ? -EBADF : result;
    }

    const int32_t pre_cancel = baf_thread_detail::task_check_cancel();
    if (pre_cancel != BAF_CANCEL_NONE) {
        return cancel_to_net_err(pre_cancel);
    }

    for (;;) {
        const int64_t result = syscall(SYS_recvfrom, op.fd, address, len, MSG_DONTWAIT);
        if (result >= 0) {
            return result == 0 && op.closed() ? -EBADF : result;
        }
        if (result == -EINTR) {
            if (op.closed()) {
                return -EBADF;
            }
            continue;
        }
        if (result != -EAGAIN) {
            return op.closed() ? -EBADF : result;
        }
        if (op.closed()) {
            return -EBADF;
        }
        bool newly_registered = false;
        PollDesc* pd = op.ensure_poller(&newly_registered);
        if (pd == nullptr) {
            return -EBADF;
        }
        if (newly_registered) {
            continue;
        }
        const int32_t cancel = baf_thread_detail::netpoll_wait_read(pd);
        if (op.closed()) {
            return -EBADF;
        }
        if (cancel != BAF_CANCEL_NONE) {
            return cancel_to_net_err(cancel);
        }
    }
}

int64_t baf_net_write(BafSocket* socket, const uint8_t* buf, int64_t len) {
    SocketOperation op(socket);
    if (op.fd < 0 || len == 0) {
        return op.fd < 0 ? op.fd : 0;
    }
    const auto address = reinterpret_cast<uint64_t>(buf);
    if (!baf_rt_threaded) {
        int64_t result = syscall(SYS_sendto, op.fd, address, len, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (result == -EAGAIN || result == -EINTR) {
            result = blocking_syscall(SYS_sendto, op.fd, address, len, MSG_NOSIGNAL);
        }
        return result <= 0 && op.closed() ? -EBADF : result;
    }

    const int32_t pre_cancel = baf_thread_detail::task_check_cancel();
    if (pre_cancel != BAF_CANCEL_NONE) {
        return cancel_to_net_err(pre_cancel);
    }

    for (;;) {
        const int64_t result = syscall(SYS_sendto, op.fd, address, len, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (result >= 0) {
            return result == 0 && op.closed() ? -EBADF : result;
        }
        if (result == -EINTR) {
            if (op.closed()) {
                return -EBADF;
            }
            continue;
        }
        if (result != -EAGAIN) {
            return op.closed() ? -EBADF : result;
        }
        if (op.closed()) {
            return -EBADF;
        }
        bool newly_registered = false;
        PollDesc* pd = op.ensure_poller(&newly_registered, true);
        if (pd == nullptr) {
            return -EBADF;
        }
        if (newly_registered || baf_thread_detail::netpoll_enable_write(pd, op.fd)) {
            continue;
        }
        const int32_t cancel = baf_thread_detail::netpoll_wait_write(pd);
        if (op.closed()) {
            return -EBADF;
        }
        if (cancel != BAF_CANCEL_NONE) {
            return cancel_to_net_err(cancel);
        }
    }
}

int64_t baf_net_close(BafSocket* socket) {
    int64_t fd = -1;
    PollDesc* pd = nullptr;
    {
        Lock lock(socket->mutex);
        if (socket->fd <= 0) {
            return -EBADF;
        }
        fd = socket->fd - 1;
        pd = static_cast<PollDesc*>(socket->poll_desc);
        const int32_t prev = __atomic_fetch_or(&socket->users, kSocketClosing, __ATOMIC_ACQ_REL);
        if ((prev & ~kSocketClosing) > 0) {
            __atomic_store_n(&socket->fd, -socket->fd, __ATOMIC_RELEASE);
            if (pd != nullptr) {
                baf_thread_detail::netpoll_close(pd, fd);
            }
            syscall(SYS_shutdown, fd, SHUT_RDWR);
            return 0;
        }
        __atomic_store_n(&socket->fd, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&socket->poll_desc, nullptr, __ATOMIC_RELEASE);
    }
    if (pd != nullptr) {
        baf_thread_detail::netpoll_close(pd, fd);
    }
    const int64_t rc = syscall(SYS_close, fd);
    if (pd != nullptr) {
        baf_thread_detail::netpoll_free(pd);
    }
    return rc;
}
