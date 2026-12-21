package zu.camera

import android.Manifest
import android.app.Activity
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.ServiceConnection
import android.content.pm.PackageManager
import android.graphics.Color
import android.os.BatteryManager
import android.os.Bundle
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.view.inputmethod.InputMethodManager
import android.widget.AdapterView
import android.widget.ArrayAdapter
import android.widget.Button
import android.widget.CheckBox
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.Spinner
import android.widget.TextView

/**
 * Zu Camera — écran « Mode Caméra » (docs/zu/02-interfaces.md §10.3).
 *
 * - Image plein cadre ; bandeau : nom de la caméra, ● ANTENNE, débit, RTT, batterie.
 * - Bordure rouge de 12 dp quand la régie met cette caméra à l'antenne (tally renvoyé par SRT).
 * - Réglages : régies trouvées sur le réseau (annonce UDP), ou adresse saisie ; tout est mémorisé.
 * - La reconnexion à la régie est automatique (SrtLink) tant que la caméra est démarrée.
 */
class MainActivity : Activity() {
    private lateinit var preview: SurfaceView
    private lateinit var tally: View
    private lateinit var camName: TextView
    private lateinit var onAir: TextView
    private lateinit var state: TextView
    private lateinit var battery: TextView
    private lateinit var stats: TextView
    private lateinit var startStop: Button
    private lateinit var settingsBtn: Button
    private lateinit var settings: View
    private lateinit var regiesBox: LinearLayout
    private lateinit var regiesEmpty: TextView
    private lateinit var host: EditText
    private lateinit var code: EditText
    private lateinit var camera: Spinner
    private lateinit var resolution: Spinner
    private lateinit var rotation: Spinner
    private lateinit var bitrate: EditText
    private lateinit var latency: EditText
    private lateinit var icBar: View
    private lateinit var icTalk: Button
    private lateinit var icListen: Button
    private lateinit var icHeard: TextView
    private var icListenOn = true
    private lateinit var mainPort: EditText
    private lateinit var proxyPort: EditText
    private lateinit var proxy: CheckBox
    private lateinit var showStats: CheckBox

    private var service: CaptureService? = null
    private var previewSurface: SurfaceHolder? = null
    private val ui = Handler(Looper.getMainLooper())
    private val prefs by lazy { getSharedPreferences("zu-camera", Context.MODE_PRIVATE) }
    private val finder by lazy { RegieFinder(this) }
    private var shownRegies = ""
    private var shownPipeline: Pipeline? = null

    /** Clé de cet appareil pour l'appairage : tirée au hasard une fois, puis gardée. */
    private val deviceKey: String by lazy {
        prefs.getString("deviceKey", null) ?: (1..4).joinToString("") { "%02X".format((0..255).random()) }.also {
            prefs.edit().putString("deviceKey", it).apply()
        }
    }
    private val model: String by lazy {
        android.provider.Settings.Global.getString(contentResolver, "device_name") ?: android.os.Build.MODEL
    }

    private val conn = object : ServiceConnection {
        override fun onServiceConnected(name: ComponentName?, binder: IBinder?) {
            service = (binder as CaptureService.LocalBinder).service
            attachPreview()
            refresh()
        }
        override fun onServiceDisconnected(name: ComponentName?) { service = null; refresh() }
    }

    private val fastTick = object : Runnable {   // tally : réaction en moins de 0,1 s
        override fun run() {
            service?.pipeline?.setDisplayRotation((display?.rotation ?: 0) * 90)   // suit le retournement du téléphone
            val p = service?.pipeline
            if (p !== shownPipeline) {   // chaîne relancée (réglages imposés par la régie) : on rebranche l'aperçu
                shownPipeline = p
                attachPreview()
                p?.setRotation(rotation.selectedItemPosition * 90)
            }
            // intercom : visible une fois la caméra reliée et acceptée par la régie
            icBar.visibility = if (p != null && p.connected && !p.waiting()) View.VISIBLE else View.GONE
            if (p != null) {
                p.intercom.listen = icListenOn
                icListen.text = if (icListenOn) "🎧 Écoute" else "🔇 Écoute coupée"
                val talking = p.talking
                icTalk.text = if (talking) "● VOUS PARLEZ" else "🎙 PARLER"
                if (talking) icTalk.setBackgroundColor(Color.parseColor("#1F9D4A")) else icTalk.setBackgroundResource(R.drawable.btn_panel)
                val heard = p.intercom.hearing()
                icHeard.visibility = if (heard) View.VISIBLE else View.GONE
                if (heard) icHeard.text = "🔊 ${p.intercom.lastHeardName.ifEmpty { "Régie" }} parle"
            } else icHeard.visibility = View.GONE
            val on = p?.tallyOnAir() == true
            val pv = !on && p?.tallyPreview() == true
            tally.visibility = if (on || pv) View.VISIBLE else View.GONE
            onAir.visibility = tally.visibility
            if (on || pv) {
                tally.setBackgroundResource(if (on) R.drawable.tally_border else R.drawable.tally_border_pvw)
                onAir.text = if (on) "● ANTENNE" else "● PRÊT"
                onAir.setBackgroundColor(Color.parseColor(if (on) "#E5252B" else "#1F9D4A"))
            }
            ui.postDelayed(this, 100)
        }
    }

    private val tick = object : Runnable {
        override fun run() {
            refresh()
            ui.postDelayed(this, 1000)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        setContentView(R.layout.activity_main)
        preview = findViewById(R.id.preview); tally = findViewById(R.id.tally)
        camName = findViewById(R.id.camName); onAir = findViewById(R.id.onAir); state = findViewById(R.id.state)
        battery = findViewById(R.id.battery); stats = findViewById(R.id.stats)
        startStop = findViewById(R.id.startStop); settingsBtn = findViewById(R.id.settingsBtn); settings = findViewById(R.id.settings)
        regiesBox = findViewById(R.id.regies); regiesEmpty = findViewById(R.id.regiesEmpty)
        code = findViewById(R.id.code)
        findViewById<Button>(R.id.scanQr).setOnClickListener { scanQr() }
        host = findViewById(R.id.host); camera = findViewById(R.id.camera)
        resolution = findViewById(R.id.resolution); rotation = findViewById(R.id.rotation)
        bitrate = findViewById(R.id.bitrate); latency = findViewById(R.id.latency)
        icBar = findViewById(R.id.icBar); icTalk = findViewById(R.id.icTalk); icListen = findViewById(R.id.icListen); icHeard = findViewById(R.id.icHeard)
        icListenOn = prefs.getBoolean("icListen", true)
        icListen.setOnClickListener {
            icListenOn = !icListenOn
            prefs.edit().putBoolean("icListen", icListenOn).apply()
        }
        @Suppress("ClickableViewAccessibility")
        icTalk.setOnTouchListener { v, e ->
            when (e.actionMasked) {
                android.view.MotionEvent.ACTION_DOWN -> { service?.pipeline?.talk(true); v.isPressed = true }
                android.view.MotionEvent.ACTION_UP, android.view.MotionEvent.ACTION_CANCEL -> { service?.pipeline?.talk(false); v.isPressed = false }
            }
            true
        }
        mainPort = findViewById(R.id.mainPort); proxyPort = findViewById(R.id.proxyPort)
        proxy = findViewById(R.id.proxy); showStats = findViewById(R.id.showStats)
        findViewById<TextView>(R.id.version).text = "Zu Camera ${packageManager.getPackageInfo(packageName, 0).versionName}"

        camera.adapter = lightAdapter((1..9).map { "CAM $it" })
        resolution.adapter = lightAdapter(listOf("1080p 30 i/s", "720p 30 i/s"))
        rotation.adapter = lightAdapter(listOf("0°", "90°", "180°", "270°"))

        host.setText(prefs.getString("host", ""))
        camera.setSelection(prefs.getInt("cam", 0))
        resolution.setSelection(prefs.getInt("res", 0))
        rotation.setSelection(prefs.getInt("rotFix", 0))
        bitrate.setText(prefs.getInt("bitrateKbps", 8_000).toString())
        latency.setText(prefs.getInt("latency", 120).toString())
        mainPort.setText(prefs.getInt("mainPort", 7401).toString())
        proxyPort.setText(prefs.getInt("proxyPort", 7403).toString())
        proxy.isChecked = prefs.getBoolean("proxy", true)
        showStats.isChecked = prefs.getBoolean("stats", false)
        camName.text = camera.selectedItem.toString()

        rotation.onItemSelectedListener = onPick { pos ->
            prefs.edit().putInt("rotFix", pos).apply()
            service?.pipeline?.setRotation(pos * 90)
        }
        camera.onItemSelectedListener = onPick { pos ->
            prefs.edit().putInt("cam", pos).apply()
            camName.text = camera.selectedItem.toString()
        }
        showStats.setOnCheckedChangeListener { _, on -> prefs.edit().putBoolean("stats", on).apply(); refresh() }

        preview.holder.addCallback(object : SurfaceHolder.Callback {
            override fun surfaceCreated(h: SurfaceHolder) = Unit
            override fun surfaceChanged(h: SurfaceHolder, format: Int, w: Int, hh: Int) { previewSurface = h; attachPreview() }
            override fun surfaceDestroyed(h: SurfaceHolder) { previewSurface = null; service?.pipeline?.setPreview(null, 0, 0) }
        })

        startStop.setOnClickListener { if (service?.pipeline != null) stopCapture() else startCapture() }
        settingsBtn.setOnClickListener { showSettings(settings.visibility != View.VISIBLE) }

        val perms = mutableListOf(Manifest.permission.CAMERA, Manifest.permission.RECORD_AUDIO)
        if (android.os.Build.VERSION.SDK_INT >= 33) perms += Manifest.permission.POST_NOTIFICATIONS
        requestPermissions(perms.toTypedArray(), 1)
        if (host.text.isBlank()) showSettings(true)   // premier lancement : choisir la régie
    }

    override fun onStart() {
        super.onStart()
        hideSystemBars()
        bindService(Intent(this, CaptureService::class.java), conn, 0)
        finder.start()
        ui.post(tick)
        ui.post(fastTick)
    }

    override fun onStop() {
        ui.removeCallbacks(tick)
        ui.removeCallbacks(fastTick)
        finder.stop()
        service?.pipeline?.setPreview(null, 0, 0)
        runCatching { unbindService(conn) }
        service = null
        super.onStop()
    }

    // ---------------------------------------------------------------- démarrage / arrêt

    private fun startCapture() {
        val missing = listOf(Manifest.permission.CAMERA, Manifest.permission.RECORD_AUDIO)
            .filter { checkSelfPermission(it) != PackageManager.PERMISSION_GRANTED }
        if (missing.isNotEmpty()) { requestPermissions(missing.toTypedArray(), 1); return }
        val target = host.text.toString().trim()
        if (target.isEmpty()) {
            showSettings(true)
            state.text = "Choisissez une régie dans les réglages"
            return
        }
        val h = if (resolution.selectedItemPosition == 1) 720 else 1080
        val kbps = bitrate.text.toString().toIntOrNull()?.coerceIn(500, 40_000) ?: 8_000
        prefs.edit()
            .putString("host", target)
            .putInt("mainPort", mainPort.text.toString().toIntOrNull() ?: 7401)
            .putInt("proxyPort", proxyPort.text.toString().toIntOrNull() ?: 7403)
            .putInt("latency", latency.text.toString().toIntOrNull()?.coerceIn(20, 2000) ?: 120)
            .putInt("bitrateKbps", kbps)
            .putInt("res", resolution.selectedItemPosition)
            .putInt("cam", camera.selectedItemPosition)
            .putBoolean("proxy", proxy.isChecked)
            .apply()
        val i = Intent(this, CaptureService::class.java)
            .putExtra(CaptureService.EXTRA_HOST, target)
            .putExtra(CaptureService.EXTRA_MAIN_PORT, prefs.getInt("mainPort", 7401))
            .putExtra(CaptureService.EXTRA_PROXY_PORT, prefs.getInt("proxyPort", 7403))
            .putExtra(CaptureService.EXTRA_LATENCY, prefs.getInt("latency", 120))
            .putExtra(CaptureService.EXTRA_HEIGHT, h)
            .putExtra(CaptureService.EXTRA_BITRATE, kbps * 1000)
            .putExtra(CaptureService.EXTRA_PROXY, proxy.isChecked)
            .putExtra(CaptureService.EXTRA_CAMERA, "cam${camera.selectedItemPosition + 1}")
            .putExtra(CaptureService.EXTRA_KEY, deviceKey)
            .putExtra(CaptureService.EXTRA_MODEL, model)
            .putExtra(CaptureService.EXTRA_CODE, code.text.toString().filter { it.isDigit() })
        showSettings(false)
        startForegroundService(i)
        bindService(Intent(this, CaptureService::class.java), conn, 0)
        ui.postDelayed({ attachPreview(); service?.pipeline?.setRotation(rotation.selectedItemPosition * 90); refresh() }, 500)
    }

    private fun stopCapture() {
        service?.pipeline?.setPreview(null, 0, 0)
        stopService(Intent(this, CaptureService::class.java))
        ui.postDelayed({ refresh() }, 300)
    }

    private fun attachPreview() {
        val h = previewSurface ?: return
        val p = service?.pipeline ?: return
        p.setPreview(h.surface, h.surfaceFrame.width(), h.surfaceFrame.height())
    }

    // ---------------------------------------------------------------- affichage

    private fun refresh() {
        val p = service?.pipeline
        val running = p != null
        startStop.text = if (running) "ARRÊTER" else "DÉMARRER"
        startStop.isActivated = running
        val target = host.text.toString().trim()
        state.text = when {
            p == null && CaptureService.stopReason != null -> "${CaptureService.stopReason} · saisissez le code de la régie ou demandez à la régie d'accepter"
            p == null && service?.startError != null -> "Erreur : ${service?.startError}"
            p == null -> if (target.isEmpty()) "Arrêtée · aucune régie choisie" else "Arrêtée · régie $target"
            !p.connected -> "Connexion à la régie $target…"
            p.waiting() -> "En attente : acceptez cette caméra sur la régie (écran Sources)"
            else -> p.statusLine()
        }
        val named = p?.assignedName.orEmpty()
        camName.text = camera.selectedItem.toString() + if (named.isNotEmpty()) " · $named" else ""
        state.setTextColor(if (p != null && (!p.connected || p.waiting())) Color.parseColor("#F2A33A") else Color.parseColor("#B8BEC8"))
        val bm = getSystemService(BatteryManager::class.java)
        battery.text = "Batterie ${bm.getIntProperty(BatteryManager.BATTERY_PROPERTY_CAPACITY)} %"
        stats.visibility = if (showStats.isChecked && p != null) View.VISIBLE else View.GONE
        if (stats.visibility == View.VISIBLE) stats.text = p!!.stats()
        settingsBtn.isEnabled = true
        updateRegies()
    }

    /** Liste des régies annoncées sur le réseau ; un appui remplit l'adresse et les ports. */
    private fun updateRegies() {
        val list = finder.regies()
        val current = host.text.toString().trim()
        // Une seule régie trouvée et aucune adresse saisie : on la choisit d'office.
        if (current.isEmpty() && list.size == 1) choose(list[0])
        val key = list.joinToString("|") { "${it.name}/${it.ip}/${it.ip == host.text.toString().trim()}" }
        if (key == shownRegies) return
        shownRegies = key
        regiesBox.removeAllViews()
        regiesEmpty.visibility = if (list.isEmpty()) View.VISIBLE else View.GONE
        for (r in list) {
            val b = Button(this).apply {
                text = "●  ${r.name}\n${r.ip} · port ${r.mainPort}"
                isAllCaps = false
                textSize = 14f
                setTextColor(Color.parseColor("#E8EAED"))
                gravity = android.view.Gravity.START or android.view.Gravity.CENTER_VERTICAL
                setBackgroundResource(R.drawable.btn_regie)
                setPadding(24, 12, 24, 12)
                isActivated = r.ip == host.text.toString().trim()
                setOnClickListener { choose(r); shownRegies = ""; updateRegies() }
            }
            regiesBox.addView(b, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply { topMargin = 8 })
        }
    }

    /** QR de l'écran Sources de la régie : « ZU:<adresse>:<port principal>:<port proxy>:<code> ». */
    private fun scanQr() {
        if (service?.pipeline != null) stopCapture()   // le lecteur a besoin de la caméra
        val opts = com.google.mlkit.vision.codescanner.GmsBarcodeScannerOptions.Builder()
            .setBarcodeFormats(com.google.mlkit.vision.barcode.common.Barcode.FORMAT_QR_CODE).build()
        com.google.mlkit.vision.codescanner.GmsBarcodeScanning.getClient(this, opts).startScan()
            .addOnSuccessListener { b ->
                val p = b.rawValue.orEmpty().split(':')
                if (p.size != 5 || p[0] != "ZU") { state.text = "Ce QR n'est pas celui d'une régie Zu"; return@addOnSuccessListener }
                host.setText(p[1]); mainPort.setText(p[2]); proxyPort.setText(p[3]); code.setText(p[4])
                prefs.edit().putString("host", p[1]).putInt("mainPort", p[2].toIntOrNull() ?: 7401)
                    .putInt("proxyPort", p[3].toIntOrNull() ?: 7403).apply()
                ui.postDelayed({ startCapture() }, 600)
            }
            .addOnFailureListener { state.text = "Lecture du QR impossible : ${it.message}" }
    }

    private fun choose(r: RegieFinder.Regie) {
        host.setText(r.ip)
        mainPort.setText(r.mainPort.toString())
        proxyPort.setText(r.proxyPort.toString())
        prefs.edit().putString("host", r.ip).putInt("mainPort", r.mainPort).putInt("proxyPort", r.proxyPort).apply()
        refresh()
    }

    private fun showSettings(show: Boolean) {
        settings.visibility = if (show) View.VISIBLE else View.GONE
        settingsBtn.text = if (show) "✕  Fermer" else "⚙  Réglages"
        if (!show) {
            getSystemService(InputMethodManager::class.java).hideSoftInputFromWindow(settings.windowToken, 0)
            hideSystemBars()
        }
    }

    private fun hideSystemBars() {
        if (android.os.Build.VERSION.SDK_INT >= 30) {
            window.insetsController?.let {
                it.hide(WindowInsets.Type.systemBars())
                it.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            }
        }
    }

    /** Listes déroulantes lisibles sur fond sombre (texte clair, fond de menu sombre). */
    private fun lightAdapter(items: List<String>) = object : ArrayAdapter<String>(this, android.R.layout.simple_spinner_item, items) {
        init { setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item) }
        override fun getView(position: Int, convertView: View?, parent: ViewGroup): View =
            super.getView(position, convertView, parent).also { (it as TextView).apply { setTextColor(Color.parseColor("#E8EAED")); textSize = 16f } }
        override fun getDropDownView(position: Int, convertView: View?, parent: ViewGroup): View =
            super.getDropDownView(position, convertView, parent).also {
                (it as TextView).apply { setTextColor(Color.parseColor("#E8EAED")); setBackgroundColor(Color.parseColor("#1E2128")) }
            }
    }

    private fun onPick(f: (Int) -> Unit) = object : AdapterView.OnItemSelectedListener {
        override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) = f(pos)
        override fun onNothingSelected(p: AdapterView<*>?) = Unit
    }
}
