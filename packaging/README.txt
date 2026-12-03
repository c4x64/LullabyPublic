Lullaby kernel modules for Android arm64
========================================

This package contains @COUNT@ standalone lullaby.ko builds, covering the
Android kernel map from 3.18 through 6.12:

  - generic non-GKI builds for every stable release in the map
  - Android GKI builds for 5.4, 5.10, 5.15, 6.1, 6.6, and 6.12
  - an exact build for the Samsung Galaxy F22 (SM-E225F),
    kernel 4.14.186-27270957

All modules expose the same single-driver interface: /dev/device0000, class
"deadr", read/write at an absolute physical address.  There are no other
drivers in the module.

Requirements
------------
  - arm64 Android device (aarch64)
  - root (Magisk or equivalent)
  - a kernel that accepts the packaged module

Usage
-----
  unzip lullaby-kernel-modules.zip -d /data/local/tmp/lullaby
  cd /data/local/tmp/lullaby
  su -c 'sh Launch.sh'

If your unzip preserved the executable bit, ./Launch.sh works too.  Running
with "sh" is always safe.

Launch.sh reads manifest.txt and tries, in order:

  1. the exact kernel release (uname -r), e.g. 4.14.186-27270957
  2. the exact base version, e.g. 4.14.186
  3. the nearest patch release in the same series
  4. the Android GKI build for the same series, e.g. 5.10-gki

Each candidate is loaded with insmod.  On success it prints:

  SUCCESS: loaded ... on kernel ...

If every candidate fails, it prints the insmod errors and:

  custom build required for <uname -r>

Layout
------
  Launch.sh          this launcher
  manifest.txt       release|file|kind|vermagic
  ko/*.ko            all packaged modules
  README.txt         this file

Why a custom build may be required
----------------------------------
The Linux kernel checks the module vermagic before running any module code.
It must match the running kernel exactly, including the version, the vendor
localversion (the part after "-", e.g. -27270957), the preempt setting, the
mod_unload setting, modversions, and the architecture.  A module built from
upstream 4.14.186 does not match a Samsung 4.14.186-27270957 kernel.

Android GKI kernels also include a device-specific build suffix and may
enforce module signing.  The GKI builds here are generic ACK builds, not
device-specific GKI builds; they will only load where the vermagic happens
to match.

The generic builds enable CONFIG_MODVERSIONS to match typical Android
kernels.  The module has an empty __versions section because no kernel
Module.symvers is available.  Linux 4.14+ accepts this: check_version()
warns "no symbol version" and returns 1 instead of rejecting the module.
Older kernels may be stricter.

For a guaranteed match, build against the exact kernel source and config of
the device:

  make -C /path/to/kernel M=/path/to/Lullaby \
    ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- modules

Use the device's /proc/config.gz and the same compiler/localversion as the
vendor kernel.  The CI workflow in .github/workflows/lullaby-full-matrix.yml
shows the full recipe, including the exact F22 build.

Safety
------
The driver calls phys_to_virt() on the requested address without validating
it.  Only read/write direct-mapped RAM.  Reading physical address 0 oopsed
and rebooted an SM-E225F during testing; MMIO, holes, and unmapped pages can
do the same.  Start with a known System RAM address and 1-64 bytes.

The node is 0600 root:root.  SELinux must allow the calling domain; on the
SM-E225F, Magisk's u:r:magisk:s0 can open it, while u:r:shell:s0 cannot.

Generated: @DATE@
