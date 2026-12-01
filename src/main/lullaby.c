/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Lullaby — physical + virtual process-memory R/W.
 *
 * Supports Linux 3.18 through 6.12.
 *
 * Physical path:
 *   - Page-walked via pfn_valid() + kmap_atomic/local_page.
 *   - No phys_to_virt(), so vendor DRAM remaps do not cause oopses.
 *
 * Virtual path:
 *   - Linux >= 4.6: get_user_pages_remote() with full signature
 *     shimming for 4.6, 4.9, 4.10, 5.9, and 6.5 API changes.
 *   - Linux <  4.6: manual page-table walk (pgd->pud->pmd->pte).
 *     This avoids the non-existent GUP API and the unsafe mm switch.
 *   - Both paths use kmap_atomic/kmap_local_page for physical access.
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
#include <asm/pgtable.h>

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

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 8, 0)
#define lullaby_mm_read_lock(mm)    mmap_read_lock(mm)
#define lullaby_mm_read_unlock(mm)  mmap_read_unlock(mm)
#else
#define lullaby_mm_read_lock(mm)    down_read(&(mm)->mmap_sem)
#define lullaby_mm_read_unlock(mm)  up_read(&(mm)->mmap_sem)
#endif

/* Leaf checks vary by kernel version and arch. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 19, 0)
#define lullaby_pud_leaf(pud)  (pud_leaf(pud))
#define lullaby_pmd_leaf(pmd)  (pmd_leaf(pmd))
#elif defined(CONFIG_ARM64)
#define lullaby_pud_leaf(pud)  (pud_sect(pud))
#define lullaby_pmd_leaf(pmd)  (pmd_sect(pmd))
#else
#define lullaby_pud_leaf(pud)  (0)
#define lullaby_pmd_leaf(pmd)  (0)
#endif

/* ── Safety helpers ────────────────────────────────────────────── */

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
    if (kend <= kstart) return false;
    return (addr + size > kstart) && (addr < kend);
}

static inline bool lullaby_page_unsafe(struct page *page)
{
    if (!page) return true;
    if (PageReserved(page)) return true;
    if (PageSlab(page))     return true;
    return false;
}

/* ================================================================== */
/* Physical memory access (safe, no phys_to_virt)                      */
/* ================================================================== */

static int lullaby_phys_xfer(u64 phys_addr, u64 user_buf_addr, u64 size, bool write)
{
    phys_addr_t addr      = (phys_addr_t)phys_addr;
    u8 __user  *user_buf  = (u8 __user *)(uintptr_t)user_buf_addr;
    size_t      remaining = (size_t)size;
    size_t      done = 0;
    u8         *kbuf = NULL;
    int         ret = 0;

    if (!remaining || remaining > LULLABY_MAX_XFER) return -EINVAL;
    if (addr + remaining < addr) return -EINVAL;
    if (addr < PAGE_SIZE) return -EACCES;
    if (lullaby_phys_overlaps_kernel(addr, remaining)) return -EACCES;
    if (!lullaby_access_ok_rw(user_buf, remaining)) return -EFAULT;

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

        if (chunk > PAGE_SIZE - offset) chunk = PAGE_SIZE - offset;
        if (!pfn_valid(pfn)) { ret = -EACCES; break; }
        page = pfn_to_page(pfn);
        if (lullaby_page_unsafe(page)) { ret = -EACCES; break; }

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
    if (copy_from_user(&req, ureq, sizeof(req))) return -EFAULT;
    return lullaby_phys_xfer(req.phys_addr, req.user_buf, req.size, false);
}

static int lullaby_phys_write(struct lullaby_phys_req __user *ureq)
{
    struct lullaby_phys_req req;
    if (copy_from_user(&req, ureq, sizeof(req))) return -EFAULT;
    return lullaby_phys_xfer(req.phys_addr, req.user_buf, req.size, true);
}

/* ================================================================== */
/* Virtual memory access                                               */
/* ================================================================== */

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 6, 0)

/* ── GUP path (4.6+) ───────────────────────────────────────────── */

#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 18, 0)
typedef unsigned int gup_flags_t;
#endif

static inline long
lullaby_gup_remote(struct task_struct *tsk, struct mm_struct *mm,
                   unsigned long addr, gup_flags_t gflags,
                   struct page **page, int write)
{
#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 9, 0)
    /* v4.6–v4.8: write/force bools, no gup_flags, no locked */
    return get_user_pages_remote(tsk, mm, addr, 1,
                                 write ? 1 : 0, 1,
                                 page, NULL);
#elif LINUX_VERSION_CODE < KERNEL_VERSION(5, 9, 0)
    /* v4.9–v5.8: gup_flags, locked out-param, vmas, tsk */
    return get_user_pages_remote(tsk, mm, addr, 1, gflags,
                                 page, NULL, NULL);
#elif LINUX_VERSION_CODE < KERNEL_VERSION(6, 5, 0)
    /* v5.9–v6.4: tsk removed, vmas and locked still present */
    return get_user_pages_remote(mm, addr, 1, gflags,
                                 page, NULL, NULL);
#else
    /* v6.5+: tsk and vmas removed, locked present */
    return get_user_pages_remote(mm, addr, 1, gflags,
                                 page, NULL);
#endif
}

static int xfer_process_memory_gup(pid_t pid, unsigned long remote_addr,
                                    void __user *user_buf, size_t size, bool write)
{
    struct task_struct *task;
    struct mm_struct   *mm;
    unsigned long       offset, done = 0;
    int                 ret = 0;
    u8                 *kbuf;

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
    if (!task) { rcu_read_unlock(); ret = -ESRCH; goto out_free; }
    get_task_struct(task);
    rcu_read_unlock();

    mm = get_task_mm(task);
    if (!mm) { ret = -EINVAL; goto out_task; }
    if (mm == &init_mm) {
        mmput(mm);
        ret = -EACCES;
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
        if (npages <= 0) { ret = -EFAULT; break; }

        if (lullaby_page_unsafe(page)) {
            if (page) put_page(page);
            ret = -EACCES;
            break;
        }

        offset = cur_addr & (PAGE_SIZE - 1);
        chunk  = size - done;
        if (chunk > PAGE_SIZE - offset) chunk = PAGE_SIZE - offset;

        maddr = lullaby_kmap(page);
        if (write)
            memcpy((u8 *)maddr + offset, kbuf + done, chunk);
        else
            memcpy(kbuf + done, (u8 *)maddr + offset, chunk);
        lullaby_kunmap(maddr);

        if (write) set_page_dirty_lock(page);
        put_page(page);
        done += chunk;
    }
    mmput(mm);

    if (!write && ret == 0) {
        if (copy_to_user(user_buf, kbuf, done)) ret = -EFAULT;
    }

out_task:
    put_task_struct(task);
out_free:
    vfree(kbuf);
    return ret;
}

#else /* LINUX_VERSION_CODE < 4.6.0 */

/* ── Page-table walk path (3.x – 4.5) ──────────────────────────── */

static int lullaby_walk_va(struct mm_struct *mm, unsigned long va,
                           unsigned long *pa_out)
{
    pgd_t *pgd;
    pud_t *pud;
    pmd_t *pmd;
    pte_t *pte;

    if (!mm || !mm->pgd) return -EINVAL;

    pgd = pgd_offset(mm, va);
    if (pgd_none(*pgd) || !pgd_present(*pgd)) return -EFAULT;

    pud = pud_offset(pgd, va);
    if (pud_none(*pud) || !pud_present(*pud)) return -EFAULT;
    if (lullaby_pud_leaf(*pud)) {
        *pa_out = (pud_pfn(*pud) << PAGE_SHIFT) | (va & ~PUD_MASK);
        return 0;
    }

    pmd = pmd_offset(pud, va);
    if (pmd_none(*pmd) || !pmd_present(*pmd)) return -EFAULT;
    if (lullaby_pmd_leaf(*pmd)) {
        *pa_out = (pmd_pfn(*pmd) << PAGE_SHIFT) | (va & ~PMD_MASK);
        return 0;
    }

    pte = pte_offset_map(pmd, va);
    if (!pte) return -EFAULT;
    if (pte_none(*pte) || !pte_present(*pte)) {
        pte_unmap(pte);
        return -EFAULT;
    }

    *pa_out = (pte_pfn(*pte) << PAGE_SHIFT) | (va & ~PAGE_MASK);
    pte_unmap(pte);
    return 0;
}

static int xfer_process_memory_ptwalk(pid_t pid, unsigned long remote_addr,
                                       void __user *user_buf, size_t size, bool write)
{
    struct task_struct *task;
    struct mm_struct   *mm;
    unsigned long       done = 0;
    int                 ret = 0;
    u8                 *kbuf;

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
    if (!task) { rcu_read_unlock(); ret = -ESRCH; goto out_free; }
    get_task_struct(task);
    rcu_read_unlock();

    mm = get_task_mm(task);
    if (!mm) { ret = -EINVAL; goto out_task; }
    if (mm == &init_mm) {
        mmput(mm);
        ret = -EACCES;
        goto out_task;
    }

    lullaby_mm_read_lock(mm);

    while (done < size) {
        unsigned long va      = remote_addr + done;
        unsigned long pa      = 0;
        unsigned long page_off;
        size_t        chunk   = size - done;
        struct page  *page;
        void         *maddr;

        ret = lullaby_walk_va(mm, va, &pa);
        if (ret) break;

        page_off = pa & (PAGE_SIZE - 1);
        if (chunk > PAGE_SIZE - page_off) chunk = PAGE_SIZE - page_off;

        page = pfn_to_page(pa >> PAGE_SHIFT);
        if (lullaby_page_unsafe(page)) { ret = -EACCES; break; }

        maddr = lullaby_kmap(page);
        if (write) memcpy((u8 *)maddr + page_off, kbuf + done, chunk);
        else       memcpy(kbuf + done, (u8 *)maddr + page_off, chunk);
        lullaby_kunmap(maddr);

        if (write) set_page_dirty_lock(page);
        done += chunk;
    }

    lullaby_mm_read_unlock(mm);
    mmput(mm);

    if (!write && ret == 0) {
        if (copy_to_user(user_buf, kbuf, done)) ret = -EFAULT;
    }

out_task:
    put_task_struct(task);
out_free:
    vfree(kbuf);
    return ret;
}

#endif /* LINUX_VERSION_CODE >= 4.6.0 */

/* ── Unified virtual xfer ───────────────────────────────────────── */

static int xfer_process_memory(pid_t pid, unsigned long remote_addr,
                                void __user *user_buf, size_t size, bool write)
{
    if (pid <= 1) return -EINVAL;
    if (!size || size > LULLABY_MAX_VIRT_XFER) return -EINVAL;
    if (remote_addr + size < remote_addr) return -EINVAL;
    if (!lullaby_access_ok_rw(user_buf, size)) return -EFAULT;
    if (!lullaby_access_ok_rw((void __user *)remote_addr, size)) return -EACCES;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 6, 0)
    return xfer_process_memory_gup(pid, remote_addr, user_buf, size, write);
#else
    return xfer_process_memory_ptwalk(pid, remote_addr, user_buf, size, write);
#endif
}

static int lullaby_virt_read(struct lullaby_virt_req __user *ureq)
{
    struct lullaby_virt_req req;
    int ret;
    if (copy_from_user(&req, ureq, sizeof(req))) return -EFAULT;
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
    if (copy_from_user(&req, ureq, sizeof(req))) return -EFAULT;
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
    if (!capable(CAP_SYS_ADMIN)) return -EPERM;
    return 0;
}

static long lullaby_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
    switch (cmd) {
    case LULLABY_IOC_PING:        return 0;
    case LULLABY_IOC_PHYS_READ:   return lullaby_phys_read((struct lullaby_phys_req __user *)arg);
    case LULLABY_IOC_PHYS_WRITE:  return lullaby_phys_write((struct lullaby_phys_req __user *)arg);
    case LULLABY_IOC_VIRT_READ:   return lullaby_virt_read((struct lullaby_virt_req __user *)arg);
    case LULLABY_IOC_VIRT_WRITE:  return lullaby_virt_write((struct lullaby_virt_req __user *)arg);
    default:                      return -ENOTTY;
    }
}

static ssize_t lullaby_read(struct file *f, char __user *buf, size_t n, loff_t *pa)
{
    if (!n || n > LULLABY_MAX_XFER) return -EINVAL;
    return lullaby_phys_xfer((u64)*pa, (u64)(uintptr_t)buf, (u64)n, false);
}

static ssize_t lullaby_write(struct file *f, const char __user *buf, size_t n, loff_t *pa)
{
    if (!n || n > LULLABY_MAX_XFER) return -EINVAL;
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

int lullaby_init(void)  { pr_debug("lullaby: loaded\n"); return 0; }
void lullaby_exit(void) { pr_debug("lullaby: unloaded\n"); }