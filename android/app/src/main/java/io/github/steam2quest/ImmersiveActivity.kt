// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.steam2quest

import android.app.NativeActivity
import android.os.Bundle

/**
 * The immersive view. Its native code (libs2q_xr.so, see src/main/cpp)
 * drives the OpenXR session and hosts the bridge; this class only makes sure
 * the guest session is running alongside it.
 */
class ImmersiveActivity : NativeActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        SessionService.start(this)
    }

    companion object {
        init {
            // Load the C++ runtime and the OpenXR loader before NativeActivity
            // dlopens libs2q_xr.so.
            System.loadLibrary("c++_shared")
            System.loadLibrary("openxr_loader")
        }
    }
}
