# KMODULE — Lullaby standalone

Lullaby code only. Single standalone kernel module `lullaby.ko`.

**Same `.ko` loads driver scheme, no other drivers:**

- one `obj-m := lullaby.o`, loaded with `insmod lullaby.ko [dev_base=0]`
- `alloc_chrdev_region` + `class_create` + `cdev_add` + `device_create`
- class `deadr` (`LULLABY_CLASS_NAME`), device `device%04u` (`LULLABY_DEVICE_FMT`),
  `dev_base` module param, first node `/dev/device0000`
- `module_init` / `module_exit`, `MODULE_LICENSE("GPL")`
- driver = `lullaby_fops`: `read` / `write` at absolute physical address
  (file offset), `default_llseek`; `lullaby_init` / `lullaby_exit` hooks kept
- `rmmod lullaby` tears everything down

## Build / run

```sh
make                       # build against /lib/modules/$(uname -r)/build
make KDIR=/path/to/kernel  # or point at a kernel tree
sudo insmod lullaby.ko dev_base=0
ls -l /dev/device0000
sudo rmmod lullaby
```

## CI

GitHub Actions (`.github/workflows/lullaby-build.yml`, "Lullaby Standalone
Build") builds `lullaby.ko`, verifies symbols, uploads the artifact, and smoke
tests standalone `insmod` → `/dev/device0000` → `rmmod` on a Linux runner.

GPL-2.0.
