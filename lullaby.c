/* SPDX-License-Identifier: GPL-2.0 */
/* MinSDK: 3.18 (3.18+) */
/*
 * Lullaby - standalone kernel module.
 *
 * Single-driver keep of the monolithic ".ko loads driver" scheme:
 *   insmod lullaby.ko [dev_base=0]
 *     -> alloc_chrdev_region + class + cdev + device node
 *     -> /dev/device0000   (LULLABY_DEVICE_FMT, first node index dev_base)
 *
 * Access modes:
 *   - legacy physical read/write: file offset = absolute physical address
 *     (all kernels)
 *   - scatter-gather (physical entries) 4.14+; mmap ring buffer 5.15+
 *   - GUP virtual read/write and virtual scatter-gather entries (5.15+;
 *     older kernels get -ENOTTY/-ENOSYS for the virtual path only)
 *
 * Physical SG deliberately does not depend on GUP: it is the fast path the
 * userspace client uses after resolving pages through /proc/<pid>/pagemap.
 *
 * No other drivers: nothing besides lullaby_fops is registered.
 */

#include <linux/module.h>
#include <linux/version.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/io.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/mm.h>
#include <linux/highmem.h>
#include <linux/pid.h>
#include <linux/sched.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 11, 0)
#include <linux/sched/mm.h>
#include <linux/sched/task.h>
#endif
#include <linux/mman.h>
#include <linux/pagemap.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/poll.h>

#define LULLABY_NAME "lullaby"

#ifndef LULLABY_CLASS_NAME
#define LULLABY_CLASS_NAME "deadr"
#endif

#ifndef LULLABY_DEVICE_FMT
#define LULLABY_DEVICE_FMT "device%04u"
#endif

#define LULLABY_NDEV 1

/* ------------------------------------------------------------------ */
/* ioctl interface                                                    */
/* ------------------------------------------------------------------ */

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
    __u32 pid;
    __u32 flags;
    __u32 reserved[6];
};

struct lullaby_rw_req {
    __u64 addr;    /* physical address, or virtual address with flags bit 0 */
    __u64 buf;     /* userspace buffer pointer */
    __u32 len;     /* bytes to transfer */
    __u32 flags;   /* 0 = physical, 1 = virtual (get_user_pages) */
    __u32 reserved[4];
};

struct lullaby_legacy_rw {
    __u64 offset;  /* physical address */
    __u64 buf;     /* userspace buffer */
    __u32 len;
    __u32 reserved[5];
};

struct lullaby_sg_entry {
    __u64 addr;    /* virtual address in target (GUP) or physical */
    __u32 offset;  /* offset into output/input buffer */
    __u32 len;
    __u32 flags;   /* 0 = physical, 1 = virtual (GUP) */
    __u32 reserved;
};

struct lullaby_sg_req {
    __u64 buf;                 /* userspace data buffer */
    __u32 entry_count;         /* number of entries in entries array */
    __u32 flags;
    __u64 entries;             /* userspace pointer to lullaby_sg_entry[] */
    __u32 reserved[4];
};

struct lullaby_ring_req {
    __u32 ring_size;           /* power of two, max 1<<20 entries */
    __u32 entry_size;          /* sizeof(struct lullaby_ring_entry) */
    __u32 flags;
    __u32 reserved[5];
};

struct lullaby_ring_flush_req {
    __u64 buf;                 /* userspace data buffer */
    __u32 count;               /* entries submitted since last flush */
    __u32 flags;
    __u32 reserved[4];
};

/* ------------------------------------------------------------------ */
/* internal state                                                     */
/* ------------------------------------------------------------------ */

#define LULLABY_STAGING_SIZE (4 * 1024 * 1024)  /* 4 MiB per open fd */
#define LULLABY_MAX_RW       LULLABY_STAGING_SIZE

/*
 * Scatter-gather entries are pure data structures.  Physical scatter-gather
 * needs no GUP, so it is available on every 4.14+ kernel; only virtual
 * (GUP) entries require 5.15+.  The ring buffer itself is built on 5.15+;
 * its types are kept here harmless on 4.14.
 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 14, 0)
#define LULLABY_MAX_SG_ENTRIES   256
#define LULLABY_MAX_RING_ENTRIES (1 << 20)

struct lullaby_ring_entry {
    __u64 addr;
    __u32 offset;
    __u32 len;
    __u32 flags;
    __u32 status;    /* 0 = pending, 1 = done, negative errno */
    __u32 reserved;  /* keeps sizeof() == 32 on 32- and 64-bit */
};

struct lullaby_ring {
    struct lullaby_ring_entry *entries;
    u32 tail;        /* next entry for the kernel to process */
    u32 size;        /* power of two */
    u32 mask;
    bool enabled;
    struct mutex mutex;  /* serializes setup and flush */
};

struct lullaby_sg_kernel_entry {
    u64 addr;
    u32 offset;
    u32 len;
    u32 flags;
};
#endif

struct lullaby_state {
    struct mm_struct *target_mm;  /* pinned by attach, NULL when detached */
    void *staging_buf;
    size_t staging_size;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 14, 0)
    struct lullaby_ring ring;
#endif
};

/* ------------------------------------------------------------------ */
/* Compatibility helpers                                              */
/* ------------------------------------------------------------------ */

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 15, 0)

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 5, 0)
static inline long lullaby_get_user_pages(struct mm_struct *mm,
                                          unsigned long start,
                                          unsigned long nr_pages,
                                          unsigned int gup_flags,
                                          struct page **pages,
                                          struct vm_area_struct **vmas)
{
    (void)vmas;
    return get_user_pages_remote(mm, start, nr_pages, gup_flags, pages, NULL);
}
#else
static inline long lullaby_get_user_pages(struct mm_struct *mm,
                                          unsigned long start,
                                          unsigned long nr_pages,
                                          unsigned int gup_flags,
                                          struct page **pages,
                                          struct vm_area_struct **vmas)
{
    return get_user_pages_remote(mm, start, nr_pages, gup_flags, pages,
                                 vmas, NULL);
}
#endif

/*
 * FOLL_REMOTE was removed in 6.3 because get_user_pages_remote() implies
 * remote access.  get_user_pages_remote() itself lost the vmas argument
 * in 6.5; the wrapper above handles both signatures.
 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 3, 0)
#define LULLABY_GUP_REMOTE_FLAG FOLL_REMOTE
#else
#define LULLABY_GUP_REMOTE_FLAG 0
#endif

#define LULLABY_GUP_READ_FLAGS  (LULLABY_GUP_REMOTE_FLAG | FOLL_FORCE)
#define LULLABY_GUP_WRITE_FLAGS (LULLABY_GUP_READ_FLAGS | FOLL_WRITE)

#else /* < 5.15 */

static inline long lullaby_get_user_pages(struct mm_struct *mm,
                                          unsigned long start,
                                          unsigned long nr_pages,
                                          unsigned int gup_flags,
                                          struct page **pages,
                                          struct vm_area_struct **vmas)
{
    (void)mm;
    (void)start;
    (void)nr_pages;
    (void)gup_flags;
    (void)pages;
    (void)vmas;
    return -ENOSYS;
}

#endif /* >= 5.15 */

/* kmap/kunmap is available on every supported kernel and has no type
 * constraints; kmap_local_page() only exists from 5.11 onwards. */
static inline void *lullaby_kmap_page(struct page *page)
{
    return kmap(page);
}

static inline void lullaby_kunmap_page(struct page *page)
{
    kunmap(page);
}

/* ------------------------------------------------------------------ */
/* GUP helpers (5.15+)                                                */
/* ------------------------------------------------------------------ */

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 15, 0)

static int lullaby_gup_read(struct mm_struct *mm, u64 vaddr, void *kbuf,
                            size_t len)
{
    unsigned long addr = (unsigned long)vaddr;
    unsigned long offset = addr & ~PAGE_MASK;
    unsigned long first_page = addr & PAGE_MASK;
    unsigned long npages;
    unsigned long nr_pinned;
    long got;
    unsigned long i;
    struct page **pages;
    struct page *page_storage;
    size_t done = 0;

    if (len == 0)
        return 0;

    /* One get_user_pages_remote() call for the whole contiguous range. */
    npages = ((offset + len) + PAGE_SIZE - 1) >> PAGE_SHIFT;

    if (npages == 1) {
        pages = &page_storage;
    } else {
        pages = kvmalloc_array(npages, sizeof(*pages), GFP_KERNEL);
        if (!pages)
            return -ENOMEM;
    }

    got = lullaby_get_user_pages(mm, first_page, npages,
                                 LULLABY_GUP_READ_FLAGS, pages, NULL);
    if (got <= 0) {
        int err = got ? (int)got : -EFAULT;

        if (npages != 1)
            kvfree(pages);
        return err;
    }
    nr_pinned = (unsigned long)got;

    for (i = 0; i < nr_pinned; i++) {
        unsigned long page_off = (i == 0) ? offset : 0;
        size_t chunk;
        void *kva;

        if (done >= len)
            break;
        chunk = min(len - done, (size_t)PAGE_SIZE - page_off);
        kva = lullaby_kmap_page(pages[i]);
        memcpy((u8 *)kbuf + done, (u8 *)kva + page_off, chunk);
        lullaby_kunmap_page(pages[i]);
        done += chunk;
    }

    for (i = 0; i < nr_pinned; i++)
        put_page(pages[i]);

    if (npages != 1)
        kvfree(pages);

    if (nr_pinned < npages || done < len)
        return -EFAULT;
    return (int)done;
}

static int lullaby_gup_write(struct mm_struct *mm, u64 vaddr,
                             const void *kbuf, size_t len)
{
    unsigned long addr = (unsigned long)vaddr;
    unsigned long offset = addr & ~PAGE_MASK;
    unsigned long first_page = addr & PAGE_MASK;
    unsigned long npages;
    unsigned long nr_pinned;
    long got;
    unsigned long i;
    struct page **pages;
    struct page *page_storage;
    size_t done = 0;

    if (len == 0)
        return 0;

    /* One get_user_pages_remote() call for the whole contiguous range. */
    npages = ((offset + len) + PAGE_SIZE - 1) >> PAGE_SHIFT;

    if (npages == 1) {
        pages = &page_storage;
    } else {
        pages = kvmalloc_array(npages, sizeof(*pages), GFP_KERNEL);
        if (!pages)
            return -ENOMEM;
    }

    got = lullaby_get_user_pages(mm, first_page, npages,
                                 LULLABY_GUP_WRITE_FLAGS, pages, NULL);
    if (got <= 0) {
        int err = got ? (int)got : -EFAULT;

        if (npages != 1)
            kvfree(pages);
        return err;
    }
    nr_pinned = (unsigned long)got;

    for (i = 0; i < nr_pinned; i++) {
        unsigned long page_off = (i == 0) ? offset : 0;
        size_t chunk;
        void *kva;

        if (done >= len)
            break;
        chunk = min(len - done, (size_t)PAGE_SIZE - page_off);
        kva = lullaby_kmap_page(pages[i]);
        memcpy((u8 *)kva + page_off, (const u8 *)kbuf + done, chunk);
        lullaby_kunmap_page(pages[i]);
        set_page_dirty_lock(pages[i]);
        done += chunk;
    }

    for (i = 0; i < nr_pinned; i++)
        put_page(pages[i]);

    if (npages != 1)
        kvfree(pages);

    if (nr_pinned < npages || done < len)
        return -EFAULT;
    return (int)done;
}

#else /* < 5.15: virtual (GUP) entries unsupported, physical SG still works */

static inline int lullaby_gup_read(struct mm_struct *mm, u64 vaddr, void *kbuf,
                            size_t len)
{
    (void)mm; (void)vaddr; (void)kbuf; (void)len;
    return -ENOSYS;
}

static inline int lullaby_gup_write(struct mm_struct *mm, u64 vaddr,
                             const void *kbuf, size_t len)
{
    (void)mm; (void)vaddr; (void)kbuf; (void)len;
    return -ENOSYS;
}

#endif /* >= 5.15 */

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 14, 0)

/* ------------------------------------------------------------------ */
/* Scatter-gather / ring (SG: 4.14+; ring: 5.15+)                     */
/* ------------------------------------------------------------------ */

static int lullaby_sg_read(struct lullaby_state *st,
                           struct lullaby_sg_req __user *ureq)
{
    struct lullaby_sg_req req;
    struct lullaby_sg_kernel_entry *entries;
    u32 i;
    int ret = 0;

    if (copy_from_user(&req, ureq, sizeof(req)))
        return -EFAULT;

    if (req.entry_count == 0 || req.entry_count > LULLABY_MAX_SG_ENTRIES)
        return -EINVAL;

    entries = kmalloc_array(req.entry_count, sizeof(*entries), GFP_KERNEL);
    if (!entries)
        return -ENOMEM;

    if (copy_from_user(entries, (void __user *)req.entries,
                       req.entry_count * sizeof(*entries))) {
        kfree(entries);
        return -EFAULT;
    }

    for (i = 0; i < req.entry_count; i++) {
        struct lullaby_sg_kernel_entry *e = &entries[i];
        void *stage;

        if (e->offset > st->staging_size ||
            e->len > st->staging_size - e->offset) {
            ret = -EINVAL;
            break;
        }
        if (e->len == 0)
            continue;

        stage = (u8 *)st->staging_buf + e->offset;

        if (e->flags & 1) {
            if (!st->target_mm) {
                ret = -ENOTCONN;
                break;
            }
            ret = lullaby_gup_read(st->target_mm, e->addr, stage, e->len);
            if (ret < 0)
                break;
            if (ret != (int)e->len) {
                ret = -EIO;
                break;
            }
            if (copy_to_user((u8 __user *)req.buf + e->offset, stage,
                             e->len)) {
                ret = -EFAULT;
                break;
            }
        } else {
            if (copy_to_user((u8 __user *)req.buf + e->offset,
                             phys_to_virt((phys_addr_t)e->addr), e->len)) {
                ret = -EFAULT;
                break;
            }
        }
    }

    kfree(entries);
    return ret < 0 ? ret : 0;
}

static int lullaby_sg_write(struct lullaby_state *st,
                            struct lullaby_sg_req __user *ureq)
{
    struct lullaby_sg_req req;
    struct lullaby_sg_kernel_entry *entries;
    u32 i;
    int ret = 0;

    if (copy_from_user(&req, ureq, sizeof(req)))
        return -EFAULT;

    if (req.entry_count == 0 || req.entry_count > LULLABY_MAX_SG_ENTRIES)
        return -EINVAL;

    entries = kmalloc_array(req.entry_count, sizeof(*entries), GFP_KERNEL);
    if (!entries)
        return -ENOMEM;

    if (copy_from_user(entries, (void __user *)req.entries,
                       req.entry_count * sizeof(*entries))) {
        kfree(entries);
        return -EFAULT;
    }

    for (i = 0; i < req.entry_count; i++) {
        struct lullaby_sg_kernel_entry *e = &entries[i];
        void *stage;

        if (e->offset > st->staging_size ||
            e->len > st->staging_size - e->offset) {
            ret = -EINVAL;
            break;
        }
        if (e->len == 0)
            continue;

        stage = (u8 *)st->staging_buf + e->offset;

        if (copy_from_user(stage, (u8 __user *)req.buf + e->offset,
                           e->len)) {
            ret = -EFAULT;
            break;
        }

        if (e->flags & 1) {
            if (!st->target_mm) {
                ret = -ENOTCONN;
                break;
            }
            ret = lullaby_gup_write(st->target_mm, e->addr, stage, e->len);
            if (ret < 0)
                break;
            if (ret != (int)e->len) {
                ret = -EIO;
                break;
            }
        } else {
            memcpy(phys_to_virt((phys_addr_t)e->addr), stage, e->len);
        }
    }

    kfree(entries);
    return ret < 0 ? ret : 0;
}

#endif /* >= 4.14 */

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 15, 0)

/* ------------------------------------------------------------------ */
/* Ring buffer (5.15+)                                                */
/* ------------------------------------------------------------------ */

static int lullaby_ring_setup(struct lullaby_state *st,
                              struct lullaby_ring_req __user *ureq)
{
    struct lullaby_ring_req req;
    struct lullaby_ring *r = &st->ring;
    size_t bytes;
    int ret = 0;

    if (copy_from_user(&req, ureq, sizeof(req)))
        return -EFAULT;

    BUILD_BUG_ON(sizeof(struct lullaby_ring_entry) != 32);

    if (req.entry_size != sizeof(struct lullaby_ring_entry))
        return -EINVAL;

    if (req.ring_size < 2 || (req.ring_size & (req.ring_size - 1)) ||
        req.ring_size > LULLABY_MAX_RING_ENTRIES)
        return -EINVAL;

    bytes = (size_t)req.ring_size * sizeof(struct lullaby_ring_entry);

    mutex_lock(&r->mutex);
    if (r->enabled) {
        ret = -EBUSY;
        goto out;
    }

    r->entries = vzalloc(bytes);
    if (!r->entries) {
        ret = -ENOMEM;
        goto out;
    }

    r->size = req.ring_size;
    r->mask = req.ring_size - 1;
    r->tail = 0;
    r->enabled = true;

out:
    mutex_unlock(&r->mutex);
    return ret;
}

static int lullaby_ring_flush(struct lullaby_state *st,
                              struct lullaby_ring_flush_req __user *ureq)
{
    struct lullaby_ring_flush_req req;
    struct lullaby_ring *r = &st->ring;
    u32 i;
    int processed = 0;

    if (copy_from_user(&req, ureq, sizeof(req)))
        return -EFAULT;

    if (!r->enabled)
        return -ENOTCONN;

    if (req.count == 0)
        return 0;

    if (req.count > r->size - 1)
        return -EINVAL;

    mutex_lock(&r->mutex);

    for (i = 0; i < req.count; i++) {
        struct lullaby_ring_entry *e = &r->entries[r->tail & r->mask];
        void *stage;

        if (e->offset > st->staging_size ||
            e->len > st->staging_size - e->offset) {
            e->status = -EINVAL;
        } else if (e->len == 0) {
            e->status = 1;
        } else {
            stage = (u8 *)st->staging_buf + e->offset;

            if (e->flags & 1) {
                if (!st->target_mm) {
                    e->status = -ENOTCONN;
                } else {
                    int ret = lullaby_gup_read(st->target_mm, e->addr,
                                               stage, e->len);

                    if (ret < 0) {
                        e->status = ret;
                    } else if (ret != (int)e->len) {
                        e->status = -EIO;
                    } else if (copy_to_user((u8 __user *)req.buf + e->offset,
                                            stage, e->len)) {
                        e->status = -EFAULT;
                    } else {
                        e->status = 1;
                    }
                }
            } else {
                if (copy_to_user((u8 __user *)req.buf + e->offset,
                                 phys_to_virt((phys_addr_t)e->addr),
                                 e->len))
                    e->status = -EFAULT;
                else
                    e->status = 1;
            }
        }

        r->tail = (r->tail + 1) & r->mask;
        processed++;
    }

    mutex_unlock(&r->mutex);
    return processed;
}

static vm_fault_t lullaby_mmap_fault(struct vm_fault *vmf)
{
    struct lullaby_state *st = vmf->vma->vm_file->private_data;
    struct lullaby_ring *r = &st->ring;
    unsigned long offset = vmf->pgoff << PAGE_SHIFT;
    struct page *page;

    if (!r->enabled || !r->entries)
        return VM_FAULT_SIGBUS;

    if (offset >= (unsigned long)r->size * sizeof(struct lullaby_ring_entry))
        return VM_FAULT_SIGBUS;

    page = vmalloc_to_page((char *)r->entries + offset);
    if (!page)
        return VM_FAULT_SIGBUS;

    get_page(page);
    vmf->page = page;
    return 0;
}

static const struct vm_operations_struct lullaby_vm_ops = {
    .fault = lullaby_mmap_fault,
};

static int lullaby_mmap_adv(struct file *filp, struct vm_area_struct *vma)
{
    struct lullaby_state *st = filp->private_data;

    if (!st || !st->ring.enabled)
        return -ENOTCONN;

    vma->vm_ops = &lullaby_vm_ops;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
    vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);
#endif
    return 0;
}

#endif /* >= 5.15 */

/* ------------------------------------------------------------------ */
/* file operations                                                    */
/* ------------------------------------------------------------------ */

static ssize_t lullaby_read(struct file *f, char __user *buf, size_t n,
                            loff_t *pa)
{
    if (n > LULLABY_MAX_RW)
        return -EINVAL;
    if (copy_to_user(buf, phys_to_virt((phys_addr_t)*pa), n))
        return -EFAULT;
    *pa += n;
    return n;
}

static ssize_t lullaby_write(struct file *f, const char __user *buf, size_t n,
                             loff_t *pa)
{
    if (n > LULLABY_MAX_RW)
        return -EINVAL;
    if (copy_from_user(phys_to_virt((phys_addr_t)*pa), buf, n))
        return -EFAULT;
    *pa += n;
    return n;
}

static long lullaby_ioctl(struct file *filp, unsigned int cmd,
                          unsigned long arg)
{
    struct lullaby_state *st = filp->private_data;
    void __user *uarg = (void __user *)arg;
    int ret = 0;

    if (!st)
        return -ENODEV;

    switch (cmd) {
    case LULLABY_IOC_ATTACH: {
        struct lullaby_attach_req req;
        struct task_struct *task;
        struct mm_struct *mm;

        if (copy_from_user(&req, uarg, sizeof(req)))
            return -EFAULT;

        if (st->target_mm)
            return -EBUSY;

        rcu_read_lock();
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 11, 0)
        {
            struct pid *pid = find_vpid(req.pid);

            task = pid ? pid_task(pid, PIDTYPE_PID) : NULL;
        }
#else
        task = find_task_by_vpid(req.pid);
#endif
        if (task)
            get_task_struct(task);
        rcu_read_unlock();

        if (!task)
            return -ESRCH;

        mm = get_task_mm(task);
        put_task_struct(task);
        if (!mm)
            return -ESRCH;

        st->target_mm = mm;
        break;
    }

    case LULLABY_IOC_DETACH:
        if (st->target_mm) {
            mmput(st->target_mm);
            st->target_mm = NULL;
        }
        break;

    case LULLABY_IOC_READ_PHYS:
    case LULLABY_IOC_WRITE_PHYS: {
        struct lullaby_rw_req req;

        if (copy_from_user(&req, uarg, sizeof(req)))
            return -EFAULT;

        if (req.len == 0)
            break;
        if (req.len > LULLABY_MAX_RW)
            return -EINVAL;

        if (req.flags & 1) {
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 0)
            return -ENOTTY;
#else
            if (!st->target_mm)
                return -ENOTCONN;

            if (cmd == LULLABY_IOC_READ_PHYS) {
                ret = lullaby_gup_read(st->target_mm, req.addr,
                                       st->staging_buf, req.len);
                if (ret == (int)req.len) {
                    if (copy_to_user((void __user *)req.buf, st->staging_buf,
                                     req.len))
                        ret = -EFAULT;
                    else
                        ret = req.len;
                } else if (ret >= 0) {
                    ret = -EIO;
                }
            } else {
                if (copy_from_user(st->staging_buf, (void __user *)req.buf,
                                   req.len)) {
                    ret = -EFAULT;
                } else {
                    ret = lullaby_gup_write(st->target_mm, req.addr,
                                            st->staging_buf, req.len);
                    if (ret >= 0 && ret != (int)req.len)
                        ret = -EIO;
                }
            }
#endif
        } else {
            if (cmd == LULLABY_IOC_READ_PHYS) {
                if (copy_to_user((void __user *)req.buf,
                                 phys_to_virt((phys_addr_t)req.addr),
                                 req.len))
                    ret = -EFAULT;
                else
                    ret = req.len;
            } else {
                if (copy_from_user(phys_to_virt((phys_addr_t)req.addr),
                                   (void __user *)req.buf, req.len))
                    ret = -EFAULT;
                else
                    ret = req.len;
            }
        }
        break;
    }

    case LULLABY_IOC_LEGACY_READ: {
        struct lullaby_legacy_rw req;

        if (copy_from_user(&req, uarg, sizeof(req)))
            return -EFAULT;
        if (req.len > LULLABY_MAX_RW)
            return -EINVAL;
        if (copy_to_user((void __user *)req.buf,
                         phys_to_virt((phys_addr_t)req.offset), req.len))
            ret = -EFAULT;
        else
            ret = req.len;
        break;
    }

    case LULLABY_IOC_LEGACY_WRITE: {
        struct lullaby_legacy_rw req;

        if (copy_from_user(&req, uarg, sizeof(req)))
            return -EFAULT;
        if (req.len > LULLABY_MAX_RW)
            return -EINVAL;
        if (copy_from_user(phys_to_virt((phys_addr_t)req.offset),
                           (void __user *)req.buf, req.len))
            ret = -EFAULT;
        else
            ret = req.len;
        break;
    }

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 14, 0)
    case LULLABY_IOC_READ_SG:
        ret = lullaby_sg_read(st, uarg);
        break;

    case LULLABY_IOC_WRITE_SG:
        ret = lullaby_sg_write(st, uarg);
        break;
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 15, 0)
    case LULLABY_IOC_RING_SETUP:
        ret = lullaby_ring_setup(st, uarg);
        break;

    case LULLABY_IOC_RING_FLUSH:
        ret = lullaby_ring_flush(st, uarg);
        break;
#endif

    default:
        ret = -ENOTTY;
    }

    return ret;
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 0)
static int lullaby_mmap(struct file *filp, struct vm_area_struct *vma)
{
    return -ENOTTY;
}
#else
static int lullaby_mmap(struct file *filp, struct vm_area_struct *vma)
{
    return lullaby_mmap_adv(filp, vma);
}
#endif

static int lullaby_release(struct inode *inode, struct file *filp)
{
    struct lullaby_state *st = filp->private_data;

    if (st) {
        if (st->target_mm) {
            mmput(st->target_mm);
            st->target_mm = NULL;
        }
        if (st->staging_buf) {
            vfree(st->staging_buf);
            st->staging_buf = NULL;
        }
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 15, 0)
        if (st->ring.entries) {
            vfree(st->ring.entries);
            st->ring.entries = NULL;
            st->ring.enabled = false;
        }
#endif
        kfree(st);
        filp->private_data = NULL;
    }
    return 0;
}

static int lullaby_open(struct inode *inode, struct file *filp)
{
    struct lullaby_state *st;

    st = kzalloc(sizeof(*st), GFP_KERNEL);
    if (!st)
        return -ENOMEM;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 14, 0)
    st->staging_buf = vmalloc(LULLABY_STAGING_SIZE);
    if (!st->staging_buf) {
        kfree(st);
        return -ENOMEM;
    }
    st->staging_size = LULLABY_STAGING_SIZE;
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 15, 0)
    mutex_init(&st->ring.mutex);
#endif

    filp->private_data = st;
    return 0;
}

static const struct file_operations lullaby_fops = {
    .owner = THIS_MODULE,
    .read = lullaby_read,
    .write = lullaby_write,
    .llseek = default_llseek,
    .unlocked_ioctl = lullaby_ioctl,
    .mmap = lullaby_mmap,
    .open = lullaby_open,
    .release = lullaby_release,
};

/* ------------------------------------------------------------------ */
/* standalone loader                                                  */
/* ------------------------------------------------------------------ */

static dev_t lullaby_devno;
static struct class *lullaby_class;
static struct cdev lullaby_cdev;
static struct device *lullaby_device;

static unsigned int dev_base;
module_param(dev_base, uint, 0444);
MODULE_PARM_DESC(dev_base, "First /dev node number (default 0)");

static int __init lullaby_module_init(void)
{
    int ret;

    ret = alloc_chrdev_region(&lullaby_devno, 0, LULLABY_NDEV,
                              LULLABY_CLASS_NAME);
    if (ret)
        return ret;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
    lullaby_class = class_create(LULLABY_CLASS_NAME);
#else
    lullaby_class = class_create(THIS_MODULE, LULLABY_CLASS_NAME);
#endif
    if (IS_ERR(lullaby_class)) {
        ret = PTR_ERR(lullaby_class);
        lullaby_class = NULL;
        goto err_region;
    }

    cdev_init(&lullaby_cdev, &lullaby_fops);
    lullaby_cdev.owner = THIS_MODULE;

    ret = cdev_add(&lullaby_cdev, lullaby_devno, LULLABY_NDEV);
    if (ret)
        goto err_class;

    lullaby_device = device_create(lullaby_class, NULL, lullaby_devno, NULL,
                                   LULLABY_DEVICE_FMT, dev_base);
    if (IS_ERR(lullaby_device)) {
        ret = PTR_ERR(lullaby_device);
        lullaby_device = NULL;
        goto err_cdev;
    }

    pr_info(LULLABY_NAME ": -> /dev/" LULLABY_DEVICE_FMT
            " (GUP/SG/ring on 5.15+)\n", dev_base);
    return 0;

err_cdev:
    cdev_del(&lullaby_cdev);
err_class:
    class_destroy(lullaby_class);
    lullaby_class = NULL;
err_region:
    unregister_chrdev_region(lullaby_devno, LULLABY_NDEV);
    return ret;
}

static void __exit lullaby_module_exit(void)
{
    if (lullaby_device) {
        device_destroy(lullaby_class, lullaby_devno);
        lullaby_device = NULL;
    }
    cdev_del(&lullaby_cdev);
    if (lullaby_class) {
        class_destroy(lullaby_class);
        lullaby_class = NULL;
    }
    unregister_chrdev_region(lullaby_devno, LULLABY_NDEV);

    pr_info(LULLABY_NAME ": unloaded\n");
}

module_init(lullaby_module_init);
module_exit(lullaby_module_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Lullaby standalone: GUP, scatter-gather, ring buffer, physical R/W");
MODULE_INFO(intree, "N");
