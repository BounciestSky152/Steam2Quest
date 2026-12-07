"""Just enough btrfs to recognise a filesystem image and read its label."""

from __future__ import annotations

import struct
import uuid
from dataclasses import dataclass
from typing import Optional

SUPERBLOCK_OFFSET = 0x10000
SUPERBLOCK_LEN = 0x1000
MAGIC = b"_BHRfS_M"
MAGIC_OFFSET = 0x40  # within the superblock


@dataclass
class BtrfsInfo:
    fsid: str
    label: str
    generation: int
    total_bytes: int
    bytes_used: int
    sectorsize: int
    nodesize: int


def parse_superblock(sb: bytes) -> Optional[BtrfsInfo]:
    """Parse a 4 KiB btrfs superblock; ``None`` if it is not one."""
    if len(sb) < 0x22B or sb[MAGIC_OFFSET:MAGIC_OFFSET + 8] != MAGIC:
        return None
    fsid = str(uuid.UUID(bytes=sb[0x20:0x30]))
    generation, = struct.unpack_from("<Q", sb, 0x48)
    total_bytes, bytes_used = struct.unpack_from("<QQ", sb, 0x70)
    sectorsize, nodesize = struct.unpack_from("<II", sb, 0x90)
    label = sb[0x12B:0x12B + 256].split(b"\0", 1)[0].decode("utf-8", "replace")
    return BtrfsInfo(
        fsid=fsid,
        label=label,
        generation=generation,
        total_bytes=total_bytes,
        bytes_used=bytes_used,
        sectorsize=sectorsize,
        nodesize=nodesize,
    )


def probe_file(path: str) -> Optional[BtrfsInfo]:
    with open(path, "rb") as f:
        f.seek(SUPERBLOCK_OFFSET)
        return parse_superblock(f.read(SUPERBLOCK_LEN))


def probe_bytes(data: bytes) -> Optional[BtrfsInfo]:
    """Probe the start of a partition (needs at least 68 KiB of it)."""
    return parse_superblock(data[SUPERBLOCK_OFFSET:SUPERBLOCK_OFFSET + SUPERBLOCK_LEN])
