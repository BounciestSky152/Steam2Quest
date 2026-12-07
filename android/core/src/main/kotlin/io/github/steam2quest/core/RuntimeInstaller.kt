// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.steam2quest.core

import java.io.BufferedInputStream
import java.io.IOException
import java.io.InputStream
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.util.zip.GZIPInputStream

class InstallException(message: String) : IOException(message)
class InstallCancelled : IOException("installation cancelled")

/**
 * Installs a runtime bundle made by s2q-image into [RuntimeLayout.rootfs].
 *
 * The new tree is unpacked next to the old one and swapped in only once it is
 * complete, so a failed or cancelled install leaves the previous runtime
 * usable.
 */
class RuntimeInstaller(
    private val layout: RuntimeLayout,
    private val log: (String) -> Unit = {},
    /** The device's Linux architecture (see [BundleManifest.archForAbi]). */
    private val deviceArch: String = "aarch64",
) {
    /** Reads just the manifest (the bundle's first member). */
    fun readManifest(open: () -> InputStream): BundleManifest {
        var found: BundleManifest? = null
        Files.createDirectories(layout.cacheDir)
        val scratch = Files.createTempDirectory(layout.cacheDir, "manifest")
        try {
            openTar(open()).use { input ->
                TarExtractor().extract(input, scratch, onPreamble = { name, data ->
                    if (name == "manifest.json") {
                        found = BundleManifest.parse(String(data))
                    }
                    throw StopReading()  // the manifest must be the first member
                }, onProgress = { throw StopReading() })
            }
        } catch (_: StopReading) {
        } finally {
            deleteTree(scratch)
        }
        return found ?: throw InstallException("this file is not a Steam2Quest runtime bundle (no manifest.json)")
    }

    /**
     * @param freeBytes free space on the target filesystem
     * @param progress  bytes written so far, and the total expected
     * @param cancelled polled during the install
     */
    fun install(
        open: () -> InputStream,
        freeBytes: () -> Long,
        progress: (done: Long, total: Long) -> Unit = { _, _ -> },
        cancelled: () -> Boolean = { false },
    ): BundleManifest {
        Files.createDirectories(layout.runtimeDir)
        deleteTree(layout.rootfsPartial)

        var manifest: BundleManifest? = null
        var warnings = 0
        val extractor = TarExtractor(onWarning = {
            if (warnings++ < 50) log("warning: $it")
        })
        try {
            openTar(open()).use { input ->
                val stats = extractor.extract(
                    input, layout.rootfsPartial,
                    onPreamble = { name, data ->
                        if (name == "manifest.json" && manifest == null) {
                            val m = BundleManifest.parse(String(data))
                            val problems = m.problems(deviceArch)
                            if (problems.isNotEmpty()) throw InstallException(problems.joinToString("; "))
                            // Need the tree plus some headroom for Steam's own files.
                            val need = m.rootfsBytes + HEADROOM_BYTES
                            val free = freeBytes()
                            if (free in 0 until need) {
                                throw InstallException(
                                    "not enough free space: need ${gib(need)}, have ${gib(free)}")
                            }
                            log("installing ${m.description} (${gib(m.rootfsBytes)})")
                            manifest = m
                        }
                    },
                    onProgress = { done ->
                        if (manifest == null) throw InstallException("the bundle's manifest.json must come first")
                        if (cancelled()) throw InstallCancelled()
                        progress(done, manifest!!.rootfsBytes)
                    },
                )
                if (manifest == null) throw InstallException("this file is not a Steam2Quest runtime bundle")
                log("unpacked ${stats.files} files, ${stats.dirs} directories, ${stats.symlinks} symlinks" +
                        (if (stats.skipped > 0) ", skipped ${stats.skipped}" else ""))
            }
        } catch (e: Exception) {
            deleteTree(layout.rootfsPartial)
            throw e
        }

        val m = manifest!!
        // Swap the new tree in.
        val old = layout.runtimeDir.resolve("rootfs.old")
        deleteTree(old)
        if (Files.exists(layout.rootfs)) Files.move(layout.rootfs, old, StandardCopyOption.ATOMIC_MOVE)
        Files.move(layout.rootfsPartial, layout.rootfs, StandardCopyOption.ATOMIC_MOVE)
        Files.write(layout.manifest, m.raw.toByteArray())
        deleteTree(old)
        return m
    }

    private class StopReading : RuntimeException()

    companion object {
        const val HEADROOM_BYTES = 2L shl 30

        fun gib(bytes: Long) = String.format("%.1f GiB", bytes / (1024.0 * 1024 * 1024))

        /** Accepts .tar.gz or plain .tar, detected by content. */
        fun openTar(raw: InputStream): InputStream {
            val buffered = BufferedInputStream(raw, 1 shl 20)
            buffered.mark(2)
            val b0 = buffered.read()
            val b1 = buffered.read()
            buffered.reset()
            return if (b0 == 0x1f && b1 == 0x8b) BufferedInputStream(GZIPInputStream(buffered, 1 shl 16), 1 shl 20)
            else buffered
        }
    }
}
