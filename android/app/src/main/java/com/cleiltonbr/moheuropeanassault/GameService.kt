package com.cleiltonbr.moheuropeanassault

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.IBinder
import android.os.PowerManager
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/* Keeps the game process alive while the app is in the background, so a
 * long boot/test can finish without keeping the phone screen on.
 *
 * - Type is specialUse: no predefined foreground-service type covers a
 *   user-started game that must keep running in the background. This is
 *   a sideloaded debug build (no Play Store submission), and the use
 *   case is declared in the manifest
 *   (PROPERTY_SPECIAL_USE_FGS_SUBTYPE).
 * - No POST_NOTIFICATIONS permission is needed to launch a foreground
 *   service: the service notification is exempt. If the user denied
 *   notifications, the notice shows in Task Manager instead of the
 *   drawer; the service still runs.
 * - A partial wake lock keeps the CPU on with the screen off. It is
 *   held only while the service runs and released in onDestroy.
 * - If the service cannot start, it stops itself and the game keeps
 *   working in the foreground only — never a crash.
 * - START_NOT_STICKY: if the system kills the service, it is not
 *   restarted on its own; the user starts the game again from the UI.
 */
class GameService : Service() {
    companion object {
        const val ACTION_STOP_GAME = "com.cleiltonbr.moheuropeanassault.STOP_GAME"
        const val NOTIFICATION_ID = 1
        private const val CHANNEL_ID = "moh-game-running"
    }

    private var wakeLock: PowerManager.WakeLock? = null

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        try {
            val power = getSystemService(Context.POWER_SERVICE) as PowerManager
            wakeLock = power.newWakeLock(
                PowerManager.PARTIAL_WAKE_LOCK, "MOH:BackgroundGame").apply {
                try {
                    acquire()
                } catch (e: Exception) {
                    appendServiceLog("Background: wake lock acquire failed: $e")
                }
            }
        } catch (e: Exception) {
            appendServiceLog("Background: wake lock unavailable: $e")
        }
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                startForeground(
                    NOTIFICATION_ID, buildNotification(),
                    ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE)
            } else {
                @Suppress("DEPRECATION")
                startForeground(NOTIFICATION_ID, buildNotification())
            }
            appendServiceLog("Background: service started; game keeps running in background")
        } catch (e: Exception) {
            // No foreground service (start refused): do not crash the
            // game — it keeps working in the foreground only.
            appendServiceLog("Background: service failed to start ($e); game continues in foreground only")
            try {
                if (wakeLock?.isHeld == true) wakeLock?.release()
            } catch (_: Exception) {
            }
            wakeLock = null
            stopSelf()
        }
        return START_NOT_STICKY
    }

    override fun onDestroy() {
        try {
            if (wakeLock?.isHeld == true) wakeLock?.release()
        } catch (_: Exception) {
        }
        wakeLock = null
        appendServiceLog("Background: service stopped")
        super.onDestroy()
    }

    private fun buildNotification(): Notification {
        val manager = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            val channel = NotificationChannel(
                CHANNEL_ID, "MOH em segundo plano", NotificationManager.IMPORTANCE_LOW)
            channel.description =
                "Mostra que o jogo continua rodando enquanto o app está em segundo plano."
            manager.createNotificationChannel(channel)
        }
        val openApp = PendingIntent.getActivity(
            this, 0,
            Intent(this, MainActivity::class.java).apply {
                flags = Intent.FLAG_ACTIVITY_SINGLE_TOP
            },
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE)
        val stopGame = PendingIntent.getActivity(
            this, 1,
            Intent(this, MainActivity::class.java).apply {
                action = ACTION_STOP_GAME
                flags = Intent.FLAG_ACTIVITY_SINGLE_TOP
            },
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE)
        return Notification.Builder(this, CHANNEL_ID)
            .setContentTitle("Medal of Honor: European Assault")
            .setContentText("Jogo rodando em segundo plano — toque para voltar.")
            .setSmallIcon(android.R.drawable.ic_media_play)
            .setContentIntent(openApp)
            .setOngoing(true)
            .addAction(
                Notification.Action.Builder(
                    android.graphics.drawable.Icon.createWithResource(
                        this, android.R.drawable.ic_media_pause),
                    "Parar jogo", stopGame).build())
            .build()
    }

    private fun appendServiceLog(message: String) {
        try {
            File(filesDir, "moh-runtime.log").appendText(
                SimpleDateFormat("yyyy-MM-dd HH:mm:ss.SSS", Locale.US).format(Date()) +
                    " " + message + "\n"
            )
        } catch (_: Exception) {
        }
    }
}
