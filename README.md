# KMODULE — Lullaby standalone

Lullaby code only. One standalone kernel module `lullaby.ko`, one character
device, no other drivers.

## Driver scheme

Same `.ko` loads driver scheme, no other drivers:

- `obj-m := lullaby.o`, loaded with `insmod lullaby.ko [dev_base=0]`
- `alloc_chrdev_region` + `class_create` + `cdev_add` + `device_create`
- class `deadr` (`LULLABY_CLASS_NAME`), device `device%04u`
  (`LULLABY_DEVICE_FMT`), `dev_base` module param, first node
  `/dev/device0000`
- `module_init` / `module_exit`, `MODULE_LICENSE("GPL")`
- driver = `lullaby_fops`: `read` / `write` at an absolute physical address
  (the file position), `default_llseek`; `lullaby_init` / `lullaby_exit`
  hooks kept
- node is `0600 root:root`; `open()` takes a reference on the module
- `rmmod lullaby` tears everything down

## Build / run

```sh
make                       # build against /lib/modules/$(uname -r)/build
make KDIR=/path/to/kernel  # or point at a kernel tree
sudo insmod lullaby.ko dev_base=0
ls -l /dev/device0000
sudo rmmod lullaby
```

## Userspace API — `lullaby.h`

`lullaby.h` is a header-only client; there is no library to link. It maps the
driver ABI directly: the file position is an absolute physical address, and
the helpers use `pread()` / `pwrite()` with an explicit address.

```c
#include "lullaby.h"

int fd = lullaby_open();                 /* /dev/device0000, needs uid 0 */
if (fd < 0) {
    perror("lullaby_open");
    return 1;
}

uint32_t value;
if (lullaby_read_u32(fd, 0x40000000, &value) == 0)
    printf("value=%#x\n", value);

lullaby_close(fd);
```

API:

- `lullaby_open()`, `lullaby_open_path()`, `lullaby_close()`
- `lullaby_read_at()` / `lullaby_write_at()` — explicit address, thread-safe
  on a shared fd
- `lullaby_seek()` / `lullaby_read()` / `lullaby_write()` — stateful stream
  API; the file position advances, so it is not thread-safe
- `lullaby_read_exact()` / `lullaby_write_exact()` — all-or-nothing
- `lullaby_read_u8/u16/u32/u64()`, `lullaby_write_u8/u16/u32/u64()`

Examples:

```sh
cc -std=gnu11 -Wall -Wextra -I. examples/lullaby_read.c -o lullaby_read
cc -std=gnu11 -Wall -Wextra -I. examples/lullaby_hold.c -o lullaby_hold

sudo ./lullaby_read 0x40000000 64   # dump 64 bytes at physical 0x40000000
sudo ./lullaby_hold                # keep the module loaded until Ctrl-C
```

### Address safety

The driver calls `phys_to_virt()` on the requested address without validation,
and `copy_to_user()` / `copy_from_user()` only protect the userspace buffer.
Pass only direct-mapped RAM (a `System RAM` range):

- reading physical `0x40000000` (the SM-E225F RAM base) works and was verified
  with the header on the device;
- reading physical `0` oopsed and rebooted the SM-E225F during testing;
- MMIO, holes, and unmapped pages can do the same. Keep transfers inside one
  known-mapped range and start with 1–64 bytes when probing.

The node is `0600 root:root`, and SELinux must allow the calling domain. On the
SM-E225F, Magisk's `u:r:magisk:s0` can open it; a plain shell at
`u:r:shell:s0` cannot.

## Unload / persistence semantics

Verified on the SM-E225F (kernel `4.14.186-27270957`):

- while a process holds `/dev/device0000` open, the module refcount rises and
  `rmmod lullaby` fails with `Try again`; the node keeps working;
- after the last fd closes, `rmmod lullaby` returns 0 and
  `/dev/device0000` disappears.

There is **no supported way to unload the module while keeping
`/dev/device0000` functional**. The `file_operations`, `cdev`, and device data
live in module memory; `rmmod` unmaps that memory. A forced unload with open
fds is a use-after-free and can panic the kernel.

Closest options, depending on what “without trace” means:

1. **No on-disk module file:** after `insmod`, delete the `.ko`
   (`rm /data/local/tmp/lullaby.ko`). The module stays in RAM and the node
   keeps working until reboot/`rmmod`; `lsmod` and `/sys/module/lullaby` still
   show it.
2. **Keepalive:** run `examples/lullaby_hold` (or any process holding the
   node). `rmmod` is refused while it runs. This keeps the module and node
   alive; it is not an unload.
3. **Load at boot:** a Magisk `post-fs-data.sh` / `service.sh` can `insmod`
   at boot, so the node exists after every reboot. The module stays loaded.
4. **Truly no module:** build the driver into the kernel image. Then there is
   no `.ko` to unload, but the code is still in the kernel.

Hiding the module from `lsmod` / sysfs is rootkit behavior, is not implemented
here, and is unreliable on this Samsung kernel (KNOX/RKP).

## CI

GitHub Actions (`.github/workflows/lullaby-build.yml`, "Lullaby Standalone
Build") builds `lullaby.ko`, verifies symbols, compiles the userspace
examples, uploads the artifact, and smoke tests standalone
`insmod` → `/dev/device0000` → `rmmod` on a Linux runner.

GPL-2.0.
