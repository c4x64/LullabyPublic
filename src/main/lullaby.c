/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Lullaby — physical memory R/W + virtual process-memory R/W component.
 * MinSDK: 5.10 (GKI 5.10+, Android GKI-compliant)
 *
 * Not a standalone .ko. Built as a translation unit inside master.ko.
 * master.ko calls lullaby_init() during module_init() and registers the
 * char device.  Userspace communicates via /dev/lullaby using ioctl().
 *
 * Two backends:
 *   PHYSICAL  — direct-mapped DRAM access via phys_to_virt().
 *   VIRTUAL   — cross-process VA access via get_user_pages_remote() +
 *               kmap_local_page(). No /proc/<pid>/mem.
 *
 * ioctl codes are defined in LullabyUserspace.h (shared with the daemon).
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/uaccess.h>
#include <linux/io.h>
#include <linux/mm.h>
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

/* Keep in sync with LullabyUserspace.h */
#define LULLABY_MAGIC       'L'
#define LULLABY_DEV_NAME    "lullaby"

/* ioctl structures — identical layout to userspace header */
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

/* Cap per-request size to keep vmalloc sane on mobile RAM */
#define LULLABY_MAX_XFER       (PAGE_SIZE * 64)
#define LULLABY_MAX_VIRT_XFER  (PAGE_SIZE * 256)

/* Serialize xfer calls; GUP is not reentrant-safe per-call here */
static DEFINE_MUTEX(lullaby_xfer_lock);

/* ------------------------------------------------------------------ */
/* Physical memory helpers                                              */
/*                                                                      */
/* phys_to_virt() only guarantees validity inside the linear map. We   */
/* add a lightweight sanity guard: reject 0 and non-canonical sizes,   */
/* and use copy_to/from_user, which honours hardened_usercopy.         */
/* ------------------------------------------------------------------ */

static int lullaby_phys_read(struct lullaby_phys_req __user *ureq)
{
    struct lullaby_phys_req req;
    void *virt;

    if (copy_from_user(&req, ureq, sizeof(req)))
        return -EFAULT;
    if (!req.size || req.size > LULLABY_MAX_XFER)
        return -EINVAL;
    if (!req.phys_addr)
        return -EINVAL;

    virt = phys_to_virt((phys_addr_t)req.phys_addr);
    if (!virt)
        return -EINVAL;

    if (copy_to_user((void __user *)(uintptr_t)req.user_buf, virt, req.size))
        return -EFAULT;
    return 0;
}

static int lullaby_phys_write(struct lullaby_phys_req __user *ureq)
{
    struct lullaby_phys_req req;
    void *virt;
    u8 *kbuf;
    int ret = 0;

    if (copy_from_user(&req, ureq, sizeof(req)))
        return -EFAULT;
    if (!req.size || req.size > LULLABY_MAX_XFER)
        return -EINVAL;
    if (!req.phys_addr)
        return -EINVAL;

    kbuf = vmalloc(req.size);
    if (!kbuf)
        return -ENOMEM;

    if (copy_from_user(kbuf, (void __user *)(uintptr_t)req.user_buf, req.size)) {
        ret = -EFAULT;
        goto out;
    }

    virt = phys_to_virt((phys_addr_t)req.phys_addr);
    if (!virt) {
        ret = -EINVAL;
        goto out;
    }

    memcpy(virt, kbuf, req.size);

out:
    vfree(kbuf);
    return ret;
}

/* ------------------------------------------------------------------ */
/* Virtual memory helpers (cross-process, GKI-safe)                    */
/*                                                                      */
/* GUP API: 5.9+ dropped the `task` arg. GKI 5.10 uses the new form.   */
/* kmap_atomic was removed for arm64 in favor of kmap_local_page.      */
/* FOLL_FORCE is required to write into COW-mapped pages.              */
/* ------------------------------------------------------------------ */

static int xfer_process_memory(pid_t pid, unsigned long remote_addr,
                                void __user *user_buf, size_t size, bool write)
{
    struct task_struct *task;
    struct mm_struct   *mm;
    unsigned long       offset, done = 0;
    int                 ret = 0;
    u8                 *kbuf;

    if (!size || size > LULLABY_MAX_VIRT_XFER)
        return -EINVAL;

    kbuf = vmalloc(size);
    if (!kbuf)
        return -ENOMEM;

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

    while (done < size) {
        struct page *page = NULL;
        unsigned long cur_addr = remote_addr + done;
        size_t chunk;
        void *maddr;
        int npages;
        gup_flags_t gflags = (write ? (FOLL_WRITE | FOLL_FORCE) : FOLL_FORCE);

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 9, 0)
        npages = get_user_pages_remote(mm, cur_addr, 1, gflags,
                                       &page, NULL, NULL);
#else
        npages = get_user_pages_remote(task, mm, cur_addr, 1, gflags,
                                       &page, NULL, NULL);
#endif
        if (npages <= 0) {
            ret = -EFAULT;
            break;
        }

        offset = cur_addr & (PAGE_SIZE - 1);
        chunk  = min(size - done, (size_t)(PAGE_SIZE - offset));

        maddr = kmap_local_page(page);
        if (write)
            memcpy(maddr + offset, kbuf + done, chunk);
        else
            memcpy(kbuf + done, maddr + offset, chunk);
        kunmap_local(maddr);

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

/* ------------------------------------------------------------------ */
/* File operations                                                      */
/* ------------------------------------------------------------------ */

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

/* Legacy read/write retained for compat — physical address via f_pos */
static ssize_t lullaby_read(struct file *f, char __user *buf, size_t n, loff_t *pa)
{
    void *virt;
    if (!n || n > LULLABY_MAX_XFER)
        return -EINVAL;
    virt = phys_to_virt((phys_addr_t)*pa);
    if (!virt)
        return -EINVAL;
    if (copy_to_user(buf, virt, n))
        return -EFAULT;
    *pa += n;
    return n;
}

static ssize_t lullaby_write(struct file *f, const char __user *buf, size_t n, loff_t *pa)
{
    u8 *kbuf;
    void *virt;
    if (!n || n > LULLABY_MAX_XFER)
        return -EINVAL;

    kbuf = vmalloc(n);
    if (!kbuf)
        return -ENOMEM;
    if (copy_from_user(kbuf, buf, n)) {
        vfree(kbuf);
        return -EFAULT;
    }
    virt = phys_to_virt((phys_addr_t)*pa);
    if (!virt) {
        vfree(kbuf);
        return -EINVAL;
    }
    memcpy(virt, kbuf, n);
    vfree(kbuf);
    *pa += n;
    return n;
}

const struct file_operations lullaby_fops = {
    .owner          = THIS_MODULE,
    .read           = lullaby_read,
    .write          = lullaby_write,
    .unlocked_ioctl = lullaby_ioctl,
#ifdef CONFIG_COMPAT
    .compat_ioctl   = lullaby_ioctl,
#endif
    .llseek         = default_llseek,
};

/* ------------------------------------------------------------------ */
/* Lifecycle (called by master.ko)                                      */
/* ------------------------------------------------------------------ */

int lullaby_init(void)
{
    pr_debug("lullaby: component loaded\n");
    return 0;
}

void lullaby_exit(void)
{
    pr_debug("lullaby: component unloaded\n");
}