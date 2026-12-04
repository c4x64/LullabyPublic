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
driver ABI directly with multiple access modes:

| Mode | Interface | Use case |
|------|-----------|----------|
| **Physical (legacy)** | `pread`/`pwrite` at file offset = physical address | Simple RAM dump, no target PID |
| **GUP virtual** | `ioctl(LULLABY_IOC_READ_PHYS, flags=1)` | Read target process virtual address via `get_user_pages_remote` |
| **Scatter-gather** | `ioctl(LULLABY_IOC_READ_SG)` | Batch many page-split reads in one kernel transition |
| **Ring buffer** | `mmap` + `ioctl(LULLABY_IOC_RING_FLUSH)` | Batched high-throughput for frame-rate reads (ESP, etc.) |

### Basic physical (legacy)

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

### GUP virtual (attach to target PID, then read virtual addresses)

```c
int fd = lullaby_open(LULLABY_DEFAULT_DEVICE);
lullaby_attach(fd, target_pid);          /* pins target mm_struct */

uint32_t value;
lullaby_read_virt(fd, 0x7f12345000, &value, 4);  /* target virtual addr */

lullaby_detach(fd);
lullaby_close(fd);
```

### Scatter-gather (batch many page-split reads)

```c
struct lullaby_sg_entry entries[64];
uint32_t count = lullaby_fill_sg_virt(entries, vaddr, len, 0);
lullaby_read_sg(fd, entries, count, buf);  /* one ioctl for all pages */
```

### Ring buffer (mmap + batched flush)

```c
lullaby_ring_setup(fd, 1024);            /* power of two */
struct lullaby_ring_entry *ring = lullaby_ring_mmap(fd, 1024);
uint32_t head = 0, tail = 0;             /* tail = entries already processed */

for (each player) {
    lullaby_ring_submit_read(ring, 1024, &head, tail, vaddr, offset, len, 1);
}

int done = lullaby_ring_flush(fd, head - tail, buf);  /* one ioctl */
if (done > 0) {
    /* results are in buf at each offset; check ring[].status for errors */
    tail += done;
}
lullaby_ring_munmap(ring, 1024);
```

API summary:

- `lullaby_open()`, `lullaby_open_path()`, `lullaby_close()`
- `lullaby_attach(fd, pid)`, `lullaby_detach(fd)` — pin target `mm_struct`
- **Physical**: `lullaby_read_phys()`, `lullaby_write_phys()`, typed `*_u8/u16/u32/u64()`
- **GUP virtual**: `lullaby_read_virt()`, `lullaby_write_virt()`, typed `*_u8/u16/u32/u64()`
- **Scatter-gather**: `lullaby_read_sg()`, `lullaby_write_sg()`, `lullaby_fill_sg_virt()`
- **Ring buffer**: `lullaby_ring_setup()`, `lullaby_ring_flush()`, `lullaby_ring_mmap()`, `lullaby_ring_submit_read()`, `lullaby_ring_munmap()`
- `lullaby_strerror(err)` — human-readable error strings

Examples:

```sh
cc -std=gnu11 -Wall -Wextra -I. examples/lullaby_read.c -o lullaby_read
cc -std=gnu11 -Wall -Wextra -I. examples/lullaby_hold.c -o lullaby_hold

# Physical (legacy)
sudo ./lullaby_read 0x40000000 64

# GUP virtual (attach to PID, read virtual address)
sudo ./lullaby_read --virt <pid> 0x7f12345000 256

# Scatter-gather
sudo ./lullaby_read --sg <pid> 0x7f12345000 4096

# Ring buffer
sudo ./lullaby_read --ring <pid> 0x7f12345000 8192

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

## Full kernel matrix package (3.18–6.12)

`.github/workflows/lullaby-full-matrix.yml` builds the standalone module for
the full Android kernel map and packages every `.ko` with `Launch.sh`:

- 140 generic non-GKI builds: 3.18, 4.4, 4.9, 4.14, 4.19, 5.4, 5.10, 5.15,
  6.1, 6.6, 6.12 (all listed stable releases)
- 6 Android GKI builds: `android11-5.4-lts`, `android12-5.10-lts`,
  `android13-5.15-lts`, `android14-6.1-lts`, `android15-6.6-lts`,
  `android16-6.12-lts`
- 1 exact Samsung F22 build: `4.14.186-27270957` (SM-E225F, Exynos 850)

That is 147 jobs. Each job runs `modules_prepare` only; no full kernel image
is built. The version map lives in `scripts/gen-kernel-matrix.py`, the build
recipe in `scripts/build-kernel-module.sh`, and the packager in
`scripts/make-package.py`.

Run it from **Actions → Lullaby Full Kernel Matrix → Run workflow**. Inputs:

- `series`: `all`, or a comma-separated subset such as `4.14,5.10`
- `sample`: build only the latest release of each selected series (18 jobs)

The package job downloads every module artifact and uploads
`lullaby-kernel-modules.zip`:

```text
Launch.sh
manifest.txt          release|file|kind|vermagic
README.txt
ko/lullaby-4.14.186.ko
ko/lullaby-4.14.186-27270957.ko
ko/lullaby-5.10-gki.ko
...
```

On an arm64 Android device with root:

```sh
unzip lullaby-kernel-modules.zip -d /data/local/tmp/lullaby
cd /data/local/tmp/lullaby
su -c 'sh Launch.sh'
```

`Launch.sh` tries, in order:

1. the exact `uname -r` release (this picks the F22 build on an SM-E225F)
2. the exact base version, e.g. `4.14.186`
3. the nearest patch release in the same series
4. the Android GKI build for the same series

It prints `SUCCESS` after a successful `insmod`, or the collected `insmod`
errors and `custom build required for <uname -r>` if nothing loads.

### Why a custom build is still often required

The kernel compares the module vermagic before running module code. It must
match the running kernel exactly, including the vendor localversion (for
example `-27270957`), `preempt`, `mod_unload`, `modversions`, and the
architecture. Generic upstream builds therefore do not match most vendor
kernels, and GKI devices usually have a device-specific build suffix and may
enforce module signing. The F22 build is exact because it uses the captured
device config, the Samsung 4.14 tree, `LOCALVERSION=-27270957`, and the
kernel's clang-11 toolchain.

The generic builds enable `CONFIG_MODVERSIONS` to match typical Android
kernels. Because no kernel `Module.symvers` is available, the module's
`__versions` section is empty. Linux 4.14+ accepts that (`check_version()`
warns and returns 1); older kernels may be stricter.

For a guaranteed match, build against the exact device kernel source,
`/proc/config.gz`, localversion, and compiler. The full-matrix workflow is
the reference recipe.

## CI

GitHub Actions (`.github/workflows/lullaby-build.yml`, "Lullaby Standalone
Build") builds `lullaby.ko`, verifies symbols, compiles the userspace
examples, uploads the artifact, and smoke tests standalone
`insmod` → `/dev/device0000` → `rmmod` on a Linux runner.

`.github/workflows/lullaby-full-matrix.yml` builds and packages the full
3.18–6.12 matrix described above. The older
`lullaby-gki-ondemand.yml` and `lullaby-f22-ondemand.yml` remain available
for single-target builds.

GPL-2.0.
