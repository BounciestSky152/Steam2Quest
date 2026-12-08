// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.steam2quest.core

import java.nio.file.Files
import java.nio.file.Path
import kotlin.streams.toList

/**
 * One text file with what is needed to see what a session did: the session
 * log, the compositor capture log, SteamVR's logs and the app's own log. The
 * app's "Save report" button writes it to Download, so `adb pull` gets all of
 * it in one go. Every section starts with a line `===== <name>`.
 */
object Report {
    const val FILE_NAME = "steam2quest-report.txt"
    const val SESSION_LINES = 400
    const val LOG_LINES = 300
    const val APP_LINES = 400
    private const val MAX_BYTES = 256 * 1024

    /**
     * The report for [layout]'s logs. [header] lines go first (build, device,
     * time); [appLog] is the app's own log, if it could be read.
     */
    fun build(layout: RuntimeLayout, header: List<String>, appLog: String? = null): String = buildString {
        append("Steam2Quest report\n")
        for (line in header) append(line).append('\n')
        val logs = layout.logs
        section(layout.sessionLog, "session.log", SESSION_LINES)
        section(logs.resolve("capture.log"), "capture.log", LOG_LINES)
        for (f in files(logs.resolve("steamvr"))) section(f, "steamvr/${f.fileName}", LOG_LINES)
        val listed = setOf(layout.sessionLog.fileName.toString(), "session.log.1", "capture.log")
        for (f in files(logs)) {
            if (f.fileName.toString() !in listed) section(f, f.fileName.toString(), LOG_LINES)
        }
        if (appLog != null) {
            append("\n===== app log (last $APP_LINES lines)\n")
            append(lastLines(appLog, APP_LINES))
        }
    }

    /** The last [n] lines of [text], each ending in a newline. */
    fun lastLines(text: String, n: Int): String {
        val lines = text.split('\n').dropLastWhile { it.isEmpty() }.takeLast(n)
        return if (lines.isEmpty()) "" else lines.joinToString("\n", postfix = "\n")
    }

    private fun StringBuilder.section(path: Path, name: String, lines: Int) {
        if (!Files.isRegularFile(path)) {
            append("\n===== $name: none\n")
            return
        }
        append("\n===== $name (last $lines lines of ${Files.size(path)} bytes)\n")
        append(lastLines(LogTail.read(path, MAX_BYTES), lines))
    }

    private fun files(dir: Path): List<Path> =
        if (!Files.isDirectory(dir)) emptyList()
        else Files.list(dir).use { s -> s.filter { Files.isRegularFile(it) }.sorted().toList() }
}
