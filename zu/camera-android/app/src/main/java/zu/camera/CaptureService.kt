package zu.camera

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.Service
import android.content.Intent
import android.content.pm.ServiceInfo
import android.net.wifi.WifiManager
import android.os.Binder
import android.os.IBinder
import android.os.PowerManager
import android.util.Log

/**
 * Service de premier plan (camera | microphone) : la capture continue écran éteint
 * ou application en arrière-plan, et Android ne tue pas le processus en cours de direct.
 */
class CaptureService : Service() {
    companion object {
        private const val CHANNEL = "zu-capture"
        private const val NOTIF_ID = 1
        const val EXTRA_HOST = "host"
        const val EXTRA_MAIN_PORT = "mainPort"
        const val EXTRA_PROXY_PORT = "proxyPort"
        const val EXTRA_LATENCY = "latency"
        const val EXTRA_HEIGHT = "height"
        const val EXTRA_BITRATE = "bitrate"
        const val EXTRA_PROXY = "proxy"
        const val EXTRA_CAMERA = "camera"
    }

    inner class LocalBinder : Binder() { val service get() = this@CaptureService }

    var pipeline: Pipeline? = null
        private set
    var startError: String? = null
        private set
    private var wifiLock: WifiManager.WifiLock? = null
    private var wakeLock: PowerManager.WakeLock? = null

    override fun onBind(intent: Intent?): IBinder = LocalBinder()

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (pipeline != null || intent == null) return START_NOT_STICKY
        val nm = getSystemService(NotificationManager::class.java)
        nm.createNotificationChannel(NotificationChannel(CHANNEL, "Capture Zu", NotificationManager.IMPORTANCE_LOW))
        val notif = Notification.Builder(this, CHANNEL)
            .setContentTitle("Zu Camera — en direct")
            .setContentText("Transmission SRT vers ${intent.getStringExtra(EXTRA_HOST)}")
            .setSmallIcon(android.R.drawable.presence_video_online)
            .setOngoing(true)
            .build()
        if (android.os.Build.VERSION.SDK_INT >= 30) {
            startForeground(NOTIF_ID, notif,
                ServiceInfo.FOREGROUND_SERVICE_TYPE_CAMERA or ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE)
        } else {
            startForeground(NOTIF_ID, notif)   // Android 10 : types camera/micro non définis
        }

        // Wi-Fi faible latence (désactive l'économie d'énergie radio tant que l'écran est allumé).
        val wm = applicationContext.getSystemService(WifiManager::class.java)
        wifiLock = wm.createWifiLock(WifiManager.WIFI_MODE_FULL_LOW_LATENCY, "zu:srt").apply { acquire() }
        wakeLock = getSystemService(PowerManager::class.java)
            .newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "zu:capture").apply { acquire(6 * 60 * 60 * 1000L) }

        val height = intent.getIntExtra(EXTRA_HEIGHT, 1080)
        val cfg = SpikeConfig(
            host = intent.getStringExtra(EXTRA_HOST) ?: "192.168.1.10",
            mainPort = intent.getIntExtra(EXTRA_MAIN_PORT, 7401),
            proxyPort = intent.getIntExtra(EXTRA_PROXY_PORT, 7403),
            latencyMs = intent.getIntExtra(EXTRA_LATENCY, 120),
            mainWidth = height * 16 / 9,
            mainHeight = height,
            mainBitrate = intent.getIntExtra(EXTRA_BITRATE, 10_000_000),
            proxyEnabled = intent.getBooleanExtra(EXTRA_PROXY, true),
            cameraLabel = intent.getStringExtra(EXTRA_CAMERA) ?: "cam1",
        )
        try {
            pipeline = Pipeline(this, cfg).also { it.start() }
            startError = null
        } catch (t: Throwable) {
            Log.e("ZuService", "démarrage impossible", t)
            startError = t.message ?: t.javaClass.simpleName
            stopSelf()
        }
        return START_NOT_STICKY
    }

    override fun onDestroy() {
        runCatching { pipeline?.stop() }
        pipeline = null
        runCatching { wifiLock?.release() }
        runCatching { wakeLock?.release() }
        super.onDestroy()
    }
}
