package zu.tsmux

import org.junit.Assume.assumeTrue
import org.junit.Test
import java.io.File
import java.util.concurrent.TimeUnit
import kotlin.test.assertEquals
import kotlin.test.assertTrue

class TsMuxerTest {

    private val dir = File(System.getProperty("zu.testdir") ?: "build/tsmux-test").apply { mkdirs() }

    @Test
    fun crc32MpegKnownValue() {
        // Vecteur de contrôle CRC-32/MPEG-2 : "123456789" -> 0x0376E6E7
        val v = Crc32Mpeg.compute("123456789".toByteArray(), 0, 9)
        assertEquals(0x0376E6E7, v)
    }

    @Test
    fun packetsAreWellFormedAndContinuityIsKept() {
        val packets = ArrayList<ByteArray>()
        val mux = TsMuxer(object : TsSink { override fun onPacket(packet188: ByteArray) { packets += packet188.copyOf() } })
        val frame = AnnexB.AUD + byteArrayOf(0, 0, 0, 1, 0x65) + ByteArray(5000) { (it % 251).toByte() }
        repeat(10) { mux.writeVideo(frame, 3000L * it, keyFrame = it == 0) }
        repeat(10) { mux.writeAudio(Adts.wrap(ByteArray(300), 48000, 1), 1920L * it) }

        val lastCc = HashMap<Int, Int>()
        for (p in packets) {
            assertEquals(188, p.size)
            assertEquals(0x47, p[0].toInt() and 0xFF)
            val pid = ((p[1].toInt() and 0x1F) shl 8) or (p[2].toInt() and 0xFF)
            val cc = p[3].toInt() and 0x0F
            lastCc[pid]?.let { assertEquals((it + 1) and 0x0F, cc, "continuité rompue sur PID $pid") }
            lastCc[pid] = cc
        }
        assertTrue(TsMuxer.VIDEO_PID in lastCc && TsMuxer.AUDIO_PID in lastCc)
    }

    @Test
    fun chunkerGroupsBySevenAndFlushesPartial() {
        val msgs = ArrayList<Int>()
        val ch = TsChunker { msgs += it.size }
        repeat(9) { ch.onPacket(ByteArray(188)) }
        ch.flush()
        assertEquals(listOf(1316, 376), msgs)
    }

    /**
     * Test de bout en bout : ffmpeg génère un H.264 Annex B (sans B-frames, comme
     * MediaCodec configuré par le spike) et un AAC ADTS ; on retire les AUD pour
     * simuler la sortie MediaCodec, on multiplexe, puis ffprobe doit relire le
     * fichier sans erreur avec le bon nombre d'images et de trames audio.
     */
    @Test
    fun ffprobeAcceptsMuxedStream() {
        assumeTrue("ffmpeg/ffprobe absents : test ignoré", which("ffmpeg") && which("ffprobe"))
        val h264 = File(dir, "src.h264")
        val aac = File(dir, "src.aac")
        run("ffmpeg", "-y", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=640x360:rate=30", "-t", "4",
            "-c:v", "libx264", "-bf", "0", "-g", "30", "-x264-params", "aud=1", "-f", "h264", h264.path)
        run("ffmpeg", "-y", "-v", "error", "-f", "lavfi", "-i", "sine=frequency=1000:sample_rate=48000", "-t", "4",
            "-ac", "1", "-c:a", "aac", "-b:a", "128k", "-f", "adts", aac.path)

        val frames = splitOnAud(h264.readBytes()).map { stripAud(it) }
        val adts = splitAdts(aac.readBytes())
        assertEquals(120, frames.size)

        val out = File(dir, "muxed.ts")
        out.outputStream().use { os ->
            val mux = TsMuxer(TsChunker { os.write(it) })
            // Entrelacement réaliste par horodatage (vidéo 3000 ticks, audio 1920 ticks)
            var vi = 0; var ai = 0
            while (vi < frames.size || ai < adts.size) {
                val vPts = 3000L * vi + 9000
                val aPts = 1920L * ai + 9000
                if (vi < frames.size && (ai >= adts.size || vPts <= aPts)) {
                    val f = frames[vi]
                    mux.writeVideo(f, vPts, keyFrame = AnnexB.nalTypes(f).contains(5)); mux.flush(); vi++
                } else {
                    mux.writeAudio(adts[ai], aPts); ai++
                }
            }
            mux.flush()
        }
        assertEquals(0L, out.length() % 188)

        val errors = run("ffprobe", "-v", "error", out.path)
        assertEquals("", errors.trim(), "ffprobe signale des erreurs")
        val v = run("ffprobe", "-v", "error", "-select_streams", "v:0", "-count_frames",
            "-show_entries", "stream=codec_name,width,height,nb_read_frames", "-of", "csv=p=0", out.path).lines().first { it.isNotBlank() }.trim()
        assertEquals("h264,640,360,120", v)
        val a = run("ffprobe", "-v", "error", "-select_streams", "a:0", "-count_frames",
            "-show_entries", "stream=codec_name,sample_rate,nb_read_frames", "-of", "csv=p=0", out.path).lines().first { it.isNotBlank() }.trim()
        val parts = a.split(",")
        assertEquals("aac", parts[0]); assertEquals("48000", parts[1])
        assertEquals(adts.size.toString(), parts[2])
        // Décodage complet sans erreur
        val dec = run("ffmpeg", "-v", "error", "-i", out.path, "-f", "null", "-")
        assertEquals("", dec.trim(), "le décodage complet signale des erreurs")
        println("muxed.ts OK : vidéo [$v], audio [$a], ${out.length()} octets")
    }

    // ---------------------------------------------------------------- outils

    private fun splitOnAud(b: ByteArray): List<ByteArray> {
        val starts = AnnexB.nalStarts(b)
        val audStarts = starts.filter { (b[it].toInt() and 0x1F) == 9 }.map { s -> if (s >= 4 && b[s - 4].toInt() == 0) s - 4 else s - 3 }
        return audStarts.mapIndexed { i, s -> b.copyOfRange(s, if (i + 1 < audStarts.size) audStarts[i + 1] else b.size) }
    }

    private fun stripAud(au: ByteArray): ByteArray {
        val starts = AnnexB.nalStarts(au)
        if (starts.size < 2) return au
        val second = starts[1].let { s -> if (au[s - 4].toInt() == 0) s - 4 else s - 3 }
        return au.copyOfRange(second, au.size)
    }

    private fun splitAdts(b: ByteArray): List<ByteArray> {
        val out = ArrayList<ByteArray>()
        var i = 0
        while (i + 7 <= b.size) {
            require((b[i].toInt() and 0xFF) == 0xFF) { "synchro ADTS perdue à $i" }
            val len = ((b[i + 3].toInt() and 3) shl 11) or ((b[i + 4].toInt() and 0xFF) shl 3) or ((b[i + 5].toInt() and 0xFF) shr 5)
            out += b.copyOfRange(i, i + len); i += len
        }
        return out
    }

    private fun which(cmd: String) = runCatching { ProcessBuilder("which", cmd).start().waitFor() == 0 }.getOrDefault(false)

    private fun run(vararg cmd: String): String {
        val p = ProcessBuilder(*cmd).redirectErrorStream(true).start()
        val text = p.inputStream.bufferedReader().readText()
        check(p.waitFor(60, TimeUnit.SECONDS)) { "délai dépassé : ${cmd.joinToString(" ")}" }
        check(p.exitValue() == 0) { "échec (${p.exitValue()}) : ${cmd.joinToString(" ")}\n$text" }
        return text
    }
}
