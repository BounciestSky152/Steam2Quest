"""From recovery image to Steam2Quest runtime bundle.

Bundle layout (a tar, gzip-compressed by default)::

    manifest.json        always the first member, so it can be read cheaply
    rootfs/...           the Frame's root filesystem

The Android app reads ``manifest.json``, checks free space against
``rootfs_bytes``, and unpacks ``rootfs/`` into its private storage.
"""

from __future__ import annotations

import datetime as _dt
import io
import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
from dataclasses import asdict, dataclass, field
from typing import Dict, List, Optional

from . import __version__
from . import btrfs
from .gpt import Partition, PartitionTable, read_partition_table
from .rootfs import describe, detect_arch, inspect_gpu, read_os_release
from .source import ImageError, ImageSource, Progress, detect_compression

BUNDLE_FORMAT = "steam2quest-runtime"
BUNDLE_FORMAT_VERSION = 1

# Paths (inside the guest) whose *contents* are left out of the bundle by
# default. They only matter to the Frame's own kernel and hardware, which the
# Quest replaces, and together they are a large share of the image.
DEFAULT_TRIM = [
    "/usr/lib/firmware",
    "/usr/lib/modules",
    "/boot",
]


def log(msg: str) -> None:
    sys.stderr.write(msg + "\n")
    sys.stderr.flush()


# ---------------------------------------------------------------------------
# Partition extraction
# ---------------------------------------------------------------------------

@dataclass
class ExtractResult:
    table: Optional[PartitionTable]
    partition: Optional[Partition]
    fs: Optional[btrfs.BtrfsInfo]
    path: str
    image_sha256: Optional[str] = None


def is_partition_image(path: str) -> bool:
    """True if ``path`` is an uncompressed btrfs filesystem image."""
    return detect_compression(path) == "none" and btrfs.probe_file(path) is not None


def extract_partition(image: str, out_path: str, name: str = "rootfs-A",
                      sha256: bool = False, progress: bool = True) -> ExtractResult:
    with ImageSource(image, sha256=sha256) as src:
        table = read_partition_table(src)
        if not table.header_crc_ok or not table.entries_crc_ok:
            raise ImageError(
                "the image's partition table fails its checksum; the download is "
                "probably corrupt or incomplete"
            )
        part = table.find(name) if name != "auto" else table.find_root()
        if part is None:
            names = ", ".join(p.name or f"#{p.index}" for p in table.partitions)
            raise ImageError(f"no partition named {name!r} (partitions: {names})")
        src.skip_to(part.offset)
        with open(out_path, "wb") as out:
            src.copy_to(out, part.size, Progress(f"extracting {part.name}", progress))
        digest = src.finish_hash() if sha256 else None
    fs = btrfs.probe_file(out_path)
    return ExtractResult(table=table, partition=part, fs=fs, path=out_path,
                         image_sha256=digest)


def probe_image(image: str, probe_root: bool = True, name: str = "rootfs-A"):
    """Partition table plus (optionally) the root partition's btrfs superblock."""
    with ImageSource(image) as src:
        table = read_partition_table(src)
        fs = None
        part = table.find(name) if name != "auto" else table.find_root()
        if probe_root and part is not None:
            src.skip_to(part.offset)
            head = src.read_exact(btrfs.SUPERBLOCK_OFFSET + btrfs.SUPERBLOCK_LEN)
            fs = btrfs.probe_bytes(head)
    return table, part, fs


# ---------------------------------------------------------------------------
# Unpacking the filesystem
# ---------------------------------------------------------------------------

class Unpacked:
    """An unpacked filesystem tree; ``close()`` undoes the unpack."""

    def __init__(self, root: str, method: str, cleanup, data_errors: int = 0):
        self.root = root
        self.method = method
        self._cleanup = cleanup
        # Files whose contents could not be unpacked (btrfs restore only).
        self.data_errors = data_errors

    def close(self) -> None:
        if self._cleanup:
            self._cleanup()
            self._cleanup = None

    def __enter__(self) -> "Unpacked":
        return self

    def __exit__(self, *exc) -> None:
        self.close()


# Some distributions (openSUSE, for one) keep admin tools such as btrfs in
# sbin directories that are not on a normal user's PATH.
SBIN_DIRS = ("/usr/sbin", "/sbin", "/usr/local/sbin")

BTRFS_MISSING = (
    "the 'btrfs' program is needed to unpack the filesystem without mounting "
    "it. Install it (package btrfs-progs; btrfsprogs on openSUSE), or run as "
    "root so the image can be loop-mounted"
)


def find_tool(name: str, extra_dirs=SBIN_DIRS) -> Optional[str]:
    """Like shutil.which, but also looks in the sbin directories."""
    exe = shutil.which(name)
    if exe:
        return exe
    for d in extra_dirs:
        path = os.path.join(d, name)
        if os.path.isfile(path) and os.access(path, os.X_OK):
            return path
    return None


def _can_mount() -> bool:
    return os.geteuid() == 0 and find_tool("mount") is not None


def _try_mount(fs_image: str, workdir: str) -> Optional[Unpacked]:
    if not _can_mount():
        return None
    mnt = tempfile.mkdtemp(prefix="mnt-", dir=workdir)
    r = subprocess.run(["mount", "-o", "loop,ro", "-t", "btrfs", fs_image, mnt],
                       capture_output=True, text=True)
    if r.returncode != 0:
        os.rmdir(mnt)
        log(f"note: loop mount failed ({r.stderr.strip() or r.returncode}); "
            "falling back to 'btrfs restore'")
        return None

    def cleanup():
        subprocess.run(["umount", mnt], check=False)
        try:
            os.rmdir(mnt)
        except OSError:
            pass

    return Unpacked(mnt, "mount", cleanup)


# What 'btrfs restore' says when it can't set an owner or an extended attribute.
# Without root it can't set either, and btrfs.* properties only exist on btrfs:
# none of that loses file contents.
_RESTORE_HARMLESS = ("failed to change owner", "setting extended attribute")


def classify_restore_errors(lines: List[str]):
    """Splits btrfs restore's error output into (content errors, number of
    harmless owner/attribute errors, number of files it failed to copy)."""
    content, harmless, files = [], 0, 0
    for line in lines:
        if any(h in line for h in _RESTORE_HARMLESS):
            harmless += 1
            continue
        content.append(line)
        if "copying data for" in line:
            files += 1
    return content, harmless, files or len(content)


def _restore(fs_image: str, workdir: str, keep: bool) -> Unpacked:
    exe = find_tool("btrfs")
    if exe is None:
        raise ImageError(BTRFS_MISSING)
    out = tempfile.mkdtemp(prefix="rootfs-", dir=workdir)
    log("unpacking the filesystem with 'btrfs restore' (this takes a while)...")
    # -x xattrs, -m owner/mode/times, -S symlinks, -i keep going past errors.
    # It asks before going on with a file that has very many extents: answer yes.
    r = subprocess.run([exe, "restore", "-x", "-m", "-S", "-i", fs_image, out],
                       input="y\n" * 100000, capture_output=True, text=True)
    content, harmless, failed = classify_restore_errors(
        [l for l in r.stderr.splitlines() if l.strip()])
    if r.returncode != 0:
        log(f"warning: btrfs restore exited with status {r.returncode}")
    if harmless:
        log(f"btrfs restore could not set {harmless} owners or attributes "
            "(expected without root; the bundle doesn't need them)")
    for line in content[:20]:
        log(f"  btrfs: {line}")
    if len(content) > 20:
        log(f"  ... and {len(content) - 20} more lines")

    def cleanup():
        if not keep:
            shutil.rmtree(out, ignore_errors=True)

    return Unpacked(out, "restore", cleanup, data_errors=failed)


def unpack(fs_image: str, workdir: str, method: str = "auto",
           keep: bool = False) -> Unpacked:
    if method in ("auto", "mount"):
        u = _try_mount(fs_image, workdir)
        if u is not None:
            return u
        if method == "mount":
            raise ImageError("could not loop-mount the filesystem (needs root and loop devices)")
    return _restore(fs_image, workdir, keep)


# ---------------------------------------------------------------------------
# Bundle writing
# ---------------------------------------------------------------------------

@dataclass
class BundleManifest:
    format: str = BUNDLE_FORMAT
    format_version: int = BUNDLE_FORMAT_VERSION
    created_by: str = f"s2q-image {__version__}"
    created_at: str = ""
    arch: str = ""
    os_release: Dict[str, str] = field(default_factory=dict)
    description: str = ""
    source: Dict[str, object] = field(default_factory=dict)
    unpack_method: str = ""
    ownership: str = ""  # "preserved" or "normalized-root"
    trimmed: List[str] = field(default_factory=list)
    rootfs_bytes: int = 0
    rootfs_entries: int = 0
    gpu: Dict[str, object] = field(default_factory=dict)


def _tree_stats(root: str, trim: List[str]):
    total = 0
    entries = 0
    for dirpath, dirnames, filenames in os.walk(root):
        r = os.path.relpath(dirpath, root)
        rel = "/" if r == "." else "/" + r.replace(os.sep, "/")
        if rel != "/" and any(rel == t or rel.startswith(t + "/") for t in trim):
            dirnames[:] = []
            continue
        entries += len(dirnames) + len(filenames)
        for fn in filenames:
            try:
                st = os.lstat(os.path.join(dirpath, fn))
            except OSError:
                continue
            if not os.path.islink(os.path.join(dirpath, fn)):
                total += st.st_size
    return total, entries


def write_bundle(root: str, out_path: str, manifest: BundleManifest,
                 trim: List[str], normalize_owner: bool,
                 compress: str = "gzip") -> None:
    trim = sorted({t.rstrip("/") for t in trim if t.strip("/")})
    manifest.trimmed = trim
    manifest.rootfs_bytes, manifest.rootfs_entries = _tree_stats(root, trim)
    manifest.ownership = "normalized-root" if normalize_owner else "preserved"

    def filt(ti: tarfile.TarInfo) -> Optional[tarfile.TarInfo]:
        guest = ti.name[len("rootfs"):] or "/"
        for t in trim:
            if guest.startswith(t + "/"):
                return None
        if normalize_owner:
            ti.uid = ti.gid = 0
            ti.uname = ti.gname = "root"
        return ti

    mode = "w:gz" if compress == "gzip" else "w"
    kwargs = {"compresslevel": 3} if compress == "gzip" else {}
    tmp = out_path + ".part"
    with tarfile.open(tmp, mode, format=tarfile.PAX_FORMAT, **kwargs) as tar:
        data = json.dumps(asdict(manifest), indent=2, sort_keys=True).encode() + b"\n"
        ti = tarfile.TarInfo("manifest.json")
        ti.size = len(data)
        ti.mode = 0o644
        ti.uname = ti.gname = "root"
        ti.mtime = int(_dt.datetime.now().timestamp())
        tar.addfile(ti, io.BytesIO(data))
        log(f"writing {out_path} ...")
        tar.add(root, arcname="rootfs", recursive=True, filter=filt)
    os.replace(tmp, out_path)


def read_bundle_manifest(path: str) -> dict:
    with tarfile.open(path, "r:*") as tar:
        first = tar.next()
        if first is None or first.name != "manifest.json":
            raise ImageError(f"{path} is not a Steam2Quest runtime bundle")
        f = tar.extractfile(first)
        assert f is not None
        return json.load(f)


def _give_to_sudo_user(path: str) -> None:
    """Under sudo, hands the output to the user who ran sudo."""
    uid, gid = os.environ.get("SUDO_UID"), os.environ.get("SUDO_GID")
    if os.geteuid() == 0 and uid and gid:
        try:
            os.chown(path, int(uid), int(gid))
        except (OSError, ValueError):
            pass


# ---------------------------------------------------------------------------
# The whole pipeline
# ---------------------------------------------------------------------------

def build_bundle(input_path: str, out_path: str, partition: str = "rootfs-A",
                 method: str = "auto", trim: Optional[List[str]] = None,
                 compress: str = "gzip", workdir: Optional[str] = None,
                 keep_work: bool = False, force: bool = False,
                 sha256: bool = False, expect_sha256: Optional[str] = None,
                 progress: bool = True) -> BundleManifest:
    trim = DEFAULT_TRIM if trim is None else trim
    # Say so now, not after the long extraction.
    if method == "restore" or (method == "auto" and not _can_mount()):
        if find_tool("btrfs") is None:
            raise ImageError(BTRFS_MISSING)
    workdir = workdir or os.path.dirname(os.path.abspath(out_path))
    os.makedirs(workdir, exist_ok=True)
    work = tempfile.mkdtemp(prefix="s2q-work-", dir=workdir)
    manifest = BundleManifest(
        created_at=_dt.datetime.now(_dt.timezone.utc).replace(microsecond=0).isoformat()
    )
    try:
        source: Dict[str, object] = {"file": os.path.basename(input_path)}
        if is_partition_image(input_path):
            fs_image = input_path
            fs = btrfs.probe_file(fs_image)
            source["kind"] = "partition-image"
        else:
            fs_image = os.path.join(work, f"{partition}.img")
            log(f"reading partition table of {input_path} ...")
            res = extract_partition(input_path, fs_image, partition,
                                    sha256=sha256 or bool(expect_sha256),
                                    progress=progress)
            fs = res.fs
            assert res.partition is not None
            source.update({
                "kind": "disk-image",
                "compression": detect_compression(input_path),
                "partition": res.partition.name,
                "partition_bytes": res.partition.size,
            })
            if res.image_sha256:
                source["sha256"] = res.image_sha256
                if expect_sha256 and res.image_sha256.lower() != expect_sha256.lower():
                    raise ImageError(
                        f"SHA-256 mismatch: got {res.image_sha256}, "
                        f"expected {expect_sha256}"
                    )
        if fs is None:
            raise ImageError("the root partition is not a btrfs filesystem")
        source.update({"filesystem": "btrfs", "fs_label": fs.label, "fs_uuid": fs.fsid})
        manifest.source = source

        with unpack(fs_image, work, method, keep=keep_work) as tree:
            manifest.unpack_method = tree.method
            if tree.data_errors:
                msg = (f"'btrfs restore' could not unpack {tree.data_errors} files: it fails on "
                       "some of this image's compressed data, so the bundle would be broken. "
                       "Run the same command with sudo instead. As root the tool loop-mounts "
                       "the image and your kernel reads it, as the Frame does")
                if not force:
                    raise ImageError(msg)
                log(f"warning: {msg}")
            manifest.os_release = read_os_release(tree.root)
            manifest.arch = detect_arch(tree.root) or "unknown"
            manifest.description = describe(manifest.os_release)
            log(f"found: {manifest.description} ({manifest.arch})")

            problems = []
            if not manifest.os_release:
                problems.append("no os-release file was found in the filesystem")
            if manifest.arch != "aarch64":
                problems.append(
                    f"the userland is {manifest.arch}, not aarch64 "
                    "(a Steam Deck image will not run on a Quest)"
                )
            if manifest.os_release.get("ID") not in (None, "steamos"):
                problems.append(f"the OS is {manifest.os_release.get('ID')!r}, not SteamOS")
            if problems and not force:
                raise ImageError("; ".join(problems) + " (use --force to bundle anyway)")
            for p in problems:
                log(f"warning: {p}")
            if manifest.os_release.get("VARIANT_ID") not in (None, "vr"):
                log(f"note: VARIANT_ID is {manifest.os_release.get('VARIANT_ID')!r}; "
                    "Steam Frame images report 'vr'")
            manifest.gpu = inspect_gpu(tree.root)
            if not manifest.gpu["turnip"]:
                log("GPU: no Turnip Vulkan driver in the image; the app's own build will be used")
            elif manifest.gpu["turnip_kgsl"]:
                log("GPU: the image's Turnip supports KGSL, so it can drive the Quest's GPU")
            else:
                log("GPU: the image's Turnip is built for msm only (no KGSL); "
                    "the app's own Turnip build will be used on the Quest")
            log(f"GPU: OpenGL through Zink {'available' if manifest.gpu['zink'] else 'not found'}")

            normalize = tree.method == "restore" and os.geteuid() != 0
            write_bundle(tree.root, out_path, manifest, trim, normalize, compress)
            _give_to_sudo_user(out_path)
    finally:
        if not keep_work:
            shutil.rmtree(work, ignore_errors=True)
        else:
            log(f"kept work files in {work}")
    return manifest
