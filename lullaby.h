/* SPDX-License-Identifier: GPL-2.0 */
/* lullaby.h - userspace API for Lullaby kernel module */

#ifndef LULLABY_H
#define LULLABY_H

#include <stdint.h>
#include <stddef.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <errno.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LULLABY_MAGIC 0xA5
#define LULLABY_IOC_ATTACH      _IOW(LULLABY_MAGIC, 0x01, struct lullaby_attach_req)
#define LULLABY_IOC_DETACH      _IO (LULLABY_MAGIC, 0x02)
#define LULLABY_IOC_READ_PHYS   _IOWR(LULLABY_MAGIC, 0x03, struct lullaby_rw_req)
#define LULLABY_IOC_WRITE_PHYS  _IOWR(LULLABY_MAGIC, 0x04, struct lullaby_rw_req)
#define LULLABY_IOC_READ_SG     _IOWR(LULLABY_MAGIC, 0x05, struct lullaby_sg_req)
#define LULLABY_IOC_WRITE_SG    _IOWR(LULLABY_MAGIC, 0x06, struct lullaby_sg_req)
#define LULLABY_IOC_RING_SETUP  _IOW(LULLABY_MAGIC, 0x07, struct lullaby_ring_req)
#define LULLABY_IOC_RING_FLUSH  _IOW(LULLABY_MAGIC, 0x08, struct lullaby_ring_flush_req)

/* legacy physical read/write (file offset = physical address) */
#define LULLABY_IOC_LEGACY_READ  _IOWR(LULLABY_MAGIC, 0x10, struct lullaby_legacy_rw)
#define LULLABY_IOC_LEGACY_WRITE _IOWR(LULLABY_MAGIC, 0x11, struct lullaby_legacy_rw)

struct lullaby_attach_req {
    uint32_t pid;
    uint32_t flags;
    uint32_t reserved[6];
};

struct lullaby_rw_req {
    uint64_t addr;    /* physical address (legacy) or virtual address (GUP) */
    uint64_t buf;     /* userspace buffer pointer */
    uint32_t len;     /* bytes to transfer */
    uint32_t flags;   /* 0 = physical, 1 = virtual (get_user_pages) */
    uint32_t reserved[4];
};

struct lullaby_legacy_rw {
    uint64_t offset;  /* physical address */
    uint64_t buf;     /* userspace buffer */
    uint32_t len;
    uint32_t reserved[5];
};

struct lullaby_sg_entry {
    uint64_t addr;    /* virtual address in target process (GUP) or physical */
    uint32_t offset;  /* offset into output/input buffer */
    uint32_t len;
    uint32_t flags;   /* 0 = physical, 1 = virtual (GUP) */
    uint32_t reserved;
};

struct lullaby_sg_req {
    uint64_t buf;                 /* userspace buffer (output for read, input for write) */
    uint32_t entry_count;         /* number of entries in entries array */
    uint32_t flags;
    uint64_t entries;             /* userspace pointer to lullaby_sg_entry[] */
    uint32_t reserved[4];
};

struct lullaby_ring_req {
    uint32_t ring_size;           /* power of two, max 1<<20 (1M entries) */
    uint32_t entry_size;          /* bytes per ring entry */
    uint32_t flags;
    uint32_t reserved[5];
};

struct lullaby_ring_flush_req {
    uint64_t buf;                 /* userspace data buffer */
    uint32_t count;               /* entries submitted since last flush */
    uint32_t flags;
    uint32_t reserved[4];
};

/* ring buffer entry (shared memory layout) */
struct lullaby_ring_entry {
    uint64_t addr;      /* virtual address in target (GUP) or physical */
    uint32_t offset;    /* offset in user buffer */
    uint32_t len;
    uint32_t flags;
    uint32_t status;    /* 0 = pending, 1 = done, negative = error */
    uint32_t reserved;
};

#define LULLABY_FLAG_VIRTUAL  1  /* use get_user_pages for virtual address */
#define LULLABY_FLAG_PHYSICAL 0  /* use physical address (default) */

#define LULLABY_DEFAULT_DEVICE "/dev/device0000"
#define LULLABY_STAGING_SIZE (4 * 1024 * 1024)  /* 4 MiB per fd */
#define LULLABY_MAX_SG_ENTRIES 256
#define LULLABY_PAGE_SIZE 4096

/* ------------------------------------------------------------------ */
/* Low-level API                                                      */
/* ------------------------------------------------------------------ */

static inline int lullaby_open(const char *path)
{
    int fd = open(path, O_RDWR | O_CLOEXEC);
    return fd;
}

static inline int lullaby_open_path(const char *path)
{
    return lullaby_open(path);
}

static inline void lullaby_close(int fd)
{
    if (fd >= 0)
        close(fd);
}

/* attach to target PID (pins mm_struct for GUP) */
static inline int lullaby_attach(int fd, uint32_t pid)
{
    struct lullaby_attach_req req = { .pid = pid, .flags = 0 };
    return ioctl(fd, LULLABY_IOC_ATTACH, &req);
}

static inline int lullaby_detach(int fd)
{
    return ioctl(fd, LULLABY_IOC_DETACH, NULL);
}

/* single virtual/physical read/write via GUP or physical */
static inline int lullaby_read_virt(int fd, uint64_t vaddr, void *buf, size_t len)
{
    struct lullaby_rw_req req = {
        .addr = vaddr,
        .buf = (uint64_t)(uintptr_t)buf,
        .len = (uint32_t)len,
        .flags = LULLABY_FLAG_VIRTUAL,
    };
    int ret = ioctl(fd, LULLABY_IOC_READ_PHYS, &req);
    return ret < 0 ? ret : 0;
}

static inline int lullaby_write_virt(int fd, uint64_t vaddr, const void *buf, size_t len)
{
    struct lullaby_rw_req req = {
        .addr = vaddr,
        .buf = (uint64_t)(uintptr_t)buf,
        .len = (uint32_t)len,
        .flags = LULLABY_FLAG_VIRTUAL,
    };
    int ret = ioctl(fd, LULLABY_IOC_WRITE_PHYS, &req);
    return ret < 0 ? ret : 0;
}

static inline int lullaby_read_phys(int fd, uint64_t paddr, void *buf, size_t len)
{
    struct lullaby_rw_req req = {
        .addr = paddr,
        .buf = (uint64_t)(uintptr_t)buf,
        .len = (uint32_t)len,
        .flags = LULLABY_FLAG_PHYSICAL,
    };
    int ret = ioctl(fd, LULLABY_IOC_READ_PHYS, &req);
    return ret < 0 ? ret : 0;
}

static inline int lullaby_write_phys(int fd, uint64_t paddr, const void *buf, size_t len)
{
    struct lullaby_rw_req req = {
        .addr = paddr,
        .buf = (uint64_t)(uintptr_t)buf,
        .len = (uint32_t)len,
        .flags = LULLABY_FLAG_PHYSICAL,
    };
    int ret = ioctl(fd, LULLABY_IOC_WRITE_PHYS, &req);
    return ret < 0 ? ret : 0;
}

/* legacy physical read/write (file offset interface) */
static inline int lullaby_legacy_read(int fd, uint64_t paddr, void *buf, size_t len)
{
    struct lullaby_legacy_rw req = { .offset = paddr, .buf = (uint64_t)(uintptr_t)buf, .len = (uint32_t)len };
    int ret = ioctl(fd, LULLABY_IOC_LEGACY_READ, &req);
    return ret < 0 ? ret : 0;
}

static inline int lullaby_legacy_write(int fd, uint64_t paddr, const void *buf, size_t len)
{
    struct lullaby_legacy_rw req = { .offset = paddr, .buf = (uint64_t)(uintptr_t)buf, .len = (uint32_t)len };
    int ret = ioctl(fd, LULLABY_IOC_LEGACY_WRITE, &req);
    return ret < 0 ? ret : 0;
}

/* ------------------------------------------------------------------ */
/* Scatter-gather API (batched reads/writes)                          */
/* ------------------------------------------------------------------ */

static inline int lullaby_read_sg(int fd, struct lullaby_sg_entry *entries,
                                  uint32_t count, void *buf)
{
    struct lullaby_sg_req req = {
        .buf = (uint64_t)(uintptr_t)buf,
        .entry_count = count,
        .flags = 0,
        .entries = (uint64_t)(uintptr_t)entries,
    };
    int ret = ioctl(fd, LULLABY_IOC_READ_SG, &req);
    return ret < 0 ? ret : 0;
}

static inline int lullaby_write_sg(int fd, struct lullaby_sg_entry *entries,
                                   uint32_t count, const void *buf)
{
    struct lullaby_sg_req req = {
        .buf = (uint64_t)(uintptr_t)buf,
        .entry_count = count,
        .flags = 0,
        .entries = (uint64_t)(uintptr_t)entries,
    };
    int ret = ioctl(fd, LULLABY_IOC_WRITE_SG, &req);
    return ret < 0 ? ret : 0;
}

/* helper: fill SG entries from a contiguous virtual address range */
static inline uint32_t lullaby_fill_sg_virt(struct lullaby_sg_entry *entries,
                                            uint64_t vaddr, size_t len,
                                            uint32_t base_offset)
{
    uint32_t count = 0;
    while (len > 0) {
        uint32_t offset = vaddr & (LULLABY_PAGE_SIZE - 1);
        size_t chunk = len < (LULLABY_PAGE_SIZE - offset)
                           ? len : (LULLABY_PAGE_SIZE - offset);

        entries[count].addr = vaddr;
        entries[count].offset = base_offset;
        entries[count].len = (uint32_t)chunk;
        entries[count].flags = LULLABY_FLAG_VIRTUAL;

        vaddr += chunk;
        base_offset += chunk;
        len -= chunk;
        count++;
    }
    return count;
}

/* ------------------------------------------------------------------ */
/* Ring buffer API (mmap + flush)                                     */
/* ------------------------------------------------------------------ */

static inline int lullaby_ring_setup(int fd, uint32_t ring_size)
{
    struct lullaby_ring_req req = {
        .ring_size = ring_size,
        .entry_size = sizeof(struct lullaby_ring_entry),
        .flags = 0,
    };
    return ioctl(fd, LULLABY_IOC_RING_SETUP, &req);
}

static inline int lullaby_ring_flush(int fd, uint32_t count, void *buf)
{
    struct lullaby_ring_flush_req req = {
        .buf = (uint64_t)(uintptr_t)buf,
        .count = count,
        .flags = 0,
    };
    /* returns the number of entries processed, or a negative errno */
    return ioctl(fd, LULLABY_IOC_RING_FLUSH, &req);
}

static inline struct lullaby_ring_entry *lullaby_ring_mmap(int fd, uint32_t ring_size)
{
    size_t map_size = ring_size * sizeof(struct lullaby_ring_entry);
    void *ptr = mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    return (ptr == MAP_FAILED) ? NULL : (struct lullaby_ring_entry *)ptr;
}

static inline void lullaby_ring_munmap(struct lullaby_ring_entry *ring, uint32_t ring_size)
{
    if (ring)
        munmap(ring, ring_size * sizeof(struct lullaby_ring_entry));
}

/*
 * Queue one read.  head is the userspace write cursor; tail is the kernel
 * cursor returned by previous flushes (processed counts).  There is always
 * one empty slot so head == tail means empty.
 */
static inline int lullaby_ring_submit_read(struct lullaby_ring_entry *ring,
                                           uint32_t ring_size,
                                           uint32_t *head, uint32_t tail,
                                           uint64_t vaddr, uint32_t offset,
                                           uint32_t len, uint32_t flags)
{
    uint32_t mask;
    struct lullaby_ring_entry *e;

    if (ring_size < 2 || (ring_size & (ring_size - 1)))
        return -EINVAL;
    if (*head - tail >= ring_size - 1)
        return -EAGAIN;

    mask = ring_size - 1;
    e = &ring[*head & mask];
    e->addr = vaddr;
    e->offset = offset;
    e->len = len;
    e->flags = flags;
    e->status = 0;  /* pending */
    __sync_synchronize();
    (*head)++;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Convenience typed read/write (all-or-nothing)                      */
/* ------------------------------------------------------------------ */

static inline int lullaby_read_u8(int fd, uint64_t addr, uint8_t *out)
{ return lullaby_read_virt(fd, addr, out, 1); }

static inline int lullaby_read_u16(int fd, uint64_t addr, uint16_t *out)
{ return lullaby_read_virt(fd, addr, out, 2); }

static inline int lullaby_read_u32(int fd, uint64_t addr, uint32_t *out)
{ return lullaby_read_virt(fd, addr, out, 4); }

static inline int lullaby_read_u64(int fd, uint64_t addr, uint64_t *out)
{ return lullaby_read_virt(fd, addr, out, 8); }

static inline int lullaby_write_u8(int fd, uint64_t addr, uint8_t val)
{ return lullaby_write_virt(fd, addr, &val, 1); }

static inline int lullaby_write_u16(int fd, uint64_t addr, uint16_t val)
{ return lullaby_write_virt(fd, addr, &val, 2); }

static inline int lullaby_write_u32(int fd, uint64_t addr, uint32_t val)
{ return lullaby_write_virt(fd, addr, &val, 4); }

static inline int lullaby_write_u64(int fd, uint64_t addr, uint64_t val)
{ return lullaby_write_virt(fd, addr, &val, 8); }

/* physical variants */
static inline int lullaby_read_phys_u8(int fd, uint64_t addr, uint8_t *out)
{ return lullaby_read_phys(fd, addr, out, 1); }

static inline int lullaby_read_phys_u16(int fd, uint64_t addr, uint16_t *out)
{ return lullaby_read_phys(fd, addr, out, 2); }

static inline int lullaby_read_phys_u32(int fd, uint64_t addr, uint32_t *out)
{ return lullaby_read_phys(fd, addr, out, 4); }

static inline int lullaby_read_phys_u64(int fd, uint64_t addr, uint64_t *out)
{ return lullaby_read_phys(fd, addr, out, 8); }

static inline int lullaby_write_phys_u8(int fd, uint64_t addr, uint8_t val)
{ return lullaby_write_phys(fd, addr, &val, 1); }

static inline int lullaby_write_phys_u16(int fd, uint64_t addr, uint16_t val)
{ return lullaby_write_phys(fd, addr, &val, 2); }

static inline int lullaby_write_phys_u32(int fd, uint64_t addr, uint32_t val)
{ return lullaby_write_phys(fd, addr, &val, 4); }

static inline int lullaby_write_phys_u64(int fd, uint64_t addr, uint64_t val)
{ return lullaby_write_phys(fd, addr, &val, 8); }

/* ------------------------------------------------------------------ */
/* Error helpers                                                      */
/* ------------------------------------------------------------------ */

static inline const char *lullaby_strerror(int err)
{
    switch (-err) {
        case ENOTCONN: return "not attached to target process (call lullaby_attach)";
        case EAGAIN:   return "ring buffer full";
        case ENOTTY:   return "ioctl not supported (kernel module too old)";
        case EFAULT:   return "bad userspace pointer";
        case EINVAL:   return "invalid argument";
        case ENOMEM:   return "out of memory";
        case ESRCH:    return "target PID not found";
        case EPERM:    return "permission denied (need root)";
        case ENODEV:   return "device not found";
        default:       return strerror(-err);
    }
}

#ifdef __cplusplus
}
#endif

#endif /* LULLABY_H */
