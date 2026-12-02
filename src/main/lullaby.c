/* SPDX-License-Identifier: GPL-2.0 */
/* MinSDK: 5.10 (GKI 5.10+) */
/* Lullaby component - absolute physical address R/W
 * Not a standalone module. Built into master.ko.
 * master.ko calls lullaby_init() and registers lullaby_fops under /dev/device####
 */

#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/io.h>

#define LULLABY_NAME "lullaby"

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

const struct file_operations lullaby_fops = {
    .owner = THIS_MODULE,
    .read  = lullaby_read,
    .write = lullaby_write,
    .llseek = default_llseek,
};

int lullaby_init(void) { return 0; }
void lullaby_exit(void) { }