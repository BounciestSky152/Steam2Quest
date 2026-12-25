"""Tests for s2q-frame-facts, which reads what the Frame's SteamVR binaries
need from their surroundings. It ships with the guest's session scripts in the
Android app, and runs on a PC against a runtime bundle too."""
import importlib.machinery
import importlib.util
import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import helpers  # noqa: E402

SCRIPT = os.path.normpath(os.path.join(
    HERE, "..", "..", "..", "android", "app", "src", "main", "assets", "guest", "session", "s2q-frame-facts"))


def load_script():
    loader = importlib.machinery.SourceFileLoader("s2q_frame_facts", SCRIPT)
    spec = importlib.util.spec_from_loader("s2q_frame_facts", loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


facts = load_script()

PLANTED = (b"\0VK_KHR_display\0VK_EXT_acquire_drm_display\0/dev/dri/card%d\0IVRDisplayComponent_003\0"
           b"wp_drm_lease_device_v1\0WAYLAND_DISPLAY\0DISPLAY\0Failed to acquire the HMD display\0"
           b"org.freedesktop.RealtimeKit1\0libdrm.so.2\0VRCOMPOSITOR_TU_DEBUG\0/usr/include/vulkan/vulkan.h\0")


def real_elf():
    """A dynamically linked executable of this machine, if it has one."""
    for name in ("ls", "true", "sh"):
        path = shutil.which(name)
        if path:
            path = os.path.realpath(path)
            with open(path, "rb") as fh:
                if fh.read(4) == b"\x7fELF":
                    return path
    return None


REAL_ELF = real_elf()


def write(root, rel, data):
    path = os.path.join(root, rel)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as fh:
        fh.write(data)


def make_root(root, steamvr="opt/steamvr"):
    """A root filesystem with the files s2q-frame-facts looks for."""
    write(root, steamvr + "/bin/linuxarm64/vrcompositor", helpers.fake_elf(183) + PLANTED)
    write(root, steamvr + "/bin/linuxarm64/helper.sh", b"#!/bin/bash\necho hi\n")
    write(root, steamvr + "/bin/linuxarm64/libother.so", helpers.fake_elf(183))
    write(root, steamvr + "/drivers/cv/driver.vrdrivermanifest", json.dumps({"name": "cv"}).encode())
    write(root, steamvr + "/drivers/cv/resources/settings/default.vrsettings",
          json.dumps({"driver_cv": {"displayFrequency": 90}}).encode())
    write(root, steamvr + "/drivers/cv/bin/linuxarm64/driver_cv.so",
          helpers.fake_elf(183) + b"\0IVRDriverDirectModeComponent_008\0")
    write(root, steamvr + "/version.txt", b"2.17.10\n")
    write(root, "usr/lib/os-release", b'NAME="SteamOS"\nVERSION_ID=3.8\n')
    os.makedirs(os.path.join(root, "etc"), exist_ok=True)
    os.symlink("../usr/lib/os-release", os.path.join(root, "etc", "os-release"))
    write(root, "usr/share/vulkan/icd.d/freedreno_icd.aarch64.json",
          json.dumps({"ICD": {"library_path": "libvulkan_freedreno.so"}}).encode())
    write(root, "usr/share/deckard/select_steamvr.sh", b"#!/bin/bash\n")
    write(root, "usr/bin/Xwayland", b"")


def body(text):
    """The report without its header (source and key differ by run)."""
    return text.split("\n\n", 1)[1]


class StringFacts(unittest.TestCase):
    def test_each_kind(self):
        kinds, messages, total = facts.string_facts(helpers.fake_elf(183) + PLANTED)
        self.assertEqual(kinds["vulkan"], {"VK_KHR_display", "VK_EXT_acquire_drm_display"})
        self.assertEqual(kinds["interfaces"], {"IVRDisplayComponent_003"})
        self.assertEqual(kinds["wayland"], {"wp_drm_lease_device_v1"})
        self.assertEqual(kinds["paths"], {"/dev/dri/card%d"})  # not the header path
        self.assertEqual(kinds["environment"], {"DISPLAY", "WAYLAND_DISPLAY", "VRCOMPOSITOR_TU_DEBUG"})
        self.assertEqual(kinds["dbus"], {"org.freedesktop.RealtimeKit1"})
        self.assertEqual(kinds["libraries"], {"libdrm.so.2"})
        self.assertEqual((messages, total), (["Failed to acquire the HMD display"], 1))


class ElfFacts(unittest.TestCase):
    def test_not_elf(self):
        self.assertIsNone(facts.parse_elf(b"#!/bin/sh\n" + bytes(80)))

    def test_header_only(self):
        elf = facts.parse_elf(helpers.fake_elf(183))
        self.assertEqual((elf["machine"], elf["needed"], elf["imports"]), ("aarch64", [], []))

    @unittest.skipUnless(REAL_ELF, "no ELF executable on this machine")
    def test_real_executable(self):
        with open(REAL_ELF, "rb") as fh:
            elf = facts.parse_elf(fh.read())
        self.assertTrue(elf["needed"], elf)
        self.assertTrue(elf["imports"], elf)
        self.assertTrue(elf["interpreter"], elf)
        self.assertTrue(elf["type"].startswith("executable"), elf["type"])


class Report(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.root = os.path.join(self.tmp, "root")
        self.out = os.path.join(self.tmp, "facts.txt")

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def run_script(self, *args):
        self.assertEqual(facts.main(list(args) + ["-o", self.out]), 0)
        with open(self.out) as fh:
            return fh.read()

    def test_root_filesystem(self):
        make_root(self.root)
        text = self.run_script(self.root, "--key", "k1")
        for want in ("key: k1", "os: NAME=SteamOS VERSION_ID=3.8", "--- version.txt", "    2.17.10",
                     "  helper.sh: script (#!/bin/bash), 20 bytes",
                     "  vrcompositor: aarch64 shared object, %d bytes (read in full below)"
                     % (len(helpers.fake_elf(183)) + len(PLANTED)),
                     "== /opt/steamvr/bin/linuxarm64/vrcompositor", "    VK_EXT_acquire_drm_display VK_KHR_display",
                     "    Failed to acquire the HMD display", "== /opt/steamvr/drivers/cv/bin/linuxarm64/driver_cv.so",
                     "    IVRDriverDirectModeComponent_008", '    "displayFrequency": 90',
                     "freedreno_icd.aarch64.json: libvulkan_freedreno.so", "  select_steamvr.sh", "  /usr/bin/Xwayland"):
            self.assertIn(want, text)

    def test_bundle_matches_root(self):
        make_root(self.root)
        from_root = self.run_script(self.root)
        bundle = os.path.join(self.tmp, "bundle.tar.gz")
        with tarfile.open(bundle, "w:gz") as tar:
            manifest = os.path.join(self.tmp, "manifest.json")
            with open(manifest, "w") as fh:
                fh.write("{}")
            tar.add(manifest, arcname="manifest.json")
            tar.add(self.root, arcname="rootfs")
        self.assertEqual(body(self.run_script(bundle)), body(from_root))

    def test_steamvr_elsewhere(self):
        library = "home/steamos/.local/share/Steam/steamapps/common/SteamVR"
        make_root(self.root, steamvr=library)
        text = self.run_script(self.root, "--steamvr", "/" + library)
        self.assertIn("== SteamVR at /" + library, text)
        self.assertIn("== /%s/bin/linuxarm64/vrcompositor" % library, text)

    def test_no_steamvr(self):
        os.makedirs(self.root)
        self.assertIn("== SteamVR at /opt/steamvr\n  not found", self.run_script(self.root))

    def test_bad_source(self):
        self.assertEqual(facts.main([os.path.join(self.tmp, "missing")]), 2)

    def test_runs_as_a_program(self):
        make_root(self.root)
        out = subprocess.run([sys.executable, "-I", SCRIPT, self.root], capture_output=True, text=True, check=True)
        self.assertTrue(out.stdout.startswith("Steam2Quest frame facts"), out.stdout[:200])


if __name__ == "__main__":
    unittest.main()
