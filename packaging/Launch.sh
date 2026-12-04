#!/bin/sh
# Lullaby launcher - pick the closest packaged lullaby.ko and load it.
#
# Usage (Android, root):
#   cd /data/local/tmp/lullaby
#   su -c 'sh Launch.sh'
#
# Exit status 0 and "SUCCESS" when a module was loaded (or was already loaded).
# Otherwise prints the insmod errors and "custom build required".

set -u

DIR=$(cd "$(dirname "$0")" 2>/dev/null && pwd) || DIR=.
MANIFEST="$DIR/manifest.txt"
RELEASE=$(uname -r)
MACHINE=$(uname -m)
BASE=${RELEASE%%-*}
BASE=${BASE%+}
SERIES=${BASE%.*}
CURPATCH=${BASE##*.}
# A dirty kernel reports a trailing "+" (e.g. 4.14.186+); strip anything
# non-numeric so the nearest-patch arithmetic cannot abort the launcher.
case "$CURPATCH" in
    ''|*[!0-9]*) CURPATCH= ;;
esac

TMP="${TMPDIR:-/data/local/tmp}/lullaby-launch.$$"
if ! ( : > "$TMP" ) 2>/dev/null; then
    TMP="/tmp/lullaby-launch.$$"
    : > "$TMP" || {
        echo "ERROR: cannot create a temporary file" >&2
        exit 1
    }
fi
CAND="$TMP.candidates"
ERR="$TMP.err"
trap 'rm -f "$TMP" "$CAND" "$ERR"' 0 1 2 15

say() { printf '%s\n' "$*"; }
die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

if [ "$(id -u)" != "0" ]; then
    say "ERROR: root is required to load a kernel module." >&2
    say "Run: su -c 'sh $0'" >&2
    exit 1
fi

if [ "$MACHINE" != "aarch64" ] && [ "$MACHINE" != "arm64" ]; then
    say "ERROR: this package is arm64 only (uname -m = $MACHINE)." >&2
    say "custom build required for $MACHINE" >&2
    exit 1
fi

if [ -d /sys/module/lullaby ]; then
    say "SUCCESS: lullaby is already loaded on kernel $RELEASE"
    exit 0
fi

[ -f "$MANIFEST" ] || die "manifest.txt is missing next to Launch.sh"

INSMOD=
for candidate in "$(command -v insmod 2>/dev/null || true)" \
    /system/bin/insmod /system/xbin/insmod /sbin/insmod /vendor/bin/insmod; do
    if [ -n "$candidate" ] && [ -x "$candidate" ]; then
        INSMOD=$candidate
        break
    fi
done
[ -n "$INSMOD" ] || die "insmod was not found on this device"

: > "$CAND"
add_candidate() {
    file=$1
    reason=$2
    [ -n "$file" ] || return 0
    printf '%s|%s\n' "$file" "$reason" >> "$CAND"
}

# 1. exact kernel release, e.g. 4.14.186-27270957 (the F22 build)
while IFS='|' read -r rel file kind vm; do
    case "$rel" in ''|'#'*) continue ;; esac
    [ "$rel" = "$RELEASE" ] && add_candidate "$file" "exact kernel release $RELEASE"
done < "$MANIFEST"

# 2. exact base version, e.g. 4.14.186
while IFS='|' read -r rel file kind vm; do
    case "$rel" in ''|'#'*) continue ;; esac
    [ "$rel" = "$BASE" ] && add_candidate "$file" "exact base version $BASE"
done < "$MANIFEST"

# 3. nearest patch in the same series, e.g. 4.14.180/4.14.190 for 4.14.186
if [ -n "$CURPATCH" ]; then
    BEST_FILE=
    BEST_DIFF=999999
    BEST_PATCH=
    while IFS='|' read -r rel file kind vm; do
        case "$rel" in ''|'#'*) continue ;; esac
        [ "$kind" = "nongki" ] || continue
        relbase=${rel%%-*}
        [ "${relbase%.*}" = "$SERIES" ] || continue
        patch=${relbase##*.}
        case "$patch" in ''|*[!0-9]*) continue ;; esac
        diff=$((patch - CURPATCH))
        [ "$diff" -lt 0 ] && diff=$((-diff))
        if [ "$diff" -lt "$BEST_DIFF" ]; then
            BEST_DIFF=$diff
            BEST_FILE=$file
            BEST_PATCH=$relbase
        fi
    done < "$MANIFEST"
    if [ -n "$BEST_FILE" ]; then
        add_candidate "$BEST_FILE" "nearest $SERIES patch $BEST_PATCH ($BEST_DIFF away)"
    fi
fi

# 4. Android GKI build for the same series, e.g. 5.10-gki
while IFS='|' read -r rel file kind vm; do
    case "$rel" in ''|'#'*) continue ;; esac
    if [ "$kind" = "gki" ] && [ "$rel" = "$SERIES-gki" ]; then
        add_candidate "$file" "Android GKI $SERIES build"
    fi
done < "$MANIFEST"

if [ ! -s "$CAND" ]; then
    say "ERROR: no packaged module is available for kernel $RELEASE." >&2
    say "custom build required for $RELEASE" >&2
    exit 1
fi

say "Lullaby launcher"
say "kernel: $RELEASE ($MACHINE)"
say "series: $SERIES"
say "insmod: $INSMOD"

LAST=
TRIED=
while IFS='|' read -r file reason; do
    [ "$file" = "$LAST" ] && continue
    LAST=$file
    TRIED="$TRIED $file"
    full="$DIR/$file"
    if [ ! -f "$full" ]; then
        say "Skipping missing file: $file"
        continue
    fi
    say "Trying $reason: $file"
    if "$INSMOD" "$full" 2>"$ERR"; then
        i=0
        while [ "$i" -lt 5 ]; do
            [ -e /dev/device0000 ] && break
            sleep 1
            i=$((i + 1))
        done
        say "SUCCESS: loaded $file on kernel $RELEASE"
        if [ -e /dev/device0000 ]; then
            say "device: /dev/device0000"
        else
            say "WARNING: /dev/device0000 was not found; check dmesg"
        fi
        exit 0
    else
        rc=$?
        say "  insmod failed (exit $rc)"
        sed 's/^/  /' "$ERR" 2>/dev/null || true
    fi
done < "$CAND"

say "ERROR: no packaged lullaby.ko could be loaded on kernel $RELEASE." >&2
say "Tried:$TRIED" >&2
say "The module vermagic must match the running kernel exactly, including" >&2
say "the vendor localversion and modversions setting." >&2
say "custom build required for $RELEASE" >&2
exit 1
