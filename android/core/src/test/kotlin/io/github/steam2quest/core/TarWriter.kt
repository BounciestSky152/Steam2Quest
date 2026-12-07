// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.steam2quest.core

import java.io.ByteArrayOutputStream
import java.nio.charset.StandardCharsets

/** Writes minimal ustar archives for tests, including hostile ones. */
class TarWriter {
    private val out = ByteArrayOutputStream()

    fun file(name: String, data: String, mode: Int = 0b110_100_100) =
        entry(name, '0', data.toByteArray(), mode = mode)

    fun dir(name: String, mode: Int = 0b111_101_101) = entry(name, '5', ByteArray(0), mode = mode)

    fun symlink(name: String, target: String) = entry(name, '2', ByteArray(0), link = target)

    fun hardlink(name: String, target: String) = entry(name, '1', ByteArray(0), link = target)

    fun pax(records: Map<String, String>): TarWriter {
        val body = StringBuilder()
        for ((k, v) in records) {
            val rest = " $k=$v\n"
            var len = rest.toByteArray().size + 1
            while ((len.toString() + rest).toByteArray().size != len) len++
            body.append(len).append(rest)
        }
        return entry("././@PaxHeader", 'x', body.toString().toByteArray())
    }

    fun entry(name: String, type: Char, data: ByteArray, mode: Int = 0b110_100_100,
              link: String = ""): TarWriter {
        val h = ByteArray(512)
        put(h, 0, 100, name.toByteArray(StandardCharsets.UTF_8).copyOf(minOf(100, name.length)))
        putOctal(h, 100, 8, mode.toLong())
        putOctal(h, 108, 8, 0)
        putOctal(h, 116, 8, 0)
        putOctal(h, 124, 12, data.size.toLong())
        putOctal(h, 136, 12, 0)
        for (i in 148 until 156) h[i] = ' '.code.toByte()
        h[156] = type.code.toByte()
        put(h, 157, 100, link.toByteArray())
        put(h, 257, 6, "ustar\u0000".toByteArray())
        put(h, 263, 2, "00".toByteArray())
        var sum = 0L
        for (b in h) sum += (b.toInt() and 0xff)
        putOctal(h, 148, 7, sum)
        out.write(h)
        out.write(data)
        val pad = (512 - data.size % 512) % 512
        out.write(ByteArray(pad))
        return this
    }

    fun bytes(): ByteArray {
        out.write(ByteArray(1024))
        return out.toByteArray()
    }

    private fun put(h: ByteArray, off: Int, len: Int, v: ByteArray) {
        System.arraycopy(v, 0, h, off, minOf(len, v.size))
    }

    private fun putOctal(h: ByteArray, off: Int, len: Int, v: Long) {
        val s = java.lang.Long.toOctalString(v).padStart(len - 1, '0')
        put(h, off, len, (s + "\u0000").toByteArray())
    }
}
