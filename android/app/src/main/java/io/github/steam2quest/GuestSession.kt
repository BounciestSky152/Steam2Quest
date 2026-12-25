// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.steam2quest

import android.content.Context
import android.net.ConnectivityManager
import android.util.Log
import io.github.steam2quest.core.ProotCommand
import io.github.steam2quest.core.RuntimeLayout
import java.io.File
import java.io.IOException
import java.nio.file.Files
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/**
 * Runs the Steam Frame userland's session (SteamVR + Steam) under PRoot.
 */
class GuestSession(private val context: Context) {
    private val layout: RuntimeLayout = S2q.layout(context)
    private var process: Process? = null
    private var waiter: Thread? = null
    @Volatile private var stopRequested = false

    val running: Boolean get() = process?.isAlive == true

    /**
     * Called (on a background thread) when the guest exits, with its status and
     * whether something other than [stop] killed it with SIGKILL.
     */
    var onExit: ((code: Int, killed: Boolean) -> Unit)? = null

    @Synchronized
    fun start() {
        if (running) return
        if (!layout.isInstalled) throw IOException(context.getString(R.string.error_not_installed))
        if (!layout.hasProot) throw IOException(context.getString(R.string.error_no_proot))

        layout.prepareGuestDirs()
        GuestAssets.sync(context, layout.overlay.toFile())
        layout.writeResolvConf(dnsServers())
        trimLog()

        // The headset's time zone, so Steam's clock matches it (the image's own
        // default is another zone).
        val env = ProotCommand.defaultGuestEnv() + ("TZ" to java.util.TimeZone.getDefault().id)
        val launch = ProotCommand.build(
            layout, listOf("/bin/bash", "${ProotCommand.GUEST_OVERLAY}/session/s2q-session"), guestEnv = env)
        val log = layout.sessionLog.toFile()
        log.appendText("\n=== ${timestamp()} starting session (build ${BuildConfig.COMMIT}) ===\n")
        val pb = ProcessBuilder(launch.argv)
            .directory(layout.base.toFile())
            .redirectErrorStream(true)
            .redirectOutput(ProcessBuilder.Redirect.appendTo(log))
        pb.environment().putAll(launch.env)
        val p = pb.start()
        process = p
        stopRequested = false
        Log.i(S2q.TAG, "guest session started")

        waiter = Thread({
            val code = try {
                p.waitFor()
            } catch (_: InterruptedException) {
                -1
            }
            // Process.waitFor gives 128 + the signal for a process a signal ended.
            val killed = code == 128 + 9 && !stopRequested
            log.appendText("=== ${timestamp()} session exited with status $code ===\n")
            if (killed) log.appendText(KILLED_NOTE)
            Log.i(S2q.TAG, "guest session exited: $code" + if (killed) " (killed)" else "")
            onExit?.invoke(code, killed)
        }, "s2q-guest-wait").apply { isDaemon = true; start() }
    }

    @Synchronized
    fun stop() {
        val p = process ?: return
        process = null
        stopRequested = true
        // PRoot was started with --kill-on-exit: ending it ends the whole guest tree.
        p.destroy()
        try {
            if (!p.waitFor(3, java.util.concurrent.TimeUnit.SECONDS)) p.destroyForcibly()
        } catch (_: InterruptedException) {
            p.destroyForcibly()
        }
    }

    private fun dnsServers(): List<String> {
        val cm = context.getSystemService(ConnectivityManager::class.java) ?: return emptyList()
        val net = cm.activeNetwork ?: return emptyList()
        val servers = cm.getLinkProperties(net)?.dnsServers ?: return emptyList()
        // IPv4 first; drop IPv6 scope suffixes, which not every resolver accepts.
        return servers.mapNotNull { it.hostAddress?.substringBefore('%') }.sortedBy { ':' in it }
    }

    /** Keeps the log from growing without bound across sessions. */
    private fun trimLog() {
        val log = layout.sessionLog
        if (Files.isRegularFile(log) && Files.size(log) > MAX_LOG_BYTES) {
            val old = File(log.toString() + ".1")
            old.delete()
            log.toFile().renameTo(old)
        }
    }

    private fun timestamp(): String = SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.US).format(Date())

    companion object {
        private const val MAX_LOG_BYTES = 4L shl 20
        private const val KILLED_NOTE =
            "PRoot was killed (SIGKILL), and not by Stop. On Android 12 and newer that is usually the " +
                "system's limit on an app's child processes: docs/BUILDING.md, Headset setup, step 3 has " +
                "the adb commands that lift it. `adb logcat -d | grep -i phantom` shows whether it was.\n"
    }
}
