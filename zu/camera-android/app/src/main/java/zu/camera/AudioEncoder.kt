package zu.camera

import android.annotation.SuppressLint
import android.media.AudioFormat
import android.media.AudioRecord
import android.media.AudioTimestamp
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaFormat
import android.media.MediaRecorder
import android.util.Log
import zu.tsmux.Adts

/**
 * Capture micro + AAC-LC via MediaCodec, horodatage sur l'horloge BOOTTIME
 * (même base que les images caméra quand SENSOR_INFO_TIMESTAMP_SOURCE = REALTIME).
 *
 * Note produit : la cible Zu est Opus (arbitrage A3). AAC est utilisé ici parce que
 * MediaCodec l'encode partout et que ffplay le lit en TS sans configuration.
 */
class AudioEncoder(
    private val sampleRate: Int = 48_000,
    private val channels: Int = 1,
    private val bitrate: Int = 128_000,
    private val onFrame: (adts: ByteArray, ptsNs: Long) -> Unit,
) {
    companion object {
        private const val TAG = "ZuAudioEnc"
        private const val SAMPLES_PER_FRAME = 1024
    }

    @Volatile private var running = false
    private var thread: Thread? = null
    @Volatile var framesOut = 0L
        private set
    @Volatile var timestampSource = "?"
        private set
    /** Intercom : reçoit le micro en 16 kHz mono pendant que le cadreur parle (null sinon). */
    @Volatile var tap: ((ShortArray, Int) -> Unit)? = null
    /** Coupe le son envoyé dans PROGRAM (le cadreur parle à la régie, pas à l'antenne). */
    @Volatile var muteOut = false
    private var dSum = 0
    private var dCnt = 0
    private val dOut = ShortArray(SAMPLES_PER_FRAME)

    fun start() {
        running = true
        thread = Thread({ runLoop() }, "zu-audio").apply { priority = Thread.MAX_PRIORITY; start() }
    }

    fun stop() {
        running = false
        thread?.join(2000)
        thread = null
    }

    @SuppressLint("MissingPermission")   // vérifiée par l'activité avant le démarrage du service
    private fun runLoop() {
        val chMask = if (channels == 2) AudioFormat.CHANNEL_IN_STEREO else AudioFormat.CHANNEL_IN_MONO
        val minBuf = AudioRecord.getMinBufferSize(sampleRate, chMask, AudioFormat.ENCODING_PCM_16BIT)
        val frameBytes = SAMPLES_PER_FRAME * 2 * channels
        val rec = AudioRecord(MediaRecorder.AudioSource.CAMCORDER, sampleRate, chMask,
            AudioFormat.ENCODING_PCM_16BIT, maxOf(minBuf, frameBytes * 4))
        val fmt = MediaFormat.createAudioFormat(MediaFormat.MIMETYPE_AUDIO_AAC, sampleRate, channels).apply {
            setInteger(MediaFormat.KEY_AAC_PROFILE, MediaCodecInfo.CodecProfileLevel.AACObjectLC)
            setInteger(MediaFormat.KEY_BIT_RATE, bitrate)
            setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, frameBytes)
        }
        val codec = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_AUDIO_AAC)
        codec.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
        codec.start()
        rec.startRecording()

        val pcm = ByteArray(frameBytes)
        val info = MediaCodec.BufferInfo()
        val ts = AudioTimestamp()
        var samplesRead = 0L
        var fallbackBaseNs = -1L
        try {
            while (running) {
                var got = 0
                while (got < frameBytes && running) {
                    val n = rec.read(pcm, got, frameBytes - got)
                    if (n <= 0) { Log.w(TAG, "AudioRecord.read=$n"); break }
                    got += n
                }
                if (got < frameBytes) continue
                tap?.let { t ->   // 48 kHz -> 16 kHz (moyenne de 3 échantillons), mono
                    val ratio = maxOf(1, sampleRate * channels / 16_000)
                    var k = 0
                    for (i in 0 until frameBytes / 2) {
                        dSum += ((pcm[2 * i].toInt() and 0xff) or (pcm[2 * i + 1].toInt() shl 8)).toShort().toInt()
                        if (++dCnt == ratio) { dOut[k++] = (dSum / ratio).toShort(); dSum = 0; dCnt = 0 }
                    }
                    t(dOut, k)
                }
                if (muteOut) java.util.Arrays.fill(pcm, 0.toByte())

                // Horodatage du premier échantillon de ce bloc.
                val ptsNs = if (rec.getTimestamp(ts, AudioTimestamp.TIMEBASE_BOOTTIME) == AudioRecord.SUCCESS) {
                    timestampSource = "AudioTimestamp BOOTTIME"
                    ts.nanoTime + (samplesRead - ts.framePosition) * 1_000_000_000L / sampleRate
                } else {
                    // Repli : base à la première lecture puis décompte des échantillons (moins précis).
                    timestampSource = "repli : décompte d'échantillons"
                    if (fallbackBaseNs < 0) fallbackBaseNs = android.os.SystemClock.elapsedRealtimeNanos() -
                        SAMPLES_PER_FRAME * 1_000_000_000L / sampleRate
                    fallbackBaseNs + samplesRead * 1_000_000_000L / sampleRate
                }
                samplesRead += SAMPLES_PER_FRAME

                val inIdx = codec.dequeueInputBuffer(10_000)
                if (inIdx >= 0) {
                    codec.getInputBuffer(inIdx)!!.apply { clear(); put(pcm, 0, frameBytes) }
                    codec.queueInputBuffer(inIdx, 0, frameBytes, ptsNs / 1000, 0)
                }
                drain(codec, info)
            }
        } catch (t: Throwable) {
            Log.e(TAG, "boucle audio interrompue", t)
        } finally {
            runCatching { rec.stop() }; rec.release()
            runCatching { codec.stop() }; codec.release()
        }
    }

    private fun drain(codec: MediaCodec, info: MediaCodec.BufferInfo) {
        while (true) {
            val idx = codec.dequeueOutputBuffer(info, 0)
            if (idx < 0) return
            val buf = codec.getOutputBuffer(idx)
            if (buf != null && info.size > 0 && info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG == 0) {
                buf.position(info.offset); buf.limit(info.offset + info.size)
                val raw = ByteArray(info.size).also { buf.get(it) }
                framesOut++
                onFrame(Adts.wrap(raw, sampleRate, channels), info.presentationTimeUs * 1000)
            }
            codec.releaseOutputBuffer(idx, false)
        }
    }
}
