// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.steam2quest

import android.content.Context
import android.os.Build
import io.github.steam2quest.core.BundleManifest
import io.github.steam2quest.core.RuntimeLayout
import java.nio.file.Paths

/** App-wide helpers. */
object S2q {
    const val TAG = "Steam2Quest"

    /** The Linux architecture this device runs natively (aarch64 on a Quest). */
    val deviceArch: String get() = BundleManifest.archForAbi(Build.SUPPORTED_ABIS.firstOrNull() ?: "arm64-v8a")

    /**
     * The runtime lives in the app's private files directory. Its bridge
     * socket (files/bridge/bridge.sock) is the path the native immersive
     * code listens on: NativeActivity's internalDataPath is filesDir.
     */
    fun layout(context: Context): RuntimeLayout = RuntimeLayout(
        base = context.filesDir.toPath(),
        nativeLibDir = Paths.get(context.applicationInfo.nativeLibraryDir),
        cacheDir = context.cacheDir.toPath(),
    )
}
