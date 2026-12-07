// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.steam2quest

import android.app.Activity
import android.content.Intent
import android.content.pm.ApplicationInfo
import android.graphics.Typeface
import android.net.Uri
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.StatFs
import android.util.Log
import android.view.View
import android.widget.Button
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.ScrollView
import android.widget.TextView
import io.github.steam2quest.core.InstallCancelled
import io.github.steam2quest.core.RuntimeInstaller
import java.io.File
import java.io.RandomAccessFile
import java.nio.file.Files

/**
 * The 2D panel: installs a runtime bundle made with tools/s2q-image from the
 * user's own Steam Frame recovery image, and starts or stops the session.
 */
class MainActivity : Activity() {
    private val layout by lazy { S2q.layout(this) }
    private val ui = Handler(Looper.getMainLooper())

    private lateinit var status: TextView
    private lateinit var progress: ProgressBar
    private lateinit var installButton: Button
    private lateinit var startButton: Button
    private lateinit var guestOnlyButton: Button
    private lateinit var stopButton: Button
    private lateinit var logView: TextView
    private lateinit var logScroll: ScrollView

    @Volatile private var installing = false
    @Volatile private var cancelInstall = false

    private val refresher = object : Runnable {
        override fun run() {
            refresh()
            ui.postDelayed(this, 1000)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(buildUi())
        if (savedInstanceState == null) handleDebugIntent(intent)
    }

    override fun onNewIntent(intent: Intent?) {
        super.onNewIntent(intent)
        handleDebugIntent(intent)
    }

    /**
     * Debuggable builds only: lets tests drive the app over adb without the
     * file picker, e.g.
     *   am start -n <pkg>/.MainActivity --es s2q.install test-bundle.tar.gz
     *   am start -n <pkg>/.MainActivity --ez s2q.start_guest true
     * The bundle must already be in the app's files directory.
     */
    private fun handleDebugIntent(intent: Intent?) {
        if (intent == null || applicationInfo.flags and ApplicationInfo.FLAG_DEBUGGABLE == 0) return
        intent.getStringExtra(EXTRA_DEBUG_INSTALL)?.let { name ->
            val file = File(filesDir, name).canonicalFile
            if (file.parentFile == filesDir.canonicalFile && file.isFile) {
                Log.i(S2q.TAG, "debug: installing $file")
                install(Uri.fromFile(file))
            } else {
                Log.w(S2q.TAG, "debug: no bundle named $name in $filesDir")
            }
        }
        if (intent.getBooleanExtra(EXTRA_DEBUG_START_GUEST, false)) {
            Log.i(S2q.TAG, "debug: starting the guest session")
            SessionService.start(this)
        }
    }

    override fun onResume() {
        super.onResume()
        ui.post(refresher)
    }

    override fun onPause() {
        ui.removeCallbacks(refresher)
        super.onPause()
    }

    private fun buildUi(): View {
        val pad = (24 * resources.displayMetrics.density).toInt()
        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, pad, pad, pad)
        }
        root.addView(TextView(this).apply {
            text = getString(R.string.app_name)
            textSize = 28f
            setTypeface(typeface, Typeface.BOLD)
        })
        root.addView(TextView(this).apply {
            text = getString(R.string.tagline)
            textSize = 15f
            setPadding(0, pad / 4, 0, pad / 2)
        })
        status = TextView(this).apply { textSize = 16f }
        root.addView(status)
        progress = ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal).apply {
            max = 1000
            visibility = View.GONE
        }
        root.addView(progress)

        val buttons = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, pad / 2, 0, pad / 2)
        }
        fun button(label: Int, onClick: () -> Unit) = Button(this).apply {
            text = getString(label)
            setOnClickListener { onClick() }
            buttons.addView(this)
        }
        installButton = button(R.string.install) { onInstallClicked() }
        startButton = button(R.string.start) { startActivity(Intent(this, ImmersiveActivity::class.java)) }
        guestOnlyButton = button(R.string.start_guest_only) { SessionService.start(this) }
        stopButton = button(R.string.stop) { SessionService.stop(this) }
        root.addView(buttons)

        logView = TextView(this).apply {
            typeface = Typeface.MONOSPACE
            textSize = 11f
            setTextIsSelectable(true)
        }
        logScroll = ScrollView(this).apply { addView(logView) }
        root.addView(logScroll, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f))
        return root
    }

    private fun refresh() {
        if (!installing) {
            val m = layout.installedManifest()
            status.text = buildString {
                if (m == null) {
                    append(getString(R.string.status_not_installed))
                } else {
                    append(getString(R.string.status_installed, m.description))
                }
                if (!layout.hasProot) append("\n").append(getString(R.string.error_no_proot))
                SessionService.lastError?.let { append("\n").append(getString(R.string.status_error, it)) }
            }
            val ready = m != null && layout.hasProot
            startButton.isEnabled = ready
            guestOnlyButton.isEnabled = ready
            installButton.isEnabled = true
            installButton.text = getString(if (m == null) R.string.install else R.string.reinstall)
        }
        logView.text = tail(layout.sessionLog.toFile(), 16 * 1024)
        logScroll.post { logScroll.fullScroll(View.FOCUS_DOWN) }
    }

    // ---------------------------------------------------------------- install

    private fun onInstallClicked() {
        if (installing) {
            cancelInstall = true
            return
        }
        val pick = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "*/*"
        }
        startActivityForResult(pick, REQUEST_BUNDLE)
    }

    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        val uri = data?.data
        if (requestCode == REQUEST_BUNDLE && resultCode == RESULT_OK && uri != null) install(uri)
    }

    private fun install(uri: Uri) {
        SessionService.stop(this)
        installing = true
        cancelInstall = false
        installButton.text = getString(R.string.cancel)
        startButton.isEnabled = false
        guestOnlyButton.isEnabled = false
        progress.visibility = View.VISIBLE
        progress.progress = 0
        status.text = getString(R.string.status_installing)

        Thread({
            val installer = RuntimeInstaller(
                layout,
                log = { line ->
                    Log.i(S2q.TAG, line)
                    ui.post { status.text = line }
                },
                deviceArch = S2q.deviceArch,
            )
            val result = try {
                val m = installer.install(
                    open = { contentResolver.openInputStream(uri) ?: throw java.io.IOException("cannot open $uri") },
                    freeBytes = {
                        Files.createDirectories(layout.base)
                        StatFs(layout.base.toString()).availableBytes
                    },
                    progress = { done, total ->
                        if (total > 0) ui.post { progress.progress = (done * 1000 / total).toInt().coerceIn(0, 1000) }
                    },
                    cancelled = { cancelInstall },
                )
                getString(R.string.status_installed, m.description)
            } catch (_: InstallCancelled) {
                getString(R.string.status_cancelled)
            } catch (e: Exception) {
                Log.e(S2q.TAG, "install failed", e)
                getString(R.string.status_install_failed, e.message ?: e.toString())
            }
            ui.post {
                installing = false
                progress.visibility = View.GONE
                refresh()
                status.text = result
            }
        }, "s2q-install").start()
    }

    private fun tail(file: java.io.File, maxBytes: Int): String {
        if (!file.isFile) return getString(R.string.log_empty)
        return try {
            RandomAccessFile(file, "r").use { f ->
                val start = maxOf(0L, f.length() - maxBytes)
                f.seek(start)
                val buf = ByteArray((f.length() - start).toInt())
                f.readFully(buf)
                String(buf)
            }
        } catch (e: Exception) {
            e.toString()
        }
    }

    companion object {
        private const val REQUEST_BUNDLE = 1
        private const val EXTRA_DEBUG_INSTALL = "s2q.install"
        private const val EXTRA_DEBUG_START_GUEST = "s2q.start_guest"
    }
}
