// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.steam2quest.core

import org.junit.After
import org.junit.Assume.assumeTrue
import org.junit.Before
import org.junit.Test
import java.io.File
import java.nio.file.Files
import java.nio.file.Path
import java.nio.file.Paths
import java.util.concurrent.TimeUnit
import kotlin.test.assertEquals
import kotlin.test.assertTrue
import kotlin.test.fail

/**
 * Runs the app's real launch path on Linux: ProotCommand's command line with
 * a real PRoot, the real session script from the app's assets, and the
 * bridge simulator standing in for the immersive view.
 *
 * Needs (CI sets them up, see .github/workflows/build.yml):
 *   S2Q_TEST_PROOT   directory with `proot` and `loader` (build-proot.sh --host)
 *   S2Q_TEST_ROOTFS  a rootfs from make-test-rootfs.sh --compositor s2q-drm-probe
 *   S2Q_TEST_TOOLS   directory with static `s2q-bridge-sim` and `s2q-bridge-probe`
 *   S2Q_TEST_LAYER   the layer build's output directory, with `libs2q_drm.so`,
 *                    `libs2q_crash.so`, `bin/s2q-drm-probe`, `bin/s2q-crash-test`,
 *                    `bin/s2q-env-check` and `bin/s2q-vk-probe` for the host
 * Skipped otherwise.
 */
class ProotIntegrationTest {
    private val prootDir = System.getenv("S2Q_TEST_PROOT")
    private val rootfsDir = System.getenv("S2Q_TEST_ROOTFS")
    private val toolsDir = System.getenv("S2Q_TEST_TOOLS")
    private val layerDir = System.getenv("S2Q_TEST_LAYER")
    private lateinit var tmp: Path
    private var sim: Process? = null

    @Before
    fun setUp() {
        assumeTrue("S2Q_TEST_PROOT, S2Q_TEST_ROOTFS, S2Q_TEST_TOOLS and S2Q_TEST_LAYER not set",
            prootDir != null && rootfsDir != null && toolsDir != null && layerDir != null)
        tmp = Files.createTempDirectory("s2q-proot")
    }

    @After
    fun tearDown() {
        sim?.destroyForcibly()
        if (::tmp.isInitialized) deleteTree(tmp)
    }

    @Test
    fun sessionRunsInsideTheGuest() {
        val layout = installGuest()
        val selftest = layout.overlay.resolve("session/selftest")
        Files.write(selftest, SELFTEST.toByteArray())
        selftest.toFile().setExecutable(true)
        writeConf(layout, "S2Q_BRIDGE_WAIT=20\nS2Q_SESSION_CMD=/opt/steam2quest/session/selftest\nS2Q_PROBE_DELAY=1\n" +
            "S2Q_FRAME_WAIT=2\n")
        startSim(layout)
        val (log, exit) = runSession(layout)

        val checks = Regex("""^CHECK (\w+)=(.*)$""", RegexOption.MULTILINE)
            .findAll(log).associate { it.groupValues[1] to it.groupValues[2].trim() }
        fun check(name: String, expected: String) = assertEquals(expected, checks[name], "CHECK $name\n$log")

        assertEquals(0, exit, log)
        check("uid", "1000")
        check("gid", "1000")
        check("user", "steamos")
        check("home", "/home/steamos")
        check("pwd", "/home/steamos")
        check("xdg", "/run/user/1000")
        check("resolv", "1")
        check("leak", "0")
        check("health", "0")
        check("hardlink", "x")
        check("socket", "yes")
        check("shm", "ok")
        check("logs", "ok")
        assertEquals("from-guest", Files.readString(layout.logs.resolve("selftest.txt")).trim())
        check("probe", "0")
        // The crash reporter under PRoot, which sees every signal first: the
        // report with the unwinder's backtrace, and the program still ends on
        // SIGSEGV. Then a crash in code without unwind tables, past which the
        // frame records go on.
        check("crash", "139")
        check("crashlog", "1")
        assertTrue((checks["crashframes"]?.toIntOrNull() ?: 0) >= 6, "CHECK crashframes\n$log")
        check("nounwind", "139")
        assertTrue((checks["nounwindrecords"]?.toIntOrNull() ?: 0) >= 4, "CHECK nounwindrecords\n$log")
        // The environment check, under PRoot and its System V IPC emulation:
        // shared memory that another process attaches, as an X server does.
        check("envexit", "0")
        for (c in listOf("sysv_shm", "sysv_sem", "sysv_msg", "posix_shm", "memfd", "eventfd", "epoll", "unix_socket")) {
            check("env_$c", "ok")
        }
        check("sysvshared", "1")
        // The /proc stand-ins, read through PRoot's binds over the host's files.
        check("procversion", "1")
        check("btime", "${STAND_IN_FACTS.nowSeconds - 1000}")
        check("cpus", "${STAND_IN_FACTS.cpus}")
        check("uptime", "1000.00")
        check("caplastcap", "40")
        check("pidmax", "${ProcStandIns.PID_MAX_LIMIT}")
        // The session's own run of it, at its start.
        assertTrue(Regex("""guest environment: \d+ of \d+ work.* \(env-check\.txt has each\)""").containsMatchIn(log), log)
        assertTrue(Files.readString(layout.logs.resolve("env-check.txt")).contains(Regex("""(?m)^sysv-shm +ok """)))
        // The session's GPU check. The test rootfs has no Vulkan loader.
        assertTrue("GPU: no Vulkan loader (libvulkan.so.1) in the guest (vk-probe.txt has each)" in log, log)
        assertTrue(Files.readString(layout.logs.resolve("vk-probe.txt")).startsWith("loader: libvulkan.so.1: "))
        check("done", "yes")
        assertTrue("DANGER-health-check-ran" !in log, "the health check ran\n$log")
        // The session script's own bridge check, before the session command.
        assertTrue("[s2q-session] probe: tracking ok" in log, log)
        // SteamVR is started as the Frame's steamvr.service starts it: vrstartup
        // starts vrserver, then vrcmd attaches to it (the stand-in vrcmd, like the
        // real one, fails if no vrserver runs).
        assertTrue("starting SteamVR as steamvr.service does: vrstartup, then vrcmd --background --waitforquit" in log, log)
        assertTrue("SteamVR: vrserver is running" in log, log)
        assertTrue("SteamVR: vrserver is answering" in log, log)
        // What vrserver logged about the driver is shown in the session log (and so on the panel).
        assertTrue("[vrserver.txt] stand-in vrserver: driver steam2quest loaded" in log, log)
        // What SteamVR's processes actually loaded, read from /proc. The stand-ins
        // are shell scripts, so they load neither our driver nor Vulkan.
        assertTrue(Regex("""vrserver \(pid \d+\) loaded drivers: none""").containsMatchIn(log), log)
        assertTrue("vrserver has not loaded driver_steam2quest.so (or unloaded it)" in log, log)
        assertTrue(Regex("""processes in this app: [1-9]\d* \(with vrcompositor\)""").containsMatchIn(log), log)
        assertTrue(Regex("""vrcompositor started \(pid \d+\): """).containsMatchIn(log), log)
        assertTrue(Regex("""vrcompositor environment: .*XDG_RUNTIME_DIR=/run/user/1000""").containsMatchIn(log), log)

        // The stand-in display under PRoot. The session's check of it saw the
        // immersive view's display (both eyes side by side) through the bridge.
        assertTrue(Regex("""stand-in display: on for vrcompositor,vrserver \(log: /var/log/steam2quest/drm\.log\); """ +
            """its test: /dev/dri/card0: 226:0, msm 1\.12\.0; DSI-1 connected, 2400x1000 at 72\.00 Hz; """ +
            """vblank every [0-9.]+ ms""").containsMatchIn(log), log)
        // It was preloaded into SteamVR, past the launcher scripts, into the
        // stand-in vrcompositor (s2q-drm-probe, dynamically linked).
        assertTrue("vrcompositor loaded: capture layer no; Vulkan drivers: none; also: libs2q_drm.so libs2q_crash.so" in log, log)
        // It sends no frame (it has no capture layer), so after S2Q_FRAME_WAIT
        // the session says where its threads wait: in a system call, or the
        // kernel function where reading that is refused.
        assertTrue(Regex("""vrcompositor \(pid \d+\) has sent no frame in \d+ s; where its (thread waits|\d+ threads wait): """ +
            """(.*; )?vrcompositor: (in |\(unreadable\))""").containsMatchIn(log), log)
        assertTrue("crash reporter: on in SteamVR's processes (log: /var/log/steam2quest/crash.log)" in log, log)
        assertTrue(Regex("""vrcompositor environment: .*LD_PRELOAD=/opt/steam2quest/layer/libs2q_drm\.so""")
            .containsMatchIn(log), log)
        // There it was active and gave the compositor the headset's display.
        val drmLog = Files.readString(layout.logs.resolve("drm.log"))
        println("===== drm.log\n$drmLog")
        assertTrue("stand-in display active in vrcompositor" in drmLog, drmLog)
        assertTrue(Regex("""opened /dev/dri/card0 as fd \d+ \(master\): headset on connector DSI-1, 2400x1000 at 72\.00 Hz""")
            .containsMatchIn(drmLog), drmLog)
        assertTrue("first WAIT_VBLANK -> ok" in drmLog, drmLog)

        // The panel's progress line: as far as the stand-ins go. They are
        // shell scripts and s2q-drm-probe, so vrserver loads no driver and
        // vrcompositor no capture layer.
        val progressText = Files.readString(layout.logs.resolve(SessionProgress.FILE_NAME))
        println("===== progress.txt\n$progressText")
        for (line in listOf("bridge ok", "gpu failed", "steamvr ok", "driver failed", "compositor ok", "layer failed")) {
            assertTrue(line in progressText.lines(), "no \"$line\" in progress.txt:\n$progressText")
        }
        val steps = SessionProgress.read(layout.logs.resolve(SessionProgress.FILE_NAME), SessionProgress.State.WAITING)
        assertEquals(SessionProgress.STEAMVR, steps.map { it.id })
    }

    /** S2Q_TEST_PICTURE=1: the session sends the test picture in place of SteamVR and Steam. */
    @Test
    fun testPictureReachesTheHeadset() {
        val layout = installGuest()
        writeConf(layout, "S2Q_BRIDGE_WAIT=20\nS2Q_TEST_PICTURE=1\nS2Q_TEST_PICTURE_SECONDS=3\n")
        startSim(layout)
        val (log, exit) = runSession(layout)

        assertEquals(0, exit, log)
        assertTrue("showing the test picture in place of SteamVR and Steam (S2Q_TEST_PICTURE=1)" in log, log)
        assertTrue("probe: test picture 2400x1000" in log, log)
        assertTrue("probe: test picture: first frame sent" in log, log)
        val sent = Regex("""probe: test picture: (\d+) frames sent in all""").find(log)?.groupValues?.get(1)?.toInt()
        assertTrue(sent != null && sent >= 30, "frames sent: $sent\n$log")  // 3 s at about 30 a second
        assertTrue("starting SteamVR" !in log, log)
        // The immersive view's side received them.
        val received = stopSim()
        assertTrue(received >= 30, "the simulator received $received frames")
        // The panel's progress line has the test picture's steps.
        val steps = SessionProgress.read(layout.logs.resolve(SessionProgress.FILE_NAME), SessionProgress.State.DONE)
        assertEquals("bridge=DONE picture=DONE frames=DONE", steps.joinToString(" ") { "${it.id}=${it.state}" })
    }

    /** The installed runtime and what GuestAssets copies from the APK, laid out as the app lays them out. */
    private fun installGuest(): RuntimeLayout {
        // nativeLibraryDir as Android lays it out.
        val native = Files.createDirectories(tmp.resolve("native"))
        Files.createSymbolicLink(native.resolve("libproot.so"), Paths.get(prootDir!!, "proot"))
        Files.createSymbolicLink(native.resolve("libproot-loader.so"), Paths.get(prootDir, "loader"))
        val layout = RuntimeLayout(tmp.resolve("files"), native, tmp.resolve("cache"))
        assertTrue(layout.hasProot)

        // The installed runtime, plus a health check that must never run.
        run("cp", "-a", "$rootfsDir/.", Files.createDirectories(layout.rootfs).toString())
        val healthCheck = layout.rootfs.resolve("usr/bin/steam-health-check")
        Files.write(healthCheck, "#!/bin/sh\necho DANGER-health-check-ran\nexit 3\n".toByteArray())
        healthCheck.toFile().setExecutable(true)

        layout.prepareGuestDirs()
        layout.writeResolvConf(listOf("192.0.2.53"))

        // What GuestAssets copies from the APK.
        val assets = Paths.get("../app/src/main/assets/guest").toAbsolutePath().normalize()
        run("cp", "-a", "$assets/session", layout.overlay.toString())
        Files.createDirectories(layout.overlay.resolve("bin"))
        Files.copy(Paths.get(toolsDir!!, "s2q-bridge-probe"), layout.overlay.resolve("bin/s2q-bridge-probe"))
        layout.overlay.resolve("bin/s2q-bridge-probe").toFile().setExecutable(true)
        // The stand-in display and the crash reporter, built for the host.
        Files.createDirectories(layout.overlay.resolve("layer/bin"))
        for (f in listOf("libs2q_drm.so", "libs2q_crash.so", "bin/s2q-drm-probe", "bin/s2q-crash-test", "bin/s2q-env-check",
                "bin/s2q-vk-probe")) {
            Files.copy(Paths.get(layerDir!!, f), layout.overlay.resolve("layer/$f"))
            if (f.startsWith("bin/")) layout.overlay.resolve("layer/$f").toFile().setExecutable(true)
        }
        return layout
    }

    private fun writeConf(layout: RuntimeLayout, text: String) {
        val conf = Files.createDirectories(layout.home.resolve(".config/steam2quest")).resolve("session.conf")
        Files.write(conf, text.toByteArray())
    }

    /**
     * The immersive view's side of the bridge, with a display unlike the
     * stand-in display's defaults (3360x1760 at 90 Hz).
     */
    private fun startSim(layout: RuntimeLayout) {
        sim = ProcessBuilder(Paths.get(toolsDir!!, "s2q-bridge-sim").toString(),
            "--socket", layout.bridgeSocket.toString(), "--seconds", "90", "--eye", "1200x1000", "--rate", "72")
            .redirectErrorStream(true).redirectOutput(tmp.resolve("sim.log").toFile()).start()
        waitFor { Files.exists(layout.bridgeSocket) }
    }

    /** Stops the simulator; returns how many frames it received. */
    private fun stopSim(): Int {
        val p = sim ?: fail("the simulator is not running")
        p.destroy()  // SIGTERM: it says what it received, then exits
        assertTrue(p.waitFor(10, TimeUnit.SECONDS), "the simulator did not stop")
        sim = null
        val log = Files.readString(tmp.resolve("sim.log"))
        println("===== sim.log\n$log")
        return Regex("""stopping after (\d+) frames received""").find(log)?.groupValues?.get(1)?.toInt()
            ?: fail("the simulator did not say how many frames it received:\n$log")
    }

    /**
     * Runs the session script as the app launches it (GuestSession): with
     * PRoot's switches from session.conf, and stand-ins for the /proc files,
     * here for every one of them, as on a Quest that hides them all. Returns
     * its output and exit status.
     */
    private fun runSession(layout: RuntimeLayout): Pair<String, Int> {
        val options = ProotOptions.fromSessionConf(layout.sessionConf)
        val standIns = ProcStandIns.prepare(layout.procStandIns, STAND_IN_FACTS) { false }
        val launch = ProotCommand.build(layout, listOf("/bin/bash", "${ProotCommand.GUEST_OVERLAY}/session/s2q-session"),
            extraBinds = standIns, options = options)
        val pb = ProcessBuilder(launch.argv).directory(layout.base.toFile()).redirectErrorStream(true)
        pb.environment().putAll(launch.env)
        pb.environment()["S2Q_TEST_LEAK"] = "host-only"   // must not reach the guest
        val guest = pb.start()
        val output = StringBuilder()
        val reader = Thread { guest.inputStream.bufferedReader().forEachLine { output.appendLine(it) } }
        reader.start()
        if (!guest.waitFor(120, TimeUnit.SECONDS)) {
            guest.destroyForcibly()
            fail("guest session did not finish:\n$output")
        }
        reader.join(5000)
        val log = output.toString()
        println(log)
        return log to guest.exitValue()
    }

    private fun run(vararg cmd: String) {
        val p = ProcessBuilder(*cmd).redirectErrorStream(true).start()
        val out = p.inputStream.bufferedReader().readText()
        assertEquals(0, p.waitFor(), "${cmd.joinToString(" ")}: $out")
    }

    private fun waitFor(condition: () -> Boolean) {
        val deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(10)
        while (!condition()) {
            if (System.nanoTime() > deadline) fail("timed out; simulator log:\n" + tmp.resolve("sim.log").toFile().readText())
            Thread.sleep(50)
        }
    }

    companion object {
        /** What the /proc stand-ins say; 3 CPUs, unlike any runner. */
        private val STAND_IN_FACTS = ProcStandIns.Facts(
            cpus = 3, uptimeSeconds = 1000.0, nowSeconds = 1_800_000_000, kernelRelease = "5.10.0-s2q-test")

        /** Runs as the session command, inside the guest. */
        private val SELFTEST = """
            #!/bin/sh
            echo "CHECK uid=${'$'}(id -u)"
            echo "CHECK gid=${'$'}(id -g)"
            echo "CHECK user=${'$'}(id -un)"
            echo "CHECK home=${'$'}HOME"
            echo "CHECK pwd=${'$'}(pwd)"
            echo "CHECK xdg=${'$'}XDG_RUNTIME_DIR"
            echo "CHECK resolv=${'$'}(grep -c 192.0.2.53 /etc/resolv.conf)"
            echo "CHECK leak=${'$'}(env | grep -c S2Q_TEST_LEAK)"
            /usr/bin/steam-health-check
            echo "CHECK health=${'$'}?"
            echo x > /tmp/a && ln /tmp/a /tmp/b && echo "CHECK hardlink=${'$'}(cat /tmp/b)"
            [ -S /run/steam2quest/bridge.sock ] && echo "CHECK socket=yes"
            touch /dev/shm/s2q-test && echo "CHECK shm=ok"
            echo from-guest > /var/log/steam2quest/selftest.txt && echo "CHECK logs=ok"
            /opt/steam2quest/bin/s2q-bridge-probe --timeout 5
            echo "CHECK probe=${'$'}?"
            crashes=/var/log/steam2quest/crash-test.log
            LD_PRELOAD=/opt/steam2quest/layer/libs2q_crash.so S2Q_CRASH_LOG=${'$'}crashes \
                /opt/steam2quest/layer/bin/s2q-crash-test segv
            echo "CHECK crash=${'$'}?"
            cat ${'$'}crashes
            echo "CHECK crashlog=${'$'}(grep -c 'SIGSEGV at address 0x8 (not mapped)${'$'}' ${'$'}crashes)"
            echo "CHECK crashframes=${'$'}(grep -c '     #[0-9]* 0x.*s2q-crash-test+0x' ${'$'}crashes)"
            : > ${'$'}crashes
            LD_PRELOAD=/opt/steam2quest/layer/libs2q_crash.so S2Q_CRASH_LOG=${'$'}crashes \
                /opt/steam2quest/layer/bin/s2q-crash-test nounwind
            echo "CHECK nounwind=${'$'}?"
            cat ${'$'}crashes
            echo "CHECK nounwindrecords=${'$'}(grep -c '     0x.*s2q-crash-test+0x' ${'$'}crashes)"
            env_check=/tmp/env-check.txt
            /opt/steam2quest/layer/bin/s2q-env-check > ${'$'}env_check
            echo "CHECK envexit=${'$'}?"
            cat ${'$'}env_check
            for c in sysv-shm sysv-sem sysv-msg posix-shm memfd eventfd epoll unix-socket; do
                echo "CHECK env_${'$'}(echo ${'$'}c | tr - _)=${'$'}(awk -v c=${'$'}c '${'$'}1 == c { print ${'$'}2 }' ${'$'}env_check)"
            done
            echo "CHECK sysvshared=${'$'}(grep -c '^sysv-shm  *ok (shared with another process)${'$'}' ${'$'}env_check)"
            echo "CHECK procversion=${'$'}(grep -c 'Steam2Quest: a stand-in' /proc/version)"
            echo "CHECK btime=${'$'}(awk '${'$'}1 == "btime" { print ${'$'}2 }' /proc/stat)"
            echo "CHECK cpus=${'$'}(grep -c '^cpu[0-9]' /proc/stat)"
            echo "CHECK uptime=${'$'}(cut -d' ' -f1 /proc/uptime)"
            echo "CHECK caplastcap=${'$'}(cat /proc/sys/kernel/cap_last_cap)"
            echo "CHECK pidmax=${'$'}(cat /proc/sys/kernel/pid_max)"
            sleep 3  # time for the session's vrcompositor probe (S2Q_PROBE_DELAY=1)
            echo "CHECK done=yes"
        """.trimIndent() + "\n"
    }
}
