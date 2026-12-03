package zu.tsmux

/**
 * Muxer MPEG-TS minimal pour le spike Zu S1 (ISO/IEC 13818-1).
 *
 * Un programme, deux flux élémentaires :
 *  - vidéo H.264 Annex B (stream_type 0x1B), PID [VIDEO_PID], porte le PCR ;
 *  - audio AAC ADTS (stream_type 0x0F), PID [AUDIO_PID], optionnel.
 *
 * Choix du spike (à réviser pour Zu Core) :
 *  - PAT + PMT émises au démarrage puis avant chaque image clé (un récepteur qui
 *    rejoint en cours de flux démarre à la première image clé suivante) ;
 *  - un PES par unité d'accès vidéo et un PES par trame AAC ;
 *  - PCR sur le premier paquet de chaque image vidéo ;
 *  - longueur PES vidéo renseignée si ≤ 65535 octets (0 = non bornée au-delà) ;
 *  - un AUD (NAL 9) est inséré si l'unité d'accès n'en contient pas, ce que
 *    plusieurs démultiplexeurs TS exigent et que MediaCodec ne produit pas.
 *
 * Les horodatages sont en ticks 90 kHz. L'appelant fournit des valeurs déjà
 * ramenées sur une base commune (voir StreamClock côté Android).
 *
 * Thread-safe : vidéo et audio arrivent de fils différents.
 */
class TsMuxer(
    private val sink: TsSink,
    private val withAudio: Boolean = true,
    /** Avance du PTS sur le PCR, en ticks 90 kHz (marge de décodage pour les récepteurs stricts). */
    private val pcrLeadTicks: Long = 3_600,
) {
    companion object {
        const val PACKET_SIZE = 188
        const val PMT_PID = 0x1000
        const val VIDEO_PID = 0x100
        const val AUDIO_PID = 0x101
        private const val STREAM_TYPE_H264 = 0x1B
        private const val STREAM_TYPE_AAC_ADTS = 0x0F
        private const val PTS_MASK = (1L shl 33) - 1
    }

    private val pkt = ByteArray(PACKET_SIZE)
    private val cc = IntArray(0x2000)
    private var tablesSent = false

    /** Nombre total de paquets TS émis (statistiques). */
    var packetsWritten: Long = 0
        private set

    @Synchronized
    fun writeVideo(accessUnit: ByteArray, ptsTicks: Long, dtsTicks: Long = ptsTicks, keyFrame: Boolean) {
        if (keyFrame || !tablesSent) writeTables()
        val au = if (AnnexB.hasAud(accessUnit)) accessUnit else AnnexB.AUD + accessUnit
        // Longueur PES déclarée dès qu'elle tient sur 16 bits : le récepteur sait alors que
        // l'image est complète sans attendre la suivante (sinon +1 image de latence).
        val pes = buildPes(0xE0, au, ptsTicks, dtsTicks, boundedLength = true)
        val pcr = (dtsTicks - pcrLeadTicks).coerceAtLeast(0) * 300
        writePes(VIDEO_PID, pes, pcr, randomAccess = keyFrame)
    }

    @Synchronized
    fun writeAudio(adtsFrame: ByteArray, ptsTicks: Long) {
        if (!withAudio || !tablesSent) return   // on attend la 1re image vidéo pour PAT/PMT
        val pes = buildPes(0xC0, adtsFrame, ptsTicks, ptsTicks, boundedLength = true)
        writePes(AUDIO_PID, pes, pcr = null, randomAccess = true)
    }

    // ---------------------------------------------------------------- tables

    private fun writeTables() {
        // PAT
        val pat = ByteArray(16)
        var i = 0
        pat[i++] = 0x00                                  // table_id
        val patLen = 13                                  // 5 + 4 (programme) + 4 (CRC)
        pat[i++] = (0xB0 or (patLen shr 8)).toByte()
        pat[i++] = patLen.toByte()
        pat[i++] = 0x00; pat[i++] = 0x01                 // transport_stream_id
        pat[i++] = 0xC1.toByte()                         // version 0, current_next 1
        pat[i++] = 0x00; pat[i++] = 0x00                 // section / last section
        pat[i++] = 0x00; pat[i++] = 0x01                 // program_number 1
        pat[i++] = (0xE0 or (PMT_PID shr 8)).toByte()
        pat[i++] = PMT_PID.toByte()
        i = putCrc(pat, i)
        writeSection(0x0000, pat, i)

        // PMT
        val streams = if (withAudio) 2 else 1
        val pmtLen = 9 + 5 * streams + 4
        val pmt = ByteArray(3 + pmtLen)
        i = 0
        pmt[i++] = 0x02
        pmt[i++] = (0xB0 or (pmtLen shr 8)).toByte()
        pmt[i++] = pmtLen.toByte()
        pmt[i++] = 0x00; pmt[i++] = 0x01                 // program_number
        pmt[i++] = 0xC1.toByte()
        pmt[i++] = 0x00; pmt[i++] = 0x00
        pmt[i++] = (0xE0 or (VIDEO_PID shr 8)).toByte()  // PCR_PID
        pmt[i++] = VIDEO_PID.toByte()
        pmt[i++] = 0xF0.toByte(); pmt[i++] = 0x00        // program_info_length 0
        i = putStream(pmt, i, STREAM_TYPE_H264, VIDEO_PID)
        if (withAudio) i = putStream(pmt, i, STREAM_TYPE_AAC_ADTS, AUDIO_PID)
        i = putCrc(pmt, i)
        writeSection(PMT_PID, pmt, i)
        tablesSent = true
    }

    private fun putStream(b: ByteArray, at: Int, type: Int, pid: Int): Int {
        var i = at
        b[i++] = type.toByte()
        b[i++] = (0xE0 or (pid shr 8)).toByte()
        b[i++] = pid.toByte()
        b[i++] = 0xF0.toByte(); b[i++] = 0x00            // ES_info_length 0
        return i
    }

    private fun putCrc(b: ByteArray, len: Int): Int {
        val crc = Crc32Mpeg.compute(b, 0, len)
        b[len] = (crc ushr 24).toByte()
        b[len + 1] = (crc ushr 16).toByte()
        b[len + 2] = (crc ushr 8).toByte()
        b[len + 3] = crc.toByte()
        return len + 4
    }

    private fun writeSection(pid: Int, section: ByteArray, len: Int) {
        pkt.fill(0xFF.toByte())
        header(pid, pusi = true, adaptation = false)
        pkt[4] = 0x00                                    // pointer_field
        System.arraycopy(section, 0, pkt, 5, len)
        emit()
    }

    // ---------------------------------------------------------------- PES

    private fun buildPes(streamId: Int, payload: ByteArray, pts: Long, dts: Long, boundedLength: Boolean): ByteArray {
        val withDts = dts != pts
        val hdrDataLen = if (withDts) 10 else 5
        val pes = ByteArray(9 + hdrDataLen + payload.size)
        pes[0] = 0; pes[1] = 0; pes[2] = 1
        pes[3] = streamId.toByte()
        val pesLen = 3 + hdrDataLen + payload.size
        // 0 = longueur non bornée, autorisé uniquement pour la vidéo en TS
        val field = if (boundedLength && pesLen <= 0xFFFF) pesLen else 0
        pes[4] = (field shr 8).toByte()
        pes[5] = field.toByte()
        pes[6] = 0x80.toByte()                           // '10', pas de brouillage
        pes[7] = (if (withDts) 0xC0 else 0x80).toByte()
        pes[8] = hdrDataLen.toByte()
        putTimestamp(pes, 9, if (withDts) 0x3 else 0x2, pts)
        if (withDts) putTimestamp(pes, 14, 0x1, dts)
        System.arraycopy(payload, 0, pes, 9 + hdrDataLen, payload.size)
        return pes
    }

    private fun putTimestamp(b: ByteArray, at: Int, prefix: Int, ts: Long) {
        val v = ts and PTS_MASK
        b[at] = ((prefix shl 4) or (((v shr 30) and 0x7).toInt() shl 1) or 1).toByte()
        b[at + 1] = (v shr 22).toByte()
        b[at + 2] = ((((v shr 15) and 0x7F).toInt() shl 1) or 1).toByte()
        b[at + 3] = (v shr 7).toByte()
        b[at + 4] = (((v and 0x7F).toInt() shl 1) or 1).toByte()
    }

    private fun writePes(pid: Int, pes: ByteArray, pcr: Long?, randomAccess: Boolean) {
        var off = 0
        var first = true
        while (off < pes.size) {
            val remaining = pes.size - off
            val pcrHere = if (first) pcr else null
            // Taille minimale du champ d'adaptation : longueur + drapeaux + PCR (6)
            val minAf = when {
                pcrHere != null -> 8
                first && randomAccess && pid == VIDEO_PID -> 2
                else -> 0
            }
            val n = minOf(184 - minAf, remaining)
            val afTotal = 184 - n                        // octets du champ d'adaptation, longueur incluse
            pkt.fill(0xFF.toByte())
            header(pid, pusi = first, adaptation = afTotal > 0)
            var p = 4
            if (afTotal > 0) {
                pkt[p++] = (afTotal - 1).toByte()        // adaptation_field_length
                if (afTotal >= 2) {
                    var flags = 0
                    if (first && randomAccess) flags = flags or 0x40
                    if (pcrHere != null) flags = flags or 0x10
                    pkt[p++] = flags.toByte()
                    if (pcrHere != null) p = putPcr(p, pcrHere)
                    // le reste du champ d'adaptation est du bourrage 0xFF (déjà rempli)
                }
                p = 4 + afTotal
            }
            System.arraycopy(pes, off, pkt, p, n)
            off += n
            first = false
            emit()
        }
    }

    private fun putPcr(at: Int, pcr27: Long): Int {
        val base = (pcr27 / 300) and PTS_MASK
        val ext = (pcr27 % 300).toInt()
        pkt[at] = (base shr 25).toByte()
        pkt[at + 1] = (base shr 17).toByte()
        pkt[at + 2] = (base shr 9).toByte()
        pkt[at + 3] = (base shr 1).toByte()
        pkt[at + 4] = (((base and 1).toInt() shl 7) or 0x7E or (ext shr 8)).toByte()
        pkt[at + 5] = ext.toByte()
        return at + 6
    }

    // ---------------------------------------------------------------- paquets

    private fun header(pid: Int, pusi: Boolean, adaptation: Boolean) {
        pkt[0] = 0x47
        pkt[1] = ((if (pusi) 0x40 else 0) or (pid shr 8)).toByte()
        pkt[2] = pid.toByte()
        val afc = if (adaptation) 0x30 else 0x10         // 11 = AF + charge utile, 01 = charge utile
        pkt[3] = (afc or cc[pid]).toByte()
        cc[pid] = (cc[pid] + 1) and 0x0F
    }

    private fun emit() {
        sink.onPacket(pkt)
        packetsWritten++
    }

    /** Signale une fin d'unité logique (image) : le sink peut envoyer un message partiel. */
    @Synchronized
    fun flush() = sink.flush()
}

/** Reçoit les paquets TS de 188 octets. Le tableau est réutilisé : copier si besoin. */
interface TsSink {
    fun onPacket(packet188: ByteArray)
    fun flush() {}
}
