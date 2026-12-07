// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.steam2quest.core

import java.io.EOFException
import java.io.IOException
import java.io.InputStream
import java.nio.charset.StandardCharsets
import java.nio.file.FileAlreadyExistsException
import java.nio.file.Files
import java.nio.file.LinkOption
import java.nio.file.Path
import java.nio.file.StandardCopyOption
import java.nio.file.StandardOpenOption
import java.nio.file.attribute.PosixFilePermission

class TarFormatException(message: String) : IOException(message)

/**
 * A streaming tar reader/extractor for runtime bundles (ustar + PAX + GNU
 * long names, as written by Python's tarfile).
 *
 * Only entries under [prefix] are extracted, with the prefix removed. Entries
 * that try to leave the destination (absolute paths, `..`, or a path through
 * a symlink) are refused. Symlink *targets* are stored as-is: they are
 * resolved later by PRoot inside the guest, never by the app.
 */
class TarExtractor(
    private val prefix: String = "rootfs/",
    private val onWarning: (String) -> Unit = {},
) {
    private val copyBuf = ByteArray(64 * 1024)

    data class Stats(var files: Long = 0, var dirs: Long = 0, var symlinks: Long = 0,
                     var hardlinks: Long = 0, var skipped: Long = 0, var bytes: Long = 0)

    private class Header(
        val name: String,
        val mode: Int,
        val size: Long,
        val type: Char,
        val linkName: String,
    )

    /**
     * Reads entries until the end of the archive.
     *  - [onPreamble] is called with the contents of each top-level member
     *    outside [prefix] (e.g. manifest.json) and may throw to abort.
     *  - [onProgress] is called with the number of file bytes written so far.
     */
    fun extract(
        input: InputStream,
        dest: Path,
        onPreamble: (name: String, data: ByteArray) -> Unit = { _, _ -> },
        onProgress: (Long) -> Unit = {},
    ): Stats {
        Files.createDirectories(dest)
        val root = dest.toAbsolutePath().normalize()
        val safeDirs = HashSet<Path>().apply { add(root) }
        val stats = Stats()
        val block = ByteArray(BLOCK)

        var paxPath: String? = null
        var paxLink: String? = null
        var paxSize: Long? = null
        var gnuLongName: String? = null
        var gnuLongLink: String? = null
        var zeroBlocks = 0

        while (true) {
            if (!readBlock(input, block)) break  // tolerate a missing end marker
            if (block.all { it == 0.toByte() }) {
                if (++zeroBlocks == 2) break
                continue
            }
            zeroBlocks = 0
            val h = parseHeader(block)

            when (h.type) {
                'x' -> { // PAX extended header for the next entry
                    val pax = parsePax(readData(input, h.size))
                    paxPath = pax["path"]
                    paxLink = pax["linkpath"]
                    paxSize = pax["size"]?.toLongOrNull()
                    continue
                }
                'g' -> { skipData(input, h.size); continue }
                'L' -> { gnuLongName = cString(readData(input, h.size)); continue }
                'K' -> { gnuLongLink = cString(readData(input, h.size)); continue }
            }

            val name = paxPath ?: gnuLongName ?: h.name
            val link = paxLink ?: gnuLongLink ?: h.linkName
            val size = paxSize ?: h.size
            paxPath = null; paxLink = null; paxSize = null
            gnuLongName = null; gnuLongLink = null

            val clean = name.removePrefix("./")
            if (!clean.startsWith(prefix) && clean != prefix.trimEnd('/')) {
                if (h.type == '0' || h.type == '\u0000' || h.type == '7') {
                    onPreamble(clean, readData(input, size))
                } else {
                    skipData(input, size)
                }
                continue
            }
            val rel = if (clean == prefix.trimEnd('/')) "" else clean.removePrefix(prefix).trim('/')
            val target = resolveInside(root, rel)
            if (target == null) {
                onWarning("refusing unsafe path: $name")
                stats.skipped++
                skipData(input, size)
                continue
            }
            if (target != root && !parentIsSafe(root, target, safeDirs)) {
                onWarning("refusing path through a symlink: $name")
                stats.skipped++
                skipData(input, size)
                continue
            }

            when (h.type) {
                '5' -> {
                    if (target != root) {
                        if (Files.isSymbolicLink(target) || (Files.exists(target, LinkOption.NOFOLLOW_LINKS) &&
                                    !Files.isDirectory(target, LinkOption.NOFOLLOW_LINKS))) {
                            Files.delete(target)
                        }
                        Files.createDirectories(target)
                    }
                    setMode(target, h.mode or 0b111_000_000)  // owner always needs rwx
                    safeDirs.add(target)
                    stats.dirs++
                    skipData(input, size)
                }
                '0', '\u0000', '7' -> {
                    removeExisting(target)
                    Files.newOutputStream(target, StandardOpenOption.CREATE_NEW,
                            StandardOpenOption.WRITE).use { out ->
                        copyData(input, size) { buf, n ->
                            out.write(buf, 0, n)
                            stats.bytes += n
                            onProgress(stats.bytes)
                        }
                    }
                    setMode(target, h.mode or 0b110_000_000)  // owner always needs rw
                    stats.files++
                }
                '2' -> {
                    if (link.isEmpty()) {
                        onWarning("symlink with an empty target: $name")
                        stats.skipped++
                        skipData(input, size)
                        continue
                    }
                    removeExisting(target)
                    Files.createSymbolicLink(target, target.fileSystem.getPath(link))
                    stats.symlinks++
                    skipData(input, size)
                }
                '1' -> {
                    val linkRel = link.removePrefix("./").removePrefix(prefix).trim('/')
                    val existing = resolveInside(root, linkRel)
                    skipData(input, size)
                    if (existing == null || !Files.exists(existing, LinkOption.NOFOLLOW_LINKS)) {
                        onWarning("hard link target missing: $link (for $name)")
                        stats.skipped++
                        continue
                    }
                    removeExisting(target)
                    try {
                        Files.createLink(target, existing)
                    } catch (e: Exception) {
                        // Some Android filesystems/SELinux policies refuse
                        // link(); a copy is equivalent for a read-mostly tree.
                        Files.copy(existing, target, StandardCopyOption.COPY_ATTRIBUTES,
                                LinkOption.NOFOLLOW_LINKS)
                    }
                    stats.hardlinks++
                }
                else -> { // devices, FIFOs: PRoot uses the host's /dev
                    stats.skipped++
                    skipData(input, size)
                }
            }
        }
        return stats
    }

    // -- path safety ---------------------------------------------------------

    private fun resolveInside(root: Path, rel: String): Path? {
        if (rel.isEmpty()) return root
        if (rel.startsWith("/") || rel.contains('\u0000')) return null
        val parts = rel.split('/').filter { it.isNotEmpty() && it != "." }
        if (parts.any { it == ".." }) return null
        var p = root
        for (part in parts) p = p.resolve(part)
        return if (p.normalize().startsWith(root)) p else null
    }

    /** True if every directory between root and target's parent is a real
     *  directory (not a symlink), creating none of them. */
    private fun parentIsSafe(root: Path, target: Path, safeDirs: MutableSet<Path>): Boolean {
        val parent = target.parent ?: return false
        if (parent in safeDirs) return true
        var p = parent
        val chain = ArrayList<Path>()
        while (p != root) {
            if (p in safeDirs) break
            chain.add(p)
            p = p.parent ?: return false
        }
        for (dir in chain.asReversed()) {
            if (Files.isSymbolicLink(dir)) return false
            if (!Files.exists(dir, LinkOption.NOFOLLOW_LINKS)) {
                Files.createDirectories(dir)  // missing parent entry: make a plain dir
            } else if (!Files.isDirectory(dir, LinkOption.NOFOLLOW_LINKS)) {
                return false
            }
            safeDirs.add(dir)
        }
        return true
    }

    private fun removeExisting(target: Path) {
        if (Files.isDirectory(target, LinkOption.NOFOLLOW_LINKS)) {
            throw TarFormatException("a directory already exists at $target")
        }
        Files.deleteIfExists(target)
    }

    private fun setMode(path: Path, mode: Int) {
        val perms = HashSet<PosixFilePermission>()
        val bits = arrayOf(
            0b100_000_000 to PosixFilePermission.OWNER_READ,
            0b010_000_000 to PosixFilePermission.OWNER_WRITE,
            0b001_000_000 to PosixFilePermission.OWNER_EXECUTE,
            0b000_100_000 to PosixFilePermission.GROUP_READ,
            0b000_010_000 to PosixFilePermission.GROUP_WRITE,
            0b000_001_000 to PosixFilePermission.GROUP_EXECUTE,
            0b000_000_100 to PosixFilePermission.OTHERS_READ,
            0b000_000_010 to PosixFilePermission.OTHERS_WRITE,
            0b000_000_001 to PosixFilePermission.OTHERS_EXECUTE,
        )
        for ((bit, perm) in bits) if (mode and bit != 0) perms.add(perm)
        try {
            Files.setPosixFilePermissions(path, perms)
        } catch (e: UnsupportedOperationException) {
            // Non-POSIX filesystem (tests on odd hosts); nothing to do.
        }
    }

    // -- tar parsing ----------------------------------------------------------

    private fun parseHeader(b: ByteArray): Header {
        val stored = parseOctal(b, 148, 8)
        var sum = 0L
        for (i in 0 until BLOCK) sum += if (i in 148 until 156) 32 else (b[i].toInt() and 0xff)
        if (stored != sum) throw TarFormatException("bad tar header checksum")
        val name = cString(b, 0, 100)
        val prefixField = if (cString(b, 257, 6).startsWith("ustar")) cString(b, 345, 155) else ""
        return Header(
            name = if (prefixField.isNotEmpty()) "$prefixField/$name" else name,
            mode = parseOctal(b, 100, 8).toInt(),
            size = parseNumber(b, 124, 12),
            type = (b[156].toInt() and 0xff).toChar(),
            linkName = cString(b, 157, 100),
        )
    }

    private fun parsePax(data: ByteArray): Map<String, String> {
        val out = HashMap<String, String>()
        var i = 0
        while (i < data.size) {
            var sp = i
            while (sp < data.size && data[sp] != ' '.code.toByte()) sp++
            val len = String(data, i, sp - i, StandardCharsets.US_ASCII).toIntOrNull()
                ?: throw TarFormatException("bad PAX record")
            if (len <= 0 || i + len > data.size) throw TarFormatException("bad PAX record length")
            val record = String(data, sp + 1, i + len - sp - 2, StandardCharsets.UTF_8)
            val eq = record.indexOf('=')
            if (eq > 0) out[record.substring(0, eq)] = record.substring(eq + 1)
            i += len
        }
        return out
    }

    private fun readBlock(input: InputStream, block: ByteArray): Boolean {
        var off = 0
        while (off < BLOCK) {
            val n = input.read(block, off, BLOCK - off)
            if (n < 0) {
                if (off == 0) return false
                throw EOFException("truncated tar header")
            }
            off += n
        }
        return true
    }

    private fun readData(input: InputStream, size: Long): ByteArray {
        if (size > MAX_METADATA) throw TarFormatException("metadata entry too large ($size bytes)")
        val out = ByteArray(size.toInt())
        var off = 0
        while (off < out.size) {
            val n = input.read(out, off, out.size - off)
            if (n < 0) throw EOFException("truncated tar entry")
            off += n
        }
        skipFully(input, padding(size))
        return out
    }

    private inline fun copyData(input: InputStream, size: Long, sink: (ByteArray, Int) -> Unit) {
        var remaining = size
        val chunk = copyBuf
        while (remaining > 0) {
            val n = input.read(chunk, 0, minOf(chunk.size.toLong(), remaining).toInt())
            if (n < 0) throw EOFException("truncated tar entry")
            sink(chunk, n)
            remaining -= n
        }
        skipFully(input, padding(size))
    }

    private fun skipData(input: InputStream, size: Long) = skipFully(input, size + padding(size))

    private fun skipFully(input: InputStream, n: Long) {
        var remaining = n
        val scratch = ByteArray(8192)
        while (remaining > 0) {
            val r = input.read(scratch, 0, minOf(scratch.size.toLong(), remaining).toInt())
            if (r < 0) throw EOFException("truncated tar entry")
            remaining -= r
        }
    }

    private fun padding(size: Long): Long = (BLOCK - size % BLOCK) % BLOCK

    companion object {
        const val BLOCK = 512
        private const val MAX_METADATA = 1L shl 20

        internal fun cString(b: ByteArray, off: Int = 0, len: Int = b.size): String {
            var end = off
            while (end < off + len && b[end] != 0.toByte()) end++
            return String(b, off, end - off, StandardCharsets.UTF_8)
        }

        internal fun parseOctal(b: ByteArray, off: Int, len: Int): Long {
            var v = 0L
            var i = off
            while (i < off + len && (b[i] == ' '.code.toByte() || b[i] == 0.toByte())) i++
            while (i < off + len) {
                val c = b[i].toInt()
                if (c < '0'.code || c > '7'.code) break
                v = v * 8 + (c - '0'.code)
                i++
            }
            return v
        }

        /** Octal, or GNU base-256 when the high bit of the first byte is set. */
        internal fun parseNumber(b: ByteArray, off: Int, len: Int): Long {
            if (b[off].toInt() and 0x80 == 0) return parseOctal(b, off, len)
            var v = (b[off].toLong() and 0x7f)
            for (i in off + 1 until off + len) v = (v shl 8) or (b[i].toLong() and 0xff)
            return v
        }
    }
}

/** Deletes a tree without following symlinks. */
fun deleteTree(path: Path) {
    if (!Files.exists(path, LinkOption.NOFOLLOW_LINKS)) return
    if (Files.isDirectory(path, LinkOption.NOFOLLOW_LINKS)) {
        try {
            Files.setPosixFilePermissions(path, PosixFilePermission.values().toSet())
        } catch (_: Exception) {
        }
        Files.newDirectoryStream(path).use { entries -> entries.forEach { deleteTree(it) } }
    }
    try {
        Files.delete(path)
    } catch (_: FileAlreadyExistsException) {
    }
}
