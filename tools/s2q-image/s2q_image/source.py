"""Forward-only access to a (possibly compressed) disk image.

Recovery images are several GiB and are usually shipped compressed, so the
reader never seeks backwards: it reads the partition table from the start of
the stream, then skips forward to the partition it wants and copies it out.
Plain files use real seeks; compressed streams skip by decompressing and
discarding.
"""

from __future__ import annotations

import bz2
import gzip
import hashlib
import io
import lzma
import os
import shutil
import subprocess
import sys
import zipfile
from typing import BinaryIO, Callable, Optional

CHUNK = 4 * 1024 * 1024

MAGIC_BZ2 = b"BZh"
MAGIC_GZIP = b"\x1f\x8b"
MAGIC_ZIP = b"PK\x03\x04"
MAGIC_XZ = b"\xfd7zXZ\x00"
MAGIC_ZSTD = b"\x28\xb5\x2f\xfd"


class ImageError(Exception):
    """The input is not something this tool can read."""


class _HashingReader(io.RawIOBase):
    """Wraps a binary file and hashes every byte read through it."""

    def __init__(self, raw: BinaryIO, hasher):
        self._raw = raw
        self._hasher = hasher

    def readable(self) -> bool:
        return True

    def readinto(self, b) -> int:
        data = self._raw.read(len(b))
        n = len(data)
        b[:n] = data
        self._hasher.update(data)
        return n

    def close(self) -> None:
        self._raw.close()
        super().close()


def detect_compression(path: str) -> str:
    with open(path, "rb") as f:
        head = f.read(8)
    if head.startswith(MAGIC_BZ2):
        return "bzip2"
    if head.startswith(MAGIC_GZIP):
        return "gzip"
    if head.startswith(MAGIC_ZIP):
        return "zip"
    if head.startswith(MAGIC_XZ):
        return "xz"
    if head.startswith(MAGIC_ZSTD):
        return "zstd"
    return "none"


def _pick_zip_member(zf: zipfile.ZipFile) -> zipfile.ZipInfo:
    members = [m for m in zf.infolist() if not m.is_dir()]
    images = [m for m in members if m.filename.lower().endswith((".img", ".raw"))]
    candidates = images or members
    if not candidates:
        raise ImageError("zip archive is empty")
    # The recovery zip holds a single disk image; take the largest just in case.
    return max(candidates, key=lambda m: m.file_size)


class ImageSource:
    """A forward-only byte stream over a disk image.

    ``pos`` is the offset in the *uncompressed* image.
    """

    def __init__(self, path: str, sha256: bool = False):
        self.path = path
        self.compression = detect_compression(path)
        self.pos = 0
        self._proc: Optional[subprocess.Popen] = None
        self._hasher = hashlib.sha256() if sha256 else None
        self._raw_file: Optional[BinaryIO] = None
        self._stream: BinaryIO = self._open()

    # -- opening -----------------------------------------------------------

    def _open_raw(self) -> BinaryIO:
        f = open(self.path, "rb")
        self._raw_file = f
        if self._hasher is not None:
            return io.BufferedReader(_HashingReader(f, self._hasher), CHUNK)
        return f

    def _open(self) -> BinaryIO:
        c = self.compression
        if c == "none":
            return self._open_raw()
        if c == "bzip2":
            return bz2.BZ2File(self._open_raw())
        if c == "gzip":
            return gzip.GzipFile(fileobj=self._open_raw())
        if c == "xz":
            return lzma.LZMAFile(self._open_raw())
        if c == "zip":
            if self._hasher is not None:
                # zipfile needs to seek in the archive; hash it separately.
                self._hash_whole_file()
            zf = zipfile.ZipFile(self.path)
            member = _pick_zip_member(zf)
            return zf.open(member)
        if c == "zstd":
            exe = shutil.which("zstd")
            if exe is None:
                raise ImageError(
                    "image is zstd-compressed and the 'zstd' program was not found; "
                    "install zstd or decompress the image first"
                )
            if self._hasher is not None:
                self._hash_whole_file()
            self._proc = subprocess.Popen(
                [exe, "-dc", "--", self.path], stdout=subprocess.PIPE
            )
            assert self._proc.stdout is not None
            return self._proc.stdout
        raise ImageError(f"unsupported compression: {c}")

    def _hash_whole_file(self) -> None:
        assert self._hasher is not None
        with open(self.path, "rb") as f:
            for chunk in iter(lambda: f.read(CHUNK), b""):
                self._hasher.update(chunk)
        self._hasher_done = True

    @property
    def seekable(self) -> bool:
        return self.compression == "none" and self._hasher is None

    # -- reading -----------------------------------------------------------

    def read_exact(self, n: int) -> bytes:
        parts = []
        remaining = n
        while remaining:
            data = self._stream.read(remaining)
            if not data:
                raise ImageError(
                    f"image ended early: wanted {n} bytes at offset {self.pos}"
                )
            parts.append(data)
            remaining -= len(data)
        self.pos += n
        return b"".join(parts)

    def skip_to(self, offset: int) -> None:
        if offset < self.pos:
            raise ImageError(
                f"cannot go back to offset {offset} (already at {self.pos})"
            )
        if self.seekable:
            self._stream.seek(offset)
            self.pos = offset
            return
        remaining = offset - self.pos
        while remaining:
            data = self._stream.read(min(CHUNK, remaining))
            if not data:
                raise ImageError(f"image ended before offset {offset}")
            remaining -= len(data)
            self.pos += len(data)

    def copy_to(
        self,
        out: BinaryIO,
        length: int,
        progress: Optional[Callable[[int, int], None]] = None,
    ) -> None:
        done = 0
        while done < length:
            data = self._stream.read(min(CHUNK, length - done))
            if not data:
                raise ImageError(
                    f"image ended early while copying ({done} of {length} bytes)"
                )
            out.write(data)
            done += len(data)
            self.pos += len(data)
            if progress:
                progress(done, length)

    def finish_hash(self) -> Optional[str]:
        """Read the rest of the input so the SHA-256 covers the whole file."""
        if self._hasher is None:
            return None
        if not getattr(self, "_hasher_done", False):
            while self._stream.read(CHUNK):
                pass
        return self._hasher.hexdigest()

    def close(self) -> None:
        try:
            self._stream.close()
        finally:
            if self._raw_file is not None:
                self._raw_file.close()
            if self._proc is not None:
                self._proc.wait()

    def __enter__(self) -> "ImageSource":
        return self

    def __exit__(self, *exc) -> None:
        self.close()


class Progress:
    """Prints a coarse progress line to stderr."""

    def __init__(self, label: str, enabled: bool = True):
        self.label = label
        self.enabled = enabled and sys.stderr.isatty()
        self._last = -1

    def __call__(self, done: int, total: int) -> None:
        if not self.enabled or total <= 0:
            return
        pct = done * 100 // total
        if pct != self._last:
            self._last = pct
            sys.stderr.write(
                f"\r{self.label}: {pct:3d}% ({done // (1 << 20)} / {total // (1 << 20)} MiB)"
            )
            if done >= total:
                sys.stderr.write("\n")
            sys.stderr.flush()


def human_size(n: int) -> str:
    size = float(n)
    for unit in ("B", "KiB", "MiB", "GiB", "TiB"):
        if size < 1024 or unit == "TiB":
            return f"{size:.1f} {unit}" if unit != "B" else f"{int(size)} B"
        size /= 1024
    return f"{n} B"


def file_size(path: str) -> int:
    return os.stat(path).st_size
