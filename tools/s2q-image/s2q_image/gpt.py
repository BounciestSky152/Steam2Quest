"""Minimal GUID Partition Table reader.

Only the primary header and entry array at the start of the disk are read, so
this works on a forward-only stream (see ``source.ImageSource``).
"""

from __future__ import annotations

import struct
import uuid
import zlib
from dataclasses import dataclass
from typing import List, Optional

from .source import ImageError, ImageSource

GPT_SIGNATURE = b"EFI PART"
HEADER_FMT = "<8sIIIIQQQQ16sQIII"
HEADER_LEN = struct.calcsize(HEADER_FMT)  # 92
ENTRY_FMT = "<16s16sQQQ72s"
ENTRY_MIN_LEN = struct.calcsize(ENTRY_FMT)  # 128

# Partition type GUIDs seen in SteamOS images. SteamOS uses the
# Discoverable Partitions Specification GUIDs inherited from the Steam Deck,
# so the Frame's aarch64 root partition carries the *x86-64* root type GUID.
KNOWN_TYPES = {
    "c12a7328-f81f-11d2-ba4b-00a0c93ec93b": "EFI system",
    "ebd0a0a2-b9e5-4433-87c0-68b6b72699c7": "Microsoft basic data",
    "4f68bce3-e8cd-4db1-96e7-fbcaf984b709": "Linux root (x86-64 GUID)",
    "b921b045-1df0-41c3-af44-4c6f280d3fae": "Linux root (aarch64)",
    "4d21b016-b534-45c2-a9fb-5c16e091fd2d": "Linux /var",
    "933ac7e1-2eb4-4f13-b844-0e14e2aef915": "Linux /home",
    "0fc63daf-8483-4772-8e79-3d69d8477de4": "Linux filesystem",
}

ROOT_TYPE_GUIDS = {
    "4f68bce3-e8cd-4db1-96e7-fbcaf984b709",
    "b921b045-1df0-41c3-af44-4c6f280d3fae",
}


@dataclass
class Partition:
    index: int  # 1-based, as in /dev/sdX<n>
    type_guid: str
    unique_guid: str
    first_lba: int
    last_lba: int  # inclusive
    attributes: int
    name: str
    sector_size: int

    @property
    def offset(self) -> int:
        return self.first_lba * self.sector_size

    @property
    def size(self) -> int:
        return (self.last_lba - self.first_lba + 1) * self.sector_size

    @property
    def type_name(self) -> str:
        return KNOWN_TYPES.get(self.type_guid, "unknown")


@dataclass
class PartitionTable:
    sector_size: int
    disk_guid: str
    first_usable_lba: int
    last_usable_lba: int
    backup_lba: int
    partitions: List[Partition]
    header_crc_ok: bool
    entries_crc_ok: bool

    def find(self, name: str) -> Optional[Partition]:
        for p in self.partitions:
            if p.name == name:
                return p
        return None

    def find_root(self, preferred: str = "rootfs-A") -> Optional[Partition]:
        """The named partition, else the first one with a root type GUID."""
        p = self.find(preferred)
        if p is not None:
            return p
        for p in self.partitions:
            if p.type_guid in ROOT_TYPE_GUIDS:
                return p
        return None


def _guid(raw: bytes) -> str:
    return str(uuid.UUID(bytes_le=raw))


def _parse_header(block: bytes):
    fields = struct.unpack_from(HEADER_FMT, block, 0)
    (sig, revision, header_size, header_crc, _reserved, current_lba, backup_lba,
     first_usable, last_usable, disk_guid, entries_lba, n_entries, entry_size,
     entries_crc) = fields
    if sig != GPT_SIGNATURE:
        return None
    if header_size < HEADER_LEN or header_size > len(block):
        raise ImageError(f"GPT header has a bad size ({header_size})")
    check = bytearray(block[:header_size])
    check[16:20] = b"\0\0\0\0"
    header_crc_ok = (zlib.crc32(bytes(check)) & 0xFFFFFFFF) == header_crc
    return {
        "revision": revision,
        "header_crc_ok": header_crc_ok,
        "current_lba": current_lba,
        "backup_lba": backup_lba,
        "first_usable": first_usable,
        "last_usable": last_usable,
        "disk_guid": _guid(disk_guid),
        "entries_lba": entries_lba,
        "n_entries": n_entries,
        "entry_size": entry_size,
        "entries_crc": entries_crc,
    }


def read_partition_table(src: ImageSource) -> PartitionTable:
    """Read the primary GPT from the start of ``src``.

    Leaves ``src.pos`` just past the partition entry array.
    """
    if src.pos != 0:
        raise ImageError("the partition table must be read from the start of the image")

    # Sector size is 512 on the Frame's USB image; 4096-byte-sector images put
    # the header at 4096 instead. Read enough to see both.
    head = src.read_exact(8192)
    hdr = None
    sector_size = 0
    for ss in (512, 4096):
        hdr = _parse_header(head[ss:ss + ss])
        if hdr is not None:
            sector_size = ss
            break
    if hdr is None:
        raise ImageError("no GPT partition table found (is this a disk image?)")
    if hdr["current_lba"] != 1:
        raise ImageError("GPT header does not describe itself as the primary header")
    if hdr["entry_size"] < ENTRY_MIN_LEN or hdr["entry_size"] % 8:
        raise ImageError(f"GPT entry size {hdr['entry_size']} is not valid")
    if hdr["n_entries"] > 4096:
        raise ImageError(f"GPT claims {hdr['n_entries']} entries; refusing")

    entries_off = hdr["entries_lba"] * sector_size
    entries_len = hdr["n_entries"] * hdr["entry_size"]
    if entries_off < 2 * sector_size:
        raise ImageError("GPT entry array overlaps the header")
    need = entries_off + entries_len
    if need > len(head):
        head += src.read_exact(need - len(head))
    entries = head[entries_off:need]
    entries_crc_ok = (zlib.crc32(entries) & 0xFFFFFFFF) == hdr["entries_crc"]

    parts: List[Partition] = []
    for i in range(hdr["n_entries"]):
        raw = entries[i * hdr["entry_size"]:i * hdr["entry_size"] + ENTRY_MIN_LEN]
        type_raw, uniq_raw, first, last, attrs, name_raw = struct.unpack(ENTRY_FMT, raw)
        if type_raw == b"\0" * 16:
            continue
        name = name_raw.decode("utf-16-le", errors="replace").split("\0", 1)[0]
        if last < first:
            raise ImageError(f"partition {i + 1} ({name!r}) ends before it starts")
        parts.append(Partition(
            index=i + 1,
            type_guid=_guid(type_raw),
            unique_guid=_guid(uniq_raw),
            first_lba=first,
            last_lba=last,
            attributes=attrs,
            name=name,
            sector_size=sector_size,
        ))

    return PartitionTable(
        sector_size=sector_size,
        disk_guid=hdr["disk_guid"],
        first_usable_lba=hdr["first_usable"],
        last_usable_lba=hdr["last_usable"],
        backup_lba=hdr["backup_lba"],
        partitions=parts,
        header_crc_ok=hdr["header_crc_ok"],
        entries_crc_ok=entries_crc_ok,
    )
