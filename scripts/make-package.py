#!/usr/bin/env python3
"""Package lullaby.ko builds plus Launch.sh into one zip.

Input files are named lullaby-<label>.ko, where <label> is a stable version
(4.14.186), a GKI series (5.10-gki), or the exact F22 release
(4.14.186-27270957).  An optional lullaby-<label>.vermagic file records the
vermagic line printed by the build.
"""

import argparse
import datetime
import os
import shutil
import sys
import zipfile


def parse_label(label):
    if label.endswith("-gki"):
        return label, label, "gki"
    if "-" in label:
        return label, label, "f22"
    return label, label, "nongki"


def version_key(label, kind):
    base = label.split("-", 1)[0]
    parts = []
    for piece in base.split("."):
        try:
            parts.append(int(piece))
        except ValueError:
            parts.append(0)
    while len(parts) < 3:
        parts.append(0)
    # nongki first, then f22, then gki, so the exact F22 entry sorts after
    # the generic 4.14.186 entry but before the 4.14 GKI entry.
    rank = {"nongki": 0, "f22": 1, "gki": 2}[kind]
    return (parts[0], parts[1], parts[2], rank, label)


def read_vermagic(path):
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as fh:
            for line in fh:
                line = line.strip()
                if line.startswith("vermagic="):
                    return line
    except OSError:
        pass
    return ""


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--ko-dir", required=True)
    parser.add_argument("--out", required=True)
    parser.add_argument("--launcher", required=True)
    parser.add_argument("--readme", required=True)
    parser.add_argument("--zip-name", default="lullaby-kernel-modules.zip")
    args = parser.parse_args()

    modules = []
    for name in os.listdir(args.ko_dir):
        if not name.startswith("lullaby-") or not name.endswith(".ko"):
            continue
        label = name[len("lullaby-"):-len(".ko")]
        release, _, kind = parse_label(label)
        vm_path = os.path.join(args.ko_dir, "lullaby-%s.vermagic" % label)
        modules.append({
            "label": label,
            "release": release,
            "kind": kind,
            "ko": os.path.join(args.ko_dir, name),
            "vermagic": read_vermagic(vm_path),
        })

    if not modules:
        print("no lullaby-*.ko files found in %s" % args.ko_dir, file=sys.stderr)
        return 1

    modules.sort(key=lambda m: version_key(m["label"], m["kind"]))

    staging = os.path.join(args.out, "package")
    ko_out = os.path.join(staging, "ko")
    shutil.rmtree(staging, ignore_errors=True)
    os.makedirs(ko_out, exist_ok=True)

    shutil.copy2(args.launcher, os.path.join(staging, "Launch.sh"))
    os.chmod(os.path.join(staging, "Launch.sh"), 0o755)

    with open(args.readme, "r", encoding="utf-8") as fh:
        readme = fh.read()
    readme = readme.replace("@COUNT@", str(len(modules)))
    readme = readme.replace("@DATE@", datetime.date.today().isoformat())
    with open(os.path.join(staging, "README.txt"), "w", encoding="utf-8") as fh:
        fh.write(readme)

    manifest_lines = [
        "# Lullaby kernel module manifest",
        "# format: release|file|kind|vermagic",
        "# kind: nongki, gki, f22",
    ]
    for mod in modules:
        target = os.path.join(ko_out, "lullaby-%s.ko" % mod["label"])
        shutil.copy2(mod["ko"], target)
        manifest_lines.append("%s|ko/lullaby-%s.ko|%s|%s" % (
            mod["release"], mod["label"], mod["kind"], mod["vermagic"]))
    with open(os.path.join(staging, "manifest.txt"), "w", encoding="utf-8") as fh:
        fh.write("\n".join(manifest_lines) + "\n")

    zip_path = os.path.join(args.out, args.zip_name)
    with zipfile.ZipFile(zip_path, "w", zipfile.ZIP_DEFLATED) as zf:
        for root, _dirs, files in os.walk(staging):
            for name in sorted(files):
                full = os.path.join(root, name)
                arc = os.path.relpath(full, staging)
                info = zipfile.ZipInfo(arc)
                info.date_time = (2026, 1, 1, 0, 0, 0)
                info.compress_type = zipfile.ZIP_DEFLATED
                info.create_system = 3  # Unix, so external_attr carries the mode
                mode = 0o755 if arc == "Launch.sh" else 0o644
                info.external_attr = (0o100000 | mode) << 16
                with open(full, "rb") as src, zf.open(info, "w") as dst:
                    shutil.copyfileobj(src, dst)

    print("packaged %d modules" % len(modules))
    print("zip: %s" % zip_path)
    for mod in modules:
        print("  %-24s %-6s %s" % (mod["release"], mod["kind"], mod["vermagic"]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
