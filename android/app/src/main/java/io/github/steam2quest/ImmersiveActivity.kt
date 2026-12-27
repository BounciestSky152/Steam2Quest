// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.steam2quest

import android.app.NativeActivity
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Typeface
import android.os.Bundle
import android.util.Log
import io.github.steam2quest.core.LogTail
import io.github.steam2quest.core.SessionProgress
import java.nio.ByteBuffer

/**
 * The immersive view. Its native code (libs2q_xr.so, see src/main/cpp)
 * drives the OpenXR session and hosts the bridge; this class makes sure the
 * guest session is running alongside it, and draws the status panel.
 */
class ImmersiveActivity : NativeActivity() {
    private var panel: Bitmap? = null
    private val background = Color.rgb(0x12, 0x15, 0x1c)
    private val titlePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.WHITE
        textSize = 36f
        typeface = Typeface.DEFAULT_BOLD
    }
    private val notePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.rgb(0xa8, 0xb2, 0xc4)
        textSize = 24f
    }
    private val framesPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.rgb(0x8f, 0xd1, 0x9e)
        textSize = 24f
    }
    private val rulePaint = Paint().apply { color = Color.rgb(0x2c, 0x33, 0x40) }
    private val stepPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        textSize = 24f
        typeface = Typeface.DEFAULT_BOLD
    }
    private val dotPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { strokeWidth = 3f }
    private val logPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.rgb(0xd8, 0xde, 0xe9)
        textSize = 21f
        typeface = Typeface.MONOSPACE
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        SessionService.start(this)
    }

    /**
     * Draws the panel the immersive view shows until SteamVR's first frame:
     * the session's state and the newest lines of its log. The native code
     * calls this on its render thread about once a second, with room for
     * [width] x [height] RGBA pixels, bottom row first, as GL takes them.
     * [steamvr] is [STEAMVR_STARTING] before SteamVR's first frame,
     * [STEAMVR_SHOWING] while its frames come (the panel then shows over them,
     * on request) and [STEAMVR_STALLED] once they stopped; [frames] says how
     * they come, or is empty.
     * The release build is not minified, so nothing strips this method.
     */
    @Suppress("unused") // called from libs2q_xr.so
    fun drawStatus(width: Int, height: Int, out: ByteBuffer, steamvr: Int, frames: String) {
        try {
            val bmp = panel?.takeIf { it.width == width && it.height == height }
                ?: Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888).also { panel = it }
            val c = Canvas(bmp)
            c.drawColor(background)
            c.save()
            c.scale(1f, -1f, 0f, height / 2f) // GL's rows run bottom to top
            val margin = 40f
            val right = width - margin
            var y = margin - titlePaint.ascent()
            c.drawText(getString(R.string.panel_title, BuildConfig.COMMIT), margin, y, titlePaint)
            y += titlePaint.descent() + 10f
            for (line in wrap(note(steamvr), notePaint, right - margin)) {
                y -= notePaint.ascent()
                c.drawText(line, margin, y, notePaint)
                y += notePaint.descent()
            }
            if (frames.isNotEmpty()) {
                y += 6f
                for (line in wrap(frames, framesPaint, right - margin)) {
                    y -= framesPaint.ascent()
                    c.drawText(line, margin, y, framesPaint)
                    y += framesPaint.descent()
                }
            }
            y = drawProgress(c, steps(steamvr), margin, y + 14f, right)
            y += 18f
            c.drawRect(margin, y, right, y + 2f, rulePaint)
            y += 18f
            val lineHeight = logPaint.fontSpacing
            val cols = ((right - margin) / logPaint.measureText("M")).toInt().coerceAtLeast(20)
            val rows = ((height - margin - y) / lineHeight).toInt().coerceAtLeast(1)
            val log = LogTail.read(S2q.layout(this).sessionLog)
            for (line in LogTail.rows(log, cols, rows)) {
                c.drawText(line, margin, y - logPaint.ascent(), logPaint)
                y += lineHeight
            }
            c.restore()
            out.rewind()
            bmp.copyPixelsToBuffer(out)
        } catch (e: Exception) {
            Log.w(S2q.TAG, "status panel: $e")
        }
    }

    /** How far the session got, from its progress file and [steamvr]. */
    private fun steps(steamvr: Int): List<SessionProgress.Step> {
        val frames = when (steamvr) {
            STEAMVR_SHOWING -> SessionProgress.State.DONE
            STEAMVR_STALLED -> SessionProgress.State.FAILED
            else -> SessionProgress.State.WAITING
        }
        return SessionProgress.read(S2q.layout(this).logs.resolve(SessionProgress.FILE_NAME), frames)
    }

    /**
     * One row of steps from (x, y): a dot and a name each, green when done,
     * red when failed, grey (an open dot) when not reached yet. Returns the
     * row's bottom.
     */
    private fun drawProgress(c: Canvas, steps: List<SessionProgress.Step>, x0: Float, y0: Float, right: Float): Float {
        val r = 8f
        var x = x0
        var y = y0 - stepPaint.ascent()
        for (step in steps) {
            val label = getString(stepName(step.id))
            val w = 2 * r + 10f + stepPaint.measureText(label)
            if (x > x0 && x + w > right) {  // no room left: the next row
                x = x0
                y += stepPaint.fontSpacing
            }
            val color = when (step.state) {
                SessionProgress.State.DONE -> Color.rgb(0x8f, 0xd1, 0x9e)
                SessionProgress.State.FAILED -> Color.rgb(0xe8, 0x7a, 0x7a)
                SessionProgress.State.SKIPPED -> Color.rgb(0x4a, 0x52, 0x60)
                SessionProgress.State.WAITING -> Color.rgb(0x8a, 0x93, 0xa5)
            }
            dotPaint.color = color
            dotPaint.style = if (step.state == SessionProgress.State.DONE || step.state == SessionProgress.State.FAILED) {
                Paint.Style.FILL
            } else {
                Paint.Style.STROKE
            }
            c.drawCircle(x + r, y - stepPaint.textSize * 0.35f, r, dotPaint)
            stepPaint.color = color
            c.drawText(label, x + 2 * r + 10f, y, stepPaint)
            x += w + 30f
        }
        return y + stepPaint.descent()
    }

    private fun stepName(id: String): Int = when (id) {
        "bridge" -> R.string.step_bridge
        "gpu" -> R.string.step_gpu
        "steamvr" -> R.string.step_steamvr
        "driver" -> R.string.step_driver
        "compositor" -> R.string.step_compositor
        "layer" -> R.string.step_layer
        "picture" -> R.string.step_picture
        else -> R.string.step_frames
    }

    private fun note(steamvr: Int): String {
        SessionService.lastError?.let { return getString(R.string.panel_error, it) }
        if (!SessionService.running) {
            if (SessionService.lastKilled) return getString(R.string.panel_killed)
            SessionService.lastExitCode?.let { return getString(R.string.panel_ended, it) }
        }
        return getString(
            when (steamvr) {
                STEAMVR_SHOWING -> R.string.panel_over_steamvr
                STEAMVR_STALLED -> R.string.panel_stalled
                else -> R.string.panel_starting
            },
        )
    }

    /** Breaks [text] into lines no wider than [width] at word boundaries. */
    private fun wrap(text: String, paint: Paint, width: Float): List<String> {
        val lines = mutableListOf<String>()
        var line = ""
        for (word in text.split(' ')) {
            val candidate = if (line.isEmpty()) word else "$line $word"
            if (line.isNotEmpty() && paint.measureText(candidate) > width) {
                lines += line
                line = word
            } else {
                line = candidate
            }
        }
        if (line.isNotEmpty()) lines += line
        return lines
    }

    companion object {
        // SteamVR's state, as drawStatus gets it.
        const val STEAMVR_STARTING = 0
        const val STEAMVR_SHOWING = 1
        const val STEAMVR_STALLED = 2

        init {
            // Load the C++ runtime and the OpenXR loader before NativeActivity
            // dlopens libs2q_xr.so.
            System.loadLibrary("c++_shared")
            System.loadLibrary("openxr_loader")
        }
    }
}
