"""Checks on an unpacked root filesystem tree."""

from __future__ import annotations

import os
import posixpath
import shlex
import struct
from typing import Dict, Optional

ELF_MAGIC = b"\x7fELF"
ELF_MACHINES = {
    3: "i386",
    40: "arm",
    62: "x86_64",
    183: "aarch64",
}


def resolve_in_root(root: str, path: str, max_links: int = 40) -> Optional[str]:
    """Resolve ``path`` (absolute inside the guest) against ``root``.

    Symlinks are followed as the guest would see them: absolute targets are
    taken relative to ``root``, never the host's ``/``.
    """
    parts = [p for p in path.split("/") if p]
    resolved: list = []
    links = 0
    while parts:
        part = parts.pop(0)
        if part == ".":
            continue
        if part == "..":
            if resolved:
                resolved.pop()
            continue
        host = os.path.join(root, *resolved, part)
        if os.path.islink(host):
            links += 1
            if links > max_links:
                return None
            target = os.readlink(host)
            if target.startswith("/"):
                resolved = []
            parts = [p for p in target.split("/") if p] + parts
            continue
        resolved.append(part)
    host = os.path.join(root, *resolved)
    return host if os.path.lexists(host) else None


def parse_os_release(text: str) -> Dict[str, str]:
    out: Dict[str, str] = {}
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, _, value = line.partition("=")
        try:
            words = shlex.split(value)
        except ValueError:
            words = [value.strip("\"'")]
        out[key.strip()] = words[0] if words else ""
    return out


def read_os_release(root: str) -> Dict[str, str]:
    for candidate in ("/etc/os-release", "/usr/lib/os-release"):
        host = resolve_in_root(root, candidate)
        if host and os.path.isfile(host):
            with open(host, encoding="utf-8", errors="replace") as f:
                return parse_os_release(f.read())
    return {}


def elf_machine(path: str) -> Optional[str]:
    try:
        with open(path, "rb") as f:
            head = f.read(20)
    except OSError:
        return None
    if len(head) < 20 or head[:4] != ELF_MAGIC:
        return None
    endian = "<" if head[5] == 1 else ">"
    machine, = struct.unpack_from(endian + "H", head, 18)
    return ELF_MACHINES.get(machine, f"elf-machine-{machine}")


def detect_arch(root: str) -> Optional[str]:
    for candidate in ("/usr/bin/bash", "/usr/bin/sh", "/bin/sh", "/usr/bin/env",
                      "/usr/lib/systemd/systemd"):
        host = resolve_in_root(root, candidate)
        if host and os.path.isfile(host):
            arch = elf_machine(host)
            if arch:
                return arch
    return None


def describe(os_release: Dict[str, str]) -> str:
    name = os_release.get("PRETTY_NAME") or os_release.get("NAME") or "unknown OS"
    bits = [name]
    if os_release.get("VERSION_ID"):
        bits.append(os_release["VERSION_ID"])
    if os_release.get("VARIANT_ID"):
        bits.append(f"variant {os_release['VARIANT_ID']}")
    if os_release.get("BUILD_ID"):
        bits.append(f"build {os_release['BUILD_ID']}")
    return ", ".join(bits)


def guest_path(rel: str) -> str:
    return "/" + posixpath.normpath(rel).lstrip("/")
