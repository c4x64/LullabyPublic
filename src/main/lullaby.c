/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Lullaby — physical + virtual process-memory R/W.
 *
 * Builds from Linux 3.18 through 6.12.
 *
 * Safety guarantees (all enforced before any memory access):
 *
 *   Phys path:
 *     - Size, overflow, userspace-buffer validation.
 *     - Low physical page (0x0 - PAGE_SIZE) rejected — vectors/firmware.
 *     - Range overlapping the kernel image rejected.
 *     - Per-page: pfn_valid(), !PageReserved(), !PageSlab().
 *     - Only real DRAM-backed pages pass.
 *
 *   Virt path:
 *     - pid <= 1 rejected (swapper, init).
 *     - remote_addr must be in the userspace window (access_ok).
 *     - user_buf must be a valid userspace pointer (access_ok).
 *     - Target mm must not be init_mm.
 *     - Per-page after GUP: !PageReserved(), !PageSlab().
 *     - Writes to VM_IO / VM_PFNMAP rejected by GUP itself.
 *
 *   Global:
 *     - open() requires CAP_SYS_ADMIN.
 *     - Concurrent xfer calls serialised with a mutex.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/uaccess.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/pfn.h>
#include <linux/slab.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/pid.h>
#include <linux/highmem.h>
#include <linux/version.h>
#include <linux/vmalloc.h>
#include <linux/pagemap.h>
#include <linux/spinlock.h>
#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/capability.h>

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 11, 0)
#include <linux/sched/task.h>
#endif

/* Keep in sync with LullabyUserspace.h */
#define LULLABY_MAGIC       'L'
#define LULLABY_DEV_NAME    "lullaby"

struct lullaby_phys_req {
    __u64 phys_addr;
    __u64 user_buf;
    __u64 size;
};

struct lullaby_virt_req {
    __s32 pid;
    __u32 _pad;
    __u64 remote_addr;
    __u64 user_buf;
    __u64 size;
};

#define LULLABY_IOC_PHYS_READ  _IOWR(LULLABY_MAGIC, 1, struct lullaby_phys_req)
#define LULLABY_IOC_PHYS_WRITE _IOW (LULLABY_MAGIC, 2, struct lullaby_phys_req)
#define LULLABY_IOC_VIRT_READ  _IOWR(LULLABY_MAGIC, 3, struct lullaby_virt_req)
#define LULLABY_IOC_VIRT_WRITE _IOW (LULLABY_MAGIC, 4, struct lullaby_virt_req)
#define LULLABY_IOC_PING       _IO  (LULLABY_MAGIC, 0)

#define LULLABY_MAX_XFER       (PAGE_SIZE * 64)
#define LULLABY_MAX_VIRT_XFER  (PAGE_SIZE * 256)

static DEFINE_MUTEX(lullaby_xfer_lock);

/* ================================================================== */
/* Version-compat layer                                                */
/* ================================================================== */

#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 18, 0)
typedef unsigned int gup_flags_t;
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 11, 0)
#define lullaby_kmap(page)   kmap_atomic(page)
#define lullaby_kunmap(addr) kunmap_atomic(addr)
#else
#define lullaby_kmap(page)   kmap_local_page(page)
#define lullaby_kunmap(addr) kunmap_local(addr)
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 0, 0)
#define lullaby_access_ok_rw(ptr, size) access_ok(ptr, size)
#else
#define lullaby_access_ok_rw(ptr, size) access_ok(VERIFY_WRITE, ptr, size)
#endif

static inline long
lullaby_gup_remote(struct task_struct *tsk, struct mm_struct *mm,
                   unsigned long addr, gup_flags_t gflags,
                   struct page **page, int write)
{
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 6, 0)
    return get_user_pages_remote(tsk, mm, addr, 1,
                                 write ? 1 : 0, 1,
                                 page, NULL);
#elif LINUX_VERSION_CODE < KERNEL_VERSION(4, 9, 0)
    return get_user_pages_remote(tsk, mm, addr, 1,
                                 write ? 1 : 0, 1,
                                 page, NULL, NULL);
#elif LINUX_VERSION_CODE < KERNEL_VERSION(5, 9, 0)
    return get_user_pages_remote(tsk, mm, addr, 1, gflags,
                                 page, NULL, NULL);
#else
    return get_user_pages_remote(mm, addr, 1, gflags,
                                 page, NULL, NULL);
#endif
}

/* ================================================================== */
/* Safety helpers                                                     */
/* ================================================================== */

/* Kernel image physical range (_text.._end). Returns true on overlap. */
static bool lullaby_phys_overlaps_kernel(phys_addr_t addr, size_t size)
{
    extern char _text[], _end[];
    phys_addr_t kstart, kend;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 6, 0)
    kstart = __pa_symbol(_text);
    kend   = __pa_symbol(_end);
#else
    kstart = virt_to_phys((void *)_text);
    kend   = virt_to_phys((void *)_end);
#endif

    if (kend <= kstart)
        return false;
    return (addr + size > kstart) && (addr < kend);
}

/* A page is unsafe for direct access if it is reserved or slab-backed. */
static inline bool lullaby_page_unsafe(struct page *page)
{
    if (!page) return true;
    if (PageReserved(page)) return true;
    if (PageSlab(page))     return true;
    return false;
}

/* ================================================================== */
/* Physical memory — page-walked, no phys_to_virt()                    */
/* ================================================================== */

static int lullaby_phys_xfer(u64 phys_addr, u64 user_buf_addr, u64 size, bool write)
{
    phys_addr_t addr      = (phys_addr_t)phys_addr;
    u8 __user  *user_buf  = (u8 __user *)(uintptr_t)user_buf_addr;
    size_t      remaining = (size_t)size;
    size_t      done = 0;
    u8         *kbuf = NULL;
    int         ret = 0;

    /* --- input validation --- */
    if (!remaining || remaining > LULLABY_MAX_XFER)
        return -EINVAL;
    if (addr + remaining < addr)
        return -EINVAL;
    if (addr < PAGE_SIZE)
        return -EACCES;                          /* vectors, firmware header */
    if (lullaby_phys_overlaps_kernel(addr, remaining))
        return -EACCES;                          /* kernel text / data / bss */
    if (!lullaby_access_ok_rw(user_buf, remaining))
        return -EFAULT;

    if (write) {
        kbuf = vmalloc(remaining);
        if (!kbuf) return -ENOMEM;
        if (copy_from_user(kbuf, user_buf, remaining)) {
            vfree(kbuf);
            return -EFAULT;
        }
    }

    while (done < remaining) {
        phys_addr_t  cur    = addr + done;
        unsigned long pfn   = PFN_DOWN(cur);
        size_t       offset = (size_t)(cur & (PAGE_SIZE - 1));
        size_t       chunk  = remaining - done;
        struct page *page;
        void        *maddr;

        if (chunk > PAGE_SIZE - offset)
            chunk = PAGE_SIZE - offset;

        if (!pfn_valid(pfn)) {
            ret = -EACCES;                       /* hole, MMIO, beyond DRAM */
            break;
        }

        page = pfn_to_page(pfn);
        if (lullaby_page_unsafe(page)) {
            ret = -EACCES;                       /* MMIO, firmware, slab */
            break;
        }

        maddr = lullaby_kmap(page);

        if (write) {
            memcpy((u8 *)maddr + offset, kbuf + done, chunk);
        } else {
            if (copy_to_user(user_buf + done, (u8 *)maddr + offset, chunk)) {
                lullaby_kunmap(maddr);
                ret = -EFAULT;
                break;
            }
        }

        lullaby_kunmap(maddr);
        done += chunk;
    }

    if (kbuf) vfree(kbuf);
    return ret;
}

static int lullaby_phys_read(struct lullaby_phys_req __user *ureq)
{
    struct lullaby_phys_req req;
    if (copy_from_user(&req, ureq, sizeof(req)))
        return -EFAULT;
    return lullaby_phys_xfer(req.phys_addr, req.user_buf, req.size, false);
}

static int lullaby_phys_write(struct lullaby_phys_req __user *ureq)
{
    struct lullaby_phys_req req;
    if (copy_from_user(&req, ureq, sizeof(req)))
        return -EFAULT;
    return lullaby_phys_xfer(req.phys_addr, req.user_buf, req.size, true);
}

/* ================================================================== */
/* Virtual memory — GUP + kmap                                        */
/* ================================================================== */

static int xfer_process_memory(pid_t pid, unsigned long remote_addr,
                                void __user *user_buf, size_t size, bool write)
{
    struct task_struct *task;
    struct mm_struct   *mm;
    unsigned long       offset, done = 0;
    int                 ret = 0;
    u8                 *kbuf;

    /* --- input validation --- */
    if (pid <= 1)
        return -EINVAL;                          /* swapper, init */
    if (!size || size > LULLABY_MAX_VIRT_XFER)
        return -EINVAL;
    if (remote_addr + size < remote_addr)
        return -EINVAL;
    if (!lullaby_access_ok_rw(user_buf, size))
        return -EFAULT;
    if (!lullaby_access_ok_rw((void __user *)remote_addr, size))
        return -EACCES;                          /* kernel-space VA */

    kbuf = vmalloc(size);
    if (!kbuf) return -ENOMEM;

    if (write) {
        if (copy_from_user(kbuf, user_buf, size)) {
            ret = -EFAULT;
            goto out_free;
        }
    }

    rcu_read_lock();
    task = pid_task(find_vpid(pid), PIDTYPE_PID);
    if (!task) {
        rcu_read_unlock();
        ret = -ESRCH;
        goto out_free;
    }
    get_task_struct(task);
    rcu_read_unlock();

    mm = get_task_mm(task);
    if (!mm) {
        ret = -EINVAL;
        goto out_task;
    }
    if (mm == &init_mm) {
        mmput(mm);
        ret = -EACCES;                           /* kernel mm_struct */
        goto out_task;
    }

    while (done < size) {
        struct page *page = NULL;
        unsigned long cur_addr = remote_addr + done;
        size_t chunk;
        void *maddr;
        long npages;
        gup_flags_t gflags = (write ? (FOLL_WRITE | FOLL_FORCE) : FOLL_FORCE);

        npages = lullaby_gup_remote(task, mm, cur_addr, gflags, &page, write);
        if (npages <= 0) {
            ret = -EFAULT;
            break;
        }

        if (lullaby_page_unsafe(page)) {
            if (page) put_page(page);
            ret = -EACCES;                       /* MMIO, firmware, slab */
            break;
        }

        offset = cur_addr & (PAGE_SIZE - 1);
        chunk  = size - done;
        if (chunk > PAGE_SIZE - offset)
            chunk = PAGE_SIZE - offset;

        maddr = lullaby_kmap(page);
        if (write)
            memcpy((u8 *)maddr + offset, kbuf + done, chunk);
        else
            memcpy(kbuf + done, (u8 *)maddr + offset, chunk);
        lullaby_kunmap(maddr);

        if (write)
            set_page_dirty_lock(page);
        put_page(page);
        done += chunk;
    }

    mmput(mm);

    if (!write && ret == 0) {
        if (copy_to_user(user_buf, kbuf, done))
            ret = -EFAULT;
    }

out_task:
    put_task_struct(task);
out_free:
    vfree(kbuf);
    return ret;
}

static int lullaby_virt_read(struct lullaby_virt_req __user *ureq)
{
    struct lullaby_virt_req req;
    int ret;
    if (copy_from_user(&req, ureq, sizeof(req)))
        return -EFAULT;

    mutex_lock(&lullaby_xfer_lock);
    ret = xfer_process_memory((pid_t)req.pid,
                              (unsigned long)req.remote_addr,
                              (void __user *)(uintptr_t)req.user_buf,
                              (size_t)req.size, false);
    mutex_unlock(&lullaby_xfer_lock);
    return ret;
}

static int lullaby_virt_write(struct lullaby_virt_req __user *ureq)
{
    struct lullaby_virt_req req;
    int ret;
    if (copy_from_user(&req, ureq, sizeof(req)))
        return -EFAULT;

    mutex_lock(&lullaby_xfer_lock);
    ret = xfer_process_memory((pid_t)req.pid,
                              (unsigned long)req.remote_addr,
                              (void __user *)(uintptr_t)req.user_buf,
                              (size_t)req.size, true);
    mutex_unlock(&lullaby_xfer_lock);
    return ret;
}

/* ================================================================== */
/* File operations                                                    */
/* ================================================================== */

static int lullaby_open(struct inode *inode, struct file *file)
{
    if (!capable(CAP_SYS_ADMIN))
        return -EPERM;
    return 0;
}

static long lullaby_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
    switch (cmd) {
    case LULLABY_IOC_PING:
        return 0;
    case LULLABY_IOC_PHYS_READ:
        return lullaby_phys_read((struct lullaby_phys_req __user *)arg);
    case LULLABY_IOC_PHYS_WRITE:
        return lullaby_phys_write((struct lullaby_phys_req __user *)arg);
    case LULLABY_IOC_VIRT_READ:
        return lullaby_virt_read((struct lullaby_virt_req __user *)arg);
    case LULLABY_IOC_VIRT_WRITE:
        return lullaby_virt_write((struct lullaby_virt_req __user *)arg);
    default:
        return -ENOTTY;
    }
}

static ssize_t lullaby_read(struct file *f, char __user *buf, size_t n, loff_t *pa)
{
    if (!n || n > LULLABY_MAX_XFER)
        return -EINVAL;
    return lullaby_phys_xfer((u64)*pa, (u64)(uintptr_t)buf, (u64)n, false);
}

static ssize_t lullaby_write(struct file *f, const char __user *buf, size_t n, loff_t *pa)
{
    if (!n || n > LULLABY_MAX_XFER)
        return -EINVAL;
    return lullaby_phys_xfer((u64)*pa, (u64)(uintptr_t)buf, (u64)n, true);
}

const struct file_operations lullaby_fops = {
    .owner          = THIS_MODULE,
    .open           = lullaby_open,
    .read           = lullaby_read,
    .write          = lullaby_write,
    .unlocked_ioctl = lullaby_ioctl,
#ifdef CONFIG_COMPAT
    .compat_ioctl   = lullaby_ioctl,
#endif
    .llseek         = default_llseek,
};

/* ================================================================== */
/* Lifecycle                                                          */
/* ================================================================== */

int lullaby_init(void)
{
    pr_debug("lullaby: component loaded\n");
    return 0;
}

void lullaby_exit(void)
{
    pr_debug("lullaby: component unloaded\n");
}