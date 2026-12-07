"""Builders for synthetic disk images used by the tests."""

from __future__ import annotations

import os
import shutil
import struct
import subprocess
import uuid
import zlib
from typing import List, Optional, Tuple

ESP = "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"
BASIC = "ebd0a0a2-b9e5-4433-87c0-68b6b72699c7"
ROOT_X86_64 = "4f68bce3-e8cd-4db1-96e7-fbcaf984b709"
VAR = "4d21b016-b534-45c2-a9fb-5c16e091fd2d"
HOME = "933ac7e1-2eb4-4f13-b844-0e14e2aef915"


def build_gpt_image(parts: List[Tuple[str, str, bytes]], sector: int = 512,
                    n_entries: int = 128, corrupt_entries: bool = False) -> bytes:
    """A GPT disk image laid out like the Steam Frame recovery image.

    Partitions are packed one after another from the first usable LBA, so
    (as on the real image) they do not start on MiB boundaries.
    """
    entry_size = 128
    entries_lba = 2
    entry_sectors = -(-n_entries * entry_size // sector)
    first_usable = entries_lba + entry_sectors

    layout = []
    lba = first_usable
    for name, type_guid, data in parts:
        n = max(1, -(-len(data) // sector))
        layout.append((name, type_guid, data, lba, lba + n - 1))
        lba += n
    last_usable = lba - 1 + 64
    total_sectors = last_usable + 1 + entry_sectors + 1

    entries = bytearray(n_entries * entry_size)
    for i, (name, type_guid, _data, first, last) in enumerate(layout):
        raw = struct.pack(
            "<16s16sQQQ72s",
            uuid.UUID(type_guid).bytes_le,
            uuid.uuid4().bytes_le,
            first,
            last,
            0,
            name.encode("utf-16-le").ljust(72, b"\0"),
        )
        entries[i * entry_size:(i + 1) * entry_size] = raw
    entries_crc = zlib.crc32(bytes(entries)) & 0xFFFFFFFF
    if corrupt_entries:
        entries[0] ^= 0xFF

    header = bytearray(struct.pack(
        "<8sIIIIQQQQ16sQIII",
        b"EFI PART", 0x00010000, 92, 0, 0,
        1, total_sectors - 1, first_usable, last_usable,
        uuid.uuid4().bytes_le, entries_lba, n_entries, entry_size, entries_crc,
    ))
    crc = zlib.crc32(bytes(header)) & 0xFFFFFFFF
    header[16:20] = struct.pack("<I", crc)

    img = bytearray(total_sectors * sector)
    # Protective MBR.
    mbr = bytearray(512)
    mbr[446:462] = struct.pack("<BBBBBBBBII", 0, 0, 2, 0, 0xEE, 0xFF, 0xFF, 0xFF, 1,
                               min(total_sectors - 1, 0xFFFFFFFF))
    mbr[510:512] = b"\x55\xaa"
    img[0:512] = mbr
    img[sector:sector + len(header)] = header
    img[entries_lba * sector:entries_lba * sector + len(entries)] = entries
    for _name, _type, data, first, _last in layout:
        img[first * sector:first * sector + len(data)] = data
    return bytes(img)


def fake_btrfs_superblock(label: str = "rootfs-A", fsid: Optional[str] = None) -> bytes:
    """68 KiB of zeros with a plausible btrfs superblock at 64 KiB."""
    sb = bytearray(0x1000)
    sb[0x20:0x30] = uuid.UUID(fsid or str(uuid.uuid4())).bytes
    sb[0x30:0x38] = struct.pack("<Q", 0x10000)
    sb[0x40:0x48] = b"_BHRfS_M"
    sb[0x48:0x50] = struct.pack("<Q", 42)
    sb[0x70:0x80] = struct.pack("<QQ", 5 << 30, 3 << 30)
    sb[0x90:0x98] = struct.pack("<II", 4096, 16384)
    sb[0x12B:0x12B + len(label)] = label.encode()
    return bytes(0x10000) + bytes(sb)


def fake_elf(machine: int) -> bytes:
    """A 64-byte ELF64 header for the given e_machine."""
    head = bytearray(64)
    head[0:4] = b"\x7fELF"
    head[4] = 2  # ELFCLASS64
    head[5] = 1  # little endian
    head[6] = 1
    head[16:18] = struct.pack("<H", 3)  # ET_DYN
    head[18:20] = struct.pack("<H", machine)
    return bytes(head)


def make_fake_rootfs(root: str, machine: int = 183, variant: str = "vr") -> None:
    """A tiny tree shaped like the Frame's rootfs."""
    def w(rel, data, mode=0o644):
        p = os.path.join(root, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as f:
            f.write(data if isinstance(data, bytes) else data.encode())
        os.chmod(p, mode)

    w("usr/lib/os-release",
      'NAME="SteamOS"\nPRETTY_NAME="SteamOS"\nID=steamos\nID_LIKE=arch\n'
      f'VARIANT_ID={variant}\nVERSION_ID=0.3.0\nBUILD_ID=20260922.1\n'
      'VERSION_CODENAME=holo\n')
    os.makedirs(os.path.join(root, "etc"), exist_ok=True)
    os.symlink("../usr/lib/os-release", os.path.join(root, "etc/os-release"))
    w("usr/bin/bash", fake_elf(machine) + b"\0" * 64, 0o755)
    os.symlink("bash", os.path.join(root, "usr/bin/sh"))
    os.symlink("usr/bin", os.path.join(root, "bin"))
    w("usr/lib/firmware/qcom/big.bin", os.urandom(4096))
    w("usr/lib/modules/6.18/kernel/x.ko", b"module")
    w("opt/steamvr/bin/linuxarm64/vrserver", fake_elf(machine), 0o755)
    os.link(os.path.join(root, "opt/steamvr/bin/linuxarm64/vrserver"),
            os.path.join(root, "opt/steamvr/bin/linuxarm64/vrserver.hardlink"))
    w("usr/share/deckard/steamvr-health-check", "#!/bin/sh\n", 0o755)


def have_btrfs_tools() -> bool:
    return bool(shutil.which("mkfs.btrfs") and shutil.which("btrfs"))


def make_btrfs_image(rootdir: str, out: str, label: str = "rootfs-A") -> None:
    with open(out, "wb"):
        pass
    subprocess.run(["mkfs.btrfs", "-q", "-f", "--rootdir", rootdir, "--shrink",
                    "-L", label, out], check=True, capture_output=True)
