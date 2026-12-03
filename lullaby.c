/* SPDX-License-Identifier: GPL-2.0 */
/* MinSDK: 3.18 (3.18+) */
/*
 * Lullaby - standalone kernel module, physical R/W + GUP virtual reads (4.14+).
 *
 * Single-driver keep of the monolithic ".ko loads driver" scheme:
 *   insmod lullaby.ko [dev_base=0]
 *     -> alloc_chrdev_region + class + cdev + device node
 *     -> /dev/device0000   (LULLABY_DEVICE_FMT, first node index dev_base)
 *   read/write at file offset = absolute physical address (legacy, all kernels)
 *   ioctl: GUP virtual reads, scatter-gather, mmap ring buffer (4.14+)
 *   rmmod lullaby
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
#else
#include <linux/sched.h>  /* get_task_mm, mmput, find_task_by_vpid */
#endif
#include <linux/mman.h>
#include <linux/pagemap.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/delay.h>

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
#define LULLABY_IOC_RING_FLUSH  _IO (LULLABY_MAGIC, 0x08)

/* legacy physical read/write (file offset = physical address) */
#define LULLABY_IOC_LEGACY_READ  _IOWR(LULLABY_MAGIC, 0x10, struct lullaby_legacy_rw)
#define LULLABY_IOC_LEGACY_WRITE _IOWR(LULLABY_MAGIC, 0x11, struct lullaby_legacy_rw)

struct lullaby_attach_req {
    __u32 pid;
    __u32 flags;
    __u32 reserved[6];
};

struct lullaby_rw_req {
    __u64 addr;    /* physical address (legacy) or virtual address (GUP) */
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
    __u64 addr;    /* virtual address in target process (GUP) or physical */
    __u32 offset;  /* offset into output/input buffer */
    __u32 len;
    __u32 flags;   /* 0 = physical, 1 = virtual (GUP) */
    __u32 reserved;
};

struct lullaby_sg_req {
    __u64 buf;                 /* userspace buffer (output for read, input for write) */
    __u32 entry_count;         /* number of entries in entries array */
    __u32 flags;
    __u64 entries;             /* userspace pointer to lullaby_sg_entry[] */
    __u32 reserved[4];
};

struct lullaby_ring_req {
    __u32 ring_size;           /* power of two, max 1<<20 (1M entries) */
    __u32 entry_size;          /* bytes per ring entry */
    __u32 flags;
    __u32 reserved[5];
};

/* ------------------------------------------------------------------ */
/* Compatibility helpers                                              */
/* ------------------------------------------------------------------ */

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 14, 0)
static inline int lullaby_get_user_pages(struct mm_struct *mm, unsigned long start,
                                         unsigned long nr_pages, unsigned int gup_flags,
                                         struct page **pages, struct vm_area_struct **vmas)
{
    return get_user_pages_remote(mm, start, nr_pages, gup_flags, pages, vmas, NULL);
}
#else
static inline int lullaby_get_user_pages(struct mm_struct *mm, unsigned long start,
                                         unsigned long nr_pages, unsigned int gup_flags,
                                         struct page **pages, struct vm_area_struct **vmas)
{
    /* Not used on pre-4.14; stub to avoid undefined reference */
    (void)mm; (void)start; (void)nr_pages; (void)gup_flags;
    (void)pages; (void)vmas;
    return -ENOSYS;
}
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 0)
static inline void *lullaby_kmap_page(struct page *page)
{
    return kmap(page);
}
static inline void lullaby_kunmap_page(struct page *page)
{
    kunmap(page);
}
#else
static inline void *lullaby_kmap_page(struct page *page)
{
    return kmap_local_page(page);
}
static inline void lullaby_kunmap_page(struct page *page)
{
    kunmap_local(page);
}
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 11, 0)
static inline struct task_struct *lullaby_find_task_by_vpid(pid_t nr)
{
    return find_task_by_vpid(nr);
}
static inline struct pid *lullaby_find_vpid(pid_t nr)
{
    struct task_struct *t = find_task_by_vpid(nr);
    return t ? get_task_pid(t, PIDTYPE_PID) : NULL;
}
#else
static inline struct task_struct *lullaby_find_task_by_vpid(pid_t nr)
{
    struct pid *pid = find_vpid(nr);
    return pid ? pid_task(pid, PIDTYPE_PID) : NULL;
}
static inline struct pid *lullaby_find_vpid(pid_t nr)
{
    return find_vpid(nr);
}
#endif

/* ------------------------------------------------------------------ */
/* Common driver state (always present)                               */
/* ------------------------------------------------------------------ */

#define LULLABY_STAGING_SIZE (4 * 1024 * 1024)  /* 4 MiB per fd */

struct lullaby_state {
    struct mm_struct *target_mm;
    struct pid *target_pid_struct;
    void *staging_buf;
    size_t staging_size;
    bool attached;
    u32 attach_pid;
};

/* ------------------------------------------------------------------ */
/* Advanced features (4.14+ only)                                     */
/* ------------------------------------------------------------------ */

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 14, 0)

#define LULLABY_MAX_SG_ENTRIES 256
#define LULLABY_MAX_RING_ENTRIES (1 << 20)

struct lullaby_sg_kernel_entry {
    u64 addr;
    u32 offset;
    u32 len;
    u32 flags;
};

struct lullaby_ring_entry {
    u64 addr;      /* virtual address in target (GUP) or physical */
    u32 offset;    /* offset in user buffer */
    u32 len;
    u32 flags;
    u32 status;    /* 0 = pending, 1 = done, negative = error */
    u32 reserved;
};

struct lullaby_ring {
    struct lullaby_ring_entry *entries;
    u32 head;
    u32 tail;
    u32 size;
    u32 mask;
    spinlock_t lock;
    wait_queue_head_t wq;
    bool enabled;
};

/* extend state for advanced features */
struct lullaby_adv_state {
    struct lullaby_ring ring;
    struct mutex ring_mutex;
};

#define LULLABY_RING_FULL(r) \
    ((((r)->head + 1) & (r)->mask) == ((r)->tail & (r)->mask))

#define LULLABY_RING_EMPTY(r) \
    (((r)->head & (r)->mask) == ((r)->tail & (r)->mask))

static inline u32 lullaby_ring_next(u32 idx, u32 mask)
{
    return (idx + 1) & mask;
}

/* ------------------------------------------------------------------ */
/* GUP helpers (4.14+)                                                */
/* ------------------------------------------------------------------ */

static int lullaby_gup_read(struct mm_struct *mm, u64 vaddr, void *kbuf, size_t len)
{
    struct page *pages[1];
    unsigned long addr = (unsigned long)vaddr;
    unsigned long end = addr + len;
    size_t done = 0;
    int ret;

    if (len > LULLABY_MAX_SG_ENTRIES * PAGE_SIZE)
        return -EINVAL;

    while (addr < end) {
        unsigned long page_addr = addr & PAGE_MASK;
        unsigned long offset = addr & ~PAGE_MASK;
        size_t chunk = min(len - done, PAGE_SIZE - offset);

        ret = lullaby_get_user_pages(mm, page_addr, 1,
                                     FOLL_REMOTE | FOLL_FORCE,
                                     pages, NULL);
        if (ret <= 0)
            return ret ?: -EFAULT;

        void *kva = lullaby_kmap_page(pages[0]);
        memcpy((u8 *)kbuf + done, kva + offset, chunk);
        lullaby_kunmap_page(pages[0]);
        put_page(pages[0]);

        addr += chunk;
        done += chunk;
    }
    return done;
}

static int lullaby_gup_write(struct mm_struct *mm, u64 vaddr, const void *kbuf, size_t len)
{
    struct page *pages[1];
    unsigned long addr = (unsigned long)vaddr;
    unsigned long end = addr + len;
    size_t done = 0;
    int ret;

    if (len > LULLABY_MAX_SG_ENTRIES * PAGE_SIZE)
        return -EINVAL;

    while (addr < end) {
        unsigned long page_addr = addr & PAGE_MASK;
        unsigned long offset = addr & ~PAGE_MASK;
        size_t chunk = min(len - done, PAGE_SIZE - offset);

        ret = lullaby_get_user_pages(mm, page_addr, 1,
                                     FOLL_REMOTE | FOLL_FORCE | FOLL_WRITE,
                                     pages, NULL);
        if (ret <= 0)
            return ret ?: -EFAULT;

        void *kva = lullaby_kmap_page(pages[0]);
        memcpy(kva + offset, (const u8 *)kbuf + done, chunk);
        lullaby_kunmap_page(pages[0]);
        set_page_dirty_lock(pages[0]);
        put_page(pages[0]);

        addr += chunk;
        done += chunk;
    }
    return done;
}

static int lullaby_sg_read(struct lullaby_state *st, struct lullaby_sg_req __user *ureq)
{
    struct lullaby_sg_req req;
    struct lullaby_sg_kernel_entry *kentries;
    int i, ret = 0;

    if (copy_from_user(&req, ureq, sizeof(req)))
        return -EFAULT;

    if (req.entry_count > LULLABY_MAX_SG_ENTRIES || req.entry_count == 0)
        return -EINVAL;

    kentries = kmalloc_array(req.entry_count, sizeof(*kentries), GFP_KERNEL);
    if (!kentries)
        return -ENOMEM;

    if (copy_from_user(kentries, (void __user *)req.entries,
                       req.entry_count * sizeof(*kentries))) {
        ret = -EFAULT;
        goto out;
    }

    for (i = 0; i < req.entry_count; i++) {
        struct lullaby_sg_kernel_entry *e = &kentries[i];
        void *dst = (u8 *)st->staging_buf + e->offset;

        if (e->offset + e->len > st->staging_size) {
            ret = -EINVAL;
            break;
        }

        if (e->flags & 1) {  /* virtual via GUP */
            if (!st->target_mm) {
                ret = -ENOTCONN;
                break;
            }
            ret = lullaby_gup_read(st->target_mm, e->addr, dst, e->len);
        } else {  /* physical */
            if (copy_to_user((void __user *)req.buf + e->offset,
                             phys_to_virt((phys_addr_t)e->addr), e->len)) {
                ret = -EFAULT;
                break;
            }
            continue;
        }

        if (ret < 0)
            break;
        if (ret != (int)e->len) {
            ret = -EIO;
            break;
        }
    }

    if (ret >= 0) {
        if (copy_to_user((void __user *)req.buf, st->staging_buf, st->staging_size))
            ret = -EFAULT;
    }

out:
    kfree(kentries);
    return ret;
}

static int lullaby_sg_write(struct lullaby_state *st, struct lullaby_sg_req __user *ureq)
{
    struct lullaby_sg_req req;
    struct lullaby_sg_kernel_entry *kentries;
    int i, ret = 0;

    if (copy_from_user(&req, ureq, sizeof(req)))
        return -EFAULT;

    if (req.entry_count > LULLABY_MAX_SG_ENTRIES || req.entry_count == 0)
        return -EINVAL;

    if (copy_from_user(st->staging_buf, (void __user *)req.buf, st->staging_size))
        return -EFAULT;

    kentries = kmalloc_array(req.entry_count, sizeof(*kentries), GFP_KERNEL);
    if (!kentries)
        return -ENOMEM;

    if (copy_from_user(kentries, (void __user *)req.entries,
                       req.entry_count * sizeof(*kentries))) {
        ret = -EFAULT;
        goto out;
    }

    for (i = 0; i < req.entry_count; i++) {
        struct lullaby_sg_kernel_entry *e = &kentries[i];
        const void *src = (const u8 *)st->staging_buf + e->offset;

        if (e->offset + e->len > st->staging_size) {
            ret = -EINVAL;
            break;
        }

        if (e->flags & 1) {
            if (!st->target_mm) {
                ret = -ENOTCONN;
                break;
            }
            ret = lullaby_gup_write(st->target_mm, e->addr, src, e->len);
        } else {
            if (copy_from_user(phys_to_virt((phys_addr_t)e->addr), src, e->len)) {
                ret = -EFAULT;
                break;
            }
            continue;
        }

        if (ret < 0)
            break;
        if (ret != (int)e->len) {
            ret = -EIO;
            break;
        }
    }

out:
    kfree(kentries);
    return ret;
}

/* ------------------------------------------------------------------ */
/* Ring buffer (mmap + flush ioctl) (4.14+)                           */
/* ------------------------------------------------------------------ */

static int lullaby_ring_setup(struct lullaby_state *st, struct lullaby_ring_req __user *ureq)
{
    struct lullaby_ring_req req;
    struct lullaby_adv_state *adv = (struct lullaby_adv_state *)st;
    size_t bytes;

    if (copy_from_user(&req, ureq, sizeof(req)))
        return -EFAULT;

    mutex_lock(&adv->ring_mutex);

    if (adv->ring.enabled) {
        mutex_unlock(&adv->ring_mutex);
        return -EBUSY;
    }

    if (req.ring_size == 0 || (req.ring_size & (req.ring_size - 1)) ||
        req.ring_size > LULLABY_MAX_RING_ENTRIES) {
        mutex_unlock(&adv->ring_mutex);
        return -EINVAL;
    }

    bytes = req.ring_size * sizeof(struct lullaby_ring_entry);
    adv->ring.entries = vmalloc(bytes);
    if (!adv->ring.entries) {
        mutex_unlock(&adv->ring_mutex);
        return -ENOMEM;
    }

    adv->ring.size = req.ring_size;
    adv->ring.mask = req.ring_size - 1;
    adv->ring.head = 0;
    adv->ring.tail = 0;
    spin_lock_init(&adv->ring.lock);
    init_waitqueue_head(&adv->ring.wq);
    adv->ring.enabled = true;

    mutex_unlock(&adv->ring_mutex);
    return 0;
}

static int lullaby_ring_flush(struct lullaby_state *st)
{
    struct lullaby_adv_state *adv = (struct lullaby_adv_state *)st;
    struct lullaby_ring *r = &adv->ring;
    unsigned long flags;
    int processed = 0;

    if (!r->enabled)
        return -ENOTCONN;

    spin_lock_irqsave(&r->lock, flags);

    while (!LULLABY_RING_EMPTY(r)) {
        struct lullaby_ring_entry *e = &r->entries[r->tail & r->mask];
        void *dst = (u8 *)st->staging_buf + e->offset;
        int ret;

        if (e->offset + e->len > st->staging_size) {
            e->status = -EINVAL;
        } else if (e->flags & 1) {
            if (!st->target_mm) {
                e->status = -ENOTCONN;
            } else {
                ret = lullaby_gup_read(st->target_mm, e->addr, dst, e->len);
                e->status = (ret == (int)e->len) ? 1 : ret ?: -EIO;
            }
        } else {
            if (copy_from_user(dst, phys_to_virt((phys_addr_t)e->addr), e->len))
                e->status = -EFAULT;
            else
                e->status = 1;
        }

        r->tail = lullaby_ring_next(r->tail, r->mask);
        processed++;
    }

    spin_unlock_irqrestore(&r->lock, flags);
    wake_up_all(&r->wq);
    return processed;
}

/* ------------------------------------------------------------------ */
/* mmap for ring buffer (4.14+)                                       */
/* ------------------------------------------------------------------ */

static vm_fault_t lullaby_mmap_fault(struct vm_fault *vmf)
{
    struct lullaby_state *st = vmf->vma->vm_file->private_data;
    struct lullaby_adv_state *adv = (struct lullaby_adv_state *)st;
    struct page *page;
    pgoff_t pgoff = vmf->pgoff;

    if (!adv->ring.enabled || !adv->ring.entries)
        return VM_FAULT_SIGBUS;

    if (pgoff >= adv->ring.size)
        return VM_FAULT_SIGBUS;

    page = vmalloc_to_page((char *)adv->ring.entries + pgoff * PAGE_SIZE);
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
    struct lullaby_adv_state *adv = (struct lullaby_adv_state *)st;

    if (!adv->ring.enabled)
        return -ENOTCONN;

    vma->vm_ops = &lullaby_vm_ops;
    vma->vm_flags |= VM_DONTEXPAND | VM_DONTDUMP;
    return 0;
}

/* ------------------------------------------------------------------ */
/* poll for ring completion (4.14+)                                   */
/* ------------------------------------------------------------------ */

static __poll_t lullaby_poll_adv(struct file *filp, struct poll_table_struct *wait)
{
    struct lullaby_state *st = filp->private_data;
    struct lullaby_adv_state *adv = (struct lullaby_adv_state *)st;
    struct lullaby_ring *r;

    if (!st)
        return EPOLLERR;

    r = &adv->ring;
    if (!r->enabled)
        return EPOLLERR;

    poll_wait(filp, &r->wq, wait);

    if (!LULLABY_RING_EMPTY(r))
        return EPOLLIN | EPOLLRDNORM;

    return 0;
}

#endif /* LINUX_VERSION_CODE >= KERNEL_VERSION(4, 14, 0) */

/* ------------------------------------------------------------------ */
/* file operations (common base)                                      */
/* ------------------------------------------------------------------ */

static ssize_t lullaby_read(struct file *f, char __user *buf, size_t n, loff_t *pa)
{
    if (copy_to_user(buf, phys_to_virt((phys_addr_t)*pa), n))
        return -EFAULT;
    *pa += n;
    return n;
}

static ssize_t lullaby_write(struct file *f, const char __user *buf, size_t n, loff_t *pa)
{
    if (copy_from_user(phys_to_virt((phys_addr_t)*pa), buf, n))
        return -EFAULT;
    *pa += n;
    return n;
}

static long lullaby_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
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
        struct pid *pid_struct;

        if (copy_from_user(&req, uarg, sizeof(req)))
            return -EFAULT;

        if (st->attached)
            return -EBUSY;

        rcu_read_lock();
        pid_struct = lullaby_find_vpid(req.pid);
        task = pid_struct ? pid_task(pid_struct, PIDTYPE_PID) : NULL;
        if (task)
            get_task_struct(task);
        rcu_read_unlock();

        if (!task) {
            if (pid_struct)
                put_pid(pid_struct);
            return -ESRCH;
        }

        mm = get_task_mm(task);
        put_task_struct(task);
        if (!mm) {
            if (pid_struct)
                put_pid(pid_struct);
            return -ESRCH;
        }

        st->target_mm = mm;
        st->target_pid_struct = pid_struct;
        st->attached = true;
        st->attach_pid = req.pid;
        break;
    }

    case LULLABY_IOC_DETACH: {
        if (st->target_mm) {
            mmput(st->target_mm);
            st->target_mm = NULL;
        }
        if (st->target_pid_struct) {
            put_pid(st->target_pid_struct);
            st->target_pid_struct = NULL;
        }
        st->attached = false;
        st->attach_pid = 0;
        break;
    }

    case LULLABY_IOC_READ_PHYS:
    case LULLABY_IOC_WRITE_PHYS: {
        struct lullaby_rw_req req;

        if (copy_from_user(&req, uarg, sizeof(req)))
            return -EFAULT;

        if (req.flags & 1) {  /* GUP virtual */
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 14, 0)
            return -ENOTTY;
#else
            if (!st->target_mm)
                return -ENOTCONN;
            if (cmd == LULLABY_IOC_READ_PHYS)
                ret = lullaby_gup_read(st->target_mm, req.addr,
                                       (void *)req.buf, req.len);
            else
                ret = lullaby_gup_write(st->target_mm, req.addr,
                                        (const void *)req.buf, req.len);
#endif
        } else {  /* physical */
            if (cmd == LULLABY_IOC_READ_PHYS) {
                if (copy_to_user((void __user *)req.buf,
                                 phys_to_virt((phys_addr_t)req.addr), req.len))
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

    case LULLABY_IOC_RING_SETUP:
        ret = lullaby_ring_setup(st, uarg);
        break;

    case LULLABY_IOC_RING_FLUSH:
        ret = lullaby_ring_flush(st);
        break;
#endif

    default:
        ret = -ENOTTY;
    }

    return ret;
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 14, 0)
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

/* ------------------------------------------------------------------ */
/* release (close)                                                    */
/* ------------------------------------------------------------------ */

static int lullaby_release(struct inode *inode, struct file *filp)
{
    struct lullaby_state *st = filp->private_data;

    if (st) {
        if (st->target_mm) {
            mmput(st->target_mm);
            st->target_mm = NULL;
        }
        if (st->target_pid_struct) {
            put_pid(st->target_pid_struct);
            st->target_pid_struct = NULL;
        }
        if (st->staging_buf) {
            vfree(st->staging_buf);
            st->staging_buf = NULL;
        }
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 14, 0)
        struct lullaby_adv_state *adv = (struct lullaby_adv_state *)st;
        if (adv->ring.entries) {
            vfree(adv->ring.entries);
            adv->ring.entries = NULL;
            adv->ring.enabled = false;
        }
#endif
        kfree(st);
        filp->private_data = NULL;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* open                                                               */
/* ------------------------------------------------------------------ */

static int lullaby_open(struct inode *inode, struct file *filp)
{
    struct lullaby_state *st;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 14, 0)
    st = kzalloc(sizeof(struct lullaby_adv_state), GFP_KERNEL);
#else
    st = kzalloc(sizeof(*st), GFP_KERNEL);
#endif
    if (!st)
        return -ENOMEM;

    st->staging_buf = vmalloc(LULLABY_STAGING_SIZE);
    if (!st->staging_buf) {
        kfree(st);
        return -ENOMEM;
    }
    st->staging_size = LULLABY_STAGING_SIZE;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 14, 0)
    struct lullaby_adv_state *adv = (struct lullaby_adv_state *)st;
    mutex_init(&adv->ring_mutex);
#endif

    filp->private_data = st;
    return 0;
}

/* full fops with all callbacks */
static const struct file_operations lullaby_fops_full = {
    .owner = THIS_MODULE,
    .read  = lullaby_read,
    .write = lullaby_write,
    .llseek = default_llseek,
    .unlocked_ioctl = lullaby_ioctl,
    .mmap = lullaby_mmap,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 14, 0)
    .poll = lullaby_poll_adv,
#endif
    .open = lullaby_open,
    .release = lullaby_release,
};

int lullaby_init(void);
void lullaby_exit(void);

int lullaby_init(void) { return 0; }
void lullaby_exit(void) { }

/* ------------------------------------------------------------------ */
/* standalone loader (same scheme as the monolithic loader, 1 driver) */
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

    ret = lullaby_init();
    if (ret)
        return ret;

    ret = alloc_chrdev_region(&lullaby_devno, 0, LULLABY_NDEV, LULLABY_CLASS_NAME);
    if (ret)
        goto err_lullaby;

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

    cdev_init(&lullaby_cdev, &lullaby_fops_full);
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

    pr_info(LULLABY_NAME ": -> /dev/" LULLABY_DEVICE_FMT, dev_base);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 14, 0)
    pr_cont(" (GUP, SG, ring)");
#endif
    pr_cont("\n");
    return 0;

err_cdev:
    cdev_del(&lullaby_cdev);
err_class:
    class_destroy(lullaby_class);
    lullaby_class = NULL;
err_region:
    unregister_chrdev_region(lullaby_devno, LULLABY_NDEV);
err_lullaby:
    lullaby_exit();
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
    lullaby_exit();

    pr_info(LULLABY_NAME ": unloaded\n");
}

module_init(lullaby_module_init);
module_exit(lullaby_module_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Lullaby standalone: GUP, scatter-gather, ring buffer, physical R/W");
MODULE_INFO(intree, "N");
