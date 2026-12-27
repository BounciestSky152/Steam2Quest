// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.steam2quest.core

import java.nio.file.Files
import java.nio.file.Path
import java.nio.file.Paths
import java.util.Locale

/**
 * Stand-ins for files in /proc that Android keeps from apps (SELinux has
 * refused /proc/stat to them since Android 8) and that desktop Linux
 * programs read: for CPU counts and load, the boot time, the kernel's
 * version and limits. A program that can't open them may fail or misread
 * the system, so before the guest starts, a file is written for each one
 * the app itself can't read (the guest runs as the app does), and PRoot
 * binds it over the real one. The ones the app can read stay as they are.
 *
 * Termux's distribution launcher does the same, with fixed files; these
 * are written for this device at each start: its CPU count, boot time and
 * kernel release.
 */
object ProcStandIns {
    /** The files, in the guest. */
    val FILES = listOf(
        "/proc/stat",
        "/proc/loadavg",
        "/proc/uptime",
        "/proc/version",
        "/proc/vmstat",
        "/proc/sys/kernel/cap_last_cap",
        "/proc/sys/fs/inotify/max_user_watches",
        "/proc/sys/kernel/pid_max",
    )

    /** What the stand-ins say about this device. */
    data class Facts(
        val cpus: Int,
        val uptimeSeconds: Double,
        val nowSeconds: Long,
        val kernelRelease: String,
        val memFreeKb: Long = 0,
    )

    /**
     * Writes a stand-in into [dir] for each file of [FILES] that [readable]
     * says can't be read, and returns the binds that put them in place.
     */
    fun prepare(dir: Path, facts: Facts, readable: (String) -> Boolean = ::canRead): List<Bind> {
        val binds = mutableListOf<Bind>()
        for (guest in FILES) {
            if (readable(guest)) continue
            Files.createDirectories(dir)
            val file = dir.resolve(guest.removePrefix("/proc/").replace('/', '_'))
            val part = file.resolveSibling(file.fileName.toString() + ".part")
            Files.write(part, content(guest, facts).toByteArray(Charsets.US_ASCII))
            Files.move(part, file, java.nio.file.StandardCopyOption.REPLACE_EXISTING)
            binds += Bind(file.toString(), guest)
        }
        return binds
    }

    /** Whether this process can read [path]. */
    fun canRead(path: String): Boolean = try {
        Files.newInputStream(Paths.get(path)).use { it.read() }
        true
    } catch (e: Exception) {
        false
    }

    /** MemFree from a meminfo file (Android lets apps read /proc/meminfo), in kB; 0 if unknown. */
    fun memFreeKb(meminfo: Path = Paths.get("/proc/meminfo")): Long = try {
        String(Files.readAllBytes(meminfo), Charsets.US_ASCII).lineSequence()
            .firstOrNull { it.startsWith("MemFree:") }
            ?.split(Regex("\\s+"))?.getOrNull(1)?.toLongOrNull() ?: 0
    } catch (e: Exception) {
        0
    }

    /** The stand-in for [guest], one of [FILES]. */
    fun content(guest: String, facts: Facts): String {
        val cpus = facts.cpus.coerceAtLeast(1)
        val up = facts.uptimeSeconds.coerceAtLeast(1.0)
        return when (guest) {
            "/proc/stat" -> stat(cpus, up, facts.nowSeconds)
            "/proc/loadavg" -> "0.10 0.10 0.10 1/128 1000\n"
            "/proc/uptime" -> String.format(Locale.ROOT, "%.2f %.2f\n", up, up * cpus * IDLE)
            "/proc/version" -> "Linux version ${facts.kernelRelease} (android@quest) " +
                "(Steam2Quest: a stand-in, Android keeps /proc/version from apps) #1 SMP PREEMPT\n"
            "/proc/vmstat" -> vmstat(facts.memFreeKb)
            "/proc/sys/kernel/cap_last_cap" -> "${capLastCap(facts.kernelRelease)}\n"
            "/proc/sys/fs/inotify/max_user_watches" -> "8192\n"
            // The most a 64-bit kernel allows, so never below the real limit:
            // a program may take a process ID above it for a bad one.
            "/proc/sys/kernel/pid_max" -> "$PID_MAX_LIMIT\n"
            else -> throw IllegalArgumentException("no stand-in for $guest")
        }
    }

    /** PID_MAX_LIMIT on 64-bit kernels. */
    const val PID_MAX_LIMIT = 4_194_304

    /** USER_HZ: /proc/stat counts time in 1/100 s. */
    private const val HZ = 100
    private const val USER = 0.10
    private const val SYSTEM = 0.05
    private const val IDLE = 0.85

    private fun stat(cpus: Int, up: Double, now: Long): String = buildString {
        val ticks = (up * HZ).toLong()
        val user = (ticks * USER).toLong()
        val system = (ticks * SYSTEM).toLong()
        val idle = ticks - user - system
        // user nice system idle iowait irq softirq steal guest guest_nice
        fun cpu(name: String, n: Int) = append("$name ${user * n} 0 ${system * n} ${idle * n} 0 0 0 0 0 0\n")
        cpu("cpu ", cpus)
        for (i in 0 until cpus) cpu("cpu$i", 1)
        append("intr 0\n")
        append("ctxt 0\n")
        append("btime ${now - up.toLong()}\n")
        append("processes 0\n")
        append("procs_running 1\n")
        append("procs_blocked 0\n")
        append("softirq 0 0 0 0 0 0 0 0 0 0 0\n")
    }

    private fun vmstat(memFreeKb: Long): String = buildString {
        append("nr_free_pages ${memFreeKb / 4}\n")
        for (key in listOf(
            "nr_inactive_anon", "nr_active_anon", "nr_inactive_file", "nr_active_file", "nr_unevictable",
            "nr_mlock", "nr_anon_pages", "nr_mapped", "nr_file_pages", "nr_dirty", "nr_writeback",
            "nr_shmem", "nr_slab_reclaimable", "nr_slab_unreclaimable", "nr_kernel_stack",
            "nr_page_table_pages", "nr_swapcached", "pgpgin", "pgpgout", "pswpin", "pswpout",
            "pgalloc_normal", "pgfree", "pgactivate", "pgdeactivate", "pgfault", "pgmajfault",
            "pgsteal_kswapd", "pgscan_kswapd", "oom_kill",
        )) append("$key 0\n")
    }

    /**
     * The highest capability number the kernel knows: 40
     * (CAP_CHECKPOINT_RESTORE) from Linux 5.9, 39 (CAP_BPF) and 38
     * (CAP_PERFMON) in 5.8, 37 (CAP_AUDIT_READ) before.
     */
    fun capLastCap(kernelRelease: String): Int {
        val m = Regex("""^(\d+)\.(\d+)""").find(kernelRelease) ?: return 40
        val major = m.groupValues[1].toInt()
        val minor = m.groupValues[2].toInt()
        return when {
            major > 5 || (major == 5 && minor >= 9) -> 40
            major == 5 && minor == 8 -> 39
            else -> 37
        }
    }
}
