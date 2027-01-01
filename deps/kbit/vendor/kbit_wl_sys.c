#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

typedef struct {
    struct xkb_context *ctx;
    struct xkb_keymap *map;
    struct xkb_state *state;
    xkb_mod_index_t mod_shift;
    xkb_mod_index_t mod_ctrl;
    xkb_mod_index_t mod_alt;
    xkb_mod_index_t mod_logo;
} kbit_xkb_t;

typedef union {
    char buf[CMSG_SPACE(sizeof(int) * 8)];
    struct cmsghdr align;
} kbit_cmsg_buf_t;

static int kbit_set_fd_nonblock_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFD);
    if (flags < 0 || fcntl(fd, F_SETFD, flags | FD_CLOEXEC) < 0) {
        return -1;
    }
    int fl = fcntl(fd, F_GETFL);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) {
        return -1;
    }
    return 0;
}

int32_t kbit_wl_connect(const uint8_t *path, size_t path_len) {
    const char *ws = getenv("WAYLAND_SOCKET");
    if (ws && ws[0] != '\0') {
        char *end = NULL;
        errno = 0;
        long val = strtol(ws, &end, 10);
        if (errno == 0 && end && *end == '\0' && val >= 0 && val <= INT32_MAX) {
            int sfd = (int)val;
            if (kbit_set_fd_nonblock_cloexec(sfd) == 0) {
                unsetenv("WAYLAND_SOCKET");
                return sfd;
            }
        }
        return -1;
    }

    if (!path || path_len == 0) {
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    if (path_len >= sizeof(addr.sun_path)) {
        return -1;
    }
    if (memchr(path, '\0', path_len) != NULL) {
        return -1;
    }
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, path_len);
    addr.sun_path[path_len] = '\0';

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        return -1;
    }

    for (;;) {
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            return fd;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EINPROGRESS) {
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            int pr;
            do {
                pr = poll(&pfd, 1, 2000);
            } while (pr < 0 && errno == EINTR);
            if (pr <= 0) {
                close(fd);
                return -1;
            }
            int so_err = 0;
            socklen_t slen = sizeof(so_err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) < 0 || so_err != 0) {
                close(fd);
                return -1;
            }
            return fd;
        }
        close(fd);
        return -1;
    }
}

int32_t kbit_wl_send_msg(
    int32_t fd,
    const uint8_t *data,
    size_t len,
    const int32_t *fds,
    size_t nfds
) {
    if (fd < 0 || (!data && len > 0) || nfds > 8) {
        return -1;
    }
    if (len == 0) {
        return 0;
    }
    size_t chunk = len > 0x7FFF0000u ? 0x7FFF0000u : len;

    struct iovec iov;
    iov.iov_base = (void *)data;
    iov.iov_len = chunk;

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;

    kbit_cmsg_buf_t cbuf;
    if (fds && nfds > 0) {
        memset(&cbuf, 0, sizeof(cbuf));
        msg.msg_control = cbuf.buf;
        msg.msg_controllen = CMSG_SPACE(sizeof(int) * nfds);
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int) * nfds);
        int tmp[8];
        for (size_t i = 0; i < nfds; i++) {
            tmp[i] = (int)fds[i];
        }
        memcpy(CMSG_DATA(cmsg), tmp, sizeof(int) * nfds);
    }

    for (;;) {
        ssize_t n = sendmsg(fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return -2;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        return (int32_t)n;
    }
}

static void kbit_close_cmsg_fds(struct msghdr *msg) {
    for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(msg); cmsg; cmsg = CMSG_NXTHDR(msg, cmsg)) {
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
            if (cmsg->cmsg_len < CMSG_LEN(0)) {
                continue;
            }
            size_t bytes = cmsg->cmsg_len - CMSG_LEN(0);
            size_t count = bytes / sizeof(int);
            unsigned char *base = CMSG_DATA(cmsg);
            for (size_t i = 0; i < count; i++) {
                int rfd = -1;
                memcpy(&rfd, base + i * sizeof(int), sizeof(int));
                if (rfd >= 0) {
                    close(rfd);
                }
            }
        }
    }
}

int32_t kbit_wl_recv_msg(
    int32_t fd,
    uint8_t *data,
    size_t cap,
    int32_t *fds,
    size_t fd_cap,
    uint32_t *out_nfds
) {
    if (out_nfds) {
        *out_nfds = 0;
    }
    if (fd < 0 || !data || cap == 0) {
        return -1;
    }
    size_t chunk = cap > 0x7FFF0000u ? 0x7FFF0000u : cap;

    struct iovec iov;
    iov.iov_base = data;
    iov.iov_len = chunk;

    kbit_cmsg_buf_t cbuf;
    memset(&cbuf, 0, sizeof(cbuf));

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf.buf;
    msg.msg_controllen = sizeof(cbuf.buf);

    ssize_t n;
    for (;;) {
        n = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return -2;
        }
        return -1;
    }
    if (msg.msg_flags & MSG_CTRUNC) {
        kbit_close_cmsg_fds(&msg);
        return -3;
    }
    if (n == 0) {
        kbit_close_cmsg_fds(&msg);
        return 0;
    }

    uint32_t got = 0;
    bool overflow = false;
    for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
            if (cmsg->cmsg_len < CMSG_LEN(0)) {
                continue;
            }
            size_t bytes = cmsg->cmsg_len - CMSG_LEN(0);
            size_t count = bytes / sizeof(int);
            unsigned char *base = CMSG_DATA(cmsg);
            for (size_t i = 0; i < count; i++) {
                int rfd = -1;
                memcpy(&rfd, base + i * sizeof(int), sizeof(int));
                if (!overflow && fds && got < fd_cap) {
                    fds[got++] = (int32_t)rfd;
                } else {
                    if (rfd >= 0) {
                        close(rfd);
                    }
                    overflow = true;
                }
            }
        }
    }
    if (overflow) {
        for (uint32_t i = 0; i < got; i++) {
            if (fds[i] >= 0) {
                close(fds[i]);
            }
        }
        return -3;
    }
    if (out_nfds) {
        *out_nfds = got;
    }
    return (int32_t)n;
}

uint64_t kbit_wl_shm_alloc(uint64_t size, int32_t *out_fd) {
    if (out_fd) {
        *out_fd = -1;
    }
    if (size == 0 || size > 0x7FFFFFFFULL) {
        return 0;
    }
    int fd = memfd_create("kbit-wl-shm", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) {
        return 0;
    }
    for (;;) {
        if (ftruncate(fd, (off_t)size) == 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        close(fd);
        return 0;
    }
    (void)fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK);
    void *ptr = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        close(fd);
        return 0;
    }
    if (out_fd) {
        *out_fd = fd;
    } else {
        close(fd);
    }
    return (uint64_t)(uintptr_t)ptr;
}

int32_t kbit_wl_shm_unmap(uint64_t ptr, uint64_t size) {
    if (ptr == 0 || size == 0 || (ptr & 3u) != 0) {
        return 0;
    }
    return munmap((void *)(uintptr_t)ptr, (size_t)size);
}

bool kbit_wl_with_shm_u32(
    uint64_t ptr,
    size_t count,
    bool (*cb)(uint32_t *, size_t, void *),
    void *ctx
) {
    if (ptr == 0 || count == 0 || !cb || (ptr & 3u) != 0) {
        return false;
    }
    return cb((uint32_t *)(uintptr_t)ptr, count, ctx);
}

static volatile sig_atomic_t kbit_wl_stop_flag = 0;
static sigset_t kbit_saved_sigmask;
static struct sigaction kbit_saved_sigpipe;
static int kbit_sigfd_refcount = 0;

static void kbit_wl_on_signal(int sig) {
    (void)sig;
    kbit_wl_stop_flag = 1;
}

void kbit_wl_install_signals(void) {
    kbit_wl_stop_flag = 0;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = kbit_wl_on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
}

int32_t kbit_wl_should_stop(void) {
    return kbit_wl_stop_flag != 0 ? 1 : 0;
}

int32_t kbit_wl_signals_open(void) {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGCHLD);

    if (kbit_sigfd_refcount == 0) {
        if (sigprocmask(SIG_BLOCK, &mask, &kbit_saved_sigmask) != 0) {
            return -1;
        }
        struct sigaction ign;
        memset(&ign, 0, sizeof(ign));
        ign.sa_handler = SIG_IGN;
        sigemptyset(&ign.sa_mask);
        sigaction(SIGPIPE, &ign, &kbit_saved_sigpipe);
    } else {
        if (sigprocmask(SIG_BLOCK, &mask, NULL) != 0) {
            return -1;
        }
    }

    int sfd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (sfd < 0) {
        if (kbit_sigfd_refcount == 0) {
            sigaction(SIGPIPE, &kbit_saved_sigpipe, NULL);
            sigprocmask(SIG_SETMASK, &kbit_saved_sigmask, NULL);
        }
        return -1;
    }
    kbit_sigfd_refcount++;
    return sfd;
}

uint32_t kbit_wl_signals_drain(int32_t sfd) {
    if (sfd < 0) {
        return 0;
    }
    uint32_t bits = 0;
    struct signalfd_siginfo info;
    for (;;) {
        ssize_t n = read(sfd, &info, sizeof(info));
        if (n == (ssize_t)sizeof(info)) {
            if (info.ssi_signo == SIGTERM || info.ssi_signo == SIGINT) {
                bits |= 1u;
            } else if (info.ssi_signo == SIGCHLD) {
                bits |= 2u;
            }
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
    return bits;
}

void kbit_wl_signals_close(int32_t sfd) {
    if (sfd >= 0) {
        close(sfd);
        if (kbit_sigfd_refcount > 0) {
            kbit_sigfd_refcount--;
            if (kbit_sigfd_refcount == 0) {
                sigaction(SIGPIPE, &kbit_saved_sigpipe, NULL);
                sigprocmask(SIG_SETMASK, &kbit_saved_sigmask, NULL);
            }
        }
    }
}

void kbit_wl_malloc_trim(void) {
#ifdef __GLIBC__
    malloc_trim(0);
#endif
}

int32_t kbit_wl_poll_fds(
    const int32_t *fds,
    size_t fds_len,
    const int16_t *events,
    size_t events_len,
    int16_t *revents,
    size_t revents_len,
    size_t count,
    int32_t timeout_ms
) {
    if (count == 0) {
        if (timeout_ms > 0) {
            int r = poll(NULL, 0, timeout_ms);
            if (r < 0) {
                return (errno == EINTR) ? 0 : -1;
            }
        }
        return 0;
    }
    if (!fds || !events || !revents || count > 200 || count > fds_len || count > events_len || count > revents_len) {
        return -1;
    }
    struct pollfd pfds[200];
    for (size_t i = 0; i < count; i++) {
        pfds[i].fd = fds[i];
        pfds[i].events = events[i];
        pfds[i].revents = 0;
    }
    int r = poll(pfds, (nfds_t)count, timeout_ms);
    if (r < 0) {
        for (size_t i = 0; i < count; i++) {
            revents[i] = 0;
        }
        return (errno == EINTR) ? 0 : -1;
    }
    for (size_t i = 0; i < count; i++) {
        revents[i] = r > 0 ? pfds[i].revents : 0;
    }
    return r;
}

int32_t kbit_wl_poll_readable(int32_t fd, int32_t timeout_ms) {
    if (fd < 0) {
        return -1;
    }
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int r = poll(&pfd, 1, timeout_ms);
    if (r < 0) {
        return (errno == EINTR) ? 0 : -1;
    }
    if (r == 0) {
        return 0;
    }
    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
        if (!(pfd.revents & POLLIN)) {
            return -1;
        }
    }
    return 1;
}

int32_t kbit_wl_pipe2(int32_t *out_fds, size_t cap) {
    if (!out_fds || cap < 2) {
        return -1;
    }
    int p[2] = { -1, -1 };
    if (pipe2(p, O_CLOEXEC | O_NONBLOCK) != 0) {
        return -1;
    }
    out_fds[0] = p[0];
    out_fds[1] = p[1];
    return 0;
}

int32_t kbit_wl_socketpair(int32_t *out_fds, size_t cap) {
    if (!out_fds || cap < 2) {
        return -1;
    }
    int sv[2] = { -1, -1 };
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, sv) != 0) {
        return -1;
    }
    out_fds[0] = sv[0];
    out_fds[1] = sv[1];
    return 0;
}

int32_t kbit_wl_read_fd(int32_t fd, uint8_t *buf, size_t cap) {
    if (fd < 0 || !buf || cap == 0) {
        return -1;
    }
    size_t chunk = cap > 0x7FFF0000u ? 0x7FFF0000u : cap;
    for (;;) {
        ssize_t n = read(fd, buf, chunk);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return -2;
            }
            return -1;
        }
        return (int32_t)n;
    }
}

int32_t kbit_wl_write_fd(int32_t fd, const uint8_t *buf, size_t len) {
    if (fd < 0 || (!buf && len > 0)) {
        return -1;
    }
    if (len == 0) {
        return 0;
    }
    size_t chunk = len > 0x7FFF0000u ? 0x7FFF0000u : len;
    for (;;) {
        ssize_t n = write(fd, buf, chunk);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return -2;
            }
            return -1;
        }
        return (int32_t)n;
    }
}

int32_t kbit_wl_set_nonblock(int32_t fd) {
    if (fd < 0) {
        return -1;
    }
    int fl = fcntl(fd, F_GETFL);
    if (fl < 0) {
        return -1;
    }
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

int32_t kbit_wl_memfd_from_bytes(const uint8_t *data, size_t len) {
    int fd = memfd_create("kbit-test", MFD_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return -1;
        }
        off += (size_t)n;
    }
    (void)lseek(fd, 0, SEEK_SET);
    return fd;
}

int32_t kbit_wl_raise_term(void) {
    return raise(SIGTERM);
}

int32_t kbit_wl_close(int32_t fd) {
    if (fd < 0) {
        return 0;
    }
    return close(fd);
}

int64_t kbit_wl_monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

static size_t kbit_utf8_floor_boundary(const uint8_t *s, size_t len) {
    if (len == 0) {
        return 0;
    }
    size_t i = len;
    while (i > 0 && (s[i - 1] & 0xC0u) == 0x80u) {
        i--;
    }
    if (i == 0) {
        return 0;
    }
    uint8_t lead = s[i - 1];
    if ((lead & 0x80u) == 0) {
        return len;
    }
    size_t need = 1;
    if ((lead & 0xE0u) == 0xC0u) {
        need = 2;
    } else if ((lead & 0xF0u) == 0xE0u) {
        need = 3;
    } else if ((lead & 0xF8u) == 0xF0u) {
        need = 4;
    } else {
        return i - 1;
    }
    return (len - (i - 1) < need) ? (i - 1) : len;
}

uint64_t kbit_xkb_init_fd(int32_t fd, uint32_t size) {
    if (fd < 0) {
        return 0;
    }
    if (size == 0 || size > (16u * 1024u * 1024u)) {
        close(fd);
        return 0;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)size) {
        close(fd);
        return 0;
    }
    char *str = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (str == MAP_FAILED) {
        return 0;
    }
    kbit_xkb_t *x = (kbit_xkb_t *)calloc(1, sizeof(kbit_xkb_t));
    if (!x) {
        munmap(str, size);
        return 0;
    }
    x->ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!x->ctx) {
        munmap(str, size);
        free(x);
        return 0;
    }
    size_t buf_len = (size_t)size;
    if (buf_len > 0 && str[buf_len - 1] == '\0') {
        buf_len--;
    }
    x->map = xkb_keymap_new_from_buffer(
        x->ctx,
        str,
        buf_len,
        XKB_KEYMAP_FORMAT_TEXT_V1,
        XKB_KEYMAP_COMPILE_NO_FLAGS
    );
    munmap(str, size);
    if (!x->map) {
        xkb_context_unref(x->ctx);
        free(x);
        return 0;
    }
    x->state = xkb_state_new(x->map);
    if (!x->state) {
        xkb_keymap_unref(x->map);
        xkb_context_unref(x->ctx);
        free(x);
        return 0;
    }
    x->mod_shift = xkb_keymap_mod_get_index(x->map, XKB_MOD_NAME_SHIFT);
    x->mod_ctrl = xkb_keymap_mod_get_index(x->map, XKB_MOD_NAME_CTRL);
    x->mod_alt = xkb_keymap_mod_get_index(x->map, XKB_MOD_NAME_ALT);
    x->mod_logo = xkb_keymap_mod_get_index(x->map, XKB_MOD_NAME_LOGO);
    return (uint64_t)(uintptr_t)x;
}

void kbit_xkb_free(uint64_t handle) {
    if (handle == 0) {
        return;
    }
    kbit_xkb_t *x = (kbit_xkb_t *)(uintptr_t)handle;
    if (x->state) xkb_state_unref(x->state);
    if (x->map) xkb_keymap_unref(x->map);
    if (x->ctx) xkb_context_unref(x->ctx);
    free(x);
}

uint32_t kbit_xkb_mods(uint64_t handle, uint32_t dep, uint32_t lat, uint32_t lck, uint32_t grp) {
    if (handle == 0) {
        return 0;
    }
    kbit_xkb_t *x = (kbit_xkb_t *)(uintptr_t)handle;
    xkb_state_update_mask(x->state, dep, lat, lck, 0, 0, grp);
    uint32_t mask = 0;
    if (x->mod_shift != XKB_MOD_INVALID && xkb_state_mod_index_is_active(x->state, x->mod_shift, XKB_STATE_MODS_EFFECTIVE) > 0) mask |= 1u;
    if (x->mod_ctrl != XKB_MOD_INVALID && xkb_state_mod_index_is_active(x->state, x->mod_ctrl, XKB_STATE_MODS_EFFECTIVE) > 0) mask |= 2u;
    if (x->mod_alt != XKB_MOD_INVALID && xkb_state_mod_index_is_active(x->state, x->mod_alt, XKB_STATE_MODS_EFFECTIVE) > 0) mask |= 4u;
    if (x->mod_logo != XKB_MOD_INVALID && xkb_state_mod_index_is_active(x->state, x->mod_logo, XKB_STATE_MODS_EFFECTIVE) > 0) mask |= 8u;
    return mask;
}

uint32_t kbit_xkb_key(uint64_t handle, uint32_t evdev_key, uint8_t *utf8_out, size_t utf8_cap, uint32_t *out_len) {
    if (out_len) {
        *out_len = 0;
    }
    if (handle == 0) {
        return 0;
    }
    kbit_xkb_t *x = (kbit_xkb_t *)(uintptr_t)handle;
    xkb_keycode_t kc = evdev_key + 8;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(x->state, kc);
    if (utf8_out && utf8_cap > 0) {
        int n = xkb_state_key_get_utf8(x->state, kc, (char *)utf8_out, utf8_cap);
        if (n > 0 && out_len) {
            size_t written = ((size_t)n < utf8_cap) ? (size_t)n : (utf8_cap - 1);
            written = kbit_utf8_floor_boundary(utf8_out, written);
            utf8_out[written] = '\0';
            *out_len = (uint32_t)written;
        }
    }
    return (uint32_t)sym;
}

int32_t kbit_xkb_key_repeats(uint64_t handle, uint32_t evdev_key) {
    if (handle == 0) {
        return 0;
    }
    kbit_xkb_t *x = (kbit_xkb_t *)(uintptr_t)handle;
    return xkb_keymap_key_repeats(x->map, evdev_key + 8) != 0 ? 1 : 0;
}

int32_t kbit_wl_inotify_init(void) {
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    return fd >= 0 ? (int32_t)fd : -1;
}

int32_t kbit_wl_inotify_watch_file(int32_t ifd, const uint8_t *path, size_t path_len) {
    if (ifd < 0 || !path || path_len == 0 || path_len >= 4096) {
        return -1;
    }
    if (memchr(path, '\0', path_len) != NULL) {
        return -1;
    }
    char buf[4096];
    memcpy(buf, path, path_len);
    buf[path_len] = '\0';
    uint32_t mask = IN_CLOSE_WRITE | IN_MOVED_TO | IN_MODIFY | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF;
    int wd = inotify_add_watch((int)ifd, buf, mask);
    return wd >= 0 ? (int32_t)wd : -1;
}

void kbit_wl_inotify_rm_watch(int32_t ifd, int32_t wd) {
    if (ifd >= 0 && wd >= 0) {
        (void)inotify_rm_watch((int)ifd, (int)wd);
    }
}

bool kbit_wl_inotify_drain(int32_t ifd) {
    if (ifd < 0) {
        return false;
    }
    const uint32_t want = IN_CLOSE_WRITE | IN_MOVED_TO | IN_MODIFY | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF;
    bool got = false;
    uint64_t buf[512];
    for (;;) {
        ssize_t n = read((int)ifd, buf, sizeof(buf));
        if (n > 0) {
            const uint8_t *base = (const uint8_t *)buf;
            size_t total = (size_t)n;
            size_t off = 0;
            while (off + sizeof(struct inotify_event) <= total) {
                struct inotify_event ev;
                memcpy(&ev, base + off, sizeof(ev));
                if ((ev.mask & want) != 0u) {
                    got = true;
                }
                size_t rem = total - off - sizeof(ev);
                if ((size_t)ev.len > rem) {
                    break;
                }
                off += sizeof(ev) + (size_t)ev.len;
            }
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
    return got;
}
