#include <stddef.h>
#include <stdint.h>
#include <linux/input.h>
#include <linux/poll.h>
#include <asm/unistd.h>
#include "gamepad.h"
#include "errno_neg.h"
#include "io.h"
#include "path.h"
#include "path_scratch.h"
#include "raw_sys.h"
#include "sysnr.h"
#include "tawc_string.h"
#include "tawc_uapi.h"
#include "usercopy.h"

#define MAGIC 0x41525047u
#define AF_UNIX 1
#define SOCK_STREAM 1
#define SOCK_CLOEXEC 02000000
#define MSG_NOSIGNAL 0x4000
#define MSG_WAITALL 0x100
struct address { unsigned short family; char path[108]; };
struct snapshot { uint32_t magic, connected, buttons; int32_t axes[8]; };
static unsigned int sequence;
static const int keys[] = { BTN_SOUTH, BTN_EAST, BTN_NORTH, BTN_WEST, BTN_TL, BTN_TR,
    BTN_SELECT, BTN_START, BTN_MODE, BTN_THUMBL, BTN_THUMBR };
static const int axes[] = { ABS_X, ABS_Y, ABS_Z, ABS_RX, ABS_RY, ABS_RZ, ABS_HAT0X, ABS_HAT0Y };

static long connect_broker(int slot, int query)
{
    long fd = TAWC_RAW(TAWC_SYS_socket, AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, 0, 0, 0);
    if (fd < 0) return fd;
    struct address addr = { .family = AF_UNIX };
    size_t n = 1;
    tawc_str_append(addr.path, sizeof(addr.path), &n, "arlinux-pad-");
    tawc_str_append_dec(addr.path, sizeof(addr.path), &n, slot);
    tawc_str_append(addr.path, sizeof(addr.path), &n, "-");
    tawc_str_append_dec(addr.path, sizeof(addr.path), &n, TAWC_RAW(TAWC_SYS_getpid, 0, 0, 0, 0, 0, 0));
    tawc_str_append(addr.path, sizeof(addr.path), &n, "-");
    tawc_str_append_dec(addr.path, sizeof(addr.path), &n, __atomic_add_fetch(&sequence, 1, __ATOMIC_RELAXED));
    long rv = TAWC_RAW(TAWC_SYS_bind, fd, (long)&addr, sizeof(addr), 0, 0, 0);
    if (rv < 0) { tawc_close((int)fd); return rv; }
    memset(&addr, 0, sizeof(addr)); addr.family = AF_UNIX; n = 1;
    tawc_str_append(addr.path, sizeof(addr.path), &n, "arlinux-gamepad-");
    tawc_str_append_dec(addr.path, sizeof(addr.path), &n, TAWC_RAW(TAWC_SYS_getuid, 0, 0, 0, 0, 0, 0));
    tawc_str_append(addr.path, sizeof(addr.path), &n, "-0");
    rv = TAWC_RAW(TAWC_SYS_connect, fd, (long)&addr, sizeof(addr), 0, 0, 0);
    if (rv < 0) { tawc_close((int)fd); return -19; }
    uint32_t request[] = { MAGIC, (uint32_t)slot, (uint32_t)query };
    rv = TAWC_RAW(TAWC_SYS_sendto, fd, (long)request, sizeof(request), MSG_NOSIGNAL, 0, 0);
    if (rv != sizeof(request)) { tawc_close((int)fd); return TAWC_EIO; }
    return fd;
}

static long snapshot(int slot, struct snapshot *out)
{
    long fd = connect_broker(slot, 1);
    if (fd < 0) return fd;
    // Bound control requests so a stopped host cannot block a SIGSYS handler.
    struct { long seconds, microseconds; } timeout = { 1, 0 };
    TAWC_RAW(TAWC_SYS_setsockopt, fd, 1, 20, (long)&timeout, sizeof(timeout), 0);
    long rv = TAWC_RAW(TAWC_SYS_recvfrom, fd, (long)out, sizeof(*out), MSG_WAITALL, 0, 0);
    tawc_close((int)fd);
    if (rv != sizeof(*out) || out->magic != MAGIC) return TAWC_EIO;
    return out->connected ? 0 : -19;
}

static int is_input_mount(const struct tawcroot_bind *bind)
{
    return bind->active && tawc_streq(bind->dst, "dev/input") &&
        bind->src_len >= 14 && tawc_streq(bind->src + bind->src_len - 14, "/runtime/input");
}

int tawcroot_gamepad_path_slot(int dirfd, const char *path)
{
    if (!tawc_starts_with(path, "event") || path[5] < '0' ||
        path[5] > '3' || path[6]) return -1;
    for (size_t i = 0; i < tawcroot_n_binds; i++) {
        const struct tawcroot_bind *bind = &tawcroot_binds[i];
        if (!is_input_mount(bind))
            continue;
        if (dirfd != bind->src_fd) {
            struct stat directory, anchor;
            if (TAWC_RAW(TAWC_SYS_fstatat, dirfd, (long)".", (long)&directory, 0, 0, 0) ||
                TAWC_RAW(TAWC_SYS_fstat, bind->src_fd, (long)&anchor, 0, 0, 0, 0) ||
                directory.st_dev != anchor.st_dev || directory.st_ino != anchor.st_ino)
                continue;
        }
        return path[5] - '0';
    }
    return -1;
}

static int tawcroot_gamepad_fd_slot(int fd)
{
    struct address addr = {0}; unsigned int length = sizeof(addr);
    long rv = TAWC_RAW(TAWC_SYS_getsockname, fd, (long)&addr, (long)&length, 0, 0, 0);
    if (rv || addr.family != AF_UNIX || addr.path[0] || !tawc_starts_with(addr.path + 1, "arlinux-pad-")) return -1;
    int slot = addr.path[13] - '0';
    return slot >= 0 && slot < 4 && addr.path[14] == '-' ? slot : -1;
}

int tawcroot_gamepad_stat_slot(int fd, unsigned mode, unsigned long long size, unsigned long nlink)
{
    if (S_ISSOCK(mode)) return tawcroot_gamepad_fd_slot(fd);
    if (!S_ISREG(mode) || size) return -1;
    long flags = tawc_fcntl(fd, F_GETFL, 0);
    if (flags < 0 || !(flags & O_PATH)) return -1;

    // An O_PATH reader holds only the empty marker inode. procfs retains
    // its name even after unplug, when the directory entry has disappeared.
    TAWCROOT_PATH_SCRATCH_AUTO(scratch);
    if (!scratch) return -1;
    char *file = scratch->buf[0], *directory = scratch->buf[1];
    long length = tawcroot_proc_fd_to_host_path(fd, file, TAWCROOT_PATH_SCRATCH_SIZE);
    if (length < 0) return -1;
    for (size_t i = 0; i < tawcroot_n_binds; ++i) {
        const struct tawcroot_bind *bind = &tawcroot_binds[i];
        if (!is_input_mount(bind)) continue;
        long n = tawcroot_proc_fd_to_host_path(bind->src_fd, directory, TAWCROOT_PATH_SCRATCH_SIZE);
        if (n < 0 || length < n + 7 || !tawc_starts_with(file, directory)) continue;
        const char *leaf = file + n;
        if (tawc_starts_with(leaf, "/event") && leaf[6] >= '0' && leaf[6] <= '3' &&
            (!leaf[7] || (!nlink && tawc_streq(leaf + 7, " (deleted)"))))
            return leaf[6] - '0';
    }
    return -1;
}

long tawcroot_gamepad_open(int dirfd, const char *path, int flags)
{
    int slot = tawcroot_gamepad_path_slot(dirfd, path);
    if (slot < 0) return TAWC_ENOSYS;
    if (flags & O_PATH) return TAWC_ENOSYS; // Kernel opens the marker itself.
    if (flags & O_DIRECTORY) return TAWC_ENOSYS;
    if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) return TAWC_EEXIST;
    // Only virtual nodes in the explicit input overlay have a running broker.
    struct snapshot state;
    long rv = snapshot(slot, &state);
    if (rv < 0) return rv;
    long fd = connect_broker(slot, 0);
    if (fd < 0) return fd;
    long fdflags = (flags & O_CLOEXEC) ? FD_CLOEXEC : 0;
    TAWC_RAW(TAWC_SYS_fcntl, fd, F_SETFD, fdflags, 0, 0, 0);
    if (flags & O_NONBLOCK) TAWC_RAW(TAWC_SYS_fcntl, fd, F_SETFL, O_NONBLOCK, 0, 0, 0);
    return fd;
}

void tawcroot_gamepad_stat(struct stat *st, int slot)
{
    st->st_mode = S_IFCHR | 0600;
    // Keep udev from classifying this fd using Android's physical event0.
    st->st_rdev = TAWC_MKDEV(13, 192 + slot);
    st->st_ino = 0x41520000u + slot;
}

static void setbit(unsigned char *bits, unsigned int bit) { bits[bit / 8] |= 1u << (bit % 8); }

long tawcroot_gamepad_ioctl(int fd, unsigned int command, long argument)
{
    if (_IOC_TYPE(command) != 'E') return TAWC_ENOSYS;
    int slot = tawcroot_gamepad_fd_slot(fd);
    if (slot < 0) return TAWC_ENOSYS;
    unsigned int nr = _IOC_NR(command), size = _IOC_SIZE(command);
    struct snapshot state;
    long rv;
    if (nr == 0x18 || (nr >= 0x40 && nr < 0x80)) {
        rv = snapshot(slot, &state);
        if (rv < 0) return rv;
    }
    // A slot can be reused after disconnect. Check the original event stream
    // after the snapshot so an old reader never returns the new pad's state.
    struct pollfd reader = { .fd = fd, .events = POLLRDHUP };
    const long timeout[2] = {0, 0};
    rv = TAWC_RAW(__NR_ppoll, (long)&reader, 1, (long)timeout, 0, 0, 0);
    if (rv < 0) return rv;
    if (reader.revents & (POLLHUP | POLLRDHUP | POLLERR)) return -19;
    unsigned char data[256] = {0};
    unsigned int count = 0;
    if (command == EVIOCGVERSION) { int version = 0x10001; memcpy(data, &version, 4); count = 4; }
    else if (command == EVIOCGID) {
        struct input_id id = { BUS_USB, 0x045e, 0x028e, 0x0114 };
        memcpy(data, &id, sizeof(id)); count = sizeof(id);
    } else if (nr == 0x06 || nr == 0x07 || nr == 0x08) {
        const char *name = nr == 6 ? "ARLinux Xbox 360 Controller" : nr == 7 ? "arlinux/gamepad" : "arlinux";
        count = (unsigned int)tawc_strlen(name) + 1; memcpy(data, name, count);
        if (count > size) count = size;
    } else if (nr >= 0x20 && nr <= 0x3f) {
        unsigned int type = nr - 0x20;
        if (!type) { setbit(data, EV_SYN); setbit(data, EV_KEY); setbit(data, EV_ABS); }
        else if (type == EV_KEY) for (int i = 0; i < 11; i++) setbit(data, keys[i]);
        else if (type == EV_ABS) for (int i = 0; i < 8; i++) setbit(data, axes[i]);
        count = size < sizeof(data) ? size : sizeof(data);
    } else if (nr == 0x18) {
        for (int i = 0; i < 11; i++) if (state.buttons & (1u << i)) setbit(data, keys[i]);
        count = size < sizeof(data) ? size : sizeof(data);
    } else if (nr >= 0x40 && nr < 0x80) {
        int axis = (int)nr - 0x40, index;
        for (index = 0; index < 8 && axes[index] != axis; index++) {}
        if (index == 8) return TAWC_EINVAL;
        struct input_absinfo info = { .value = state.axes[index], .maximum = index >= 6 ? 1 : 32767,
            .minimum = index == 2 || index == 5 ? 0 : index >= 6 ? -1 : -32767 };
        memcpy(data, &info, sizeof(info)); count = sizeof(info);
    } else if (nr == 0x0a || nr == 0x19 || nr == 0x1a || nr == 0x1b) {
        count = size < sizeof(data) ? size : sizeof(data);
    } else if (command == EVIOCGRAB || command == EVIOCSCLOCKID) return 0;
    else return -25;
    rv = tawc_copy_to_guest((void *)(uintptr_t)argument, data, count);
    return rv < 0 ? rv : (nr == 6 || nr == 7 || nr == 8 || (nr >= 0x20 && nr <= 0x3f) || nr == 0x18 ? (long)count : 0);
}
