package zu.camera

import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioTrack
import android.os.SystemClock

/**
 * Intercom du cadreur : voix de la régie (et des autres intervenants) reçue sur la liaison SRT principale.
 *
 * Paquet « ZUA » (régie -> caméra comme caméra -> régie) :
 *   'Z' 'U' 'A' | source (1 octet) | longueur du nom (1 octet) | nom UTF-8 | PCM 16 bits LE, 16 kHz, mono
 * Bus isolé : rien de ce qui est joué ici n'entre dans l'image ou le son envoyés à la régie.
 * La sortie (AudioTrack « communication ») n'est ouverte que pendant qu'on reçoit de la voix.
 */
class Intercom {
    companion object {
        const val RATE = 16_000
        const val CHUNK = 600                          // 37,5 ms : le paquet tient dans un message SRT (1316 octets)
        private const val RING = RATE * 4
        private const val LEAD = RATE * 150 / 1000     // 150 ms d'avance contre la gigue du Wi-Fi

        fun packet(src: Int, name: String, pcm: ShortArray, from: Int, n: Int): ByteArray {
            val nm = name.toByteArray(Charsets.UTF_8).let { if (it.size > 40) it.copyOf(40) else it }
            val b = ByteArray(5 + nm.size + n * 2)
            b[0] = 'Z'.code.toByte(); b[1] = 'U'.code.toByte(); b[2] = 'A'.code.toByte()
            b[3] = src.toByte(); b[4] = nm.size.toByte()
            System.arraycopy(nm, 0, b, 5, nm.size)
            var o = 5 + nm.size
            for (i in from until from + n) { val s = pcm[i].toInt(); b[o++] = s.toByte(); b[o++] = (s shr 8).toByte() }
            return b
        }
    }

    /** Écouter l'intercom (sinon les paquets sont ignorés, mais on sait toujours qui parle). */
    @Volatile var listen = true
    @Volatile var lastHeardAt = 0L
        private set
    @Volatile var lastHeardName = ""
        private set

    private val lock = Object()
    private val ring = IntArray(RING)
    private var readPos = 0L
    private val wpos = HashMap<Int, Long>()
    @Volatile private var running = false
    private var thread: Thread? = null

    /** Quelqu'un parle en ce moment (moins de 0,6 s depuis le dernier paquet). */
    fun hearing(): Boolean = SystemClock.elapsedRealtime() - lastHeardAt < 600

    /** Paquet « ZUA » reçu de la régie (fil de lecture SRT). */
    fun onPacket(b: ByteArray) {
        if (b.size < 5) return
        val src = b[3].toInt() and 0xff
        val nl = b[4].toInt() and 0xff
        if (5 + nl > b.size) return
        lastHeardName = String(b, 5, nl, Charsets.UTF_8)
        lastHeardAt = SystemClock.elapsedRealtime()
        if (!listen) return
        val off = 5 + nl
        val n = (b.size - off) / 2
        synchronized(lock) {
            var w = wpos[src] ?: 0L
            if (w < readPos + LEAD / 2 || w > readPos + RING / 2) w = readPos + LEAD   // début de phrase ou retard : on recale
            for (i in 0 until n) {
                val s = ((b[off + 2 * i].toInt() and 0xff) or (b[off + 2 * i + 1].toInt() shl 8)).toShort().toInt()
                val idx = ((w + i) % RING).toInt()
                ring[idx] += s
            }
            wpos[src] = w + n
        }
        if (!running) {
            running = true
            thread = Thread({ loop() }, "zu-intercom").apply { start() }
        }
    }

    private fun loop() {
        val min = AudioTrack.getMinBufferSize(RATE, AudioFormat.CHANNEL_OUT_MONO, AudioFormat.ENCODING_PCM_16BIT)
        val track = runCatching {
            AudioTrack.Builder()
                .setAudioAttributes(AudioAttributes.Builder()
                    .setUsage(AudioAttributes.USAGE_VOICE_COMMUNICATION)
                    .setContentType(AudioAttributes.CONTENT_TYPE_SPEECH).build())
                .setAudioFormat(AudioFormat.Builder().setSampleRate(RATE)
                    .setChannelMask(AudioFormat.CHANNEL_OUT_MONO).setEncoding(AudioFormat.ENCODING_PCM_16BIT).build())
                .setBufferSizeInBytes(maxOf(min, RATE / 10 * 2))
                .setTransferMode(AudioTrack.MODE_STREAM).build()
        }.getOrNull()
        if (track == null) { running = false; return }
        track.play()
        val chunk = ShortArray(RATE * 20 / 1000)
        try {
            while (running && SystemClock.elapsedRealtime() - lastHeardAt < 5000) {   // 5 s de silence : on rend la sortie audio
                synchronized(lock) {
                    for (i in chunk.indices) {
                        val idx = ((readPos + i) % RING).toInt()
                        chunk[i] = ring[idx].coerceIn(-32768, 32767).toShort()
                        ring[idx] = 0
                    }
                    readPos += chunk.size
                }
                if (track.write(chunk, 0, chunk.size) < 0) break   // écriture bloquante : cadence temps réel
            }
        } finally {
            runCatching { track.stop() }
            track.release()
            running = false
        }
    }

    fun stop() {
        running = false
        thread?.join(1000)
        thread = null
    }
}
