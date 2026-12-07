# s2q-image

Turns a **Steam Frame recovery image** into a **Steam2Quest runtime bundle**:
a tarball of the Frame's aarch64 SteamOS root filesystem that the Steam2Quest
app installs on a Meta Quest.

Steam2Quest does not ship any Valve software. You download the recovery image
from Valve yourself and run this tool on your own copy.

## Requirements

- Python 3.9 or newer (standard library only)
- Linux, plus **one** of:
  - root, so the btrfs partition can be loop-mounted (fastest, keeps file ownership), or
  - `btrfs-progs`: `btrfs restore` unpacks the filesystem without root or mounting
    (Debian/Ubuntu: `sudo apt install btrfs-progs`; openSUSE: `sudo zypper install btrfsprogs`).
    The tool also finds it in `/usr/sbin`, which isn't on a normal user's PATH everywhere
  Some images (the Frame's, for one) have compressed files that `btrfs restore`
  can't unpack. The tool notices and stops; run it with sudo instead.
- About 15 GB of free space for temporary files (`--workdir` moves them)
- `zstd`, only if your image is `.zst`

Windows users can run it inside WSL2. macOS can't read btrfs, so use a Linux VM.

## Use

```bash
# What's in the image? (reads only the partition table + root superblock)
python3 -m s2q_image info steamframe-oobe-repair-*.img.bz2

# Build the bundle (auto: loop-mount if root, otherwise btrfs restore)
python3 -m s2q_image bundle steamframe-oobe-repair-*.img.bz2 -o steamframe-runtime.tar.gz

# Copy it to the headset
adb push steamframe-runtime.tar.gz /sdcard/Download/
```

Other commands:

| Command | What it does |
|---|---|
| `extract IMAGE -o rootfs-A.img` | Copy one partition out as a raw btrfs image |
| `bundle rootfs-A.img -o ...` | Build a bundle from an already extracted partition |
| `manifest BUNDLE` | Print a bundle's `manifest.json` |

Useful `bundle` options: `--sha256` records the input's SHA-256 in the
manifest, `--expect-sha256 HEX` fails on a mismatch, `--trim PATH` leaves out
more of the tree, `--no-trim` keeps everything, and `--force` bundles even if
the tree doesn't look like aarch64 SteamOS.

## What it does

1. Detects the compression format from the file's magic bytes (`.img`, bzip2,
   gzip, xz, zip, or zstd) and streams the image forward. It never decompresses
   the whole image to disk.
2. Parses the GPT and checks both CRC32s. The Frame image has `esp`, `efi-A`,
   `rootfs-A`, `var-A` and `home` partitions. Their starts are not
   MiB-aligned, so offsets are computed from the table, not hard-coded.
3. Copies `rootfs-A` out and checks for the btrfs superblock magic.
4. Unpacks the filesystem by loop-mounting it read-only, or with
   `btrfs restore -x -m -S -i`.
5. Reads `os-release` and the ELF header of `/usr/bin/bash`. It refuses
   anything that isn't aarch64. A Steam Deck image is x86-64 and would never
   run on a Quest.
6. Writes `manifest.json` (always the first tar member) followed by `rootfs/`.

By default the contents of `/usr/lib/firmware`, `/usr/lib/modules` and `/boot`
are left out. They only serve the Frame's own kernel and hardware, which the
Quest replaces. The empty directories are kept.

## Bundle format (v1)

```
manifest.json
rootfs/…
```

`manifest.json` fields: `format` (`steam2quest-runtime`), `format_version`,
`created_by`, `created_at`, `arch`, `os_release` (all key/value pairs),
`description`, `source` (file name, partition, filesystem label/UUID, optional
SHA-256), `unpack_method` (`mount`|`restore`), `ownership`
(`preserved`|`normalized-root`), `trimmed`, `rootfs_bytes` and
`rootfs_entries`. The app checks `rootfs_bytes` against free space before
unpacking.

Without root, `btrfs restore` cannot set file owners, so every file in the
bundle is recorded as owned by root. That does not matter on the Quest:
PRoot shows the guest whatever owner it is told to. Hard links also become
separate copies.

## Tests

```bash
python3 -m unittest discover -s tests -v
```

The end-to-end tests build a real btrfs filesystem with `mkfs.btrfs --rootdir`,
wrap it in a GPT laid out like the Frame image, and compress it with bzip2.
They are skipped when btrfs-progs is not installed.
