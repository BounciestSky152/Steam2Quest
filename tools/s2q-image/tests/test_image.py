import bz2
import gzip
import io
import json
import lzma
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
sys.path.insert(0, HERE)

import helpers  # noqa: E402
from s2q_image import btrfs, cli  # noqa: E402
from s2q_image.bundle import (build_bundle, extract_partition, probe_image,  # noqa: E402
                              read_bundle_manifest, write_bundle, BundleManifest)
from s2q_image.gpt import read_partition_table  # noqa: E402
from s2q_image.rootfs import (detect_arch, inspect_gpu, parse_os_release, read_os_release,  # noqa: E402
                              resolve_in_root)
from s2q_image.source import ImageError, ImageSource  # noqa: E402


def frame_like_parts(root_data: bytes):
    return [
        ("esp", helpers.ESP, b"E" * 3000),
        ("efi-A", helpers.BASIC, b"F" * 1000),
        ("rootfs-A", helpers.ROOT_X86_64, root_data),
        ("var-A", helpers.VAR, b"V" * 2048),
        ("home", helpers.HOME, b"H" * 512),
    ]


class TmpDirCase(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="s2q-test-")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def path(self, name):
        return os.path.join(self.tmp, name)

    def write(self, name, data):
        p = self.path(name)
        with open(p, "wb") as f:
            f.write(data)
        return p


class GptTests(TmpDirCase):
    def setUp(self):
        super().setUp()
        self.root = helpers.fake_btrfs_superblock("rootfs-A") + os.urandom(5000)
        self.disk = helpers.build_gpt_image(frame_like_parts(self.root))

    def test_reads_frame_layout(self):
        p = self.write("disk.img", self.disk)
        with ImageSource(p) as src:
            t = read_partition_table(src)
        self.assertTrue(t.header_crc_ok)
        self.assertTrue(t.entries_crc_ok)
        self.assertEqual(t.sector_size, 512)
        self.assertEqual([x.name for x in t.partitions],
                         ["esp", "efi-A", "rootfs-A", "var-A", "home"])
        self.assertEqual(t.partitions[0].first_lba, 34)
        root = t.find_root()
        self.assertEqual(root.name, "rootfs-A")
        self.assertEqual(root.type_name, "Linux root (x86-64 GUID)")
        self.assertEqual(self.disk[root.offset:root.offset + len(self.root)], self.root)

    def test_find_root_by_type_guid(self):
        parts = frame_like_parts(self.root)
        parts[2] = ("something", helpers.ROOT_X86_64, self.root)
        p = self.write("disk.img", helpers.build_gpt_image(parts))
        with ImageSource(p) as src:
            t = read_partition_table(src)
        self.assertIsNone(t.find("rootfs-A"))
        self.assertEqual(t.find_root().name, "something")

    def test_4096_byte_sectors(self):
        p = self.write("disk.img", helpers.build_gpt_image(frame_like_parts(self.root),
                                                           sector=4096))
        out = self.path("root.img")
        res = extract_partition(p, out, progress=False)
        self.assertEqual(res.table.sector_size, 4096)
        with open(out, "rb") as f:
            self.assertEqual(f.read(len(self.root)), self.root)

    def test_bad_entry_checksum_is_refused(self):
        p = self.write("disk.img", helpers.build_gpt_image(frame_like_parts(self.root),
                                                           corrupt_entries=True))
        with self.assertRaisesRegex(ImageError, "checksum"):
            extract_partition(p, self.path("out.img"), progress=False)

    def test_not_a_disk(self):
        p = self.write("junk.img", os.urandom(16384))
        with self.assertRaisesRegex(ImageError, "no GPT"):
            extract_partition(p, self.path("out.img"), progress=False)

    def test_missing_partition(self):
        p = self.write("disk.img", self.disk)
        with self.assertRaisesRegex(ImageError, "no partition named 'rootfs-B'"):
            extract_partition(p, self.path("out.img"), "rootfs-B", progress=False)

    def test_truncated_image(self):
        p = self.write("disk.img", self.disk[:40000])
        with self.assertRaisesRegex(ImageError, "ended"):
            extract_partition(p, self.path("out.img"), progress=False)


class CompressionTests(TmpDirCase):
    def setUp(self):
        super().setUp()
        self.root = helpers.fake_btrfs_superblock("rootfs-A") + os.urandom(20000)
        self.disk = helpers.build_gpt_image(frame_like_parts(self.root))

    def check(self, path):
        out = self.path("root.img")
        res = extract_partition(path, out, sha256=True, progress=False)
        self.assertEqual(res.partition.name, "rootfs-A")
        self.assertEqual(res.fs.label, "rootfs-A")
        with open(out, "rb") as f:
            data = f.read()
        self.assertEqual(data[:len(self.root)], self.root)
        self.assertEqual(len(data), res.partition.size)
        import hashlib
        with open(path, "rb") as f:
            self.assertEqual(res.image_sha256, hashlib.sha256(f.read()).hexdigest())
        table, part, fs = probe_image(path)
        self.assertEqual(part.name, "rootfs-A")
        self.assertEqual(fs.label, "rootfs-A")

    def test_raw(self):
        self.check(self.write("d.img", self.disk))

    def test_bzip2(self):
        self.check(self.write("d.img.bz2", bz2.compress(self.disk)))

    def test_gzip(self):
        self.check(self.write("d.img.gz", gzip.compress(self.disk)))

    def test_xz(self):
        self.check(self.write("d.img.xz", lzma.compress(self.disk)))

    def test_zip(self):
        p = self.path("d.img.zip")
        with zipfile.ZipFile(p, "w", zipfile.ZIP_DEFLATED) as z:
            z.writestr("readme.txt", "hello")
            z.writestr("steamframe-oobe-repair.img", self.disk)
        self.check(p)

    @unittest.skipUnless(shutil.which("zstd"), "zstd not installed")
    def test_zstd(self):
        raw = self.write("d.img", self.disk)
        subprocess.run(["zstd", "-q", "-f", raw, "-o", raw + ".zst"], check=True)
        self.check(raw + ".zst")


class BtrfsAndRootfsTests(TmpDirCase):
    def test_superblock(self):
        sb = helpers.fake_btrfs_superblock("hello", "11111111-2222-3333-4444-555555555555")
        info = btrfs.probe_bytes(sb)
        self.assertEqual(info.label, "hello")
        self.assertEqual(info.fsid, "11111111-2222-3333-4444-555555555555")
        self.assertEqual(info.generation, 42)
        self.assertEqual(info.nodesize, 16384)
        self.assertIsNone(btrfs.probe_bytes(bytes(0x11000)))

    def test_os_release_and_arch(self):
        root = self.path("root")
        helpers.make_fake_rootfs(root)
        osr = read_os_release(root)
        self.assertEqual(osr["ID"], "steamos")
        self.assertEqual(osr["VARIANT_ID"], "vr")
        self.assertEqual(detect_arch(root), "aarch64")

    def test_x86_64_detected(self):
        root = self.path("root")
        helpers.make_fake_rootfs(root, machine=62)
        self.assertEqual(detect_arch(root), "x86_64")

    def test_absolute_symlinks_stay_inside_root(self):
        root = self.path("root")
        os.makedirs(os.path.join(root, "etc"))
        os.makedirs(os.path.join(root, "usr/lib"))
        with open(os.path.join(root, "usr/lib/os-release"), "w") as f:
            f.write("ID=steamos\n")
        os.symlink("/usr/lib/os-release", os.path.join(root, "etc/os-release"))
        # A link that tries to climb out of the root must not reach the host.
        os.symlink("../../../../../../etc/hostname", os.path.join(root, "etc/escape"))
        self.assertEqual(resolve_in_root(root, "/etc/os-release"),
                         os.path.join(root, "usr/lib/os-release"))
        self.assertIsNone(resolve_in_root(root, "/etc/escape"))

    def test_parse_os_release_quoting(self):
        d = parse_os_release('NAME="Steam OS"\n# c\nX=\'a b\'\nEMPTY=\nBAD\n')
        self.assertEqual(d, {"NAME": "Steam OS", "X": "a b", "EMPTY": ""})


class GpuInspectionTests(TmpDirCase):
    def _write(self, root, rel, data):
        p = os.path.join(root, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as f:
            f.write(data if isinstance(data, bytes) else data.encode())

    def _icd(self, root, name, lib):
        self._write(root, f"usr/share/vulkan/icd.d/{name}",
                    json.dumps({"file_format_version": "1.0.1",
                                "ICD": {"library_path": lib, "api_version": "1.4.0"}}))

    def test_msm_only_turnip(self):
        root = os.path.join(self.tmp, "root")
        helpers.make_fake_rootfs(root)
        self._icd(root, "freedreno_icd.aarch64.json", "/usr/lib/libvulkan_freedreno.so")
        self._write(root, "usr/lib/libvulkan_freedreno.so", b"\x7fELF" + b"\0" * 4096 + b"msm_drm")
        gpu = inspect_gpu(root)
        self.assertTrue(gpu["turnip"])
        self.assertFalse(gpu["turnip_kgsl"])
        self.assertFalse(gpu["zink"])

    def test_kgsl_turnip_and_zink(self):
        root = os.path.join(self.tmp, "root")
        helpers.make_fake_rootfs(root)
        # A relative library name, resolved in the guest's library directories.
        self._icd(root, "freedreno_icd.aarch64.json", "libvulkan_freedreno.so")
        # The marker straddles the reader's chunk boundary.
        self._write(root, "usr/lib/libvulkan_freedreno.so",
                    b"\0" * ((1 << 20) - 5) + b"/dev/kgsl-3d0" + b"\0" * 16)
        self._icd(root, "lvp_icd.aarch64.json", "/usr/lib/libvulkan_lvp.so")
        self._write(root, "usr/lib/libvulkan_lvp.so", b"\x7fELF")
        self._write(root, "usr/lib/libgallium-25.2.0.so", b"\0zink_create_screen\0")
        gpu = inspect_gpu(root)
        self.assertTrue(gpu["turnip_kgsl"])
        self.assertTrue(gpu["zink"])
        self.assertEqual(len(gpu["vulkan_icds"]), 2)

    def test_no_vulkan(self):
        root = os.path.join(self.tmp, "root")
        helpers.make_fake_rootfs(root)
        gpu = inspect_gpu(root)
        self.assertEqual(gpu, {"vulkan_icds": [], "turnip": False, "turnip_kgsl": False, "zink": False})


class ToolLookupTests(TmpDirCase):
    def test_finds_tools_outside_path(self):
        # openSUSE keeps btrfs in /usr/sbin, which normal users don't have on PATH.
        from s2q_image.bundle import find_tool
        sbin = os.path.join(self.tmp, "sbin")
        os.mkdir(sbin)
        tool = os.path.join(sbin, "s2q-no-such-tool")
        with open(tool, "w") as f:
            f.write("#!/bin/sh\n")
        self.assertIsNone(find_tool("s2q-no-such-tool", extra_dirs=(sbin,)))  # not executable
        os.chmod(tool, 0o755)
        self.assertEqual(find_tool("s2q-no-such-tool", extra_dirs=(sbin,)), tool)
        self.assertIsNone(find_tool("s2q-no-such-tool", extra_dirs=()))

    def test_missing_btrfs_fails_before_extracting(self):
        from unittest import mock
        from s2q_image import bundle
        with mock.patch.object(bundle, "find_tool", return_value=None), \
                mock.patch.object(bundle, "extract_partition") as extract:
            with self.assertRaises(ImageError) as cm:
                build_bundle(os.path.join(self.tmp, "frame.img"),
                             os.path.join(self.tmp, "out.tar.gz"), method="restore")
            extract.assert_not_called()
        self.assertIn("btrfsprogs", str(cm.exception))


class RestoreErrorTests(TmpDirCase):
    # As printed by btrfs restore on the real Frame image, without root.
    LINES = [
        "ERROR: zstd frame incomplete",
        "ERROR: copying data for /w/rootfs//Makefile failed",
        "ERROR: failed to change owner of '/w/rootfs//bin': Operation not permitted",
        "ERROR: setting extended attribute btrfs.compression on file /w/rootfs//boot/Image: "
        "Operation not supported",
        "ERROR: zstd frame incomplete",
        "ERROR: copying data for /w/rootfs//usr/lib/os-release failed",
    ]

    def test_owner_and_attribute_errors_are_harmless(self):
        from s2q_image.bundle import classify_restore_errors
        content, harmless, failed = classify_restore_errors(self.LINES)
        self.assertEqual(harmless, 2)
        self.assertEqual(failed, 2)
        self.assertEqual(len(content), 4)
        self.assertEqual(classify_restore_errors(self.LINES[2:4]), ([], 2, 0))

    def test_unreadable_files_stop_the_bundle_and_suggest_sudo(self):
        from types import SimpleNamespace
        from unittest import mock
        from s2q_image import bundle
        root = self.path("root")
        helpers.make_fake_rootfs(root)
        fs = SimpleNamespace(label="rootfs-A", fsid="x")
        fs_image = self.write("rootfs-A.img", b"")
        out = self.path("out.tar.gz")
        tree = bundle.Unpacked(root, "restore", None, data_errors=2)
        with mock.patch.object(bundle, "is_partition_image", return_value=True), \
                mock.patch.object(bundle.btrfs, "probe_file", return_value=fs), \
                mock.patch.object(bundle, "find_tool", return_value="/usr/sbin/btrfs"), \
                mock.patch.object(bundle, "unpack", return_value=tree):
            with self.assertRaises(ImageError) as cm:
                build_bundle(fs_image, out, method="restore")
            self.assertIn("sudo", str(cm.exception))
            self.assertFalse(os.path.exists(out))
            tree = bundle.Unpacked(root, "restore", None, data_errors=2)
            with mock.patch.object(bundle, "unpack", return_value=tree):
                build_bundle(fs_image, out, method="restore", force=True)
            self.assertTrue(os.path.exists(out))


class WriteBundleTests(TmpDirCase):
    def test_trim_and_normalize(self):
        root = self.path("root")
        helpers.make_fake_rootfs(root)
        out = self.path("b.tar.gz")
        m = BundleManifest(arch="aarch64")
        write_bundle(root, out, m, ["/usr/lib/firmware/"], normalize_owner=True)
        with tarfile.open(out) as tar:
            names = tar.getnames()
            self.assertEqual(names[0], "manifest.json")
            self.assertIn("rootfs/usr/lib/firmware", names)
            self.assertNotIn("rootfs/usr/lib/firmware/qcom", names)
            self.assertIn("rootfs/usr/lib/modules/6.18/kernel/x.ko", names)
            self.assertTrue(all(t.uid == 0 and t.uname == "root" for t in tar.getmembers()))
            self.assertEqual(tar.getmember("rootfs/etc/os-release").linkname,
                             "../usr/lib/os-release")
        man = read_bundle_manifest(out)
        self.assertEqual(man["trimmed"], ["/usr/lib/firmware"])
        self.assertEqual(man["ownership"], "normalized-root")
        self.assertGreater(man["rootfs_bytes"], 0)


@unittest.skipUnless(helpers.have_btrfs_tools(), "btrfs-progs not installed")
class EndToEndTests(TmpDirCase):
    """Real btrfs filesystem -> GPT -> bzip2 -> bundle, like the real image."""

    def make_image(self, machine=183):
        root = self.path("src-root")
        helpers.make_fake_rootfs(root, machine=machine)
        fs = self.path("rootfs-A.img")
        helpers.make_btrfs_image(root, fs)
        with open(fs, "rb") as f:
            fs_data = f.read()
        disk = helpers.build_gpt_image(frame_like_parts(fs_data))
        return self.write("steamframe-test.img.bz2", bz2.compress(disk, 1)), fs

    def test_bundle_from_compressed_disk_image(self):
        image, _fs = self.make_image()
        out = self.path("runtime.tar.gz")
        rc = cli.main(["bundle", image, "-o", out, "--method", "restore", "-q",
                       "--sha256"])
        self.assertEqual(rc, 0)
        man = read_bundle_manifest(out)
        self.assertEqual(man["format"], "steam2quest-runtime")
        self.assertEqual(man["arch"], "aarch64")
        self.assertEqual(man["os_release"]["VARIANT_ID"], "vr")
        self.assertEqual(man["source"]["partition"], "rootfs-A")
        self.assertEqual(man["source"]["compression"], "bzip2")
        self.assertEqual(man["source"]["fs_label"], "rootfs-A")
        self.assertEqual(len(man["source"]["sha256"]), 64)
        self.assertEqual(man["unpack_method"], "restore")
        with tarfile.open(out) as tar:
            bash = tar.getmember("rootfs/usr/bin/bash")
            self.assertEqual(bash.mode & 0o777, 0o755)
            self.assertTrue(tar.getmember("rootfs/usr/bin/sh").issym())
            self.assertTrue(tar.getmember("rootfs/bin").issym())
            self.assertNotIn("rootfs/usr/lib/firmware/qcom/big.bin", tar.getnames())
            self.assertNotIn("rootfs/usr/lib/modules/6.18", tar.getnames())
            self.assertIn("rootfs/opt/steamvr/bin/linuxarm64/vrserver", tar.getnames())
        # Work files are cleaned up.
        self.assertEqual(sorted(os.listdir(self.tmp)),
                         sorted(["src-root", "rootfs-A.img", "steamframe-test.img.bz2",
                                 "runtime.tar.gz"]))

    def test_bundle_from_partition_image(self):
        _image, fs = self.make_image()
        out = self.path("runtime.tar")
        m = build_bundle(fs, out, method="restore", compress="none", progress=False)
        self.assertEqual(m.source["kind"], "partition-image")
        self.assertEqual(read_bundle_manifest(out)["arch"], "aarch64")

    def test_refuses_steam_deck_style_x86_image(self):
        image, _fs = self.make_image(machine=62)
        out = self.path("runtime.tar.gz")
        with self.assertRaisesRegex(ImageError, "x86_64, not aarch64"):
            build_bundle(image, out, method="restore", progress=False)
        self.assertFalse(os.path.exists(out))

    def test_info_command(self):
        image, _fs = self.make_image()
        buf = io.StringIO()
        old = sys.stdout
        sys.stdout = buf
        try:
            rc = cli.main(["info", image, "--json"])
        finally:
            sys.stdout = old
        self.assertEqual(rc, 0)
        info = json.loads(buf.getvalue())
        self.assertEqual(info["root_partition"], "rootfs-A")
        self.assertEqual(info["root_filesystem"]["label"], "rootfs-A")


if __name__ == "__main__":
    unittest.main()
