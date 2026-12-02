package zu.tsmux

/** CRC-32/MPEG-2 : polynôme 0x04C11DB7, init 0xFFFFFFFF, sans réflexion ni XOR final. */
object Crc32Mpeg {
    private val table = IntArray(256) { n ->
        var c = n shl 24
        repeat(8) { c = if (c and 0x80000000.toInt() != 0) (c shl 1) xor 0x04C11DB7 else c shl 1 }
        c
    }

    fun compute(b: ByteArray, off: Int, len: Int): Int {
        var crc = -1
        for (i in off until off + len) {
            crc = (crc shl 8) xor table[((crc ushr 24) xor (b[i].toInt() and 0xFF)) and 0xFF]
        }
        return crc
    }
}

/** Utilitaires H.264 Annex B. */
object AnnexB {
    /** Access Unit Delimiter, primary_pic_type = 7 (tous types de tranches). */
    val AUD = byteArrayOf(0, 0, 0, 1, 0x09, 0xF0.toByte())

    /** Positions des débuts de NAL (premier octet après le code de démarrage). */
    fun nalStarts(b: ByteArray): List<Int> {
        val out = ArrayList<Int>()
        var i = 0
        while (i + 3 <= b.size) {
            if (b[i].toInt() == 0 && b[i + 1].toInt() == 0) {
                if (b[i + 2].toInt() == 1) { out += i + 3; i += 3; continue }
                if (i + 4 <= b.size && b[i + 2].toInt() == 0 && b[i + 3].toInt() == 1) { out += i + 4; i += 4; continue }
            }
            i++
        }
        return out
    }

    fun nalTypes(b: ByteArray): List<Int> = nalStarts(b).filter { it < b.size }.map { b[it].toInt() and 0x1F }

    fun hasAud(b: ByteArray): Boolean = nalTypes(b).firstOrNull() == 9

    /** Vrai si l'unité contient déjà SPS (7) et PPS (8). */
    fun hasParameterSets(b: ByteArray): Boolean {
        val t = nalTypes(b)
        return 7 in t && 8 in t
    }
}

/** En-tête ADTS (7 octets, sans CRC) pour une trame AAC brute sortie de MediaCodec. */
object Adts {
    private val RATES = intArrayOf(96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350)

    /** @param objectType 2 = AAC-LC */
    fun wrap(raw: ByteArray, sampleRate: Int, channels: Int, objectType: Int = 2): ByteArray {
        val freqIdx = RATES.indexOf(sampleRate)
        require(freqIdx >= 0) { "fréquence non prise en charge par ADTS : $sampleRate" }
        val len = raw.size + 7
        val out = ByteArray(len)
        out[0] = 0xFF.toByte()
        out[1] = 0xF1.toByte()                           // MPEG-4, couche 0, sans CRC
        out[2] = (((objectType - 1) shl 6) or (freqIdx shl 2) or (channels shr 2)).toByte()
        out[3] = (((channels and 3) shl 6) or (len shr 11)).toByte()
        out[4] = ((len shr 3) and 0xFF).toByte()
        out[5] = (((len and 7) shl 5) or 0x1F).toByte()
        out[6] = 0xFC.toByte()
        System.arraycopy(raw, 0, out, 7, raw.size)
        return out
    }
}

/**
 * Regroupe les paquets TS par 7 (1316 octets) : charge utile standard d'un message SRT live.
 * [flush] envoie un message partiel (multiple de 188) pour ne pas retenir la fin d'une image.
 */
class TsChunker(private val out: (ByteArray) -> Unit) : TsSink {
    companion object { const val PACKETS_PER_MESSAGE = 7 }

    private val buf = ByteArray(TsMuxer.PACKET_SIZE * PACKETS_PER_MESSAGE)
    private var count = 0

    override fun onPacket(packet188: ByteArray) {
        System.arraycopy(packet188, 0, buf, count * TsMuxer.PACKET_SIZE, TsMuxer.PACKET_SIZE)
        if (++count == PACKETS_PER_MESSAGE) flush()
    }

    override fun flush() {
        if (count == 0) return
        out(buf.copyOf(count * TsMuxer.PACKET_SIZE))
        count = 0
    }
}
