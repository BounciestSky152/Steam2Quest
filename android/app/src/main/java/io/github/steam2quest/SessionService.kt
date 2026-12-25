// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.steam2quest

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.os.IBinder
import android.os.PowerManager
import android.util.Log

/**
 * Foreground service that owns the guest session, so SteamVR keeps running
 * while the immersive view is in front.
 */
class SessionService : Service() {
    private var session: GuestSession? = null
    private var wakeLock: PowerManager.WakeLock? = null

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_STOP) {
            stopSession()
            stopSelf()
            return START_NOT_STICKY
        }
        startForeground(NOTIFICATION_ID, notification())
        if (session?.running != true) {
            val s = GuestSession(this)
            s.onExit = { code, killed ->
                Log.i(S2q.TAG, "session ended ($code); stopping service")
                lastExitCode = code
                lastKilled = killed
                running = false
                stopSelf()
            }
            try {
                s.start()
                session = s
                lastError = null
                lastExitCode = null
                lastKilled = false
                running = true
                acquireWakeLock()
            } catch (e: Exception) {
                Log.e(S2q.TAG, "could not start the guest session", e)
                lastError = e.message ?: e.toString()
                stopSelf()
            }
        }
        return START_NOT_STICKY
    }

    override fun onDestroy() {
        stopSession()
        super.onDestroy()
    }

    private fun stopSession() {
        session?.stop()
        session = null
        running = false
        wakeLock?.let { if (it.isHeld) it.release() }
        wakeLock = null
    }

    private fun acquireWakeLock() {
        val pm = getSystemService(PowerManager::class.java) ?: return
        wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "steam2quest:session").apply {
            setReferenceCounted(false)
            acquire(6 * 60 * 60 * 1000L)
        }
    }

    private fun notification(): Notification {
        val nm = getSystemService(NotificationManager::class.java)
        nm.createNotificationChannel(
            NotificationChannel(CHANNEL, getString(R.string.notification_channel), NotificationManager.IMPORTANCE_LOW))
        val open = PendingIntent.getActivity(
            this, 0, Intent(this, MainActivity::class.java), PendingIntent.FLAG_IMMUTABLE)
        val stop = PendingIntent.getService(
            this, 1, Intent(this, SessionService::class.java).setAction(ACTION_STOP), PendingIntent.FLAG_IMMUTABLE)
        return Notification.Builder(this, CHANNEL)
            .setSmallIcon(R.drawable.ic_launcher)
            .setContentTitle(getString(R.string.notification_title))
            .setContentText(getString(R.string.notification_text))
            .setContentIntent(open)
            .addAction(Notification.Action.Builder(null, getString(R.string.stop), stop).build())
            .setOngoing(true)
            .build()
    }

    companion object {
        private const val CHANNEL = "session"
        private const val NOTIFICATION_ID = 1
        const val ACTION_STOP = "io.github.steam2quest.STOP"

        @Volatile var lastError: String? = null
        @Volatile var lastExitCode: Int? = null

        /** Whether the last session was killed (SIGKILL) without Stop being pressed. */
        @Volatile var lastKilled: Boolean = false

        /** Whether the guest session runs (read by the immersive view's status panel). */
        @Volatile var running: Boolean = false

        fun start(context: Context) {
            context.startForegroundService(Intent(context, SessionService::class.java))
        }

        fun stop(context: Context) {
            context.startService(Intent(context, SessionService::class.java).setAction(ACTION_STOP))
        }
    }
}
