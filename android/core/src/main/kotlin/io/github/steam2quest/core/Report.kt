// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.steam2quest.core

import java.nio.file.Files
import java.nio.file.Path

/**
 * One text file with what is needed to see what a session did: the session
 * log, the compositor capture log, the stand-in display's log, SteamVR's
 * logs, what s2q-frame-facts read from SteamVR's binaries, the frames the
 * capture layer wrote (S2Q_CAPTURE_DUMP; named, not included), the app's
 * processes when it was saved, and the app's own log. The app's "Save
 * report" button writes it to Download, so `adb pull` gets all of it in one
 * go. Every section starts with a line `===== <name>`.
 */
object Report {
    const val FILE_NAME = "steam2quest-report.txt"
    const val SESSION_LINES = 400
    const val LOG_LINES = 300
    const val APP_LINES = 400
    const val FACTS_LINES = 5000
    private const val FACTS = "frame-facts.txt"
    private const val FRAMES = "frames"
    private const val MAX_BYTES = 256 * 1024
    private const val MAX_FACTS_BYTES = 512 * 1024

    /**
     * The report for [layout]'s logs. [header] lines go first (build, device,
     * time); [appLog] is the app's own log, if it could be read, and
     * [processes] the app's processes, if they were listed.
     */
    fun build(
        layout: RuntimeLayout,
        header: List<String>,
        appLog: String? = null,
        processes: List<Processes.Info>? = null,
    ): String = buildString {
        append("Steam2Quest report\n")
        for (line in header) append(line).append('\n')
        val logs = layout.logs
        section(layout.sessionLog, "session.log", SESSION_LINES)
        section(logs.resolve("capture.log"), "capture.log", LOG_LINES)
        section(logs.resolve("drm.log"), "drm.log", LOG_LINES)
        for (f in files(logs.resolve("steamvr"))) section(f, "steamvr/${f.fileName}", LOG_LINES)
        val listed = setOf(layout.sessionLog.fileName.toString(), "session.log.1", "capture.log", "drm.log", FACTS)
        for (f in files(logs)) {
            val name = f.fileName.toString()
            // .part: a file still being written.
            if (name !in listed && !name.endsWith(".part")) section(f, name, LOG_LINES)
        }
        // Facts, unlike logs, matter from the top.
        val facts = logs.resolve(FACTS)
        if (Files.isRegularFile(facts)) {
            append("\n===== $FACTS (first $FACTS_LINES lines of ${Files.size(facts)} bytes)\n")
            append(firstLines(LogTail.readHead(facts, MAX_FACTS_BYTES), FACTS_LINES))
        } else {
            append("\n===== $FACTS: none\n")
        }
        // Pictures: only their names here.
        val frames = files(logs.resolve(FRAMES)).filter { !it.fileName.toString().endsWith(".part") }
        if (frames.isNotEmpty()) {
            append("\n===== $FRAMES (S2Q_CAPTURE_DUMP's pictures, not in this report; docs/BUILDING.md says how to fetch them)\n")
            for (f in frames) {
                append("${f.fileName}: ${Files.size(f)} bytes, written ${Files.getLastModifiedTime(f)}\n")
            }
        }
        if (processes != null) {
            append("\n===== processes of this app when the report was saved (${processes.size})\n")
            for (line in Processes.describe(processes)) append(line).append('\n')
        }
        if (appLog != null) {
            append("\n===== app log (last $APP_LINES lines)\n")
            append(lastLines(appLog, APP_LINES))
        }
    }

    /** The first [n] lines of [text], each ending in a newline. */
    fun firstLines(text: String, n: Int): String {
        val lines = text.split('\n').dropLastWhile { it.isEmpty() }.take(n)
        return if (lines.isEmpty()) "" else lines.joinToString("\n", postfix = "\n")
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
        else Files.newDirectoryStream(dir).use { s -> s.filter { Files.isRegularFile(it) }.sorted() }
}
