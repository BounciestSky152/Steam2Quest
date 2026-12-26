// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.steam2quest

import android.content.Context
import android.util.Log
import java.io.File

/**
 * Copies the files the app ships for the guest (assets/guest/...) into the
 * overlay directory that appears at /opt/steam2quest inside the guest:
 *
 *   session/s2q-session   the session script PRoot starts
 *   session/noop          replaces SteamOS's Steam-deleting health checks
 *   driver/steam2quest    the SteamVR driver (built by CI for linuxarm64)
 *   layer/                the compositor capture layer and the stand-in
 *                         display (libs2q_drm.so)
 *
 * The copy is redone whenever the app is updated.
 */
object GuestAssets {
    private const val ROOT = "guest"

    fun sync(context: Context, overlay: File) {
        val stamp = File(overlay, ".assets-version")
        val version = versionStamp(context)
        if (stamp.isFile && stamp.readText() == version) return

        File(overlay, "session").deleteRecursively()
        File(overlay, "driver").deleteRecursively()
        File(overlay, "layer").deleteRecursively()
        val copied = copyTree(context, ROOT, overlay)
        stamp.writeText(version)
        Log.i(S2q.TAG, "guest assets: copied $copied files to $overlay")
    }

    private fun versionStamp(context: Context): String {
        val info = context.packageManager.getPackageInfo(context.packageName, 0)
        @Suppress("DEPRECATION")
        return "${info.versionName}/${info.versionCode}/${info.lastUpdateTime}"
    }

    private fun copyTree(context: Context, assetPath: String, dest: File): Int {
        val children = context.assets.list(assetPath).orEmpty()
        if (children.isEmpty()) {
            // A file (or an empty directory, which assets can't represent).
            return try {
                dest.parentFile?.mkdirs()
                context.assets.open(assetPath).use { input -> dest.outputStream().use { input.copyTo(it) } }
                if (isExecutable(assetPath)) dest.setExecutable(true, false)
                dest.setReadable(true, false)
                1
            } catch (e: java.io.FileNotFoundException) {
                0
            }
        }
        dest.mkdirs()
        return children.sumOf { copyTree(context, "$assetPath/$it", File(dest, it)) }
    }

    private fun isExecutable(path: String): Boolean =
        path.startsWith("$ROOT/session/") || path.endsWith(".so") || path.endsWith(".sh") || "/bin/" in path
}
