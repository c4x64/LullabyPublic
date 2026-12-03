#!/usr/bin/env python3
"""Generate the GitHub Actions matrix for the Lullaby kernel-module builds.

The version map is the single source of truth.  Every stable version gets a
generic non-GKI build; each GKI series also gets one ACK build; the Samsung
F22 (SM-E225F) gets one exact build using its captured config and localversion.

Output is the JSON object expected by strategy.matrix: {"include": [...]}.
"""

import argparse
import json
import sys

VERSIONS = {
    "3.18": [
        "3.18.14", "3.18.31", "3.18.35", "3.18.48", "3.18.71",
        "3.18.91", "3.18.102", "3.18.120", "3.18.140",
    ],
    "4.4": [
        "4.4.21", "4.4.78", "4.4.83", "4.4.100", "4.4.110",
        "4.4.117", "4.4.124", "4.4.142", "4.4.153", "4.4.167",
        "4.4.177", "4.4.192", "4.4.210", "4.4.228", "4.4.240",
        "4.4.260", "4.4.302",
    ],
    "4.9": [
        "4.9.96", "4.9.111", "4.9.117", "4.9.140", "4.9.148",
        "4.9.168", "4.9.186", "4.9.198", "4.9.210", "4.9.237",
        "4.9.253", "4.9.277", "4.9.290", "4.9.307", "4.9.316",
        "4.9.337",
    ],
    "4.14": [
        "4.14.42", "4.14.83", "4.14.117", "4.14.141", "4.14.150",
        "4.14.157", "4.14.168", "4.14.180", "4.14.186", "4.14.190",
        "4.14.202", "4.14.221", "4.14.258", "4.14.277", "4.14.290",
        "4.14.302", "4.14.315", "4.14.336",
    ],
    "4.19": [
        "4.19.81", "4.19.107", "4.19.113", "4.19.127", "4.19.140",
        "4.19.157", "4.19.177", "4.19.191", "4.19.208", "4.19.232",
        "4.19.256", "4.19.277", "4.19.290", "4.19.307", "4.19.314",
    ],
    "5.4": [
        "5.4.61", "5.4.86", "5.4.101", "5.4.110", "5.4.142",
        "5.4.147", "5.4.165", "5.4.179", "5.4.192", "5.4.210",
        "5.4.228", "5.4.247", "5.4.260", "5.4.276",
    ],
    "5.10": [
        "5.10.43", "5.10.66", "5.10.81", "5.10.101", "5.10.107",
        "5.10.117", "5.10.136", "5.10.149", "5.10.157", "5.10.168",
        "5.10.177", "5.10.185", "5.10.198", "5.10.209", "5.10.218",
    ],
    "5.15": [
        "5.15.41", "5.15.61", "5.15.74", "5.15.86", "5.15.94",
        "5.15.104", "5.15.110", "5.15.123", "5.15.131", "5.15.137",
        "5.15.148", "5.15.153", "5.15.160",
    ],
    "6.1": [
        "6.1.21", "6.1.25", "6.1.33", "6.1.38", "6.1.43",
        "6.1.50", "6.1.57", "6.1.63", "6.1.68", "6.1.75",
        "6.1.80", "6.1.86", "6.1.92",
    ],
    "6.6": [
        "6.6.2", "6.6.7", "6.6.13", "6.6.17", "6.6.21",
        "6.6.25", "6.6.30", "6.6.32",
    ],
    "6.12": [
        "6.12.1", "6.12.3",
    ],
}

# Android GKI (ACK) branches.  One build per series; the listed stable
# versions in VERSIONS are still built separately as generic non-GKI modules.
GKI = [
    ("5.4", "android11-5.4-lts"),
    ("5.10", "android12-5.10-lts"),
    ("5.15", "android13-5.15-lts"),
    ("6.1", "android14-6.1-lts"),
    ("6.6", "android15-6.6-lts"),
    ("6.12", "android16-6.12-lts"),
]

F22 = {
    "label": "4.14.186-27270957",
    "version": "4.14.186-27270957",
    "series": "4.14",
    "kind": "f22",
    "ref": "android-4.14-stable",
    "toolchain": "clang11",
    "runner": "ubuntu-22.04",
}


def entry(version, series, kind, ref, toolchain="gcc"):
    return {
        "label": version,
        "version": version,
        "series": series,
        "kind": kind,
        "ref": ref,
        "toolchain": toolchain,
        "runner": "ubuntu-22.04",
    }


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--series", default="all",
                        help="'all' or comma-separated series, e.g. 4.14,5.10")
    parser.add_argument("--sample", action="store_true",
                        help="build only the latest version of each selected series")
    parser.add_argument("--no-gki", action="store_true")
    parser.add_argument("--no-f22", action="store_true")
    args = parser.parse_args()

    if args.series == "all":
        selected = None
    else:
        selected = {s.strip() for s in args.series.split(",") if s.strip()}
        unknown = selected - set(VERSIONS)
        if unknown:
            parser.error("unknown series: %s" % ", ".join(sorted(unknown)))

    entries = []
    for series, versions in VERSIONS.items():
        if selected is not None and series not in selected:
            continue
        chosen = versions[-1:] if args.sample else versions
        for version in chosen:
            entries.append(entry(version, series, "nongki", "v" + version))

    if not args.no_gki:
        for series, branch in GKI:
            if selected is not None and series not in selected:
                continue
            entries.append(entry(series + "-gki", series, "gki", branch))

    if not args.no_f22:
        if selected is None or "4.14" in selected:
            entries.append(dict(F22))

    json.dump({"include": entries}, sys.stdout, separators=(",", ":"))
    sys.stdout.write("\n")


if __name__ == "__main__":
    main()
