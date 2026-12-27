// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.steam2quest.core

import java.nio.file.Files
import java.nio.file.LinkOption
import java.nio.file.Path

data class Bind(val host: String, val guest: String) {
    fun arg(): String = if (host == guest) host else "$host:$guest"
}

/** A process to start: argv[0] is the executable. */
data class Launch(val argv: List<String>, val env: Map<String, String>)

/**
 * PRoot's own switches. They apply before the guest starts, so the session's
 * overrides file (session.conf, which the guest's session script sources)
 * is read for them here too: `S2Q_PROOT_SYSVIPC=0` and `S2Q_PROOT_PROC=0`
 * turn them off.
 */
data class ProotOptions(
    /** PRoot emulates System V IPC (shared memory, semaphores, message queues), which Android's kernel lacks. */
    val sysvipc: Boolean = true,
    /** Stand-ins for the /proc files Android keeps from apps (see [ProcStandIns]). */
    val procStandIns: Boolean = true,
) {
    companion object {
        fun fromSessionConf(conf: Path): ProotOptions {
            val values = SessionConf.read(conf)
            return ProotOptions(
                sysvipc = values["S2Q_PROOT_SYSVIPC"] != "0",
                procStandIns = values["S2Q_PROOT_PROC"] != "0",
            )
        }
    }
}

/**
 * The simple assignments in a shell file such as session.conf
 * (`NAME=value`, `export NAME="value"`), as a shell would leave them; other
 * lines are skipped. The last assignment of a name counts.
 */
object SessionConf {
    private val ASSIGNMENT = Regex("""^\s*(?:export\s+)?([A-Za-z_][A-Za-z0-9_]*)=(.*)$""")

    fun read(conf: Path): Map<String, String> {
        val text = try {
            String(Files.readAllBytes(conf), Charsets.UTF_8)
        } catch (e: Exception) {
            return emptyMap()
        }
        return parse(text)
    }

    fun parse(text: String): Map<String, String> {
        val values = LinkedHashMap<String, String>()
        for (line in text.split('\n')) {
            val m = ASSIGNMENT.matchEntire(line.trimEnd('\r')) ?: continue
            values[m.groupValues[1]] = value(m.groupValues[2]) ?: continue
        }
        return values
    }

    /** The value a shell assigns for [raw], the text after '='; null if it isn't a plain one. */
    private fun value(raw: String): String? {
        if (raw.startsWith("'")) {
            val end = raw.indexOf('\'', 1)
            return if (end > 0) raw.substring(1, end) else null
        }
        if (raw.startsWith("\"")) {
            val end = raw.indexOf('"', 1)
            return if (end > 0) raw.substring(1, end) else null
        }
        // Unquoted: up to a blank (a comment may follow) or the end.
        val v = raw.takeWhile { !it.isWhitespace() && it != ';' }
        return if ('$' in v || '`' in v) null else v
    }
}

/**
 * Builds the PRoot command line that runs a program inside the Steam Frame
 * userland as the `steamos` user (uid/gid 1000).
 */
object ProotCommand {
    const val GUEST_UID = 1000
    const val GUEST_HOME = "/home/steamos"
    const val GUEST_OVERLAY = "/opt/steam2quest"
    const val GUEST_BRIDGE_DIR = "/run/steam2quest"
    /** Guest-side logs (the capture layer's) land next to session.log. */
    const val GUEST_LOGS = "/var/log/steam2quest"

    /**
     * SteamOS services that "repair" a Steam install (by deleting it) after
     * SteamVR fails to start a few times. They are replaced by a no-op inside
     * the guest; Steam2Quest supervises the session itself.
     */
    val NEUTRALIZED = listOf(
        "/usr/share/deckard/steamvr-health-check",
        "/usr/share/deckard/steam-health-check",  // where the Frame's 0.3.0 image has it
        "/usr/bin/steam-health-check",
    )

    fun defaultGuestEnv(): Map<String, String> = linkedMapOf(
        "HOME" to GUEST_HOME,
        "USER" to "steamos",
        "LOGNAME" to "steamos",
        "SHELL" to "/bin/bash",
        "PATH" to "/usr/local/sbin:/usr/local/bin:/usr/bin:/usr/sbin:/bin:/sbin",
        "LANG" to "C.UTF-8",
        "TMPDIR" to "/tmp",
        "XDG_RUNTIME_DIR" to "/run/user/$GUEST_UID",
        "S2Q_OVERLAY" to GUEST_OVERLAY,
        "S2Q_BRIDGE_SOCKET" to "$GUEST_BRIDGE_DIR/bridge.sock",
    )

    fun build(
        layout: RuntimeLayout,
        guestArgv: List<String>,
        guestEnv: Map<String, String> = defaultGuestEnv(),
        extraBinds: List<Bind> = emptyList(),
        options: ProotOptions = ProotOptions(),
    ): Launch {
        require(guestArgv.isNotEmpty()) { "no guest command" }
        val binds = mutableListOf(
            Bind("/dev", "/dev"),
            Bind("/proc", "/proc"),
            Bind("/sys", "/sys"),
            Bind(layout.shm.toString(), "/dev/shm"),
            Bind(layout.runUser.toString(), "/run/user/$GUEST_UID"),
            Bind(layout.bridgeDir.toString(), GUEST_BRIDGE_DIR),
            Bind(layout.home.toString(), GUEST_HOME),
            Bind(layout.tmp.toString(), "/tmp"),
            Bind(layout.overlay.toString(), GUEST_OVERLAY),
            Bind(layout.logs.toString(), GUEST_LOGS),
            Bind(layout.resolvConf.toString(), "/etc/resolv.conf"),
        )
        val noop = layout.overlay.resolve("session/noop")
        for (guest in NEUTRALIZED) {
            if (Files.exists(layout.rootfs.resolve(guest.removePrefix("/")), LinkOption.NOFOLLOW_LINKS)) {
                binds += Bind(noop.toString(), guest)
            }
        }
        binds += extraBinds

        val argv = mutableListOf(
            layout.proot.toString(),
            "--kill-on-exit",
            "--link2symlink",   // Android refuses hard links in app storage
        )
        if (options.sysvipc) argv += "--sysvipc"
        argv += listOf(
            "-r", layout.rootfs.toString(),
            "-i", "$GUEST_UID:$GUEST_UID",
            "-w", GUEST_HOME,
        )
        for (b in binds) {
            argv += "-b"
            argv += b.arg()
        }
        // Start from a clean environment so Android's variables don't leak in.
        argv += "/usr/bin/env"
        argv += "-i"
        for ((k, v) in guestEnv) argv += "$k=$v"
        argv += guestArgv

        val env = linkedMapOf(
            "PROOT_LOADER" to layout.prootLoader.toString(),
            "PROOT_TMP_DIR" to layout.prootTmp.toString(),
        )
        return Launch(argv, env)
    }
}
