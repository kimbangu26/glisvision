package zu.spike.s1

import android.Manifest
import android.app.Activity
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.ServiceConnection
import android.content.pm.PackageManager
import android.os.Bundle
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.WindowManager
import android.widget.ArrayAdapter
import android.widget.Button
import android.widget.CheckBox
import android.widget.EditText
import android.widget.Spinner
import android.widget.TextView
import android.widget.AdapterView
import android.view.View

class MainActivity : Activity() {
    private lateinit var host: EditText
    private lateinit var mainPort: EditText
    private lateinit var proxyPort: EditText
    private lateinit var latency: EditText
    private lateinit var bitrate: EditText
    private lateinit var resolution: Spinner
    private lateinit var rotation: Spinner
    private lateinit var proxy: CheckBox
    private lateinit var startStop: Button
    private lateinit var stats: TextView
    private lateinit var preview: SurfaceView

    private var service: CaptureService? = null
    private var previewSurface: SurfaceHolder? = null
    private val ui = Handler(Looper.getMainLooper())
    private val prefs by lazy { getSharedPreferences("zu-s1", Context.MODE_PRIVATE) }

    private val conn = object : ServiceConnection {
        override fun onServiceConnected(name: ComponentName?, binder: IBinder?) {
            service = (binder as CaptureService.LocalBinder).service
            attachPreview()
            refreshButton()
        }
        override fun onServiceDisconnected(name: ComponentName?) { service = null; refreshButton() }
    }

    private val tick = object : Runnable {
        override fun run() {
            val s = service
            stats.text = when {
                s?.pipeline != null -> s.pipeline!!.stats()
                s?.startError != null -> "Erreur au démarrage : ${s.startError}"
                else -> "Arrêté. Sur le PC : voir README (ffplay en mode listener)."
            }
            ui.postDelayed(this, 1000)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        setContentView(R.layout.activity_main)
        host = findViewById(R.id.host); mainPort = findViewById(R.id.mainPort); proxyPort = findViewById(R.id.proxyPort)
        latency = findViewById(R.id.latency); bitrate = findViewById(R.id.bitrate)
        resolution = findViewById(R.id.resolution); rotation = findViewById(R.id.rotation)
        proxy = findViewById(R.id.proxy); startStop = findViewById(R.id.startStop)
        stats = findViewById(R.id.stats); preview = findViewById(R.id.preview)

        resolution.adapter = ArrayAdapter(this, android.R.layout.simple_spinner_dropdown_item, listOf("1080p30", "720p30"))
        rotation.adapter = ArrayAdapter(this, android.R.layout.simple_spinner_dropdown_item, listOf("0°", "90°", "180°", "270°"))

        host.setText(prefs.getString("host", "192.168.1.10"))
        mainPort.setText(prefs.getInt("mainPort", 7401).toString())
        proxyPort.setText(prefs.getInt("proxyPort", 7403).toString())
        latency.setText(prefs.getInt("latency", 120).toString())
        bitrate.setText(prefs.getInt("bitrateKbps", 10_000).toString())
        resolution.setSelection(prefs.getInt("res", 0))
        rotation.setSelection(prefs.getInt("rot", 0))
        proxy.isChecked = prefs.getBoolean("proxy", true)

        rotation.onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
            override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                prefs.edit().putInt("rot", pos).apply()
                service?.pipeline?.setRotation(pos * 90)
            }
            override fun onNothingSelected(p: AdapterView<*>?) = Unit
        }

        preview.holder.addCallback(object : SurfaceHolder.Callback {
            override fun surfaceCreated(h: SurfaceHolder) = Unit
            override fun surfaceChanged(h: SurfaceHolder, format: Int, w: Int, hh: Int) { previewSurface = h; attachPreview() }
            override fun surfaceDestroyed(h: SurfaceHolder) { previewSurface = null; service?.pipeline?.setPreview(null, 0, 0) }
        })

        startStop.setOnClickListener { if (service?.pipeline != null) stopCapture() else startCapture() }
        val perms = mutableListOf(Manifest.permission.CAMERA, Manifest.permission.RECORD_AUDIO)
        if (android.os.Build.VERSION.SDK_INT >= 33) perms += Manifest.permission.POST_NOTIFICATIONS
        requestPermissions(perms.toTypedArray(), 1)
    }

    override fun onStart() {
        super.onStart()
        bindService(Intent(this, CaptureService::class.java), conn, 0)
        ui.post(tick)
    }

    override fun onStop() {
        ui.removeCallbacks(tick)
        service?.pipeline?.setPreview(null, 0, 0)
        runCatching { unbindService(conn) }
        service = null
        super.onStop()
    }

    private fun startCapture() {
        val missing = listOf(Manifest.permission.CAMERA, Manifest.permission.RECORD_AUDIO)
            .filter { checkSelfPermission(it) != PackageManager.PERMISSION_GRANTED }
        if (missing.isNotEmpty()) { requestPermissions(missing.toTypedArray(), 1); return }
        val h = if (resolution.selectedItemPosition == 1) 720 else 1080
        val kbps = bitrate.text.toString().toIntOrNull() ?: 10_000
        prefs.edit()
            .putString("host", host.text.toString().trim())
            .putInt("mainPort", mainPort.text.toString().toIntOrNull() ?: 7401)
            .putInt("proxyPort", proxyPort.text.toString().toIntOrNull() ?: 7403)
            .putInt("latency", latency.text.toString().toIntOrNull() ?: 120)
            .putInt("bitrateKbps", kbps)
            .putInt("res", resolution.selectedItemPosition)
            .putBoolean("proxy", proxy.isChecked)
            .apply()
        val i = Intent(this, CaptureService::class.java)
            .putExtra(CaptureService.EXTRA_HOST, host.text.toString().trim())
            .putExtra(CaptureService.EXTRA_MAIN_PORT, prefs.getInt("mainPort", 7401))
            .putExtra(CaptureService.EXTRA_PROXY_PORT, prefs.getInt("proxyPort", 7403))
            .putExtra(CaptureService.EXTRA_LATENCY, prefs.getInt("latency", 120))
            .putExtra(CaptureService.EXTRA_HEIGHT, h)
            .putExtra(CaptureService.EXTRA_BITRATE, kbps * 1000)
            .putExtra(CaptureService.EXTRA_PROXY, proxy.isChecked)
        startForegroundService(i)
        bindService(Intent(this, CaptureService::class.java), conn, 0)
        ui.postDelayed({ attachPreview(); service?.pipeline?.setRotation(rotation.selectedItemPosition * 90); refreshButton() }, 500)
    }

    private fun stopCapture() {
        service?.pipeline?.setPreview(null, 0, 0)
        stopService(Intent(this, CaptureService::class.java))
        ui.postDelayed({ refreshButton() }, 300)
    }

    private fun attachPreview() {
        val h = previewSurface ?: return
        val p = service?.pipeline ?: return
        p.setPreview(h.surface, h.surfaceFrame.width(), h.surfaceFrame.height())
    }

    private fun refreshButton() {
        startStop.text = if (service?.pipeline != null) "ARRÊTER" else "DÉMARRER"
    }
}
