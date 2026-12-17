#include "baf_runtime.h"
#include "sys_internal.hpp"
#include "thread_internal.hpp"

#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>

static_assert(sizeof(BafFileStat) == 24, "BafFileStat size must match Baf FileStat");

namespace {

using baf_sys_detail::syscall;

constexpr int64_t kMaxPathBytes = 4096;

int64_t g_argc = 0;
const char* const* g_argv = nullptr;
int64_t g_envc = 0;
const char* const* g_envp = nullptr;

struct LinuxDirent64 {
    uint64_t d_ino;
    int64_t d_off;
    uint16_t d_reclen;
    uint8_t d_type;
    char d_name[];
};

int64_t cstr_len(const char* s) {
    if (s == nullptr) {
        return 0;
    }
    int64_t n = 0;
    while (s[n] != '\0') {
        ++n;
    }
    return n;
}

bool cstr_eq(const char* a, const char* b) {
    if (a == nullptr || b == nullptr) {
        return false;
    }
    while (*a != '\0' && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

struct Elf64Ehdr {
    uint8_t e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
};

struct Elf64Phdr {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
};

struct Elf64Dyn {
    int64_t d_tag;
    uint64_t d_val;
};

struct Elf64Sym {
    uint32_t st_name;
    uint8_t st_info;
    uint8_t st_other;
    uint16_t st_shndx;
    uint64_t st_value;
    uint64_t st_size;
};

uint32_t gnu_hash_str(const char* s) {
    uint32_t h = 5381;
    for (const auto* p = reinterpret_cast<const uint8_t*>(s); *p != '\0'; ++p) {
        h = (h << 5) + h + *p;
    }
    return h;
}

void* lookup_vdso_symbol(uintptr_t ehdr_addr, const char* target_name) {
    if (ehdr_addr == 0) {
        return nullptr;
    }
    const auto* ehdr = reinterpret_cast<const Elf64Ehdr*>(ehdr_addr);
    if (ehdr->e_ident[0] != 0x7f || ehdr->e_ident[1] != 'E' ||
        ehdr->e_ident[2] != 'L' || ehdr->e_ident[3] != 'F' ||
        ehdr->e_ident[4] != 2 || ehdr->e_phentsize != sizeof(Elf64Phdr) ||
        ehdr->e_phnum == 0 || ehdr->e_phnum > 64) {
        return nullptr;
    }

    const auto* phdrs = reinterpret_cast<const Elf64Phdr*>(ehdr_addr + ehdr->e_phoff);
    uintptr_t load_bias = ehdr_addr;
    bool found_load = false;
    const Elf64Dyn* dyn = nullptr;
    for (uint16_t i = 0; i < ehdr->e_phnum; ++i) {
        if (phdrs[i].p_type == 1 && !found_load) { // PT_LOAD
            load_bias = ehdr_addr + phdrs[i].p_offset - phdrs[i].p_vaddr;
            found_load = true;
        } else if (phdrs[i].p_type == 2) { // PT_DYNAMIC
            dyn = reinterpret_cast<const Elf64Dyn*>(ehdr_addr + phdrs[i].p_offset);
        }
    }
    if (!found_load || dyn == nullptr) {
        return nullptr;
    }

    auto resolve_ptr = [ehdr_addr, load_bias](uint64_t val) -> uintptr_t {
        if (val == 0) {
            return 0;
        }
        return (val >= ehdr_addr) ? static_cast<uintptr_t>(val)
                                  : static_cast<uintptr_t>(load_bias + val);
    };

    const char* strtab = nullptr;
    const Elf64Sym* symtab = nullptr;
    const uint32_t* sysv_hash = nullptr;
    const uint32_t* gnu_hash = nullptr;

    for (const Elf64Dyn* d = dyn; d->d_tag != 0; ++d) {
        if (d->d_tag == 5) { // DT_STRTAB
            strtab = reinterpret_cast<const char*>(resolve_ptr(d->d_val));
        } else if (d->d_tag == 6) { // DT_SYMTAB
            symtab = reinterpret_cast<const Elf64Sym*>(resolve_ptr(d->d_val));
        } else if (d->d_tag == 4) { // DT_HASH
            sysv_hash = reinterpret_cast<const uint32_t*>(resolve_ptr(d->d_val));
        } else if (d->d_tag == 0x6ffffef5LL) { // DT_GNU_HASH
            gnu_hash = reinterpret_cast<const uint32_t*>(resolve_ptr(d->d_val));
        }
    }
    if (strtab == nullptr || symtab == nullptr) {
        return nullptr;
    }

    if (gnu_hash != nullptr) {
        const uint32_t nbuckets = gnu_hash[0];
        const uint32_t symbias = gnu_hash[1];
        const uint32_t bloom_size = gnu_hash[2];
        const uint32_t bloom_shift = gnu_hash[3];
        if (nbuckets > 0 && bloom_size > 0) {
            const auto* bloom = reinterpret_cast<const uint64_t*>(gnu_hash + 4);
            const uint32_t* buckets = reinterpret_cast<const uint32_t*>(bloom + bloom_size);
            const uint32_t* chains = buckets + nbuckets;
            const uint32_t h = gnu_hash_str(target_name);
            const uint64_t word = bloom[(h / 64) % bloom_size];
            const uint64_t mask = (1ULL << (h % 64)) | (1ULL << ((h >> bloom_shift) % 64));
            if ((word & mask) == mask) {
                uint32_t idx = buckets[h % nbuckets];
                if (idx >= symbias) {
                    const uint32_t target_hash = h & ~1U;
                    for (;;) {
                        const uint32_t ch = chains[idx - symbias];
                        if ((ch & ~1U) == target_hash) {
                            const Elf64Sym& sym = symtab[idx];
                            if ((sym.st_info & 0xfU) == 2 && sym.st_shndx != 0 &&
                                cstr_eq(strtab + sym.st_name, target_name)) {
                                return reinterpret_cast<void*>(load_bias + sym.st_value);
                            }
                        }
                        if ((ch & 1U) != 0) {
                            break;
                        }
                        ++idx;
                    }
                }
            }
        }
    }

    if (sysv_hash != nullptr) {
        const uint32_t nchain = sysv_hash[1];
        for (uint32_t i = 1; i < nchain; ++i) {
            const Elf64Sym& sym = symtab[i];
            if ((sym.st_info & 0xfU) == 2 && sym.st_shndx != 0 &&
                cstr_eq(strtab + sym.st_name, target_name)) {
                return reinterpret_cast<void*>(load_bias + sym.st_value);
            }
        }
    }

    return nullptr;
}

void init_vdso(const char* const* envp, int64_t envc) {
    baf_vdso_clock_gettime = nullptr;
    const auto* auxv = reinterpret_cast<const uint64_t*>(envp + envc + 1);
    uintptr_t ehdr_addr = 0;
    for (int i = 0; i < 128; ++i) {
        const uint64_t a_type = auxv[i * 2];
        const uint64_t a_val = auxv[i * 2 + 1];
        if (a_type == 0) { // AT_NULL
            break;
        }
        if (a_type == 33) { // AT_SYSINFO_EHDR
            ehdr_addr = static_cast<uintptr_t>(a_val);
            break;
        }
    }
    if (ehdr_addr == 0) {
        return;
    }
    void* fn = lookup_vdso_symbol(ehdr_addr, "__vdso_clock_gettime");
    if (fn == nullptr) {
        fn = lookup_vdso_symbol(ehdr_addr, "__kernel_clock_gettime");
    }
    baf_vdso_clock_gettime = reinterpret_cast<BafClockGettimeFn>(fn);
}

int64_t copy_cpath(BafString s, char* buf, int64_t cap) {
    if (s.len < 0 || (s.len > 0 && s.data == nullptr)) {
        return -EINVAL;
    }
    if (s.len == 0) {
        return -ENOENT;
    }
    if (s.len >= cap) {
        return -ENAMETOOLONG;
    }
    for (int64_t i = 0; i < s.len; ++i) {
        if (s.data[i] == '\0') {
            return -EINVAL;
        }
        buf[i] = s.data[i];
    }
    buf[s.len] = '\0';
    return 0;
}

void fill_stat(const struct stat& st, BafFileStat* out) {
    out->size = static_cast<int64_t>(st.st_size);
    out->mod_time_sec = static_cast<int64_t>(st.st_mtim.tv_sec);
    out->mode = static_cast<uint32_t>(st.st_mode);
    out->is_dir = S_ISDIR(st.st_mode) ? 1U : 0U;
}

int64_t copy_cstr_slice(const char* src, uint8_t* dst, int64_t cap) {
    if (src == nullptr) {
        return 0;
    }
    const int64_t len = cstr_len(src);
    if (dst != nullptr && cap > 0) {
        const int64_t n = (len < cap) ? len : cap;
        if (n > 0) {
            baf_rt_memcpy(dst, src, static_cast<uint64_t>(n));
        }
    }
    return len;
}

[[noreturn]] void child_fail(int err_fd, int64_t neg_err) {
    int32_t code = (neg_err < 0) ? static_cast<int32_t>(-neg_err) : EIO;
    const auto* p = reinterpret_cast<const uint8_t*>(&code);
    uint64_t off = 0;
    while (off < sizeof(code)) {
        const int64_t n = syscall(SYS_write,
                                  static_cast<uint64_t>(err_fd),
                                  reinterpret_cast<uint64_t>(p + off),
                                  sizeof(code) - off);
        if (n == -EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        off += static_cast<uint64_t>(n);
    }
    syscall(SYS_exit, 127);
    __builtin_unreachable();
}

} // namespace

extern "C" {

BafClockGettimeFn baf_vdso_clock_gettime = nullptr;

void baf_os_init_args(const void* init_sp) {
    g_argc = 0;
    g_argv = nullptr;
    g_envc = 0;
    g_envp = nullptr;
    baf_vdso_clock_gettime = nullptr;
    if (init_sp == nullptr) {
        return;
    }
    const auto* sp = static_cast<const uint64_t*>(init_sp);
    const int64_t argc = static_cast<int64_t>(sp[0]);
    if (argc < 0 || argc > (1LL << 20)) {
        return;
    }
    const char* const* argv = reinterpret_cast<const char* const*>(sp + 1);
    const char* const* envp = argv + argc + 1;
    int64_t envc = 0;
    while (envc < (1LL << 20) && envp[envc] != nullptr) {
        ++envc;
    }
    g_argc = argc;
    g_argv = argv;
    g_envc = envc;
    g_envp = envp;
    init_vdso(envp, envc);
}

const char* const* baf_os_initial_environment() {
    return g_envp;
}

int64_t baf_os_argc(void) {
    return g_argc;
}

int64_t baf_os_arg_copy(int64_t index, uint8_t* dst, int64_t cap) {
    if (index < 0 || index >= g_argc || g_argv == nullptr) {
        return -EINVAL;
    }
    return copy_cstr_slice(g_argv[index], dst, cap);
}

int64_t baf_os_envc(void) {
    return g_envc;
}

int64_t baf_os_env_copy(int64_t index, uint8_t* dst, int64_t cap) {
    if (index < 0 || index >= g_envc || g_envp == nullptr) {
        return -EINVAL;
    }
    return copy_cstr_slice(g_envp[index], dst, cap);
}

int64_t baf_os_getpid(void) {
    return syscall(SYS_getpid, 0);
}

int64_t baf_os_getcwd(uint8_t* dst, int64_t cap) {
    if (dst == nullptr || cap <= 0) {
        return -EINVAL;
    }
    const int64_t rc = syscall(SYS_getcwd, reinterpret_cast<uint64_t>(dst),
                               static_cast<uint64_t>(cap));
    if (rc < 0) {
        return rc;
    }
    // SYS_getcwd returns length including the trailing NUL on Linux.
    if (rc > 0 && dst[rc - 1] == '\0') {
        return rc - 1;
    }
    return rc;
}

int64_t baf_os_chdir(BafString path) {
    char buf[kMaxPathBytes];
    const int64_t err = copy_cpath(path, buf, sizeof(buf));
    if (err < 0) {
        return err;
    }
    return syscall(SYS_chdir, reinterpret_cast<uint64_t>(buf));
}

int64_t baf_os_getrandom(uint8_t* dst, int64_t len) {
    if (len == 0) {
        return 0;
    }
    if (dst == nullptr || len < 0) {
        return -EINVAL;
    }
    const bool threaded = baf_rt_threaded;
    if (threaded) {
        baf_thread_detail::task_block_begin();
    }
    int64_t done = 0;
    int64_t rc = 0;
    while (done < len) {
        do {
            rc = syscall(SYS_getrandom,
                         reinterpret_cast<uint64_t>(dst + done),
                         static_cast<uint64_t>(len - done), 0);
        } while (rc == -EINTR);
        if (rc <= 0) {
            break;
        }
        done += rc;
    }
    if (threaded) {
        baf_thread_detail::task_block_end();
    }
    return rc < 0 ? rc : done;
}

int64_t baf_os_open(BafString path, int64_t flags, uint32_t perm) {
    char buf[kMaxPathBytes];
    const int64_t err = copy_cpath(path, buf, sizeof(buf));
    if (err < 0) {
        return err;
    }
    int64_t rc;
    do {
        rc = syscall(SYS_openat,
                     static_cast<uint64_t>(AT_FDCWD),
                     reinterpret_cast<uint64_t>(buf),
                     static_cast<uint64_t>(flags | O_CLOEXEC),
                     static_cast<uint64_t>(perm));
    } while (rc == -EINTR);
    return rc;
}

int64_t baf_os_close(int64_t fd) {
    if (fd < 0) {
        return -EBADF;
    }
    return syscall(SYS_close, static_cast<uint64_t>(fd));
}

int64_t baf_os_read(int64_t fd, uint8_t* buf, int64_t len) {
    if (fd < 0) {
        return -EBADF;
    }
    if (len <= 0) {
        return 0;
    }
    const bool threaded = baf_rt_threaded;
    if (threaded) {
        baf_thread_detail::task_block_begin();
    }
    int64_t rc;
    do {
        rc = syscall(SYS_read,
                     static_cast<uint64_t>(fd),
                     reinterpret_cast<uint64_t>(buf),
                     static_cast<uint64_t>(len));
    } while (rc == -EINTR);
    if (threaded) {
        baf_thread_detail::task_block_end();
    }
    return rc;
}

int64_t baf_os_write(int64_t fd, const uint8_t* buf, int64_t len) {
    if (fd < 0) {
        return -EBADF;
    }
    if (len <= 0) {
        return 0;
    }
    const bool threaded = baf_rt_threaded;
    if (threaded) {
        baf_thread_detail::task_block_begin();
    }
    int64_t rc;
    do {
        rc = syscall(SYS_write,
                     static_cast<uint64_t>(fd),
                     reinterpret_cast<uint64_t>(buf),
                     static_cast<uint64_t>(len));
    } while (rc == -EINTR);
    if (threaded) {
        baf_thread_detail::task_block_end();
    }
    return rc;
}

int64_t baf_os_lseek(int64_t fd, int64_t offset, int64_t whence) {
    if (fd < 0) {
        return -EBADF;
    }
    return syscall(SYS_lseek,
                   static_cast<uint64_t>(fd),
                   static_cast<uint64_t>(offset),
                   static_cast<uint64_t>(whence));
}

int64_t baf_os_fsync(int64_t fd) {
    if (fd < 0) {
        return -EBADF;
    }
    int64_t rc;
    do {
        rc = syscall(SYS_fsync, static_cast<uint64_t>(fd));
    } while (rc == -EINTR);
    return rc;
}

int64_t baf_os_stat(BafString path, BafFileStat* out) {
    if (out == nullptr) {
        return -EINVAL;
    }
    char buf[kMaxPathBytes];
    const int64_t err = copy_cpath(path, buf, sizeof(buf));
    if (err < 0) {
        return err;
    }
    struct stat st{};
    const int64_t rc = syscall(SYS_newfstatat,
                               static_cast<uint64_t>(AT_FDCWD),
                               reinterpret_cast<uint64_t>(buf),
                               reinterpret_cast<uint64_t>(&st),
                               0);
    if (rc < 0) {
        return rc;
    }
    fill_stat(st, out);
    return 0;
}

int64_t baf_os_fstat(int64_t fd, BafFileStat* out) {
    if (fd < 0) {
        return -EBADF;
    }
    if (out == nullptr) {
        return -EINVAL;
    }
    struct stat st{};
    const int64_t rc = syscall(SYS_fstat,
                               static_cast<uint64_t>(fd),
                               reinterpret_cast<uint64_t>(&st));
    if (rc < 0) {
        return rc;
    }
    fill_stat(st, out);
    return 0;
}

int64_t baf_os_mkdir(BafString path, uint32_t perm) {
    char buf[kMaxPathBytes];
    const int64_t err = copy_cpath(path, buf, sizeof(buf));
    if (err < 0) {
        return err;
    }
    return syscall(SYS_mkdirat,
                   static_cast<uint64_t>(AT_FDCWD),
                   reinterpret_cast<uint64_t>(buf),
                   static_cast<uint64_t>(perm));
}

int64_t baf_os_unlink(BafString path) {
    char buf[kMaxPathBytes];
    const int64_t err = copy_cpath(path, buf, sizeof(buf));
    if (err < 0) {
        return err;
    }
    return syscall(SYS_unlinkat,
                   static_cast<uint64_t>(AT_FDCWD),
                   reinterpret_cast<uint64_t>(buf),
                   0);
}

int64_t baf_os_rmdir(BafString path) {
    char buf[kMaxPathBytes];
    const int64_t err = copy_cpath(path, buf, sizeof(buf));
    if (err < 0) {
        return err;
    }
    return syscall(SYS_unlinkat,
                   static_cast<uint64_t>(AT_FDCWD),
                   reinterpret_cast<uint64_t>(buf),
                   static_cast<uint64_t>(AT_REMOVEDIR));
}

int64_t baf_os_rename(BafString oldpath, BafString newpath) {
    char oldbuf[kMaxPathBytes];
    char newbuf[kMaxPathBytes];
    const int64_t err1 = copy_cpath(oldpath, oldbuf, sizeof(oldbuf));
    if (err1 < 0) {
        return err1;
    }
    const int64_t err2 = copy_cpath(newpath, newbuf, sizeof(newbuf));
    if (err2 < 0) {
        return err2;
    }
    return syscall(SYS_renameat,
                   static_cast<uint64_t>(AT_FDCWD),
                   reinterpret_cast<uint64_t>(oldbuf),
                   static_cast<uint64_t>(AT_FDCWD),
                   reinterpret_cast<uint64_t>(newbuf));
}

int64_t baf_os_getdents64(int64_t fd, uint8_t* buf, int64_t cap) {
    if (fd < 0) {
        return -EBADF;
    }
    if (buf == nullptr || cap <= 0) {
        return -EINVAL;
    }
    return syscall(SYS_getdents64,
                   static_cast<uint64_t>(fd),
                   reinterpret_cast<uint64_t>(buf),
                   static_cast<uint64_t>(cap));
}

int64_t baf_os_dirent_copy(const uint8_t* buf, int64_t offset, int64_t* next_off_out,
                           uint8_t* kind_out, uint8_t* name_dst, int64_t name_cap) {
    if (buf == nullptr || offset < 0) {
        return -EINVAL;
    }
    const auto* de = reinterpret_cast<const LinuxDirent64*>(buf + offset);
    if (de->d_reclen < 20) {
        return -EINVAL;
    }
    if (next_off_out != nullptr) {
        *next_off_out = offset + static_cast<int64_t>(de->d_reclen);
    }
    if (kind_out != nullptr) {
        if (de->d_type == 4) { // DT_DIR
            *kind_out = 1;
        } else if (de->d_type == 0) { // DT_UNKNOWN
            *kind_out = 2;
        } else {
            *kind_out = 0;
        }
    }
    const int64_t max_name = static_cast<int64_t>(de->d_reclen) - 19;
    int64_t name_len = 0;
    while (name_len < max_name && de->d_name[name_len] != '\0') {
        ++name_len;
    }
    if (name_dst != nullptr && name_cap > 0) {
        const int64_t n = (name_len < name_cap) ? name_len : name_cap;
        if (n > 0) {
            baf_rt_memcpy(name_dst, de->d_name, static_cast<uint64_t>(n));
        }
    }
    return name_len;
}

int64_t baf_os_pipe(int64_t* read_fd_out, int64_t* write_fd_out) {
    if (read_fd_out == nullptr || write_fd_out == nullptr) {
        return -EINVAL;
    }
    int fds[2] = {-1, -1};
    const int64_t rc = syscall(SYS_pipe2, reinterpret_cast<uint64_t>(fds), O_CLOEXEC);
    if (rc < 0) {
        return rc;
    }
    *read_fd_out = fds[0];
    *write_fd_out = fds[1];
    return 0;
}

int64_t baf_os_spawn(BafString path, const BafString* argv, int64_t argc,
                     const BafString* envp, int64_t envc, BafString dir,
                     int64_t stdin_fd, int64_t stdout_fd, int64_t stderr_fd,
                     int64_t* pid_out) {
    if (pid_out == nullptr || argc < 0 || envc < 0 ||
        (argc > 0 && argv == nullptr) || (envc > 0 && envp == nullptr)) {
        return -EINVAL;
    }
    char path_buf[kMaxPathBytes];
    const int64_t path_err = copy_cpath(path, path_buf, sizeof(path_buf));
    if (path_err < 0) {
        return path_err;
    }

    char dir_buf[kMaxPathBytes];
    if (dir.len < 0) {
        return -EINVAL;
    }
    if (dir.len > 0) {
        const int64_t dir_err = copy_cpath(dir, dir_buf, sizeof(dir_buf));
        if (dir_err < 0) {
            return dir_err;
        }
    }

    uint64_t str_bytes = 0;
    auto measure_strings = [&](const BafString* items, int64_t count) -> int64_t {
        for (int64_t i = 0; i < count; ++i) {
            const BafString& s = items[i];
            if (s.len < 0 || (s.len > 0 && s.data == nullptr)) {
                return -EINVAL;
            }
            for (int64_t j = 0; j < s.len; ++j) {
                if (s.data[j] == '\0') {
                    return -EINVAL;
                }
            }
            str_bytes += static_cast<uint64_t>(s.len) + 1ULL;
        }
        return 0;
    };
    if (const int64_t err = measure_strings(argv, argc); err < 0) {
        return err;
    }
    if (const int64_t err = measure_strings(envp, envc); err < 0) {
        return err;
    }

    const uint64_t ptr_slots = static_cast<uint64_t>(argc) + 1ULL + static_cast<uint64_t>(envc) + 1ULL;
    const uint64_t total_alloc = ptr_slots * sizeof(char*) + str_bytes;
    void* raw_buf = baf_os_alloc(total_alloc);
    if (raw_buf == nullptr) {
        return -ENOMEM;
    }

    auto** c_argv = static_cast<char**>(raw_buf);
    auto** c_envp = c_argv + argc + 1;
    char* cursor = reinterpret_cast<char*>(c_envp + envc + 1);
    auto pack_strings = [&](char** out_ptrs, const BafString* items, int64_t count) {
        for (int64_t i = 0; i < count; ++i) {
            out_ptrs[i] = cursor;
            if (items[i].len > 0) {
                baf_rt_memcpy(cursor, items[i].data, static_cast<uint64_t>(items[i].len));
                cursor += items[i].len;
            }
            *cursor++ = '\0';
        }
        out_ptrs[count] = nullptr;
    };
    pack_strings(c_argv, argv, argc);
    pack_strings(c_envp, envp, envc);

    int err_pipe[2] = {-1, -1};
    if (const int64_t rc = syscall(SYS_pipe2, reinterpret_cast<uint64_t>(err_pipe), O_CLOEXEC); rc < 0) {
        baf_os_free(raw_buf);
        return rc;
    }
    if (err_pipe[1] < 3) {
        const int64_t moved = syscall(SYS_fcntl, static_cast<uint64_t>(err_pipe[1]), F_DUPFD_CLOEXEC, 3);
        syscall(SYS_close, static_cast<uint64_t>(err_pipe[1]));
        if (moved < 0) {
            syscall(SYS_close, static_cast<uint64_t>(err_pipe[0]));
            baf_os_free(raw_buf);
            return moved;
        }
        err_pipe[1] = static_cast<int>(moved);
    }

    const int64_t pid = syscall(SYS_clone, SIGCHLD, 0, 0, 0, 0);
    if (pid == 0) {
        // Child shares no heap/scheduler locks; use only raw syscalls until execve.
        syscall(SYS_close, static_cast<uint64_t>(err_pipe[0]));

        if (dir.len > 0) {
            const int64_t rc = syscall(SYS_chdir, reinterpret_cast<uint64_t>(dir_buf));
            if (rc < 0) {
                child_fail(err_pipe[1], rc);
            }
        }

        int64_t fds[3] = {stdin_fd, stdout_fd, stderr_fd};
        for (int i = 0; i < 3; ++i) {
            if (fds[i] < 0) {
                const int64_t flags = (i == 0 ? O_RDONLY : O_WRONLY) | O_CLOEXEC;
                const int64_t devnull = syscall(SYS_openat,
                                                static_cast<uint64_t>(AT_FDCWD),
                                                reinterpret_cast<uint64_t>("/dev/null"),
                                                static_cast<uint64_t>(flags),
                                                0);
                if (devnull < 0) {
                    child_fail(err_pipe[1], devnull);
                }
                fds[i] = devnull;
            }
        }
        for (int i = 0; i < 3; ++i) {
            if (fds[i] < 3 && fds[i] != i) {
                const int64_t moved = syscall(SYS_fcntl, static_cast<uint64_t>(fds[i]), F_DUPFD_CLOEXEC, 3);
                if (moved < 0) {
                    child_fail(err_pipe[1], moved);
                }
                fds[i] = moved;
            }
        }
        for (int i = 0; i < 3; ++i) {
            if (fds[i] == i) {
                const int64_t rc = syscall(SYS_fcntl, static_cast<uint64_t>(i), F_SETFD, 0);
                if (rc < 0) {
                    child_fail(err_pipe[1], rc);
                }
            } else {
                const int64_t rc = syscall(SYS_dup3, static_cast<uint64_t>(fds[i]), static_cast<uint64_t>(i), 0);
                if (rc < 0) {
                    child_fail(err_pipe[1], rc);
                }
            }
        }

        const int64_t rc = syscall(SYS_execve,
                                   reinterpret_cast<uint64_t>(path_buf),
                                   reinterpret_cast<uint64_t>(c_argv),
                                   reinterpret_cast<uint64_t>(c_envp));
        child_fail(err_pipe[1], rc < 0 ? rc : -ENOEXEC);
    }

    syscall(SYS_close, static_cast<uint64_t>(err_pipe[1]));
    baf_os_free(raw_buf);
    if (pid < 0) {
        syscall(SYS_close, static_cast<uint64_t>(err_pipe[0]));
        return pid;
    }

    int32_t child_errno = 0;
    uint64_t got = 0;
    auto* dst = reinterpret_cast<uint8_t*>(&child_errno);
    while (got < sizeof(child_errno)) {
        const int64_t n = syscall(SYS_read,
                                  static_cast<uint64_t>(err_pipe[0]),
                                  reinterpret_cast<uint64_t>(dst + got),
                                  sizeof(child_errno) - got);
        if (n == -EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        got += static_cast<uint64_t>(n);
    }
    syscall(SYS_close, static_cast<uint64_t>(err_pipe[0]));

    if (got > 0) {
        int st = 0;
        while (syscall(SYS_wait4, static_cast<uint64_t>(pid), reinterpret_cast<uint64_t>(&st), 0, 0) == -EINTR) {}
        return (got == sizeof(child_errno) && child_errno > 0)
                   ? -static_cast<int64_t>(child_errno)
                   : -EIO;
    }

    *pid_out = pid;
    return 0;
}

int64_t baf_os_waitpid(int64_t pid, int32_t* exit_code_out, int32_t* signal_out) {
    if (pid <= 0 || exit_code_out == nullptr || signal_out == nullptr) {
        return -EINVAL;
    }
    const bool threaded = baf_rt_threaded;
    if (threaded) {
        baf_thread_detail::task_block_begin();
    }
    int status = 0;
    int64_t rc;
    do {
        rc = syscall(SYS_wait4,
                     static_cast<uint64_t>(pid),
                     reinterpret_cast<uint64_t>(&status),
                     0,
                     0);
    } while (rc == -EINTR);
    if (threaded) {
        baf_thread_detail::task_block_end();
    }
    if (rc < 0) {
        return rc;
    }
    if (WIFEXITED(status)) {
        *exit_code_out = WEXITSTATUS(status);
        *signal_out = 0;
    } else if (WIFSIGNALED(status)) {
        *exit_code_out = -1;
        *signal_out = WTERMSIG(status);
    } else {
        *exit_code_out = -1;
        *signal_out = 0;
    }
    return 0;
}

int64_t baf_os_kill(int64_t pid, int64_t sig) {
    if (pid <= 0) {
        return -EINVAL;
    }
    return syscall(SYS_kill, static_cast<uint64_t>(pid), static_cast<uint64_t>(sig));
}

} // extern "C"
