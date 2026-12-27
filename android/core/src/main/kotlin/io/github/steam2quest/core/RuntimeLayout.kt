// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.steam2quest.core

import java.nio.file.Files
import java.nio.file.Path

/**
 * Where everything lives in the app's private storage, and where it appears
 * inside the guest.
 *
 * | host (app storage)        | guest                      |
 * |---------------------------|----------------------------|
 * | runtime/rootfs            | /                          |
 * | home                      | /home/steamos              |
 * | tmp                       | /tmp                       |
 * | shm                       | /dev/shm                   |
 * | run-user                  | /run/user/1000             |
 * | bridge (bridge.sock)      | /run/steam2quest           |
 * | overlay                   | /opt/steam2quest           |
 * | etc/resolv.conf           | /etc/resolv.conf           |
 * | logs                      | /var/log/steam2quest       |
 * | proc/stat, …              | /proc/stat, … (stand-ins for the ones Android hides) |
 */
class RuntimeLayout(val base: Path, val nativeLibDir: Path, val cacheDir: Path) {
    val runtimeDir: Path = base.resolve("runtime")
    val rootfs: Path = runtimeDir.resolve("rootfs")
    val rootfsPartial: Path = runtimeDir.resolve("rootfs.partial")
    val manifest: Path = runtimeDir.resolve("manifest.json")
    val home: Path = base.resolve("home")
    val tmp: Path = base.resolve("tmp")
    val shm: Path = base.resolve("shm")
    val runUser: Path = base.resolve("run-user")
    val bridgeDir: Path = base.resolve("bridge")
    val bridgeSocket: Path = bridgeDir.resolve("bridge.sock")
    val overlay: Path = base.resolve("overlay")
    val etc: Path = base.resolve("etc")
    val resolvConf: Path = etc.resolve("resolv.conf")
    val logs: Path = base.resolve("logs")
    val sessionLog: Path = logs.resolve("session.log")
    /** The session's overrides, which the guest's session script sources. */
    val sessionConf: Path = home.resolve(".config/steam2quest/session.conf")
    /** Stand-ins for the /proc files Android keeps from apps (see [ProcStandIns]). */
    val procStandIns: Path = base.resolve("proc")
    val prootTmp: Path = cacheDir.resolve("proot")

    val proot: Path = nativeLibDir.resolve("libproot.so")
    val prootLoader: Path = nativeLibDir.resolve("libproot-loader.so")

    val isInstalled: Boolean
        get() = Files.isDirectory(rootfs) && Files.isRegularFile(manifest)

    val hasProot: Boolean
        get() = Files.isRegularFile(proot) && Files.isRegularFile(prootLoader)

    fun installedManifest(): BundleManifest? =
        if (Files.isRegularFile(manifest)) BundleManifest.parse(String(Files.readAllBytes(manifest))) else null

    /** Creates the writable directories the guest expects. */
    fun prepareGuestDirs() {
        for (d in listOf(home, tmp, shm, runUser, bridgeDir, overlay, etc, logs, prootTmp)) {
            Files.createDirectories(d)
        }
        // XDG_RUNTIME_DIR must be private to its owner.
        setOwnerOnly(runUser)
    }

    /** Writes the guest's resolv.conf from the device's current DNS servers. */
    fun writeResolvConf(servers: List<String>) {
        Files.createDirectories(etc)
        val usable = servers.filter { it.isNotBlank() }.ifEmpty { listOf("1.1.1.1", "8.8.8.8") }
        val text = buildString {
            append("# Written by Steam2Quest from the headset's network settings\n")
            for (s in usable.take(3)) append("nameserver ").append(s).append('\n')
        }
        Files.write(resolvConf, text.toByteArray())
    }

    private fun setOwnerOnly(p: Path) {
        try {
            Files.setPosixFilePermissions(p, java.nio.file.attribute.PosixFilePermissions.fromString("rwx------"))
        } catch (_: Exception) {
        }
    }
}
