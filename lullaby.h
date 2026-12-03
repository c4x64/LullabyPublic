/* SPDX-License-Identifier: GPL-2.0 */
/*
 * lullaby.h - userspace client API for the lullaby physical-memory driver.
 *
 * The module exposes one character device:
 *
 *     /dev/device0000        (class "deadr", mode 0600 root:root)
 *
 * The file position is an absolute physical address:
 *
 *     pread(fd, buf, len, phys)   read  len bytes at physical address phys
 *     pwrite(fd, buf, len, phys)  write len bytes at physical address phys
 *     lseek(fd, phys, SEEK_SET)   set the stream position
 *     read(fd, buf, len)          read at the current position, advance it
 *     write(fd, buf, len)         write at the current position, advance it
 *
 * Requirements and hazards
 * ------------------------
 * - root: the node is 0600 root:root. On Android, SELinux must also allow the
 *   calling domain to open the device (Magisk's u:r:magisk:s0 does; a plain
 *   adb shell at u:r:shell:s0 does not).
 * - phys must be direct-mapped RAM (a "System RAM" range). The driver calls
 *   phys_to_virt() without validating the address. MMIO, holes, or unmapped
 *   pages can fault in kernel mode and crash/oops the device. copy_to_user()
 *   and copy_from_user() only protect faults on the userspace buffer.
 * - Keep a transfer inside one known-mapped RAM range. A transfer that runs
 *   off the end of RAM can fault. Start with 1-64 bytes when probing.
 * - There is no address validation, locking, or cache maintenance. Writing
 *   RAM behind a live kernel or userspace mapping can corrupt the device.
 *
 * Lifetime
 * --------
 * open() takes a reference on the module (cdev.owner). While any fd is open,
 * "rmmod lullaby" is refused. Closing the last fd allows rmmod, which removes
 * /dev/device0000. The node cannot outlive the module; do not use a stale fd
 * after a forced unload.
 *
 * Thread safety
 * -------------
 * lullaby_read_at()/lullaby_write_at() use pread()/pwrite() with an explicit
 * address, so one fd may be shared by several threads. lullaby_read() and
 * lullaby_write() use the shared file position and are not thread-safe.
 *
 * A 64-bit off_t is required. The target is arm64 Android; for a 32-bit build
 * define _FILE_OFFSET_BITS=64 before including this header.
 */
#ifndef LULLABY_H
#define LULLABY_H

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

/* First node created by "insmod lullaby.ko" (dev_base=0). */
#define LULLABY_DEVICE "/dev/device0000"

/* sysfs class name used by the module: /sys/class/deadr/device0000 */
#define LULLABY_CLASS "deadr"

#if !defined(__LP64__) && !defined(_FILE_OFFSET_BITS)
#error "lullaby.h needs a 64-bit off_t; compile with -D_FILE_OFFSET_BITS=64"
#endif

/* Open /dev/device0000. Returns a fd or -1 with errno set. */
static inline int lullaby_open(void)
{
    return open(LULLABY_DEVICE, O_RDWR | O_CLOEXEC);
}

/* Open an arbitrary lullaby node, e.g. /dev/device0001 with dev_base=1. */
static inline int lullaby_open_path(const char *path)
{
    if (!path) {
        errno = EINVAL;
        return -1;
    }
    return open(path, O_RDWR | O_CLOEXEC);
}

static inline void lullaby_close(int fd)
{
    if (fd >= 0)
        (void)close(fd);
}

/*
 * Read len bytes at absolute physical address phys. Returns the number of
 * bytes read (len on success) or -1. This does not change the shared file
 * position and is safe to call concurrently on one fd.
 */
static inline ssize_t
lullaby_read_at(int fd, uint64_t phys, void *buf, size_t len)
{
    if (fd < 0 || (!buf && len != 0)) {
        errno = EINVAL;
        return -1;
    }
    if (phys > (uint64_t)INT64_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    return pread(fd, buf, len, (off_t)phys);
}

/* Write len bytes at absolute physical address phys. Same rules as above. */
static inline ssize_t
lullaby_write_at(int fd, uint64_t phys, const void *buf, size_t len)
{
    if (fd < 0 || (!buf && len != 0)) {
        errno = EINVAL;
        return -1;
    }
    if (phys > (uint64_t)INT64_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    return pwrite(fd, buf, len, (off_t)phys);
}

/* Stateful stream API: set the address, then read/write and advance. */
static inline int lullaby_seek(int fd, uint64_t phys)
{
    if (fd < 0) {
        errno = EINVAL;
        return -1;
    }
    if (phys > (uint64_t)INT64_MAX) {
        errno = EOVERFLOW;
        return -1;
    }
    return lseek(fd, (off_t)phys, SEEK_SET) < 0 ? -1 : 0;
}

static inline ssize_t lullaby_read(int fd, void *buf, size_t len)
{
    if (fd < 0 || (!buf && len != 0)) {
        errno = EINVAL;
        return -1;
    }
    return read(fd, buf, len);
}

static inline ssize_t lullaby_write(int fd, const void *buf, size_t len)
{
    if (fd < 0 || (!buf && len != 0)) {
        errno = EINVAL;
        return -1;
    }
    return write(fd, buf, len);
}

/* All-or-nothing variants: return 0 on success, -1 with errno on failure. */
static inline int
lullaby_read_exact(int fd, uint64_t phys, void *buf, size_t len)
{
    ssize_t n = lullaby_read_at(fd, phys, buf, len);

    if (n < 0)
        return -1;
    if ((size_t)n != len) {
        errno = EIO;
        return -1;
    }
    return 0;
}

static inline int
lullaby_write_exact(int fd, uint64_t phys, const void *buf, size_t len)
{
    ssize_t n = lullaby_write_at(fd, phys, buf, len);

    if (n < 0)
        return -1;
    if ((size_t)n != len) {
        errno = EIO;
        return -1;
    }
    return 0;
}

/* Typed helpers: the value is read/written in host byte order. */
static inline int lullaby_read_u8(int fd, uint64_t phys, uint8_t *out)
{
    if (!out) {
        errno = EINVAL;
        return -1;
    }
    return lullaby_read_exact(fd, phys, out, sizeof(*out));
}

static inline int lullaby_read_u16(int fd, uint64_t phys, uint16_t *out)
{
    if (!out) {
        errno = EINVAL;
        return -1;
    }
    return lullaby_read_exact(fd, phys, out, sizeof(*out));
}

static inline int lullaby_read_u32(int fd, uint64_t phys, uint32_t *out)
{
    if (!out) {
        errno = EINVAL;
        return -1;
    }
    return lullaby_read_exact(fd, phys, out, sizeof(*out));
}

static inline int lullaby_read_u64(int fd, uint64_t phys, uint64_t *out)
{
    if (!out) {
        errno = EINVAL;
        return -1;
    }
    return lullaby_read_exact(fd, phys, out, sizeof(*out));
}

static inline int lullaby_write_u8(int fd, uint64_t phys, uint8_t value)
{
    return lullaby_write_exact(fd, phys, &value, sizeof(value));
}

static inline int lullaby_write_u16(int fd, uint64_t phys, uint16_t value)
{
    return lullaby_write_exact(fd, phys, &value, sizeof(value));
}

static inline int lullaby_write_u32(int fd, uint64_t phys, uint32_t value)
{
    return lullaby_write_exact(fd, phys, &value, sizeof(value));
}

static inline int lullaby_write_u64(int fd, uint64_t phys, uint64_t value)
{
    return lullaby_write_exact(fd, phys, &value, sizeof(value));
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* LULLABY_H */
