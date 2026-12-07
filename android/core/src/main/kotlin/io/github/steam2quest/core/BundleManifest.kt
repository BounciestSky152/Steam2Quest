// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.steam2quest.core

import org.json.JSONObject

/** The `manifest.json` that s2q-image writes as the first member of a bundle. */
data class BundleManifest(
    val format: String,
    val formatVersion: Int,
    val arch: String,
    val description: String,
    val osRelease: Map<String, String>,
    val rootfsBytes: Long,
    val rootfsEntries: Long,
    val createdBy: String,
    val raw: String,
) {
    val variantId: String? get() = osRelease["VARIANT_ID"]
    val versionId: String? get() = osRelease["VERSION_ID"]
    val buildId: String? get() = osRelease["BUILD_ID"]

    /**
     * Reasons this bundle cannot be installed on a device whose CPU runs
     * [deviceArch] Linux binaries; empty if it can. The Quest is aarch64; the
     * x86-64 emulator used in tests takes an x86-64 test bundle.
     */
    fun problems(deviceArch: String = "aarch64"): List<String> {
        val out = mutableListOf<String>()
        if (format != FORMAT) out += "not a Steam2Quest runtime bundle (format \"$format\")"
        if (formatVersion != FORMAT_VERSION) {
            out += "bundle format version $formatVersion is not supported (this app reads $FORMAT_VERSION)"
        }
        if (arch != deviceArch) out += "the bundle's userland is $arch, not $deviceArch"
        if (osRelease["ID"] != null && osRelease["ID"] != "steamos") {
            out += "the bundle is ${osRelease["ID"]}, not SteamOS"
        }
        return out
    }

    companion object {
        const val FORMAT = "steam2quest-runtime"
        const val FORMAT_VERSION = 1

        /** The Linux architecture name for an Android ABI ("arm64-v8a" -> "aarch64"). */
        fun archForAbi(abi: String): String = when (abi) {
            "arm64-v8a" -> "aarch64"
            "x86_64" -> "x86_64"
            "armeabi-v7a" -> "arm"
            "x86" -> "i386"
            else -> abi
        }

        fun parse(json: String): BundleManifest {
            val o = JSONObject(json)
            val osr = mutableMapOf<String, String>()
            o.optJSONObject("os_release")?.let { r ->
                val keys = r.keys()
                while (keys.hasNext()) {
                    val k = keys.next()
                    osr[k] = r.optString(k)
                }
            }
            return BundleManifest(
                format = o.optString("format"),
                formatVersion = o.optInt("format_version", -1),
                arch = o.optString("arch", "unknown"),
                description = o.optString("description"),
                osRelease = osr,
                rootfsBytes = o.optLong("rootfs_bytes", 0),
                rootfsEntries = o.optLong("rootfs_entries", 0),
                createdBy = o.optString("created_by"),
                raw = json,
            )
        }
    }
}
