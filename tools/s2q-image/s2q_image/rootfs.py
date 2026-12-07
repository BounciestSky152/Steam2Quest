"""Checks on an unpacked root filesystem tree."""

from __future__ import annotations

import glob
import json
import os
import posixpath
import shlex
import struct
from typing import Dict, List, Optional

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


def _file_contains(path: str, needles: List[bytes], chunk: int = 1 << 20) -> Dict[bytes, bool]:
    """Which of ``needles`` occur in the file (read in overlapping chunks)."""
    found = {n: False for n in needles}
    keep = max(len(n) for n in needles) - 1
    try:
        with open(path, "rb") as f:
            tail = b""
            while not all(found.values()):
                block = f.read(chunk)
                if not block:
                    break
                data = tail + block
                for n in needles:
                    if not found[n] and n in data:
                        found[n] = True
                tail = data[-keep:] if keep else b""
    except OSError:
        pass
    return found


def inspect_gpu(root: str) -> Dict[str, object]:
    """What the guest's own Mesa offers on a Quest.

    Horizon OS exposes the GPU only through KGSL. Turnip reaches it only if
    it was built with ``-Dfreedreno-kmds=kgsl``, which leaves ``/dev/kgsl-3d0``
    in the driver. Zink lets OpenGL run on top of whichever Turnip is used.
    """
    icds = []
    for d in ("/usr/share/vulkan/icd.d", "/etc/vulkan/icd.d"):
        host_dir = resolve_in_root(root, d)
        if not host_dir or not os.path.isdir(host_dir):
            continue
        for path in sorted(glob.glob(os.path.join(host_dir, "*.json"))):
            entry: Dict[str, object] = {"manifest": posixpath.join(d, os.path.basename(path))}
            try:
                with open(path, encoding="utf-8") as f:
                    lib = json.load(f)["ICD"]["library_path"]
            except (OSError, ValueError, KeyError, TypeError):
                continue
            entry["library"] = lib
            host_lib = None
            if lib.startswith("/"):
                host_lib = resolve_in_root(root, lib)
            else:
                for libdir in ("/usr/lib", "/usr/lib64", "/usr/lib/aarch64-linux-gnu"):
                    host_lib = resolve_in_root(root, posixpath.join(libdir, lib))
                    if host_lib:
                        break
            if "freedreno" in os.path.basename(lib) and host_lib and os.path.isfile(host_lib):
                entry["turnip"] = True
                entry["kgsl"] = _file_contains(host_lib, [b"/dev/kgsl-3d0"])[b"/dev/kgsl-3d0"]
            icds.append(entry)
    zink = False
    for d in ("/usr/lib", "/usr/lib64", "/usr/lib/aarch64-linux-gnu"):
        host_dir = resolve_in_root(root, d)
        if not host_dir or not os.path.isdir(host_dir):
            continue
        if os.path.exists(os.path.join(host_dir, "dri", "zink_dri.so")):
            zink = True
        for lib in glob.glob(os.path.join(host_dir, "libgallium-*.so")):
            if _file_contains(lib, [b"zink_create_screen"])[b"zink_create_screen"]:
                zink = True
    turnips = [i for i in icds if i.get("turnip")]
    return {
        "vulkan_icds": icds,
        "turnip": bool(turnips),
        "turnip_kgsl": any(i.get("kgsl") for i in turnips),
        "zink": zink,
    }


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
