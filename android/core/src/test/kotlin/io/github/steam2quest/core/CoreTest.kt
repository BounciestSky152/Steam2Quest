// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.steam2quest.core

import org.junit.After
import org.junit.Before
import org.junit.Test
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.nio.file.Files
import java.nio.file.LinkOption
import java.nio.file.Path
import java.nio.file.attribute.PosixFilePermission
import java.util.zip.GZIPOutputStream
import kotlin.test.assertContains
import kotlin.test.assertEquals
import kotlin.test.assertFailsWith
import kotlin.test.assertFalse
import kotlin.test.assertNotNull
import kotlin.test.assertNull
import kotlin.test.assertTrue

class CoreTest {
    private lateinit var tmp: Path
    private lateinit var layout: RuntimeLayout

    @Before
    fun setUp() {
        tmp = Files.createTempDirectory("s2q-core-test")
        layout = RuntimeLayout(tmp.resolve("files"), tmp.resolve("lib"), tmp.resolve("cache"))
    }

    @After
    fun tearDown() = deleteTree(tmp)

    private fun fixture(): ByteArray =
        javaClass.getResourceAsStream("/fixture-bundle.tar.gz")!!.use { it.readBytes() }

    private fun manifestJson(arch: String = "aarch64", bytes: Long = 100, format: String = "steam2quest-runtime") =
        """{"format":"$format","format_version":1,"arch":"$arch","rootfs_bytes":$bytes,
           "description":"SteamOS, 0.3.0, variant vr","os_release":{"ID":"steamos","VARIANT_ID":"vr"}}"""

    private fun gzip(b: ByteArray): ByteArray {
        val bo = ByteArrayOutputStream()
        GZIPOutputStream(bo).use { it.write(b) }
        return bo.toByteArray()
    }

    // -- the real s2q-image output -------------------------------------------

    @Test
    fun extractsBundleWrittenByS2qImage() {
        val dest = tmp.resolve("out")
        var manifest: String? = null
        val stats = TarExtractor().extract(RuntimeInstaller.openTar(ByteArrayInputStream(fixture())), dest,
            onPreamble = { name, data -> if (name == "manifest.json") manifest = String(data) })

        assertNotNull(manifest)
        assertEquals("aarch64", BundleManifest.parse(manifest!!).arch)
        val bash = dest.resolve("usr/bin/bash")
        assertTrue(Files.isRegularFile(bash))
        assertTrue(PosixFilePermission.OWNER_EXECUTE in Files.getPosixFilePermissions(bash))
        assertTrue(PosixFilePermission.OTHERS_EXECUTE in Files.getPosixFilePermissions(bash))
        assertEquals("../usr/lib/os-release", Files.readSymbolicLink(dest.resolve("etc/os-release")).toString())
        assertEquals("usr/bin", Files.readSymbolicLink(dest.resolve("bin")).toString())
        assertEquals("/usr/lib/os-release", Files.readSymbolicLink(dest.resolve("usr/share/abs-link")).toString())
        assertTrue(Files.isRegularFile(dest.resolve("opt/steamvr/bin/linuxarm64/vrserver.hardlink")))
        assertEquals(1, stats.hardlinks)
        // PAX long names and UTF-8 names.
        val deep = Files.walk(dest).filter { it.fileName.toString().startsWith("file-with-a-long-name") }
            .findFirst().get()
        assertEquals("deep\n", String(Files.readAllBytes(deep)))
        assertTrue(Files.isRegularFile(dest.resolve("usr/share/café.txt")))
        // Trimmed by s2q-image: directory kept, contents gone.
        assertTrue(Files.isDirectory(dest.resolve("usr/lib/firmware")))
        assertFalse(Files.exists(dest.resolve("usr/lib/firmware/qcom")))
        assertEquals(0, stats.skipped)
    }

    @Test
    fun installsAndReplacesRuntime() {
        val installer = RuntimeInstaller(layout)
        assertFalse(layout.isInstalled)
        val m = installer.readManifest { ByteArrayInputStream(fixture()) }
        assertEquals("vr", m.variantId)
        assertEquals(0, Files.list(layout.cacheDir).count())  // scratch removed

        var lastProgress = 0L
        installer.install({ ByteArrayInputStream(fixture()) }, { Long.MAX_VALUE },
            progress = { done, _ -> lastProgress = done })
        assertTrue(layout.isInstalled)
        assertTrue(lastProgress > 0)
        assertEquals("steamos", layout.installedManifest()!!.osRelease["ID"])

        // Reinstalling replaces the tree and leaves no partial/old copies.
        Files.write(layout.rootfs.resolve("stale-file"), byteArrayOf(1))
        installer.install({ ByteArrayInputStream(fixture()) }, { Long.MAX_VALUE })
        assertFalse(Files.exists(layout.rootfs.resolve("stale-file")))
        assertFalse(Files.exists(layout.rootfsPartial))
        assertFalse(Files.exists(layout.runtimeDir.resolve("rootfs.old")))
    }

    @Test
    fun failedInstallKeepsPreviousRuntime() {
        val installer = RuntimeInstaller(layout)
        installer.install({ ByteArrayInputStream(fixture()) }, { Long.MAX_VALUE })

        val e = assertFailsWith<InstallException> {
            installer.install({ ByteArrayInputStream(fixture()) }, { 1000L })
        }
        assertContains(e.message!!, "not enough free space")
        assertTrue(layout.isInstalled)
        assertFalse(Files.exists(layout.rootfsPartial))

        assertFailsWith<InstallCancelled> {
            installer.install({ ByteArrayInputStream(fixture()) }, { Long.MAX_VALUE }, cancelled = { true })
        }
        assertTrue(Files.isRegularFile(layout.rootfs.resolve("usr/bin/bash")))
    }

    @Test
    fun acceptsBundlesForTheDevicesArchitecture() {
        // The x86-64 emulator used in tests takes an x86-64 bundle.
        val x86 = TarWriter().file("manifest.json", manifestJson(arch = "x86_64")).file("rootfs/a", "a").bytes()
        RuntimeInstaller(layout, deviceArch = "x86_64").install({ ByteArrayInputStream(gzip(x86)) }, { Long.MAX_VALUE })
        assertTrue(Files.isRegularFile(layout.rootfs.resolve("a")))
        assertEquals("aarch64", BundleManifest.archForAbi("arm64-v8a"))
        assertEquals("x86_64", BundleManifest.archForAbi("x86_64"))
    }

    @Test
    fun refusesWrongBundles() {
        val installer = RuntimeInstaller(layout)
        val x86 = TarWriter().file("manifest.json", manifestJson(arch = "x86_64")).file("rootfs/a", "a").bytes()
        assertContains(assertFailsWith<InstallException> {
            installer.install({ ByteArrayInputStream(gzip(x86)) }, { Long.MAX_VALUE })
        }.message!!, "x86_64")

        val noManifest = TarWriter().file("rootfs/a", "a").bytes()
        assertFailsWith<InstallException> {
            installer.install({ ByteArrayInputStream(noManifest) }, { Long.MAX_VALUE })
        }
        assertFailsWith<InstallException> {
            installer.readManifest { ByteArrayInputStream(noManifest) }
        }
        assertFalse(layout.isInstalled)
    }

    // -- hostile archives ---------------------------------------------------

    @Test
    fun refusesPathTraversal() {
        val warnings = mutableListOf<String>()
        val dest = tmp.resolve("out")
        val tar = TarWriter()
            .file("rootfs/ok", "fine")
            .file("rootfs/../escape", "bad")
            .file("rootfs/a/../../escape2", "bad")
            .bytes()
        val stats = TarExtractor(onWarning = { warnings += it })
            .extract(ByteArrayInputStream(tar), dest)
        assertTrue(Files.isRegularFile(dest.resolve("ok")))
        assertFalse(Files.exists(tmp.resolve("escape")))
        assertFalse(Files.exists(tmp.resolve("escape2")))
        assertEquals(2, stats.skipped)
        assertEquals(2, warnings.size)
    }

    @Test
    fun refusesWritingThroughSymlinks() {
        val dest = tmp.resolve("out")
        val outside = tmp.resolve("outside")
        Files.createDirectories(outside)
        val tar = TarWriter()
            .symlink("rootfs/evil", outside.toString())
            .file("rootfs/evil/owned", "bad")
            .symlink("rootfs/rel", "../outside")
            .dir("rootfs/rel/sub")
            .bytes()
        val stats = TarExtractor().extract(ByteArrayInputStream(tar), dest)
        assertFalse(Files.exists(outside.resolve("owned")))
        assertFalse(Files.exists(outside.resolve("sub")))
        assertEquals(2, stats.skipped)
        assertTrue(Files.isSymbolicLink(dest.resolve("evil")))
    }

    @Test
    fun replacesSymlinkWithFileInsteadOfFollowingIt() {
        val dest = tmp.resolve("out")
        val victim = tmp.resolve("victim")
        Files.write(victim, "keep".toByteArray())
        val tar = TarWriter()
            .symlink("rootfs/x", victim.toString())
            .file("rootfs/x", "new")
            .bytes()
        TarExtractor().extract(ByteArrayInputStream(tar), dest)
        assertEquals("keep", String(Files.readAllBytes(victim)))
        assertFalse(Files.isSymbolicLink(dest.resolve("x")))
        assertEquals("new", String(Files.readAllBytes(dest.resolve("x"))))
    }

    @Test
    fun handlesPaxAndMissingParents() {
        val dest = tmp.resolve("out")
        val long = "rootfs/" + "d".repeat(150) + "/f"
        val tar = TarWriter()
            .pax(mapOf("path" to long))
            .file("ignored-short-name", "pax!")
            .file("rootfs/no/parent/entries", "x")
            .hardlink("rootfs/link-to-missing", "rootfs/nope")
            .bytes()
        val stats = TarExtractor().extract(ByteArrayInputStream(tar), dest)
        assertEquals("pax!", String(Files.readAllBytes(dest.resolve("d".repeat(150)).resolve("f"))))
        assertEquals("x", String(Files.readAllBytes(dest.resolve("no/parent/entries"))))
        assertFalse(Files.exists(dest.resolve("link-to-missing"), LinkOption.NOFOLLOW_LINKS))
        assertEquals(1, stats.skipped)
    }

    @Test
    fun badChecksumIsAnError() {
        val tar = TarWriter().file("rootfs/a", "a").bytes()
        tar[0] = 'b'.code.toByte()
        assertFailsWith<TarFormatException> {
            TarExtractor().extract(ByteArrayInputStream(tar), tmp.resolve("out"))
        }
    }

    @Test
    fun parsesBase256Sizes() {
        val b = ByteArray(12)
        b[0] = 0x80.toByte()
        b[11] = 0x10
        b[10] = 0x01
        assertEquals(0x0110L, TarExtractor.parseNumber(b, 0, 12))
    }

    // -- PRoot command line -------------------------------------------------

    @Test
    fun buildsProotCommand() {
        Files.createDirectories(layout.rootfs.resolve("usr/share/deckard"))
        Files.write(layout.rootfs.resolve("usr/share/deckard/steamvr-health-check"), byteArrayOf())
        Files.write(layout.rootfs.resolve("usr/share/deckard/steam-health-check"), byteArrayOf())
        val launch = ProotCommand.build(layout, listOf("/bin/bash", "/opt/steam2quest/session/s2q-session"))
        val a = launch.argv
        assertEquals(layout.proot.toString(), a[0])
        assertEquals(layout.rootfs.toString(), a[a.indexOf("-r") + 1])
        assertEquals("1000:1000", a[a.indexOf("-i") + 1])
        assertTrue("--kill-on-exit" in a)
        val binds = a.indices.filter { a[it] == "-b" }.map { a[it + 1] }
        assertTrue("/dev" in binds)
        assertTrue("${layout.bridgeDir}:/run/steam2quest" in binds)
        assertTrue("${layout.shm}:/dev/shm" in binds)
        assertTrue("${layout.logs}:/var/log/steam2quest" in binds)
        assertTrue("${layout.overlay.resolve("session/noop")}:/usr/share/deckard/steamvr-health-check" in binds)
        assertTrue("${layout.overlay.resolve("session/noop")}:/usr/share/deckard/steam-health-check" in binds)
        assertFalse(binds.any { it.endsWith(":/usr/bin/steam-health-check") })  // not in this rootfs
        // Guest command runs from a clean environment, after all PRoot options.
        val envAt = a.indexOf("/usr/bin/env")
        assertTrue(envAt > a.lastIndexOf("-b"))
        assertEquals("-i", a[envAt + 1])
        assertTrue("HOME=/home/steamos" in a)
        assertTrue("S2Q_BRIDGE_SOCKET=/run/steam2quest/bridge.sock" in a)
        assertEquals(listOf("/bin/bash", "/opt/steam2quest/session/s2q-session"), a.takeLast(2))
        assertEquals(layout.prootLoader.toString(), launch.env["PROOT_LOADER"])
        // PRoot emulates System V IPC unless turned off.
        assertTrue("--sysvipc" in a && a.indexOf("--sysvipc") < a.indexOf("-r"))
        val off = ProotCommand.build(layout, listOf("/bin/true"), options = ProotOptions(sysvipc = false)).argv
        assertFalse("--sysvipc" in off)
    }

    @Test
    fun readsSessionConfLikeAShell() {
        val conf = """
            # Steam2Quest overrides
            S2Q_PROOT_SYSVIPC=0   # off for now
            export S2Q_CAPTURE_DUMP="1"
            S2Q_TEST_PICTURE='1'
            S2Q_BRIDGE_WAIT=30;
            S2Q_FROM_ELSEWHERE=${'$'}HOME/x
            S2Q_UNTERMINATED="oops
              S2Q_INDENTED=yes
            not an assignment
            S2Q_TWICE=1
            S2Q_TWICE=2
        """.trimIndent().replace("\n", "\r\n")
        val v = SessionConf.parse(conf)
        assertEquals("0", v["S2Q_PROOT_SYSVIPC"])
        assertEquals("1", v["S2Q_CAPTURE_DUMP"])
        assertEquals("1", v["S2Q_TEST_PICTURE"])
        assertEquals("30", v["S2Q_BRIDGE_WAIT"])
        assertNull(v["S2Q_FROM_ELSEWHERE"])  // not a plain value
        assertNull(v["S2Q_UNTERMINATED"])
        assertEquals("yes", v["S2Q_INDENTED"])
        assertEquals("2", v["S2Q_TWICE"])
        assertEquals(setOf("S2Q_PROOT_SYSVIPC", "S2Q_CAPTURE_DUMP", "S2Q_TEST_PICTURE", "S2Q_BRIDGE_WAIT",
            "S2Q_INDENTED", "S2Q_TWICE"), v.keys)

        // PRoot's switches come from the same file, on unless set to 0.
        assertEquals(ProotOptions(), ProotOptions.fromSessionConf(layout.sessionConf))  // no file
        Files.createDirectories(layout.sessionConf.parent)
        Files.write(layout.sessionConf, "S2Q_PROOT_SYSVIPC=0\nS2Q_PROOT_PROC=1\n".toByteArray())
        assertEquals(ProotOptions(sysvipc = false, procStandIns = true), ProotOptions.fromSessionConf(layout.sessionConf))
        Files.write(layout.sessionConf, "S2Q_PROOT_PROC=0\n".toByteArray())
        assertEquals(ProotOptions(sysvipc = true, procStandIns = false), ProotOptions.fromSessionConf(layout.sessionConf))
    }

    @Test
    fun writesStandInsForTheProcFilesAndroidHides() {
        val facts = ProcStandIns.Facts(cpus = 6, uptimeSeconds = 1000.0, nowSeconds = 1_800_000_000,
            kernelRelease = "5.10.205-android12-9-gabcdef", memFreeKb = 400_000)
        // Only the ones that can't be read get one.
        val hidden = setOf("/proc/stat", "/proc/version")
        val binds = ProcStandIns.prepare(layout.procStandIns, facts) { it !in hidden }
        assertEquals(hidden, binds.map { it.guest }.toSet())
        for (b in binds) {
            assertTrue(b.host.startsWith(layout.procStandIns.toString()), b.host)
            assertEquals(ProcStandIns.content(b.guest, facts), String(Files.readAllBytes(java.nio.file.Paths.get(b.host))))
        }
        assertFalse(Files.list(layout.procStandIns).use { s -> s.anyMatch { it.toString().endsWith(".part") } })

        val stat = ProcStandIns.content("/proc/stat", facts).lines()
        assertEquals(1 + 6, stat.count { it.startsWith("cpu") })
        // 1000 s of 100 ticks, 10% user, 5% system, 85% idle; the total line adds the CPUs up.
        assertEquals("cpu0 10000 0 5000 85000 0 0 0 0 0 0", stat[1])
        assertEquals("cpu  60000 0 30000 510000 0 0 0 0 0 0", stat[0])
        assertTrue("btime 1799999000" in stat)
        assertEquals("1000.00 5100.00\n", ProcStandIns.content("/proc/uptime", facts))
        assertTrue(ProcStandIns.content("/proc/version", facts).startsWith("Linux version 5.10.205-android12-9-gabcdef "))
        assertTrue("nr_free_pages 100000" in ProcStandIns.content("/proc/vmstat", facts).lines())
        assertEquals("40\n", ProcStandIns.content("/proc/sys/kernel/cap_last_cap", facts))
        assertEquals(37, ProcStandIns.capLastCap("4.19.157"))
        assertEquals(39, ProcStandIns.capLastCap("5.8.1"))
        assertEquals(40, ProcStandIns.capLastCap("6.1.0"))
        assertEquals(40, ProcStandIns.capLastCap("unknown"))
        assertEquals("4194304\n", ProcStandIns.content("/proc/sys/kernel/pid_max", facts))
        val load = ProcStandIns.content("/proc/loadavg", facts).trim().split(' ')
        assertEquals(5, load.size)

        // Every file can be read: nothing to stand in for.
        assertEquals(emptyList(), ProcStandIns.prepare(tmp.resolve("none"), facts) { true })
        assertFalse(Files.exists(tmp.resolve("none")))
        // All of them, through the PRoot command.
        val all = ProcStandIns.prepare(layout.procStandIns, facts) { false }
        assertEquals(ProcStandIns.FILES, all.map { it.guest })
        val a = ProotCommand.build(layout, listOf("/bin/true"), extraBinds = all).argv
        assertTrue("${layout.procStandIns.resolve("sys_kernel_cap_last_cap")}:/proc/sys/kernel/cap_last_cap" in a)

        val meminfo = tmp.resolve("meminfo")
        Files.write(meminfo, "MemTotal:        8000000 kB\nMemFree:          123456 kB\n".toByteArray())
        assertEquals(123456, ProcStandIns.memFreeKb(meminfo))
        assertEquals(0, ProcStandIns.memFreeKb(tmp.resolve("missing")))
    }

    @Test
    fun writesResolvConfAndGuestDirs() {
        layout.prepareGuestDirs()
        assertTrue(Files.isDirectory(layout.bridgeDir))
        assertEquals("rwx------",
            java.nio.file.attribute.PosixFilePermissions.toString(Files.getPosixFilePermissions(layout.runUser)))
        layout.writeResolvConf(listOf("192.168.1.1", "", "fd00::1"))
        val text = String(Files.readAllBytes(layout.resolvConf))
        assertContains(text, "nameserver 192.168.1.1\n")
        assertContains(text, "nameserver fd00::1\n")
        layout.writeResolvConf(emptyList())
        assertContains(String(Files.readAllBytes(layout.resolvConf)), "nameserver 1.1.1.1")
    }

    @Test
    fun manifestProblems() {
        assertTrue(BundleManifest.parse(manifestJson()).problems().isEmpty())
        assertEquals(1, BundleManifest.parse(manifestJson(format = "other")).problems().size)
        assertNull(BundleManifest.parse("{}").variantId)
        assertEquals(3, BundleManifest.parse("{}").problems().size)
    }

    @Test
    fun logTailRows() {
        val text = "first\nsecond line that wraps\n\nthird\n"
        assertEquals(listOf("first", "second lin", "e that wra", "ps", "", "third"), LogTail.rows(text, 10, 99))
        // Only the newest rows, wrapped parts counted as rows.
        assertEquals(listOf("ps", "", "third"), LogTail.rows(text, 10, 3))
        assertEquals(emptyList(), LogTail.rows("", 10, 3))
        // A progress line shows its last redraw; escapes and control characters go.
        assertEquals("100%", LogTail.clean("10%\r50%\r100%"))
        assertEquals("red ok", LogTail.clean("\u001B[31mred\u001B[0m ok  "))
        assertEquals("a    b?c", LogTail.clean("a\tb\u0007c"))
    }

    @Test
    fun reportNamesFramesAndListsProcesses() {
        Files.createDirectories(layout.logs.resolve("frames"))
        Files.write(layout.logs.resolve("frames/headset.ppm"), "P6\n1 1\n255\nabc".toByteArray())
        Files.write(layout.logs.resolve("frames/window.ppm.part"), "half".toByteArray())
        val procs = listOf(Processes.Info(7, 1, "S", 2048, "vrserver", "/opt/vrserver --keepalive"))

        val report = Report.build(layout, listOf("build: abc1234"), processes = procs)
        val sections = report.lines().filter { it.startsWith("===== ") }
        assertTrue(sections.contains("===== frames (S2Q_CAPTURE_DUMP's pictures, not in this report; " +
            "docs/BUILDING.md says how to fetch them)"), sections.toString())
        assertTrue(sections.contains("===== processes of this app when the report was saved (1)"), sections.toString())
        // The picture is named, not included; a half-written one not even named.
        assertTrue(Regex("""\nheadset\.ppm: 14 bytes, written \d{4}-""").containsMatchIn(report), report)
        assertFalse("abc" in report.substringAfter("===== frames"), report)
        assertFalse("window.ppm" in report, report)
        assertTrue("      7       1  S       2  vrserver         /opt/vrserver --keepalive\n" in report, report)
        // Without frames or a process list, neither section.
        Files.delete(layout.logs.resolve("frames/headset.ppm"))
        val plain = Report.build(layout, listOf("build: abc1234"))
        assertFalse("===== frames" in plain || "===== processes" in plain, plain)
    }

    @Test
    fun progressSaysHowFarTheSessionGot() {
        val waiting = SessionProgress.State.WAITING
        fun states(steps: List<SessionProgress.Step>) = steps.joinToString(" ") { "${it.id}=${it.state}" }
        // Nothing yet: every step waits.
        assertEquals("bridge=WAITING gpu=WAITING steamvr=WAITING driver=WAITING compositor=WAITING layer=WAITING frames=WAITING",
            states(SessionProgress.parse("", waiting)))
        // The last line for a step counts; frames come from the headset.
        val text = "bridge ok\ngpu ok\nsteamvr ok\ndriver failed\ncompositor ok\nlayer ok\ncompositor ended\n" +
            "\nnonsense\nsteamvr\n"
        assertEquals("bridge=DONE gpu=DONE steamvr=DONE driver=FAILED compositor=FAILED layer=DONE frames=DONE",
            states(SessionProgress.parse(text, SessionProgress.State.DONE)))
        assertEquals("bridge=DONE gpu=SKIPPED steamvr=SKIPPED driver=WAITING compositor=WAITING layer=WAITING frames=WAITING",
            states(SessionProgress.parse("bridge ok\ngpu skipped\nsteamvr skipped\n", waiting)))
        // The test picture's own steps.
        assertEquals("bridge=DONE picture=DONE frames=FAILED",
            states(SessionProgress.parse("bridge ok\npicture ok\n", SessionProgress.State.FAILED)))
        // A file that isn't there yet.
        assertEquals(SessionProgress.STEAMVR, SessionProgress.read(tmp.resolve("none.txt"), waiting).map { it.id })
        Files.write(tmp.resolve("progress.txt"), "bridge failed\n".toByteArray())
        assertEquals(SessionProgress.State.FAILED, SessionProgress.read(tmp.resolve("progress.txt"), waiting)[0].state)
    }

    @Test
    fun processesComeFromProc() {
        val proc = Files.createDirectories(tmp.resolve("proc"))
        fun process(dir: String, status: String, cmdline: String? = null) {
            val d = Files.createDirectories(proc.resolve(dir))
            Files.write(d.resolve("status"), status.toByteArray())
            if (cmdline != null) Files.write(d.resolve("cmdline"), cmdline.toByteArray())
        }
        process("self", "Name:\tjava\nUid:\t1000\t1000\t1000\t1000\n")
        process("100", "Name:\tvrserver\nState:\tS (sleeping)\nPPid:\t42\nUid:\t1000\t1000\t1000\t1000\n" +
            "VmRSS:\t  204800 kB\n", "/opt/bin/vrserver\u0000--keepalive\u0000")
        process("101", "Name:\tvrcompositor\nState:\tR (running)\nPPid:\t100\nUid:\t1000\t1000\t1000\t1000\n", "")
        process("102", "Name:\tinit\nState:\tS (sleeping)\nPPid:\t0\nUid:\t0\t0\t0\t0\n", "/init")  // another user's
        process("99", "Name:\tlong\nState:\tZ (zombie)\nPPid:\t1\nUid:\t1000\t1000\t1000\t1000\n", "x".repeat(500))
        Files.createDirectories(proc.resolve("103"))  // gone while being read: no status
        Files.createDirectories(proc.resolve("sys"))

        val list = Processes.list(proc)
        assertEquals(listOf(99, 100, 101), list.map { it.pid })
        val server = list[1]
        assertEquals(Processes.Info(100, 42, "S", 204800, "vrserver", "/opt/bin/vrserver --keepalive"), server)
        assertEquals(Processes.Info(101, 100, "R", -1, "vrcompositor", ""), list[2])
        assertEquals(Processes.MAX_COMMAND + 3, list[0].command.length)
        val lines = Processes.describe(list)
        assertEquals("    pid    ppid st  rss MB  name             command", lines[0])
        assertEquals("    100      42  S     200  vrserver         /opt/bin/vrserver --keepalive", lines[2])
        assertEquals("    101     100  R       -  vrcompositor     ", lines[3])
        // Another user's list, or none when /proc can't be read.
        assertEquals(listOf(102), Processes.list(proc, uid = "0").map { it.pid })
        assertEquals(emptyList(), Processes.list(tmp.resolve("no-proc")))
    }

    @Test
    fun reportHasEveryLogInSections() {
        Files.createDirectories(layout.logs.resolve("steamvr"))
        Files.write(layout.sessionLog, (1..500).joinToString("") { "line $it\n" }.toByteArray())
        Files.write(layout.logs.resolve("steamvr/vrserver.txt"), "vrserver says hi\n".toByteArray())
        Files.write(layout.logs.resolve("steamvr/vrclient_vrcmd.txt"), "vrcmd says hi\n".toByteArray())
        Files.write(layout.logs.resolve("selftest.txt"), "from-guest\n".toByteArray())
        Files.write(layout.logs.resolve("session.log.1"), "old session\n".toByteArray())
        val facts = (1..6000).joinToString("") { "fact $it\n" }
        Files.write(layout.logs.resolve("frame-facts.txt"), facts.toByteArray())
        Files.write(layout.logs.resolve("frame-facts.txt.part"), "half-written\n".toByteArray())

        val report = Report.build(layout, listOf("build: abc1234"), appLog = "app line 1\napp line 2\n")
        val lines = report.lines()
        assertEquals(listOf("Steam2Quest report", "build: abc1234"), lines.take(2))
        val sections = lines.filter { it.startsWith("===== ") }
        assertEquals(
            listOf(
                "===== session.log (last ${Report.SESSION_LINES} lines of ${Files.size(layout.sessionLog)} bytes)",
                "===== capture.log: none",
                "===== drm.log: none",
                "===== steamvr/vrclient_vrcmd.txt (last ${Report.LOG_LINES} lines of 14 bytes)",
                "===== steamvr/vrserver.txt (last ${Report.LOG_LINES} lines of 17 bytes)",
                "===== selftest.txt (last ${Report.LOG_LINES} lines of 11 bytes)",
                "===== frame-facts.txt (first ${Report.FACTS_LINES} lines of ${facts.length} bytes)",
                "===== app log (last ${Report.APP_LINES} lines)",
            ),
            sections,
        )
        // Only the newest session lines; the previous session's log is left out.
        assertTrue("line 101\n" in report && "line 500\n" in report)
        assertFalse("line 100\n" in report)
        assertFalse("old session" in report)
        // The facts from their start.
        assertTrue("\nfact 1\n" in report && "\nfact ${Report.FACTS_LINES}\n" in report)
        assertFalse("\nfact ${Report.FACTS_LINES + 1}\n" in report)
        assertFalse("half-written" in report)
        assertTrue(report.endsWith("app line 1\napp line 2\n"))
        assertEquals("b\nc\n", Report.lastLines("a\nb\nc\n", 2))
        assertEquals("", Report.lastLines("", 2))
        assertEquals("a\nb\n", Report.firstLines("a\nb\nc\n", 2))
    }

    @Test
    fun logHeadEndsAtALineBreak() {
        val f = tmp.resolve("head.txt")
        Files.write(f, "first line\nsecond line\nthird".toByteArray())
        assertEquals("first line\n", LogTail.readHead(f, 15))
        assertEquals("first line\nsecond line\nthird", LogTail.readHead(f, 100))
        assertEquals("", LogTail.readHead(tmp.resolve("missing.txt")))
    }

    @Test
    fun logTailReadsWholeLinesFromTheEnd() {
        val log = tmp.resolve("session.log")
        assertEquals("", LogTail.read(log))  // no file yet
        Files.write(log, "one\ntwo\nthree\n".toByteArray())
        assertEquals("one\ntwo\nthree\n", LogTail.read(log))
        // Starting mid-file drops the partial line it starts in.
        assertEquals("three\n", LogTail.read(log, maxBytes = 8))
        // Bytes that are not UTF-8 do not stop it.
        Files.write(log, byteArrayOf('a'.code.toByte(), 0xff.toByte(), '\n'.code.toByte()))
        assertEquals("a�\n", LogTail.read(log))
    }
}
