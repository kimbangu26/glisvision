package zu.camera

import android.content.Context
import android.net.wifi.WifiManager
import android.os.SystemClock
import android.util.Log
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetSocketAddress
import java.net.SocketTimeoutException

/**
 * Découverte des régies Zu sur le réseau local.
 *
 * Chaque régie diffuse chaque seconde, en UDP sur le port 7400 :
 * « ZU-REGIE 1 <port principal> <port proxy> <nom du PC> ».
 * Une régie dont on n'a plus de nouvelles depuis 5 s disparaît de la liste.
 */
class RegieFinder(private val ctx: Context) {
    data class Regie(val name: String, val ip: String, val mainPort: Int, val proxyPort: Int, val seenAt: Long)

    companion object {
        private const val TAG = "ZuFinder"
        const val PORT = 7400
    }

    @Volatile private var running = false
    private var thread: Thread? = null
    private var socket: DatagramSocket? = null
    private var lock: WifiManager.MulticastLock? = null
    private val found = LinkedHashMap<String, Regie>()

    /** Régies vues depuis moins de 5 s. */
    fun regies(): List<Regie> = synchronized(found) {
        val now = SystemClock.elapsedRealtime()
        found.values.filter { now - it.seenAt < 5000 }
    }

    fun start() {
        if (running) return
        running = true
        // Certains téléphones filtrent les diffusions Wi-Fi sans ce verrou.
        lock = ctx.applicationContext.getSystemService(WifiManager::class.java)
            .createMulticastLock("zu:finder").apply { setReferenceCounted(false); acquire() }
        thread = Thread({ loop() }, "zu-finder").apply { isDaemon = true; start() }
    }

    fun stop() {
        running = false
        runCatching { socket?.close() }
        thread?.join(1000)
        thread = null
        runCatching { lock?.release() }
    }

    private fun loop() {
        try {
            val s = DatagramSocket(null).apply {
                reuseAddress = true
                broadcast = true
                soTimeout = 1000
                bind(InetSocketAddress(PORT))
            }
            socket = s
            val buf = ByteArray(512)
            while (running) {
                val p = DatagramPacket(buf, buf.size)
                try { s.receive(p) } catch (_: SocketTimeoutException) { continue }
                val parts = String(p.data, 0, p.length, Charsets.UTF_8).trim().split(' ')
                if (parts.size < 4 || parts[0] != "ZU-REGIE") continue
                val ip = p.address.hostAddress ?: continue
                val main = parts[2].toIntOrNull() ?: continue
                val proxy = parts[3].toIntOrNull() ?: main + 2
                val name = parts.drop(4).joinToString(" ").ifEmpty { ip }
                synchronized(found) { found[ip] = Regie(name, ip, main, proxy, SystemClock.elapsedRealtime()) }
            }
        } catch (t: Throwable) {
            if (running) Log.w(TAG, "découverte indisponible : ${t.message}")
        } finally {
            runCatching { socket?.close() }
        }
    }
}
