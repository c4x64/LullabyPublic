#!/bin/sh
# Exercise packaging/Launch.sh selection logic with a fake uname/id/insmod.
# No device, root, or kernel module is required.

set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
LAUNCHER="$ROOT/packaging/Launch.sh"
T=$(mktemp -d "${TMPDIR:-/tmp}/lullaby-launcher-test.XXXXXX") || exit 1
trap 'rm -rf "$T"' 0 1 2 15

mkdir -p "$T/bin" "$T/pkg/ko"
cp "$LAUNCHER" "$T/pkg/Launch.sh"

cat > "$T/pkg/manifest.txt" <<'EOF'
4.14.186|ko/lullaby-4.14.186.ko|nongki|vermagic=4.14.186
4.14.186-27270957|ko/lullaby-4.14.186-27270957.ko|f22|vermagic=4.14.186-27270957
4.14.202|ko/lullaby-4.14.202.ko|nongki|vermagic=4.14.202
5.10-gki|ko/lullaby-5.10-gki.ko|gki|vermagic=5.10.1-gki
EOF
for f in 4.14.186 4.14.186-27270957 4.14.202 5.10-gki; do
    : > "$T/pkg/ko/lullaby-$f.ko"
done

cat > "$T/bin/uname" <<'EOF'
#!/bin/sh
case "$1" in
    -r) printf '%s\n' "${FAKE_RELEASE:?}" ;;
    -m) printf '%s\n' "${FAKE_MACHINE:-aarch64}" ;;
    *)  printf '%s\n' "${FAKE_RELEASE:?}" ;;
esac
EOF
cat > "$T/bin/id" <<'EOF'
#!/bin/sh
printf '0\n'
EOF
cat > "$T/bin/insmod" <<'EOF'
#!/bin/sh
case "$1" in
    *"${FAIL_MATCH:-__never__}"*) echo "insmod: ERROR: forced failure" >&2; exit 1 ;;
esac
exit 0
EOF
chmod +x "$T/bin/uname" "$T/bin/id" "$T/bin/insmod"

FAILS=0
run_case() {
    name=$1 release=$2 machine=$3 failmatch=$4 want_rc=$5 want_text=$6
    out="$T/out.txt"
    (cd "$T/pkg" && \
        PATH="$T/bin:$PATH" \
        FAKE_RELEASE="$release" \
        FAKE_MACHINE="$machine" \
        FAIL_MATCH="$failmatch" \
        sh Launch.sh) >"$out" 2>&1
    rc=$?
    if [ "$rc" -ne "$want_rc" ]; then
        echo "FAIL: $name (exit $rc, wanted $want_rc)"
        sed 's/^/  /' "$out"
        FAILS=$((FAILS + 1))
        return
    fi
    if ! grep -q "$want_text" "$out"; then
        echo "FAIL: $name (missing '$want_text')"
        sed 's/^/  /' "$out"
        FAILS=$((FAILS + 1))
        return
    fi
    echo "ok: $name"
}

run_case "exact F22 release" "4.14.186-27270957" aarch64 "" 0 "SUCCESS"
run_case "exact base" "4.14.186" aarch64 "" 0 "SUCCESS"
run_case "nearest patch" "4.14.190" aarch64 "" 0 "nearest 4.14 patch 4.14.186"
run_case "dirty release plus" "4.14.186+" aarch64 "" 0 "SUCCESS"
run_case "fall through exact to base" "4.14.186-27270957" aarch64 "27270957" 0 "SUCCESS"
run_case "unsupported kernel" "9.9.9" aarch64 "" 1 "custom build required"
run_case "non-arm64" "4.14.186" x86_64 "" 1 "custom build required"

if [ "$FAILS" -ne 0 ]; then
    echo "$FAILS launcher test(s) failed" >&2
    exit 1
fi
echo "all launcher tests passed"
