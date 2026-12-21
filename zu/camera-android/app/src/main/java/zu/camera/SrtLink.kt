package zu.camera

import android.util.Log
import io.github.thibaultbee.srtdroid.core.enums.SockOpt
import io.github.thibaultbee.srtdroid.core.enums.Transtype
import io.github.thibaultbee.srtdroid.core.models.SrtSocket
import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicLong

/**
 * Liaison SRT sortante (mode caller, live) vers la régie.
 *
 * - Un fil dédié par liaison : une liaison bloquée ne bloque ni l'autre flux ni l'encodeur.
 * - File bornée : en cas de congestion, on jette les messages les plus anciens
 *   (le direct prime sur l'exhaustivité) et on demande une image clé au retour.
 * - Reconnexion automatique toutes les [RETRY_MS] ms.
 */
class SrtLink(
    private val name: String,
    private val host: String,
    private val port: Int,
    private val latencyMs: Int,
    private val streamId: String,
    /** Appelé (depuis le fil SRT) à chaque (re)connexion : on y demande une image clé. */
    private val onConnected: () -> Unit,
    /** Message de contrôle reçu de la régie (ex. « ZU TALLY PGM »), depuis le fil de lecture. */
    private val onControl: (String) -> Unit = {},
    /** Paquet de voix « ZUA » (intercom) reçu de la régie, depuis le fil de lecture. */
    private val onAudio: (ByteArray) -> Unit = {},
) {
    companion object {
        private const val TAG = "ZuSrt"
        private const val QUEUE_MESSAGES = 512           // ~670 ko : environ 0,5 s à 10 Mb/s
        private const val RETRY_MS = 1000L
    }

    private val queue = ArrayBlockingQueue<ByteArray>(QUEUE_MESSAGES)
    @Volatile private var running = false
    @Volatile private var socket: SrtSocket? = null
    @Volatile var connected = false
        private set
    private var thread: Thread? = null

    val dropped = AtomicLong()
    val sentBytes = AtomicLong()
    @Volatile var lastError: String = ""
        private set

    fun start() {
        running = true
        thread = Thread({ loop() }, "zu-srt-$name").apply { priority = Thread.MAX_PRIORITY; start() }
    }

    fun stop() {
        running = false
        runCatching { socket?.close() }
        thread?.interrupt()
        thread?.join(2000)
        thread = null
    }

    /** Non bloquant. Appelé par le muxer (fil encodeur). */
    fun offer(msg: ByteArray) {
        if (!connected) return                            // pas de file d'attente tant qu'on n'est pas relié
        while (!queue.offer(msg)) {
            queue.poll()
            dropped.incrementAndGet()
        }
    }

    /** RTT SRT en ms ; -1 si non connecté. */
    fun rttMs(): Double {
        val s = socket ?: return -1.0
        if (!connected) return -1.0
        return runCatching { s.bistats(false, true).msRTT }.getOrDefault(-1.0)
    }

    /** Statistiques SRT instantanées ; null si non connecté. */
    fun statsLine(): String {
        val s = socket
        if (!connected || s == null) return "$name: déconnecté ${if (lastError.isNotEmpty()) "($lastError)" else ""}"
        return runCatching {
            val st = s.bistats(true, true)
            "%s: %.1f Mb/s RTT %.0f ms perte %d retr %d drop %d file %d tampon %d ms".format(
                name, st.mbpsSendRate, st.msRTT, st.pktSndLoss, st.pktRetrans, st.pktSndDrop + dropped.get().toInt(), queue.size, st.msSndBuf
            )
        }.getOrElse { "$name: stats indisponibles" }
    }

    /** Lit les messages que la régie renvoie sur la même connexion SRT (tally). */
    private fun startReader(s: SrtSocket) {
        Thread({
            while (running && socket === s) {
                try {
                    val b = s.recv(1316)
                    if (b.size > 5 && b[0] == 'Z'.code.toByte() && b[1] == 'U'.code.toByte() && b[2] == 'A'.code.toByte()) onAudio(b)
                    else if (b.isNotEmpty()) onControl(String(b, Charsets.UTF_8).trim())
                } catch (t: Throwable) {
                    // délai dépassé (rien reçu) : on continue tant que la connexion vit
                    if (runCatching { s.bistats(false, true) }.isFailure) break
                }
            }
        }, "zu-srt-rx-$name").apply { isDaemon = true; start() }
    }

    private fun loop() {
        while (running) {
            val s = SrtSocket()
            try {
                s.setSockFlag(SockOpt.TRANSTYPE, Transtype.LIVE)
                s.setSockFlag(SockOpt.LATENCY, latencyMs)
                s.setSockFlag(SockOpt.STREAMID, streamId)
                s.setSockFlag(SockOpt.CONNTIMEO, 3000)
                s.setSockFlag(SockOpt.RCVTIMEO, 500)              // lecture du tally : jamais bloquée plus de 0,5 s
                socket = s
                s.connect(host, port)
                queue.clear()
                connected = true
                lastError = ""
                Log.i(TAG, "$name connecté à $host:$port (latence $latencyMs ms, streamid $streamId)")
                onConnected()
                startReader(s)
                while (running) {
                    val msg = queue.poll(200, TimeUnit.MILLISECONDS) ?: continue
                    s.send(msg)
                    sentBytes.addAndGet(msg.size.toLong())
                }
            } catch (t: Throwable) {
                if (running) {
                    lastError = t.message ?: t.javaClass.simpleName
                    Log.w(TAG, "$name : $lastError")
                }
            } finally {
                connected = false
                socket = null
                runCatching { s.close() }
            }
            if (running) runCatching { Thread.sleep(RETRY_MS) }
        }
    }
}
