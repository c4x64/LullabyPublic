/* SPDX-License-Identifier: GPL-2.0 */
/* MinSDK: 5.10 (GKI 5.10+) */
/*
 * Lullaby - standalone kernel module, absolute physical address R/W.
 *
 * Single-driver keep of the monolithic ".ko loads driver" scheme:
 *   insmod lullaby.ko [dev_base=0]
 *     -> alloc_chrdev_region + class + cdev + device node
 *     -> /dev/device0000   (LULLABY_DEVICE_FMT, first node index dev_base)
 *   read/write at file offset = absolute physical address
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

#define LULLABY_NAME "lullaby"

#ifndef LULLABY_CLASS_NAME
#define LULLABY_CLASS_NAME "deadr"
#endif

#ifndef LULLABY_DEVICE_FMT
#define LULLABY_DEVICE_FMT "device%04u"
#endif

#define LULLABY_NDEV 1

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

    pr_info(LULLABY_NAME ": -> /dev/" LULLABY_DEVICE_FMT "\n", dev_base);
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
MODULE_DESCRIPTION("Lullaby standalone: absolute physical address R/W");
