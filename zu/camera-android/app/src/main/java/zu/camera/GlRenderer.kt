package zu.camera

import android.graphics.SurfaceTexture
import android.opengl.EGL14
import android.opengl.EGLConfig
import android.opengl.EGLContext
import android.opengl.EGLDisplay
import android.opengl.EGLExt
import android.opengl.EGLSurface
import android.opengl.GLES11Ext
import android.opengl.GLES20
import android.opengl.Matrix
import android.os.Handler
import android.os.HandlerThread
import android.os.SystemClock
import android.util.Log
import android.view.Surface
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.CountDownLatch

/**
 * Fil GL unique : texture OES de la caméra -> N surfaces (2 encodeurs + prévisualisation).
 * L'image reste dans le GPU de bout en bout (invariant I-7).
 *
 * Chaque image est présentée aux encodeurs avec l'horodatage de capture
 * (eglPresentationTimeANDROID), qui devient le PTS du flux.
 */
class GlRenderer(
    private val cameraBufferWidth: Int,
    private val cameraBufferHeight: Int,
    /** true si les horodatages caméra sont sur la base BOOTTIME (SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME). */
    private val cameraTimestampsAreBoottime: Boolean,
) {
    companion object { private const val TAG = "ZuGl" }

    private class Target(val surface: Surface, val width: Int, val height: Int, val timed: Boolean) {
        var egl: EGLSurface = EGL14.EGL_NO_SURFACE
    }

    private val thread = HandlerThread("zu-gl").apply { start(); priority = Thread.MAX_PRIORITY }
    private val handler = Handler(thread.looper)

    private var display: EGLDisplay = EGL14.EGL_NO_DISPLAY
    private var context: EGLContext = EGL14.EGL_NO_CONTEXT
    private var config: EGLConfig? = null
    private var pbuffer: EGLSurface = EGL14.EGL_NO_SURFACE
    private var program = 0
    private var texId = 0
    private var aPos = 0; private var aTex = 0; private var uTexM = 0; private var uRot = 0
    private lateinit var surfaceTexture: SurfaceTexture
    private val texMatrix = FloatArray(16)
    private val rotMatrix = FloatArray(16)

    private val encoderTargets = ArrayList<Target>()
    private var preview: Target? = null

    /** Rotation supplémentaire appliquée à l'image (0/90/180/270), modifiable en direct. */
    @Volatile var extraRotationDeg = 0
    /** Compensation de l'orientation de l'écran (0/90/180/270), calculée par l'appli. */
    @Volatile var autoRotationDeg = 0

    @Volatile var framesRendered = 0L
        private set
    /** Écart moyen (ms) entre l'horodatage capteur et l'arrivée de l'image dans le fil GL. */
    @Volatile var avgCaptureToGlMs = 0.0
        private set

    private val quad: ByteBuffer = ByteBuffer.allocateDirect(16 * 4).order(ByteOrder.nativeOrder()).apply {
        asFloatBuffer().put(floatArrayOf(
            -1f, -1f, 0f, 0f,
             1f, -1f, 1f, 0f,
            -1f,  1f, 0f, 1f,
             1f,  1f, 1f, 1f,
        ))
    }

    /** Crée le contexte EGL et la SurfaceTexture ; renvoie la Surface à donner à Camera2. */
    fun start(encoderSurfaces: List<Triple<Surface, Int, Int>>): Surface {
        var result: Surface? = null
        runSync {
            initEgl()
            encoderSurfaces.forEach { (s, w, h) -> encoderTargets += Target(s, w, h, timed = true).also { it.egl = windowSurface(s) } }
            makeCurrent(pbuffer)
            initGl()
            surfaceTexture = SurfaceTexture(texId).apply {
                setDefaultBufferSize(cameraBufferWidth, cameraBufferHeight)
                setOnFrameAvailableListener({ onFrame() }, handler)
            }
            result = Surface(surfaceTexture)
        }
        return result!!
    }

    fun setPreview(surface: Surface?, width: Int, height: Int) = handler.post {
        preview?.let { if (it.egl != EGL14.EGL_NO_SURFACE) EGL14.eglDestroySurface(display, it.egl) }
        preview = surface?.let { s -> Target(s, width, height, timed = false).also { t -> t.egl = runCatching { windowSurface(s) }.getOrDefault(EGL14.EGL_NO_SURFACE) } }
    }

    fun stop() {
        runSync {
            runCatching { surfaceTexture.release() }
            (encoderTargets + listOfNotNull(preview)).forEach { if (it.egl != EGL14.EGL_NO_SURFACE) EGL14.eglDestroySurface(display, it.egl) }
            encoderTargets.clear(); preview = null
            EGL14.eglMakeCurrent(display, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT)
            EGL14.eglDestroySurface(display, pbuffer)
            EGL14.eglDestroyContext(display, context)
            EGL14.eglTerminate(display)
        }
        thread.quitSafely()
    }

    // ---------------------------------------------------------------- rendu

    private fun onFrame() {
        makeCurrent(pbuffer)
        surfaceTexture.updateTexImage()
        surfaceTexture.getTransformMatrix(texMatrix)
        val nowNs = SystemClock.elapsedRealtimeNanos()
        // Si les horodatages caméra ne sont pas en BOOTTIME, on les remplace par l'heure d'arrivée (moins précis).
        val ptsNs = if (cameraTimestampsAreBoottime) surfaceTexture.timestamp else nowNs
        if (cameraTimestampsAreBoottime) {
            val d = (nowNs - ptsNs) / 1e6
            avgCaptureToGlMs = if (framesRendered == 0L) d else avgCaptureToGlMs * 0.95 + d * 0.05
        }

        Matrix.setIdentityM(rotMatrix, 0)
        val rot = (autoRotationDeg + extraRotationDeg) % 360
        if (rot != 0) {
            Matrix.translateM(rotMatrix, 0, 0.5f, 0.5f, 0f)
            Matrix.rotateM(rotMatrix, 0, rot.toFloat(), 0f, 0f, 1f)
            Matrix.translateM(rotMatrix, 0, -0.5f, -0.5f, 0f)
        }

        for (t in encoderTargets) draw(t, ptsNs)
        preview?.let { if (it.egl != EGL14.EGL_NO_SURFACE) draw(it, ptsNs) }
        framesRendered++
    }

    private fun draw(t: Target, ptsNs: Long) {
        makeCurrent(t.egl)
        GLES20.glViewport(0, 0, t.width, t.height)
        GLES20.glClearColor(0f, 0f, 0f, 1f)
        GLES20.glClear(GLES20.GL_COLOR_BUFFER_BIT)
        GLES20.glUseProgram(program)
        GLES20.glActiveTexture(GLES20.GL_TEXTURE0)
        GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, texId)
        GLES20.glUniformMatrix4fv(uTexM, 1, false, texMatrix, 0)
        GLES20.glUniformMatrix4fv(uRot, 1, false, rotMatrix, 0)
        quad.position(0)
        GLES20.glVertexAttribPointer(aPos, 2, GLES20.GL_FLOAT, false, 16, quad)
        GLES20.glEnableVertexAttribArray(aPos)
        // ByteBuffer : la position est en OCTETS. Les coordonnées de texture commencent après 2 floats = 8 octets.
        // (Avec position(2), toute l'image prenait la couleur d'un seul pixel de la caméra.)
        quad.position(2 * 4)
        GLES20.glVertexAttribPointer(aTex, 2, GLES20.GL_FLOAT, false, 16, quad)
        GLES20.glEnableVertexAttribArray(aTex)
        GLES20.glDrawArrays(GLES20.GL_TRIANGLE_STRIP, 0, 4)
        if (t.timed) EGLExt.eglPresentationTimeANDROID(display, t.egl, ptsNs)
        if (!EGL14.eglSwapBuffers(display, t.egl)) Log.w(TAG, "eglSwapBuffers: 0x${Integer.toHexString(EGL14.eglGetError())}")
    }

    // ---------------------------------------------------------------- EGL / GL

    private fun initEgl() {
        display = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY)
        val ver = IntArray(2)
        check(EGL14.eglInitialize(display, ver, 0, ver, 1)) { "eglInitialize" }
        val attribs = intArrayOf(
            EGL14.EGL_RED_SIZE, 8, EGL14.EGL_GREEN_SIZE, 8, EGL14.EGL_BLUE_SIZE, 8, EGL14.EGL_ALPHA_SIZE, 8,
            EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT,
            EGL14.EGL_SURFACE_TYPE, EGL14.EGL_WINDOW_BIT or EGL14.EGL_PBUFFER_BIT,
            EGLExt.EGL_RECORDABLE_ANDROID, 1,
            EGL14.EGL_NONE,
        )
        val configs = arrayOfNulls<EGLConfig>(1); val n = IntArray(1)
        check(EGL14.eglChooseConfig(display, attribs, 0, configs, 0, 1, n, 0) && n[0] > 0) { "eglChooseConfig" }
        config = configs[0]
        context = EGL14.eglCreateContext(display, config, EGL14.EGL_NO_CONTEXT,
            intArrayOf(EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE), 0)
        check(context != EGL14.EGL_NO_CONTEXT) { "eglCreateContext" }
        pbuffer = EGL14.eglCreatePbufferSurface(display, config, intArrayOf(EGL14.EGL_WIDTH, 1, EGL14.EGL_HEIGHT, 1, EGL14.EGL_NONE), 0)
    }

    private fun windowSurface(s: Surface): EGLSurface {
        val e = EGL14.eglCreateWindowSurface(display, config, s, intArrayOf(EGL14.EGL_NONE), 0)
        check(e != EGL14.EGL_NO_SURFACE) { "eglCreateWindowSurface: 0x${Integer.toHexString(EGL14.eglGetError())}" }
        return e
    }

    private fun makeCurrent(s: EGLSurface) {
        if (!EGL14.eglMakeCurrent(display, s, s, context)) Log.w(TAG, "eglMakeCurrent: 0x${Integer.toHexString(EGL14.eglGetError())}")
    }

    private fun initGl() {
        val vs = """
            attribute vec4 aPos;
            attribute vec4 aTex;
            uniform mat4 uTexM;
            uniform mat4 uRot;
            varying vec2 vTex;
            void main() { gl_Position = aPos; vTex = (uTexM * (uRot * aTex)).xy; }
        """.trimIndent()
        val fs = """
            #extension GL_OES_EGL_image_external : require
            precision mediump float;
            varying vec2 vTex;
            uniform samplerExternalOES uTex;
            void main() { gl_FragColor = texture2D(uTex, vTex); }
        """.trimIndent()
        program = GLES20.glCreateProgram()
        GLES20.glAttachShader(program, shader(GLES20.GL_VERTEX_SHADER, vs))
        GLES20.glAttachShader(program, shader(GLES20.GL_FRAGMENT_SHADER, fs))
        GLES20.glLinkProgram(program)
        val ok = IntArray(1); GLES20.glGetProgramiv(program, GLES20.GL_LINK_STATUS, ok, 0)
        check(ok[0] != 0) { "link: ${GLES20.glGetProgramInfoLog(program)}" }
        aPos = GLES20.glGetAttribLocation(program, "aPos")
        aTex = GLES20.glGetAttribLocation(program, "aTex")
        uTexM = GLES20.glGetUniformLocation(program, "uTexM")
        uRot = GLES20.glGetUniformLocation(program, "uRot")
        val t = IntArray(1); GLES20.glGenTextures(1, t, 0); texId = t[0]
        GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, texId)
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_MIN_FILTER, GLES20.GL_LINEAR)
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_MAG_FILTER, GLES20.GL_LINEAR)
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_WRAP_S, GLES20.GL_CLAMP_TO_EDGE)
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_WRAP_T, GLES20.GL_CLAMP_TO_EDGE)
    }

    private fun shader(type: Int, src: String): Int {
        val s = GLES20.glCreateShader(type)
        GLES20.glShaderSource(s, src); GLES20.glCompileShader(s)
        val ok = IntArray(1); GLES20.glGetShaderiv(s, GLES20.GL_COMPILE_STATUS, ok, 0)
        check(ok[0] != 0) { "shader: ${GLES20.glGetShaderInfoLog(s)}" }
        return s
    }

    private fun runSync(block: () -> Unit) {
        val latch = CountDownLatch(1)
        var err: Throwable? = null
        handler.post { try { block() } catch (t: Throwable) { err = t } finally { latch.countDown() } }
        latch.await()
        err?.let { throw it }
    }
}
