package zu.camera

import android.annotation.SuppressLint
import android.content.Context
import android.hardware.camera2.CameraCaptureSession
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraDevice
import android.hardware.camera2.CameraManager
import android.hardware.camera2.CaptureRequest
import android.graphics.SurfaceTexture
import android.os.Handler
import android.os.HandlerThread
import android.os.SystemClock
import android.util.Log
import android.util.Range
import android.util.Size
import android.view.Surface
import zu.tsmux.TsChunker
import zu.tsmux.TsMuxer

data class SpikeConfig(
    val host: String,
    val mainPort: Int = 7401,
    val proxyPort: Int = 7403,
    val latencyMs: Int = 120,
    val mainWidth: Int = 1920,
    val mainHeight: Int = 1080,
    val mainBitrate: Int = 10_000_000,
    val proxyWidth: Int = 640,
    val proxyHeight: Int = 360,
    val proxyBitrate: Int = 800_000,
    val fps: Int = 30,
    val cameraLabel: String = "cam1",
    val proxyEnabled: Boolean = true,
    val deviceKey: String = "",      // clé de l'appareil (appairage), 8 caractères hexadécimaux
    val model: String = "",          // « Galaxy A05 »
    val pairCode: String = "",       // code à 6 chiffres affiché par la régie (ou lu dans son QR)
)

/**
 * Chaîne complète du spike S1 :
 * Camera2 -> SurfaceTexture -> GL -> { encodeur principal, encodeur proxy, prévisualisation }
 * Micro -> AAC -> flux principal.
 * Chaque flux : TsMuxer -> TsChunker (7 x 188 o) -> SrtLink.
 */
class Pipeline(private val ctx: Context, val cfg: SpikeConfig) {
    companion object { private const val TAG = "ZuPipeline" }

    private val camThread = HandlerThread("zu-camera").apply { start() }
    private val camHandler = Handler(camThread.looper)
    private var camera: CameraDevice? = null
    private var session: CameraCaptureSession? = null

    private lateinit var gl: GlRenderer
    private lateinit var mainEnc: VideoEncoder
    private var proxyEnc: VideoEncoder? = null
    private lateinit var audio: AudioEncoder
    private lateinit var mainLink: SrtLink
    private var proxyLink: SrtLink? = null
    private lateinit var mainMux: TsMuxer
    private var proxyMux: TsMuxer? = null

    /** Base temporelle commune (BOOTTIME) ; PTS = (t - base) en 90 kHz + 1 s de marge. */
    private var baseNs = 0L
    private fun ticks(ns: Long): Long = (ns - baseNs) * 9 / 100_000 + 90_000

    var cameraInfo = ""
        private set

    // Retard de l'encodeur principal : sortie de MediaCodec − PTS (heure de passage dans GL, base BOOTTIME).
    // Mesure de diagnostic : dit si le retard vu par la régie naît dans le téléphone avant l'envoi SRT.
    private val encLagLock = Any()
    private var encLagSumMs = 0.0
    private var encLagMaxMs = -1.0
    private var encLagCount = 0
    private fun noteEncoderLag(ptsUs: Long) {
        val lagMs = (SystemClock.elapsedRealtimeNanos() - ptsUs * 1000) / 1e6
        synchronized(encLagLock) {
            encLagSumMs += lagMs; encLagCount++
            if (lagMs > encLagMaxMs) encLagMaxMs = lagMs
        }
    }
    private var lastStatsAt = 0L
    private var lastMainFrames = 0L; private var lastMainBytes = 0L
    private var lastProxyFrames = 0L; private var lastProxyBytes = 0L
    private var lastRendered = 0L

    fun start() {
        baseNs = SystemClock.elapsedRealtimeNanos()
        val mgr = ctx.getSystemService(Context.CAMERA_SERVICE) as CameraManager
        val camId = mgr.cameraIdList.first { mgr.getCameraCharacteristics(it).get(CameraCharacteristics.LENS_FACING) == CameraCharacteristics.LENS_FACING_BACK }
        val chars = mgr.getCameraCharacteristics(camId)
        val boottime = chars.get(CameraCharacteristics.SENSOR_INFO_TIMESTAMP_SOURCE) == CameraCharacteristics.SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME
        val size = pickSize(chars, cfg.mainWidth, cfg.mainHeight)
        val fpsRange = pickFps(chars, cfg.fps)
        cameraInfo = "caméra $camId ${size.width}x${size.height} $fpsRange fps, capteur ${chars.get(CameraCharacteristics.SENSOR_ORIENTATION)}°, " +
            "horodatage ${if (boottime) "BOOTTIME" else "INCONNU (repli : heure d'arrivée)"}"
        Log.i(TAG, cameraInfo)

        // Flux principal (vidéo + audio)
        mainMux = TsMuxer(TsChunker { mainLink.offer(it) }, withAudio = true)
        mainEnc = VideoEncoder("main", cfg.mainWidth, cfg.mainHeight, cfg.fps, cfg.mainBitrate, 1) { au, ptsUs, key ->
            noteEncoderLag(ptsUs)
            val t = ticks(ptsUs * 1000)
            if (t >= 0) { mainMux.writeVideo(au, t, keyFrame = key); mainMux.flush() }
        }
        mainLink = SrtLink("main", cfg.host, cfg.mainPort, cfg.latencyMs, streamId("main"),
            onConnected = { mainEnc.requestKeyFrame() }, onControl = ::onControl, onAudio = intercom::onPacket)

        // Flux proxy (vidéo seule, pour le Multiview)
        if (cfg.proxyEnabled) {
            val pm = TsMuxer(TsChunker { proxyLink?.offer(it) }, withAudio = false)
            proxyMux = pm
            val pe = VideoEncoder("proxy", cfg.proxyWidth, cfg.proxyHeight, cfg.fps, cfg.proxyBitrate, 1) { au, ptsUs, key ->
                val t = ticks(ptsUs * 1000)
                if (t >= 0) { pm.writeVideo(au, t, keyFrame = key); pm.flush() }
            }
            proxyEnc = pe
            proxyLink = SrtLink("proxy", cfg.host, cfg.proxyPort, cfg.latencyMs, streamId("proxy"),
                onConnected = { pe.requestKeyFrame() }, onControl = ::onControl)
        }

        mainEnc.start()
        proxyEnc?.start()
        val targets = buildList {
            add(Triple(mainEnc.inputSurface, cfg.mainWidth, cfg.mainHeight))
            proxyEnc?.let { add(Triple(it.inputSurface, cfg.proxyWidth, cfg.proxyHeight)) }
        }
        gl = GlRenderer(size.width, size.height, boottime)
        val camSurface = gl.start(targets)

        audio = AudioEncoder { adts, ptsNs ->
            val t = ticks(ptsNs)
            if (t >= 0) { mainMux.writeAudio(adts, t); mainMux.flush() }
        }

        mainLink.start()
        camHandler.postDelayed(statusTick, 1000)
        proxyLink?.start()
        audio.start()
        openCamera(mgr, camId, camSurface, fpsRange)
    }

    /** État envoyé à la régie toutes les 2 s (écran Sources : batterie, Wi-Fi, qualité). */
    private val statusTick = object : Runnable {
        override fun run() {
            runCatching { mainLink.offer(statusMessage().toByteArray(Charsets.UTF_8)) }
            camHandler.postDelayed(this, 2000)
        }
    }

    private fun statusMessage(): String {
        val bat = ctx.getSystemService(android.os.BatteryManager::class.java).getIntProperty(android.os.BatteryManager.BATTERY_PROPERTY_CAPACITY)
        @Suppress("DEPRECATION")
        val wi = ctx.applicationContext.getSystemService(android.net.wifi.WifiManager::class.java).connectionInfo
        return "ZU STAT bat=$bat rssi=${wi.rssi} f=${wi.frequency} lk=${wi.linkSpeed} h=${cfg.mainHeight} fps=${cfg.fps} " +
            "br=${cfg.mainBitrate / 1000} proxy=${if (cfg.proxyEnabled) 1 else 0}"
    }

    fun stop() {
        camHandler.removeCallbacks(statusTick)
        runCatching { session?.close() }
        runCatching { camera?.close() }
        camThread.quitSafely()
        runCatching { talk(false); intercom.stop() }
        runCatching { audio.stop() }
        runCatching { mainLink.stop() }
        runCatching { proxyLink?.stop() }
        runCatching { gl.stop() }
        runCatching { mainEnc.stop() }
        runCatching { proxyEnc?.stop() }
    }

    // ---------------------------------------------------------------- état pour l'écran caméra

    /** Vrai quand la régie a mis cette caméra à l'antenne (tally rouge). */
    @Volatile var onAir = false
        private set
    @Volatile private var preview = false
    @Volatile private var lastTallyAt = 0L

    /** Identité annoncée à la régie (SRT Access Control) : flux, clé de l'appareil, modèle, code, capacités. */
    private fun streamId(flow: String): String {
        fun clean(s: String) = s.replace(',', ' ').replace('=', ' ').take(40)
        return "#!::r=zu/${cfg.cameraLabel}/$flow,m=publish,u=${cfg.deviceKey},n=${clean(cfg.model)},k=${cfg.pairCode}," +
            "c=${clean("${cfg.mainHeight}p${cfg.fps} · H.264 · Android ${android.os.Build.VERSION.RELEASE}")}"
    }

    /** La régie a refusé cette caméra (écran Sources). */
    @Volatile var onRefused: (() -> Unit)? = null
    /** La régie impose hauteur, images/s et débit (kb/s). */
    @Volatile var onReconfigure: ((Int, Int, Int) -> Unit)? = null
    /** Nom donné par la régie (« BALCON ») ; vide tant qu'elle n'en a pas donné. */
    @Volatile var assignedName = ""
        private set
    @Volatile private var lastWaitAt = 0L
    /** Connectée mais pas encore acceptée sur la régie. */
    fun waiting(): Boolean = connected && SystemClock.elapsedRealtime() - lastWaitAt < 3000

    private fun onControl(msg: String) {
        when {
            msg == "ZU WAIT" -> { lastWaitAt = SystemClock.elapsedRealtime(); return }
            msg == "ZU REFUSE" -> { onRefused?.invoke(); return }
            msg.startsWith("ZU NAME") -> { assignedName = msg.removePrefix("ZU NAME").trim(); lastWaitAt = 0; return }
            msg.startsWith("ZU CONF ") -> {
                val kv = msg.removePrefix("ZU CONF ").split(' ').mapNotNull { it.split('=').takeIf { p -> p.size == 2 } }
                    .associate { it[0] to (it[1].toIntOrNull() ?: 0) }
                val h = kv["h"] ?: 0; val fps = kv["fps"] ?: 0; val br = kv["br"] ?: 0
                if (h in listOf(720, 1080) && fps in 15..60 && br in 500..40_000 &&
                    (h != cfg.mainHeight || fps != cfg.fps || br * 1000 != cfg.mainBitrate)) onReconfigure?.invoke(h, fps, br)
                return
            }
        }
        lastWaitAt = 0
        when (msg) {
            "ZU TALLY PGM" -> { onAir = true; preview = false; lastTallyAt = SystemClock.elapsedRealtime() }
            "ZU TALLY PVW" -> { onAir = false; preview = true; lastTallyAt = SystemClock.elapsedRealtime() }
            "ZU TALLY OFF" -> { onAir = false; preview = false; lastTallyAt = SystemClock.elapsedRealtime() }
        }
    }

    // ---------------------------------------------------------------- intercom
    val intercom = Intercom()
    @Volatile var talking = false
        private set
    private val talkBuf = ShortArray(Intercom.CHUNK * 4)
    private var talkN = 0

    /** Maintenir pour parler : le micro part vers la régie, et le son de cette caméra est coupé dans PROGRAM. */
    fun talk(on: Boolean) {
        if (!::audio.isInitialized || on == talking) return
        talking = on
        if (on) {
            talkN = 0
            audio.muteOut = true
            audio.tap = { s, n ->
                var i = 0
                while (i < n) {
                    val c = minOf(n - i, Intercom.CHUNK - talkN)
                    System.arraycopy(s, i, talkBuf, talkN, c)
                    talkN += c; i += c
                    if (talkN == Intercom.CHUNK) { mainLink.offer(Intercom.packet(0, "", talkBuf, 0, talkN)); talkN = 0 }
                }
            }
        } else {
            audio.tap = null
            audio.muteOut = false
        }
    }

    val connected: Boolean get() = ::mainLink.isInitialized && mainLink.connected

    /** Tally fiable : la régie le répète chaque seconde ; sans nouvelles depuis 3 s, on l'éteint. */
    fun tallyOnAir(): Boolean = onAir && connected && SystemClock.elapsedRealtime() - lastTallyAt < 3000
    /** Caméra en préparation (PREVIEW, mode Pro de la régie) : tally vert. */
    fun tallyPreview(): Boolean = preview && connected && SystemClock.elapsedRealtime() - lastTallyAt < 3000

    /** Ligne d'état courte pour le bandeau (débit envoyé, RTT). */
    fun statusLine(): String {
        val now = SystemClock.elapsedRealtime()
        val dt = (now - lastStatusAt).coerceAtLeast(1) / 1000.0
        lastStatusAt = now
        val b = mainEnc.bytesOut
        val mbps = (b - lastStatusBytes) * 8 / dt / 1e6
        lastStatusBytes = b
        val rtt = mainLink.rttMs()
        return "%dp%d  %.1f Mb/s%s".format(cfg.mainHeight, cfg.fps, mbps, if (rtt >= 0) "  RTT %.0f ms".format(rtt) else "").replace('.', ',')
    }
    private var lastStatusAt = SystemClock.elapsedRealtime()
    private var lastStatusBytes = 0L

    fun setPreview(surface: Surface?, w: Int, h: Int) { if (::gl.isInitialized) gl.setPreview(surface, w, h) }
    fun setRotation(deg: Int) { if (::gl.isInitialized) gl.extraRotationDeg = deg }
    /** Rotation de l'écran (Display.getRotation() en degrés) : l'image de Camera2 est droite en portrait. */
    fun setDisplayRotation(deg: Int) { if (::gl.isInitialized) gl.autoRotationDeg = (360 - deg) % 360 }

    /** Résumé lisible, à appeler environ une fois par seconde. */
    fun stats(): String {
        val now = SystemClock.elapsedRealtime()
        val dt = (now - lastStatsAt).coerceAtLeast(1) / 1000.0
        lastStatsAt = now
        val mf = mainEnc.framesOut; val mb = mainEnc.bytesOut
        val pf = proxyEnc?.framesOut ?: 0; val pb = proxyEnc?.bytesOut ?: 0
        val r = gl.framesRendered
        val s = buildString {
            appendLine(cameraInfo)
            appendLine("GL %.1f i/s, capteur→GL %.1f ms (moyenne)".format((r - lastRendered) / dt, gl.avgCaptureToGlMs))
            appendLine("main  %s %.1f i/s %.2f Mb/s%s".format(mainEnc.codecName, (mf - lastMainFrames) / dt, (mb - lastMainBytes) * 8 / dt / 1e6,
                if (mainEnc.lowLatencyApplied) " [faible latence]" else ""))
            synchronized(encLagLock) {
                if (encLagCount > 0) appendLine("main  retard encodeur %.0f ms (max %.0f)".format(encLagSumMs / encLagCount, encLagMaxMs))
                encLagSumMs = 0.0; encLagMaxMs = -1.0; encLagCount = 0
            }
            proxyEnc?.let { appendLine("proxy %s %.1f i/s %.2f Mb/s".format(it.codecName, (pf - lastProxyFrames) / dt, (pb - lastProxyBytes) * 8 / dt / 1e6)) }
            appendLine("audio AAC ${audio.framesOut} trames, horodatage : ${audio.timestampSource}")
            appendLine(mainLink.statsLine())
            proxyLink?.let { appendLine(it.statsLine()) }
        }
        lastMainFrames = mf; lastMainBytes = mb; lastProxyFrames = pf; lastProxyBytes = pb; lastRendered = r
        return s
    }

    // ---------------------------------------------------------------- caméra

    @SuppressLint("MissingPermission")   // vérifiée par l'activité
    private fun openCamera(mgr: CameraManager, id: String, surface: Surface, fps: Range<Int>) {
        mgr.openCamera(id, object : CameraDevice.StateCallback() {
            override fun onOpened(device: CameraDevice) {
                camera = device
                @Suppress("DEPRECATION")
                device.createCaptureSession(listOf(surface), object : CameraCaptureSession.StateCallback() {
                    override fun onConfigured(s: CameraCaptureSession) {
                        session = s
                        val req = device.createCaptureRequest(CameraDevice.TEMPLATE_RECORD).apply {
                            addTarget(surface)
                            set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, fps)
                            set(CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE, CaptureRequest.CONTROL_VIDEO_STABILIZATION_MODE_OFF)
                        }.build()
                        s.setRepeatingRequest(req, null, camHandler)
                    }
                    override fun onConfigureFailed(s: CameraCaptureSession) { Log.e(TAG, "configuration de session caméra refusée") }
                }, camHandler)
            }
            override fun onDisconnected(device: CameraDevice) { device.close(); camera = null }
            override fun onError(device: CameraDevice, error: Int) { Log.e(TAG, "erreur caméra $error"); device.close(); camera = null }
        }, camHandler)
    }

    private fun pickSize(chars: CameraCharacteristics, w: Int, h: Int): Size {
        val map = chars.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP)!!
        val sizes = map.getOutputSizes(SurfaceTexture::class.java)
        sizes.firstOrNull { it.width == w && it.height == h }?.let { return it }
        // Sinon : la plus grande taille 16:9 qui ne dépasse pas la cible.
        return sizes.filter { it.width * 9 == it.height * 16 && it.width <= w }.maxByOrNull { it.width }
            ?: sizes.minByOrNull { kotlin.math.abs(it.width - w) + kotlin.math.abs(it.height - h) }!!
    }

    private fun pickFps(chars: CameraCharacteristics, fps: Int): Range<Int> {
        val ranges = chars.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES).orEmpty()
        return ranges.firstOrNull { it.lower == fps && it.upper == fps }
            ?: ranges.filter { it.upper == fps }.maxByOrNull { it.lower }
            ?: Range(fps, fps)
    }
}
