// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.steam2quest.core

import java.nio.file.Files
import java.nio.file.Path
import java.nio.file.Paths
import java.util.Locale

/**
 * The processes that run as this app's user, read from /proc: the app, PRoot,
 * and everything in the guest (PRoot's loader gives them their real names).
 * The report lists them as they were when it was saved, so it shows whether
 * vrserver and vrcompositor were still running, and which started which.
 */
object Processes {
    data class Info(
        val pid: Int,
        val ppid: Int,
        val state: String,    // R, S, D, Z, T...
        val rssKb: Long,      // -1: not known
        val name: String,     // the kernel's name for it (at most 15 characters)
        val command: String,  // its command line, shortened
    )

    const val MAX_COMMAND = 240

    /** The processes in [proc] that run as user [uid] (default: this process's), by pid. */
    fun list(proc: Path = Paths.get("/proc"), uid: String? = null): List<Info> {
        val user = uid ?: realUid(proc.resolve("self/status")) ?: return emptyList()
        val dirs = try {
            Files.newDirectoryStream(proc).use { s -> s.filter { isPid(it.fileName.toString()) } }
        } catch (e: Exception) {
            return emptyList()
        }
        val out = ArrayList<Info>()
        for (dir in dirs) {
            val status = fields(dir.resolve("status")) ?: continue  // gone, or not ours to read
            if (status["Uid"]?.let { firstWord(it) } != user) continue
            out.add(
                Info(
                    pid = dir.fileName.toString().toInt(),
                    ppid = status["PPid"]?.toIntOrNull() ?: 0,
                    state = status["State"]?.let { firstWord(it) } ?: "?",
                    rssKb = status["VmRSS"]?.let { firstWord(it).toLongOrNull() } ?: -1,
                    name = status["Name"] ?: "?",
                    command = command(dir.resolve("cmdline")),
                ),
            )
        }
        out.sortBy { it.pid }
        return out
    }

    /** One line per process, under a heading line. */
    fun describe(list: List<Info>): List<String> {
        val lines = ArrayList<String>()
        lines.add(String.format(Locale.ROOT, "%7s %7s %2s %7s  %-15s  %s", "pid", "ppid", "st", "rss MB", "name", "command"))
        for (p in list) {
            val rss = if (p.rssKb < 0) "-" else String.format(Locale.ROOT, "%.0f", p.rssKb / 1024.0)
            lines.add(
                String.format(Locale.ROOT, "%7d %7d %2s %7s  %-15s  %s", p.pid, p.ppid, p.state, rss, p.name, p.command),
            )
        }
        return lines
    }

    private fun isPid(name: String) = name.isNotEmpty() && name.all { it in '0'..'9' }

    private fun firstWord(value: String) = value.trim().split(' ', '\t').first()

    private fun realUid(status: Path): String? = fields(status)?.get("Uid")?.let { firstWord(it) }

    /** "Key:\tvalue" lines, or null if the file can't be read. */
    private fun fields(path: Path): Map<String, String>? = try {
        val map = HashMap<String, String>()
        for (line in String(Files.readAllBytes(path), Charsets.UTF_8).split('\n')) {
            val colon = line.indexOf(':')
            if (colon > 0) map[line.substring(0, colon)] = line.substring(colon + 1).trim()
        }
        map
    } catch (e: Exception) {
        null
    }

    /** The command line with its arguments' NULs as spaces, or "" (a kernel thread, or gone). */
    private fun command(path: Path): String = try {
        val text = String(Files.readAllBytes(path), Charsets.UTF_8).replace('\u0000', ' ').trim()
        if (text.length <= MAX_COMMAND) text else text.substring(0, MAX_COMMAND) + "..."
    } catch (e: Exception) {
        ""
    }
}
