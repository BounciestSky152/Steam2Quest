"""Command-line interface: ``s2q-image info|extract|bundle|manifest``."""

from __future__ import annotations

import argparse
import json
import os
import sys
from dataclasses import asdict
from typing import List, Optional

from . import __version__
from .bundle import (DEFAULT_TRIM, build_bundle, extract_partition, probe_image,
                     read_bundle_manifest)
from .source import ImageError, human_size


def cmd_info(args) -> int:
    table, part, fs = probe_image(args.image, probe_root=not args.no_probe,
                                  name=args.partition)
    if args.json:
        out = {
            "sector_size": table.sector_size,
            "disk_guid": table.disk_guid,
            "header_crc_ok": table.header_crc_ok,
            "entries_crc_ok": table.entries_crc_ok,
            "partitions": [
                dict(asdict(p), offset=p.offset, size=p.size, type_name=p.type_name)
                for p in table.partitions
            ],
            "root_partition": part.name if part else None,
            "root_filesystem": asdict(fs) if fs else None,
        }
        print(json.dumps(out, indent=2))
        return 0

    print(f"GPT, {table.sector_size}-byte sectors, disk {table.disk_guid}")
    crc = "ok" if table.header_crc_ok and table.entries_crc_ok else "BAD"
    print(f"partition table checksums: {crc}")
    print(f"{'#':>2}  {'name':<12} {'offset':>14} {'size':>10}  type")
    for p in table.partitions:
        print(f"{p.index:>2}  {p.name:<12} {p.offset:>14} {human_size(p.size):>10}  "
              f"{p.type_name} ({p.type_guid})")
    if part is None:
        print(f"\nno partition named {args.partition!r}")
        return 1
    if args.no_probe:
        return 0
    if fs is None:
        print(f"\n{part.name}: not a btrfs filesystem")
        return 1
    print(f"\n{part.name}: btrfs, label {fs.label!r}, uuid {fs.fsid}, "
          f"{human_size(fs.bytes_used)} used of {human_size(fs.total_bytes)}")
    return 0


def cmd_extract(args) -> int:
    res = extract_partition(args.image, args.output, args.partition,
                            sha256=args.sha256, progress=not args.quiet)
    assert res.partition is not None
    print(f"wrote {args.output}: partition {res.partition.name}, "
          f"{human_size(res.partition.size)}")
    if res.fs:
        print(f"btrfs label {res.fs.label!r}, uuid {res.fs.fsid}")
    else:
        print("warning: the partition does not contain a btrfs filesystem")
    if res.image_sha256:
        print(f"image sha256: {res.image_sha256}")
    return 0


def cmd_bundle(args) -> int:
    trim: Optional[List[str]]
    if args.no_trim:
        trim = []
    else:
        trim = list(DEFAULT_TRIM) + [t if t.startswith("/") else "/" + t for t in args.trim]
    m = build_bundle(
        args.input, args.output, partition=args.partition, method=args.method,
        trim=trim, compress=args.compress, workdir=args.workdir,
        keep_work=args.keep_work, force=args.force, sha256=args.sha256,
        expect_sha256=args.expect_sha256, progress=not args.quiet,
    )
    size = os.stat(args.output).st_size
    print(f"wrote {args.output} ({human_size(size)})")
    print(f"  {m.description} [{m.arch}]")
    print(f"  root filesystem: {human_size(m.rootfs_bytes)} in {m.rootfs_entries} entries "
          f"(unpacked with {m.unpack_method}, ownership {m.ownership})")
    if m.trimmed:
        print(f"  left out: {', '.join(m.trimmed)}")
    print("next: copy it to the headset, e.g.\n"
          f"  adb push {args.output} /sdcard/Download/")
    return 0


def cmd_manifest(args) -> int:
    print(json.dumps(read_bundle_manifest(args.bundle), indent=2, sort_keys=True))
    return 0


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        prog="s2q-image",
        description="Turn a Steam Frame recovery image into a Steam2Quest runtime bundle.",
    )
    ap.add_argument("--version", action="version", version=f"%(prog)s {__version__}")
    sub = ap.add_subparsers(dest="command", required=True)

    p = sub.add_parser("info", help="show the image's partitions and root filesystem")
    p.add_argument("image")
    p.add_argument("--partition", default="rootfs-A",
                   help="root partition name, or 'auto' (default: rootfs-A)")
    p.add_argument("--no-probe", action="store_true",
                   help="only read the partition table (fast on compressed images)")
    p.add_argument("--json", action="store_true")
    p.set_defaults(func=cmd_info)

    p = sub.add_parser("extract", help="copy one partition out as a raw image")
    p.add_argument("image")
    p.add_argument("-o", "--output", required=True)
    p.add_argument("--partition", default="rootfs-A")
    p.add_argument("--sha256", action="store_true",
                   help="also print the SHA-256 of the input file")
    p.add_argument("-q", "--quiet", action="store_true")
    p.set_defaults(func=cmd_extract)

    p = sub.add_parser("bundle", help="build a runtime bundle for the Quest app")
    p.add_argument("input", help="recovery image (.img, .img.bz2, .img.zip, ...) "
                                 "or an already extracted rootfs partition image")
    p.add_argument("-o", "--output", default="steamframe-runtime.tar.gz")
    p.add_argument("--partition", default="rootfs-A")
    p.add_argument("--method", choices=["auto", "mount", "restore"], default="auto",
                   help="how to read the filesystem: loop-mount (root only) or "
                        "'btrfs restore' (no root needed); default: try mount first")
    p.add_argument("--compress", choices=["gzip", "none"], default="gzip")
    p.add_argument("--trim", action="append", default=[], metavar="PATH",
                   help="also leave out the contents of PATH (repeatable)")
    p.add_argument("--no-trim", action="store_true",
                   help=f"keep everything (default leaves out {', '.join(DEFAULT_TRIM)})")
    p.add_argument("--workdir", help="where to put temporary files "
                                     "(default: next to the output; needs ~15 GB)")
    p.add_argument("--keep-work", action="store_true")
    p.add_argument("--force", action="store_true",
                   help="bundle even if it does not look like an aarch64 SteamOS")
    p.add_argument("--sha256", action="store_true",
                   help="record the input file's SHA-256 in the manifest")
    p.add_argument("--expect-sha256", metavar="HEX",
                   help="fail unless the input file has this SHA-256")
    p.add_argument("-q", "--quiet", action="store_true")
    p.set_defaults(func=cmd_bundle)

    p = sub.add_parser("manifest", help="print a bundle's manifest")
    p.add_argument("bundle")
    p.set_defaults(func=cmd_manifest)
    return ap


def main(argv: Optional[List[str]] = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        return args.func(args)
    except ImageError as e:
        print(f"s2q-image: error: {e}", file=sys.stderr)
        return 2
    except OSError as e:
        print(f"s2q-image: error: {e}", file=sys.stderr)
        return 2
    except KeyboardInterrupt:
        return 130


if __name__ == "__main__":
    sys.exit(main())
