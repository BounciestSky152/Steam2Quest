// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.steam2quest.core

import org.junit.After
import org.junit.Assume.assumeTrue
import org.junit.Before
import org.junit.Test
import java.io.File
import java.io.FileInputStream
import java.nio.file.Files
import java.nio.file.LinkOption
import java.nio.file.Path
import kotlin.test.assertEquals
import kotlin.test.assertTrue

/**
 * Installs a real bundle made by s2q-image from a btrfs image, the way the
 * app does, and checks the tree that comes out.
 *
 * Needs S2Q_TEST_BUNDLE (CI builds one from the PRoot test rootfs); skipped
 * otherwise.
 */
class BundleInstallIntegrationTest {
    private val bundle = System.getenv("S2Q_TEST_BUNDLE")
    private lateinit var tmp: Path

    @Before
    fun setUp() {
        assumeTrue("S2Q_TEST_BUNDLE not set", bundle != null)
        tmp = Files.createTempDirectory("s2q-install")
    }

    @After
    fun tearDown() {
        if (::tmp.isInitialized) tmp.toFile().deleteRecursively()
    }

    @Test
    fun installsTheTestBundle() {
        val layout = RuntimeLayout(tmp.resolve("files"), tmp.resolve("native"), tmp.resolve("cache"))
        val lines = mutableListOf<String>()
        val installer = RuntimeInstaller(layout, log = { lines += it })
        val open = { FileInputStream(File(bundle!!)) }
        val arch = installer.readManifest(open).arch
        val m = RuntimeInstaller(layout, log = { lines += it }, deviceArch = arch)
            .install(open, { Long.MAX_VALUE })
        println(lines.joinToString("\n"))
        println("installed: ${m.description} [${m.arch}]")

        val root = layout.rootfs
        assertTrue(Files.isRegularFile(root.resolve("bin/busybox")), "busybox")
        assertTrue(Files.isExecutable(root.resolve("bin/bash")), "bash is executable")
        // Applets are symlinks to busybox, and /usr/bin/env points back to /bin.
        assertEquals("busybox", Files.readSymbolicLink(root.resolve("bin/sh")).toString())
        assertTrue(Files.isSymbolicLink(root.resolve("usr/bin/env")))
        assertTrue(Files.exists(root.resolve("usr/bin/env")), "env link resolves inside the tree")
        assertTrue(Files.isExecutable(root.resolve("usr/bin/s2q-bridge-probe")), "probe")
        assertTrue(Files.readString(root.resolve("etc/passwd")).contains("steamos:x:1000:1000"))
        assertTrue(Files.isDirectory(root.resolve("tmp"), LinkOption.NOFOLLOW_LINKS))
        assertTrue(Files.isRegularFile(layout.manifest))
    }
}
