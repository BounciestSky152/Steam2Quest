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
