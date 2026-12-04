#!/usr/bin/env bash
# Build one standalone lullaby.ko against one kernel tree.
#
# This script is meant to run inside GitHub Actions (or another disposable
# Linux box).  It only prepares the kernel for external modules; it never
# builds a full kernel image.
#
# Required environment:
#   KIND       nongki | gki | f22
#   VERSION    human label, e.g. 4.14.186, 5.10-gki, 4.14.186-27270957
#   SERIES     kernel series, e.g. 4.14
#   REF        git tag (stable) or branch (GKI / F22)
#   TOOLCHAIN  gcc | clang11
#   LABEL      output basename (defaults to VERSION)
# Optional:
#   OUT_DIR    output directory (default: $PWD/dist)
#   KERNEL_SRC kernel source directory (default: $RUNNER_TEMP/kernel-$LABEL)
#   GITHUB_WORKSPACE repository root (default: $PWD)

set -euo pipefail

KIND=${KIND:?KIND is required}
VERSION=${VERSION:?VERSION is required}
SERIES=${SERIES:?SERIES is required}
REF=${REF:?REF is required}
TOOLCHAIN=${TOOLCHAIN:-gcc}
LABEL=${LABEL:-$VERSION}
OUT_DIR=${OUT_DIR:-$PWD/dist}
WORKSPACE=${GITHUB_WORKSPACE:-$PWD}
KERNEL_SRC=${KERNEL_SRC:-${RUNNER_TEMP:-/tmp}/kernel-$LABEL}

log() { printf '==> %s\n' "$*"; }

log "build $LABEL (kind=$KIND series=$SERIES ref=$REF toolchain=$TOOLCHAIN)"
log "workspace=$WORKSPACE"
log "kernel source=$KERNEL_SRC"

# ---------------------------------------------------------------------------
# Toolchain
# ---------------------------------------------------------------------------
MAKE_ARGS=(ARCH=arm64)
# -fcommon: 3.18/4.4/4.9/4.14/4.19-era scripts/dtc defines yylloc in both
# lexer and parser; GCC 10+ defaults to -fno-common.  -Wno-error: do not let
# host-tool warnings break modern GCC builds of old kernels.
HOSTCFLAGS_VALUE="-Wno-error -fcommon"

case "$TOOLCHAIN" in
    clang11)
        command -v clang-11 >/dev/null || { echo "clang-11 is missing" >&2; exit 1; }
        command -v ld.lld-11 >/dev/null || { echo "ld.lld-11 is missing" >&2; exit 1; }
        MAKE_ARGS+=(
            CROSS_COMPILE=aarch64-linux-gnu-
            CC=clang-11
            CLANG_TRIPLE=aarch64-linux-gnu-
            LD=ld.lld-11
            NM=llvm-nm-11
            OBJCOPY=llvm-objcopy-11
            OBJDUMP=llvm-objdump-11
            STRIP=llvm-strip-11
            READELF=llvm-readelf-11
        )
        ;;
    gcc|"")
        command -v aarch64-linux-gnu-gcc >/dev/null || {
            echo "aarch64-linux-gnu-gcc is missing" >&2
            exit 1
        }
        MAKE_ARGS+=(CROSS_COMPILE=aarch64-linux-gnu- CC=aarch64-linux-gnu-gcc)
        ;;
    *)
        echo "unknown TOOLCHAIN: $TOOLCHAIN" >&2
        exit 1
        ;;
esac

MAKE_ARGS+=(HOSTCFLAGS="$HOSTCFLAGS_VALUE")

# F22 needs its Samsung localversion on every make invocation so the vermagic
# is 4.14.186-27270957.
if [ "$KIND" = "f22" ]; then
    MAKE_ARGS+=(LOCALVERSION=-27270957)
fi

# ---------------------------------------------------------------------------
# Kernel source
# ---------------------------------------------------------------------------
if [ ! -d "$KERNEL_SRC/.git" ]; then
    rm -rf "$KERNEL_SRC"
    case "$KIND" in
        gki)
            log "cloning Android common kernel $REF"
            timeout 600 git clone --depth 1 --single-branch --branch "$REF" \
                https://github.com/aosp-mirror/kernel_common.git "$KERNEL_SRC"
            ;;
        f22)
            log "cloning Samsung Exynos 850 kernel $REF"
            timeout 600 git clone --depth 1 --single-branch --branch "$REF" \
                https://github.com/SamsungOpenSource/kernel-exynos850.git \
                "$KERNEL_SRC" 2>/dev/null || {
                log "Samsung tree unavailable, falling back to stable v4.14.186"
                timeout 600 git clone --depth 1 --single-branch --branch v4.14.186 \
                    https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git \
                    "$KERNEL_SRC"
            }
            ;;
        *)
            log "cloning stable kernel $REF"
            timeout 600 git clone --depth 1 --single-branch --branch "$REF" \
                https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git \
                "$KERNEL_SRC"
            ;;
    esac
fi
log "kernel commit: $(git -C "$KERNEL_SRC" rev-parse HEAD)"

# Very early 3.18 tags predate compiler-gcc11.h but their compiler-gcc.h
# blindly includes linux/compiler-gccN.h for __GNUC__.  Fall back to the
# GCC5 header, which is what later 3.18 tags do.
if [ ! -f "$KERNEL_SRC/include/linux/compiler-gcc11.h" ] && \
   [ -f "$KERNEL_SRC/include/linux/compiler-gcc5.h" ]; then
    cp "$KERNEL_SRC/include/linux/compiler-gcc5.h" \
       "$KERNEL_SRC/include/linux/compiler-gcc11.h"
fi

# ---------------------------------------------------------------------------
# Configuration helpers
# ---------------------------------------------------------------------------
enable_config() {
    local sym=$1
    sed -i "/^CONFIG_${sym}=/d; /^# CONFIG_${sym} is not set/d" "$KERNEL_SRC/.config"
    printf 'CONFIG_%s=y\n' "$sym" >> "$KERNEL_SRC/.config"
}

disable_config() {
    local sym=$1
    sed -i "/^CONFIG_${sym}=/d; /^# CONFIG_${sym} is not set/d" "$KERNEL_SRC/.config"
    printf '# CONFIG_%s is not set\n' "$sym" >> "$KERNEL_SRC/.config"
}

# ---------------------------------------------------------------------------
# Configure + prepare
# ---------------------------------------------------------------------------
case "$KIND" in
    f22)
        log "using captured SM-E225F config"
        cp "$WORKSPACE/device-f22/config" "$KERNEL_SRC/.config"
        sed -i '/^CONFIG_LOCALVERSION=/d' "$KERNEL_SRC/.config"
        printf 'CONFIG_LOCALVERSION=""\n' >> "$KERNEL_SRC/.config"
        disable_config LOCALVERSION_AUTO
        enable_config MODVERSIONS
        disable_config MODULE_SIG
        enable_config SECTION_MISMATCH_WARN_ONLY
        ;;
    gki)
        log "using gki_defconfig"
        make -C "$KERNEL_SRC" "${MAKE_ARGS[@]}" gki_defconfig
        # GCC cannot run the clang-only LTO/CFI paths, and 6.1+ GKI enables
        # BTF and Rust.  Disable them before preparing headers; none of them
        # affects the module vermagic.
        disable_config DEBUG_INFO_BTF
        disable_config DEBUG_INFO_BTF_MODULES
        disable_config LTO_CLANG
        disable_config LTO_CLANG_FULL
        disable_config LTO_CLANG_THIN
        disable_config CFI_CLANG
        disable_config RUST
        ;;
    nongki)
        log "using arm64 defconfig"
        make -C "$KERNEL_SRC" "${MAKE_ARGS[@]}" defconfig
        # Android kernels normally use modversions.  The module gets an empty
        # __versions section because there is no Module.symvers, which Linux
        # 4.14+ accepts (check_version warns and returns 1).
        enable_config MODVERSIONS
        ;;
    *)
        echo "unknown KIND: $KIND" >&2
        exit 1
        ;;
esac

log "resolving configuration"
resolve_config() {
    if make -C "$KERNEL_SRC" "${MAKE_ARGS[@]}" olddefconfig; then
        return 0
    fi
    # 3.18 and 4.4 predate olddefconfig; oldconfig with empty answers takes
    # the default for every new symbol.
    log "olddefconfig is unavailable; using oldconfig defaults"
    set +o pipefail
    yes "" | make -C "$KERNEL_SRC" "${MAKE_ARGS[@]}" oldconfig
    local rc=$?
    set -o pipefail
    return "$rc"
}
resolve_config

grep -q '^CONFIG_MODULES=y' "$KERNEL_SRC/.config" || {
    echo "CONFIG_MODULES is not enabled in the resolved config" >&2
    exit 1
}
grep -q '^CONFIG_MODVERSIONS=y' "$KERNEL_SRC/.config" || {
    echo "CONFIG_MODVERSIONS is not enabled in the resolved config" >&2
    exit 1
}

log "preparing kernel headers (modules_prepare only)"
make -C "$KERNEL_SRC" -j"$(nproc)" "${MAKE_ARGS[@]}" \
    KCFLAGS="-Wno-error" modules_prepare

# ---------------------------------------------------------------------------
# Build the external module
# ---------------------------------------------------------------------------
# GCC 11 cannot emit `-mcmodel=large -fPIC` for arm64.  Old kernels append
# -mcmodel=large to KBUILD_CFLAGS_MODULE for Cortex-A53 erratum 843419 / PLTs.
# CFLAGS_MODULE is appended last, so override with small code model for this
# trivial module.  Vermagic is unaffected.
MODULE_CFLAGS=
if [ "$KIND" = "nongki" ]; then
    case "$SERIES" in
        3.18|4.4|4.9|4.14|4.19) MODULE_CFLAGS=-mcmodel=small ;;
    esac
fi

log "building lullaby.ko"
make -C "$KERNEL_SRC" M="$WORKSPACE" "${MAKE_ARGS[@]}" \
    KBUILD_MODPOST_WARN=1 KCFLAGS="-Wno-error" CFLAGS_MODULE="$MODULE_CFLAGS" modules

KO="$WORKSPACE/lullaby.ko"
test -f "$KO"

mkdir -p "$OUT_DIR"
OUT_KO="$OUT_DIR/lullaby-$LABEL.ko"
cp "$KO" "$OUT_KO"

VM=$(strings "$KO" | grep '^vermagic=' | head -n 1 || true)
printf '%s\n' "$VM" > "$OUT_DIR/lullaby-$LABEL.vermagic"

log "built $OUT_KO"
log "$VM"
