package zu.spike.s1

import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaCodecInfo.CodecCapabilities
import android.media.MediaCodecList
import android.media.MediaFormat
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.HandlerThread
import android.util.Log
import android.view.Surface
import zu.tsmux.AnnexB

/**
 * Encodeur H.264 matériel à surface d'entrée (aucune copie CPU de l'image).
 * Sorties : unités d'accès Annex B, SPS/PPS préfixés sur chaque image clé.
 */
class VideoEncoder(
    val label: String,
    val width: Int,
    val height: Int,
    private val fps: Int,
    private val bitrate: Int,
    private val iFrameSeconds: Int,
    private val onAccessUnit: (au: ByteArray, ptsUs: Long, key: Boolean) -> Unit,
) {
    companion object { private const val TAG = "ZuVideoEnc" }

    private lateinit var codec: MediaCodec
    lateinit var inputSurface: Surface
        private set
    private val thread = HandlerThread("zu-venc-$label").apply { start() }
    private var csd: ByteArray = ByteArray(0)
    @Volatile var framesOut = 0L
        private set
    @Volatile var bytesOut = 0L
        private set
    var codecName: String = "?"
        private set
    var lowLatencyApplied = false
        private set

    fun start() {
        val mime = MediaFormat.MIMETYPE_VIDEO_AVC
        val info = pickHardwareEncoder(mime)
        codec = if (info != null) MediaCodec.createByCodecName(info.name) else MediaCodec.createEncoderByType(mime)
        codecName = codec.name
        val caps = codec.codecInfo.getCapabilitiesForType(mime)

        val fmt = MediaFormat.createVideoFormat(mime, width, height).apply {
            setInteger(MediaFormat.KEY_COLOR_FORMAT, CodecCapabilities.COLOR_FormatSurface)
            setInteger(MediaFormat.KEY_BIT_RATE, bitrate)
            setInteger(MediaFormat.KEY_FRAME_RATE, fps)
            setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, iFrameSeconds)
            setInteger(MediaFormat.KEY_MAX_B_FRAMES, 0)            // pas de réordonnancement : PTS == DTS
            setInteger(MediaFormat.KEY_PRIORITY, 0)                // temps réel
            setInteger(MediaFormat.KEY_LATENCY, 1)
            // Répète la dernière image si la caméra marque une pause (évite un flux muet).
            setLong(MediaFormat.KEY_REPEAT_PREVIOUS_FRAME_AFTER, 100_000L)
            if (caps.encoderCapabilities.isBitrateModeSupported(MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR)) {
                setInteger(MediaFormat.KEY_BITRATE_MODE, MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR)
            }
            if (Build.VERSION.SDK_INT >= 30 && caps.isFeatureSupported(CodecCapabilities.FEATURE_LowLatency)) {
                setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
                lowLatencyApplied = true
            }
        }

        codec.setCallback(object : MediaCodec.Callback() {
            override fun onInputBufferAvailable(c: MediaCodec, index: Int) = Unit   // entrée par surface
            override fun onOutputBufferAvailable(c: MediaCodec, index: Int, info: MediaCodec.BufferInfo) {
                try {
                    val buf = c.getOutputBuffer(index)
                    if (buf != null && info.size > 0) {
                        buf.position(info.offset); buf.limit(info.offset + info.size)
                        val data = ByteArray(info.size).also { buf.get(it) }
                        if (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG != 0) {
                            csd = data
                        } else {
                            val key = info.flags and MediaCodec.BUFFER_FLAG_KEY_FRAME != 0
                            val au = if (key && !AnnexB.hasParameterSets(data)) csd + data else data
                            framesOut++; bytesOut += au.size
                            onAccessUnit(au, info.presentationTimeUs, key)
                        }
                    }
                    c.releaseOutputBuffer(index, false)
                } catch (e: IllegalStateException) {
                    Log.w(TAG, "$label : sortie après arrêt ignorée")
                }
            }
            override fun onError(c: MediaCodec, e: MediaCodec.CodecException) { Log.e(TAG, "$label : ${e.diagnosticInfo}", e) }
            override fun onOutputFormatChanged(c: MediaCodec, format: MediaFormat) { Log.i(TAG, "$label : format $format") }
        }, Handler(thread.looper))

        codec.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
        inputSurface = codec.createInputSurface()
        codec.start()
        Log.i(TAG, "$label : $codecName ${width}x$height ${bitrate / 1000} kb/s, faible latence=$lowLatencyApplied")
    }

    fun requestKeyFrame() {
        runCatching { codec.setParameters(Bundle().apply { putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0) }) }
    }

    fun stop() {
        runCatching { codec.stop() }
        runCatching { codec.release() }
        runCatching { inputSurface.release() }
        thread.quitSafely()
    }

    private fun pickHardwareEncoder(mime: String): MediaCodecInfo? =
        MediaCodecList(MediaCodecList.REGULAR_CODECS).codecInfos.firstOrNull {
            it.isEncoder && it.isHardwareAccelerated && it.supportedTypes.any { t -> t.equals(mime, true) }
        }
}
