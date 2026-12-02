/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Lullaby — minimal phys + virt R/W, Linux 3.x to 6.x.
 *
 * Virtual path: manual page-table walk (pgd->pud->pmd->pte).
 *   No get_user_pages_remote(), so no signature hell.
 * Physical path: pfn_valid() + kmap_atomic/kmap_local_page.
 *   No phys_to_virt(), so no vendor DRAM remap oopses.
 *
 * Cap: PAGE_SIZE * 256 per call. open() requires CAP_SYS_ADMIN.
 */

#include <linux/module.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/uaccess.h>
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
#include <linux/mutex.h>
#include <linux/capability.h>
#include <asm/pgtable.h>

#define LULLABY_MAGIC       'L'
#define LULLABY_DEV_NAME    "lullaby"

struct lullaby_phys_req { __u64 phys_addr; __u64 user_buf; __u64 size; };
struct lullaby_virt_req { __s32 pid; __u32 _pad; __u64 remote_addr; __u64 user_buf; __u64 size; };

#define LULLABY_IOC_PHYS_READ  _IOWR(LULLABY_MAGIC, 1, struct lullaby_phys_req)
#define LULLABY_IOC_PHYS_WRITE _IOW (LULLABY_MAGIC, 2, struct lullaby_phys_req)
#define LULLABY_IOC_VIRT_READ  _IOWR(LULLABY_MAGIC, 3, struct lullaby_virt_req)
#define LULLABY_IOC_VIRT_WRITE _IOW (LULLABY_MAGIC, 4, struct lullaby_virt_req)
#define LULLABY_IOC_PING       _IO  (LULLABY_MAGIC, 0)

#define LULLABY_MAX_XFER       (PAGE_SIZE * 256)

static DEFINE_MUTEX(lullaby_lock);

/* ── compat ────────────────────────────────────────────────────── */
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 11, 0)
#define lullaby_kmap(p)   kmap_atomic(p)
#define lullaby_kunmap(a) kunmap_atomic(a)
#else
#define lullaby_kmap(p)   kmap_local_page(p)
#define lullaby_kunmap(a) kunmap_local(a)
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 0, 0)
#define lullaby_access_ok(p, s) access_ok(p, s)
#else
#define lullaby_access_ok(p, s) access_ok(VERIFY_WRITE, p, s)
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 8, 0)
#define lullaby_mm_lock(mm)   mmap_read_lock(mm)
#define lullaby_mm_unlock(mm) mmap_read_unlock(mm)
#else
#define lullaby_mm_lock(mm)   down_read(&(mm)->mmap_sem)
#define lullaby_mm_unlock(mm) up_read(&(mm)->mmap_sem)
#endif

/* leaf helpers — arch-specific, guarded by version */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 19, 0)
#define lullaby_pud_leaf(p)  pud_leaf(p)
#define lullaby_pmd_leaf(p)  pmd_leaf(p)
#elif defined(CONFIG_ARM64)
#define lullaby_pud_leaf(p)  pud_sect(p)
#define lullaby_pmd_leaf(p)  pmd_sect(p)
#else
#define lullaby_pud_leaf(p)  0
#define lullaby_pmd_leaf(p)  0
#endif

static bool page_unsafe(struct page *p) {
    if (!p) return true;
    if (PageReserved(p)) return true;
    if (PageSlab(p))     return true;
    return false;
}

/* ── phys ──────────────────────────────────────────────────────── */
static int phys_xfer(u64 phys, u64 ubuf, u64 size, bool write) {
    phys_addr_t addr = (phys_addr_t)phys;
    u8 __user *user = (u8 __user *)(uintptr_t)ubuf;
    size_t left = (size_t)size, done = 0;
    u8 *kbuf = NULL;
    int ret = 0;

    if (!left || left > LULLABY_MAX_XFER) return -EINVAL;
    if (addr + left < addr) return -EINVAL;
    if (addr < PAGE_SIZE) return -EACCES;
    if (!lullaby_access_ok(user, left)) return -EFAULT;

    if (write) {
        kbuf = vmalloc(left);
        if (!kbuf) return -ENOMEM;
        if (copy_from_user(kbuf, user, left)) { vfree(kbuf); return -EFAULT; }
    }

    while (done < left) {
        phys_addr_t cur = addr + done;
        unsigned long pfn = PFN_DOWN(cur);
        size_t off = (size_t)(cur & (PAGE_SIZE - 1));
        size_t chunk = left - done;
        struct page *page;
        void *maddr;

        if (chunk > PAGE_SIZE - off) chunk = PAGE_SIZE - off;
        if (!pfn_valid(pfn)) { ret = -EACCES; break; }
        page = pfn_to_page(pfn);
        if (page_unsafe(page)) { ret = -EACCES; break; }

        maddr = lullaby_kmap(page);
        if (write) memcpy((u8 *)maddr + off, kbuf + done, chunk);
        else {
            if (copy_to_user(user + done, (u8 *)maddr + off, chunk)) {
                lullaby_kunmap(maddr); ret = -EFAULT; break;
            }
        }
        lullaby_kunmap(maddr);
        done += chunk;
    }
    if (kbuf) vfree(kbuf);
    return ret;
}

static int lullaby_phys_read(struct lullaby_phys_req __user *u) {
    struct lullaby_phys_req r;
    if (copy_from_user(&r, u, sizeof(r))) return -EFAULT;
    return phys_xfer(r.phys_addr, r.user_buf, r.size, false);
}
static int lullaby_phys_write(struct lullaby_phys_req __user *u) {
    struct lullaby_phys_req r;
    if (copy_from_user(&r, u, sizeof(r))) return -EFAULT;
    return phys_xfer(r.phys_addr, r.user_buf, r.size, true);
}

/* ── virt: page-table walk ─────────────────────────────────────── */
static int walk_va(struct mm_struct *mm, unsigned long va, unsigned long *pa) {
    pgd_t *pgd; pud_t *pud; pmd_t *pmd; pte_t *pte;

    if (!mm || !mm->pgd) return -EINVAL;
    pgd = pgd_offset(mm, va);
    if (pgd_none(*pgd) || !pgd_present(*pgd)) return -EFAULT;

    pud = pud_offset(pgd, va);
    if (pud_none(*pud) || !pud_present(*pud)) return -EFAULT;
    if (lullaby_pud_leaf(*pud)) {
        *pa = (pud_pfn(*pud) << PAGE_SHIFT) | (va & ~PUD_MASK);
        return 0;
    }

    pmd = pmd_offset(pud, va);
    if (pmd_none(*pmd) || !pmd_present(*pmd)) return -EFAULT;
    if (lullaby_pmd_leaf(*pmd)) {
        *pa = (pmd_pfn(*pmd) << PAGE_SHIFT) | (va & ~PMD_MASK);
        return 0;
    }

    pte = pte_offset_map(pmd, va);
    if (!pte) return -EFAULT;
    if (pte_none(*pte) || !pte_present(*pte)) { pte_unmap(pte); return -EFAULT; }
    *pa = (pte_pfn(*pte) << PAGE_SHIFT) | (va & ~PAGE_MASK);
    pte_unmap(pte);
    return 0;
}

static int virt_xfer(pid_t pid, unsigned long va, void __user *ubuf, size_t size, bool write) {
    struct task_struct *task;
    struct mm_struct *mm;
    size_t done = 0;
    u8 *kbuf;
    int ret = 0;

    if (pid <= 1) return -EINVAL;
    if (!size || size > LULLABY_MAX_XFER) return -EINVAL;
    if (va + size < va) return -EINVAL;
    if (!lullaby_access_ok(ubuf, size)) return -EFAULT;
    if (!lullaby_access_ok((void __user *)va, size)) return -EACCES;

    kbuf = vmalloc(size);
    if (!kbuf) return -ENOMEM;
    if (write && copy_from_user(kbuf, ubuf, size)) { ret = -EFAULT; goto out; }

    rcu_read_lock();
    task = pid_task(find_vpid(pid), PIDTYPE_PID);
    if (!task) { rcu_read_unlock(); ret = -ESRCH; goto out; }
    get_task_struct(task);
    rcu_read_unlock();

    mm = get_task_mm(task);
    if (!mm) { ret = -EINVAL; goto put_task; }
    if (mm == &init_mm) { mmput(mm); ret = -EACCES; goto put_task; }

    lullaby_mm_lock(mm);

    while (done < size) {
        unsigned long cur = va + done, pa = 0, poff;
        size_t chunk = size - done;
        struct page *page;
        void *maddr;

        ret = walk_va(mm, cur, &pa);
        if (ret) break;
        poff = pa & (PAGE_SIZE - 1);
        if (chunk > PAGE_SIZE - poff) chunk = PAGE_SIZE - poff;

        page = pfn_to_page(pa >> PAGE_SHIFT);
        if (page_unsafe(page)) { ret = -EACCES; break; }

        maddr = lullaby_kmap(page);
        if (write) memcpy((u8 *)maddr + poff, kbuf + done, chunk);
        else       memcpy(kbuf + done, (u8 *)maddr + poff, chunk);
        lullaby_kunmap(maddr);
        if (write) set_page_dirty_lock(page);
        done += chunk;
    }

    lullaby_mm_unlock(mm);
    mmput(mm);

    if (!write && ret == 0 && copy_to_user(ubuf, kbuf, done)) ret = -EFAULT;

put_task:
    put_task_struct(task);
out:
    vfree(kbuf);
    return ret;
}

static int lullaby_virt_read(struct lullaby_virt_req __user *u) {
    struct lullaby_virt_req r;
    if (copy_from_user(&r, u, sizeof(r))) return -EFAULT;
    mutex_lock(&lullaby_lock);
    int ret = virt_xfer((pid_t)r.pid, (unsigned long)r.remote_addr, (void __user *)(uintptr_t)r.user_buf, (size_t)r.size, false);
    mutex_unlock(&lullaby_lock);
    return ret;
}
static int lullaby_virt_write(struct lullaby_virt_req __user *u) {
    struct lullaby_virt_req r;
    if (copy_from_user(&r, u, sizeof(r))) return -EFAULT;
    mutex_lock(&lullaby_lock);
    int ret = virt_xfer((pid_t)r.pid, (unsigned long)r.remote_addr, (void __user *)(uintptr_t)r.user_buf, (size_t)r.size, true);
    mutex_unlock(&lullaby_lock);
    return ret;
}

/* ── file ops ──────────────────────────────────────────────────── */
static int lullaby_open(struct inode *i, struct file *f) {
    return capable(CAP_SYS_ADMIN) ? 0 : -EPERM;
}

static long lullaby_ioctl(struct file *f, unsigned int cmd, unsigned long arg) {
    switch (cmd) {
    case LULLABY_IOC_PING:        return 0;
    case LULLABY_IOC_PHYS_READ:   return lullaby_phys_read((struct lullaby_phys_req __user *)arg);
    case LULLABY_IOC_PHYS_WRITE:  return lullaby_phys_write((struct lullaby_phys_req __user *)arg);
    case LULLABY_IOC_VIRT_READ:   return lullaby_virt_read((struct lullaby_virt_req __user *)arg);
    case LULLABY_IOC_VIRT_WRITE:  return lullaby_virt_write((struct lullaby_virt_req __user *)arg);
    default:                      return -ENOTTY;
    }
}

const struct file_operations lullaby_fops = {
    .owner          = THIS_MODULE,
    .open           = lullaby_open,
    .unlocked_ioctl = lullaby_ioctl,
#ifdef CONFIG_COMPAT
    .compat_ioctl   = lullaby_ioctl,
#endif
};

int lullaby_init(void)  { pr_debug("lullaby: loaded\n"); return 0; }
void lullaby_exit(void) { pr_debug("lullaby: unloaded\n"); }