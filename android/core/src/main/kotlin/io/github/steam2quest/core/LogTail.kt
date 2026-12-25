// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.steam2quest.core

import java.io.IOException
import java.io.RandomAccessFile
import java.nio.ByteBuffer
import java.nio.charset.CodingErrorAction
import java.nio.charset.StandardCharsets
import java.nio.file.Path

/**
 * The newest lines of a log, for showing it on a fixed-size screen: the
 * immersive view's status panel shows the session log this way.
 */
object LogTail {
    private val ESCAPES = Regex("\u001B\\[[0-?]*[ -/]*[@-~]|\u001B[@-Z\\\\-_]")

    /**
     * The last [maxBytes] of the file as text, from the first whole line on;
     * "" if it cannot be read.
     */
    fun read(path: Path, maxBytes: Int = 64 * 1024): String = try {
        RandomAccessFile(path.toFile(), "r").use { f ->
            val start = maxOf(0L, f.length() - maxBytes)
            f.seek(start)
            val buf = ByteArray((f.length() - start).toInt())
            f.readFully(buf)
            var from = 0
            if (start > 0) {
                // The read began mid-line: drop that partial line.
                val nl = buf.indexOf('\n'.code.toByte())
                from = if (nl >= 0) nl + 1 else buf.size
            }
            decode(buf, from, buf.size)
        }
    } catch (_: IOException) {
        ""
    }

    /**
     * The first [maxBytes] of the file as text, up to the last whole line; ""
     * if it cannot be read.
     */
    fun readHead(path: Path, maxBytes: Int = 64 * 1024): String = try {
        RandomAccessFile(path.toFile(), "r").use { f ->
            val buf = ByteArray(minOf(f.length(), maxBytes.toLong()).toInt())
            f.readFully(buf)
            var to = buf.size
            if (f.length() > buf.size) {
                // The read ended mid-line: drop that partial line.
                to = buf.lastIndexOf('\n'.code.toByte()) + 1
            }
            decode(buf, 0, to)
        }
    } catch (_: IOException) {
        ""
    }

    private fun decode(buf: ByteArray, from: Int, to: Int): String =
        StandardCharsets.UTF_8.newDecoder()
            .onMalformedInput(CodingErrorAction.REPLACE)
            .onUnmappableCharacter(CodingErrorAction.REPLACE)
            .decode(ByteBuffer.wrap(buf, from, to - from))
            .toString()

    /**
     * The last [rows] screen rows of [text], with lines longer than [cols]
     * characters wrapped onto further rows.
     */
    fun rows(text: String, cols: Int, rows: Int): List<String> {
        require(cols > 0 && rows > 0) { "cols and rows must be positive" }
        val out = ArrayDeque<String>()
        val lines = text.split('\n').dropLastWhile { it.isEmpty() }
        for (raw in lines.asReversed()) {
            val line = clean(raw)
            val parts = if (line.isEmpty()) listOf("") else line.chunked(cols)
            for (part in parts.asReversed()) {
                out.addFirst(part)
                if (out.size == rows) return out.toList()
            }
        }
        return out.toList()
    }

    /**
     * One line as a terminal would end up showing it: what follows its last
     * carriage return (progress output redraws a line that way), without
     * terminal escapes or control characters, tabs as spaces.
     */
    fun clean(line: String): String {
        val s = ESCAPES.replace(line.substringAfterLast('\r'), "").replace("\t", "    ")
        return buildString(s.length) {
            for (c in s) append(if (c < ' ' || c == '\u007f') '?' else c)
        }.trimEnd()
    }
}
