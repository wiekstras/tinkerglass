package dev.tinkerglass.phone

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.res.Configuration
import android.graphics.Color
import android.net.ConnectivityManager
import android.net.wifi.WifiManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.util.Log
import android.view.Gravity
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.ViewGroup
import android.view.WindowManager
import android.widget.FrameLayout
import dev.tinkerglass.phone.core.Au
import dev.tinkerglass.phone.core.BridgeStatus
import dev.tinkerglass.phone.core.ClockSync
import dev.tinkerglass.phone.core.CodecSupport
import dev.tinkerglass.phone.core.Control
import dev.tinkerglass.phone.core.EncSettings
import dev.tinkerglass.phone.core.Endpoint
import dev.tinkerglass.phone.core.Fmt
import dev.tinkerglass.phone.core.Health
import dev.tinkerglass.phone.core.Info
import dev.tinkerglass.phone.core.LatencyProbe
import dev.tinkerglass.phone.core.Meter
import dev.tinkerglass.phone.core.Phase
import dev.tinkerglass.phone.core.Problem
import dev.tinkerglass.phone.core.Problems
import dev.tinkerglass.phone.core.RecentHosts
import dev.tinkerglass.phone.core.Source
import dev.tinkerglass.phone.core.Stat
import dev.tinkerglass.phone.core.StreamListener
import dev.tinkerglass.phone.core.StreamPlan
import dev.tinkerglass.phone.core.Streamer
import dev.tinkerglass.phone.core.WeakLink
import java.util.concurrent.Executors

class AspectSurfaceView(context: Context) : SurfaceView(context) {
    var ratio = 16f / 9f
        set(v) {
            if (v != field) {
                field = v
                requestLayout()
            }
        }

    override fun onMeasure(wSpec: Int, hSpec: Int) {
        val w = MeasureSpec.getSize(wSpec)
        val h = MeasureSpec.getSize(hSpec)
        var mw = w
        var mh = (w / ratio).toInt()
        if (mh > h) {
            mh = h
            mw = (h * ratio).toInt()
        }
        setMeasuredDimension(mw, mh)
    }
}

class MainActivity : Activity(), StreamListener, SurfaceHolder.Callback {
    private val ui = Handler(Looper.getMainLooper())
    private val meter = Meter()
    private val sync = ClockSync()
    private lateinit var prefs: Prefs
    private lateinit var support: CodecSupport
    private lateinit var surfaceView: AspectSurfaceView
    private lateinit var overlay: StreamOverlay
    private lateinit var connect: ConnectScreen
    private lateinit var sheet: SourceSheet
    private var decoder: VideoDecoder? = null
    private var streamer: Streamer? = null
    private var discoverer: Discoverer? = null
    private var hostProbe: HostProbe? = null
    private lateinit var usbGoggles: UsbGoggles
    private var usbSeen = false
    private val usbPermission = object : android.content.BroadcastReceiver() {
        override fun onReceive(c: Context, i: Intent) {
            if (i.getBooleanExtra(android.hardware.usb.UsbManager.EXTRA_PERMISSION_GRANTED, false)) connectTo(UsbGoggles.HOST, false)
            else connect.setProblem(Problem(Phase.PROBLEM, "USB permission denied", null))
        }
    }
    private var started = false
    private var poller: StatusPoller? = null
    private var probeMode: String? = null
    private var csv: java.io.Writer? = null
    private var probe = LatencyProbe(sync)
    private var source = Source.AUTO
    private var target = ""
    private var live = false
    private var net = PhoneNet(false, null, null, false)
    private var netAt = 0L
    @Volatile private var status: BridgeStatus? = null
    @Volatile private var statusReached = false
    @Volatile private var hevc: Boolean? = null
    /** The retries ran out: the banner offers Reconnect, nothing polls or reconnects until then. */
    private var gaveUp: Problem? = null
    /** The link was weak for a while: lowered once per stream, Stop offered. */
    private var weakNote: String? = null
    private val weak = WeakLink()
    private var controlError: String? = null
    private var sentEnc: EncSettings? = null
    /** POST /control calls, one at a time, off the UI thread. */
    private val control = Executors.newSingleThreadExecutor()

    private val tick = object : Runnable {
        override fun run() {
            val now = System.nanoTime()
            if (now - netAt > 2_000_000_000L) {
                net = PhoneNet.read(this@MainActivity)
                netAt = now
                usbSeen = usbGoggles.device() != null
                if (!live) connect.setUsb(usbSeen, net)
            }
            if (live) {
                watchLink(now)
                showState(now)
                if (overlay.chromeVisible) refreshOverlay(now)
            }
            synchronized(this@MainActivity) { csv?.flush() }
            ui.postDelayed(this, 500)
        }
    }

    private val report = object : Runnable {
        override fun run() {
            Log.i(PROBE_TAG, "report ${probeMode}\n" + probe.report(System.nanoTime()))
            synchronized(this@MainActivity) { csv?.flush() }
            ui.postDelayed(this, 30_000)
        }
    }

    private fun openProbe(mode: String) {
        probeMode = mode
        val file = java.io.File(getExternalFilesDir(null), "probe-$mode-${System.currentTimeMillis() / 1000}.csv")
        val w = java.io.BufferedWriter(java.io.FileWriter(file))
        w.write("pts_us,tap_us,arrival_us,out_us,offset_us,min_rtt_us,encode_ms,bridge_queue_ms,network_ms,to_phone_ms,decode_ms,total_ms\n")
        csv = w
        Log.i(PROBE_TAG, "mode $mode, csv ${file.absolutePath}")
        probe = LatencyProbe(sync) { line -> synchronized(this) { csv?.write(line + "\n") } }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        prefs = Prefs(this)
        usbGoggles = UsbGoggles(this)
        support = CodecProbe.detect()
        source = prefs.source
        val root = FrameLayout(this)
        root.setBackgroundColor(Color.BLACK)

        surfaceView = AspectSurfaceView(this)
        surfaceView.holder.addCallback(this)
        root.addView(surfaceView, FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT, Gravity.CENTER))

        // The overlay covers the whole screen and takes the taps: the picture is letterboxed, so a tap on the black
        // bars must toggle the panel too, and the panel's own scroll view must not swallow the tap that closes it.
        overlay = StreamOverlay(this, { openSheet() }, { disconnect() }, { stopEverything() }, ::applySettings) { if (live) toggleChrome() }
        overlay.visibility = View.GONE
        root.addView(overlay, FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT))

        connect = ConnectScreen(this, ::connectTo, ::toggleDiscovery, { openSheet() }) { h ->
            prefs.recent = RecentHosts.remove(prefs.recent, h)
            connect.setRecent(prefs.recent)
            probeRecent()
        }
        connect.onUsb = ::watchUsb
        root.addView(connect, FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT))

        sheet = SourceSheet(this, ::pickSource)
        root.addView(sheet, FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT))
        setContentView(root)
        applyInsets(root)
        layoutFor(resources.configuration)

        // Launch extras (adb am start --es host/source, --ez http, --es probe) override what was saved.
        intent.getStringExtra("source")?.let {
            source = Source.fromPref(it)
            prefs.source = source
        }
        intent.getStringExtra("host")?.let {
            prefs.host = it
            prefs.http = intent.getBooleanExtra("http", false)
            prefs.streaming = true
        }
        if (intent.action == android.hardware.usb.UsbManager.ACTION_USB_DEVICE_ATTACHED) {
            prefs.host = UsbGoggles.HOST
            prefs.http = false
            prefs.streaming = true
        }
        intent.getStringExtra("probe")?.let { openProbe(it) }
        connect.host = prefs.host
        connect.http = prefs.http
        connect.setRecent(prefs.recent)
        updateSourceLabels()
        showScreen(prefs.streaming && prefs.host.isNotEmpty())
    }

    private fun applyInsets(root: View) {
        root.setOnApplyWindowInsetsListener { _, ins ->
            var l = 0
            var t = 0
            var r = 0
            var b = 0
            if (Build.VERSION.SDK_INT >= 28) ins.displayCutout?.let {
                l = it.safeInsetLeft
                t = it.safeInsetTop
                r = it.safeInsetRight
                b = it.safeInsetBottom
            }
            overlay.setPadding(l, t, r, b)
            connect.setPadding(l, t, r, b)
            ins
        }
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        layoutFor(newConfig)
    }

    private fun layoutFor(c: Configuration) {
        val portrait = c.orientation == Configuration.ORIENTATION_PORTRAIT
        overlay.setPortrait(portrait)
        connect.setPortrait(portrait)
        sheet.setPortrait(portrait)
    }

    private fun showScreen(streaming: Boolean) {
        live = streaming
        connect.visibility = if (streaming) View.GONE else View.VISIBLE
        overlay.visibility = if (streaming) View.VISIBLE else View.GONE
        if (!streaming) {
            overlay.setChrome(false)
            connect.setNet(net)
        }
        probeRecent()
    }

    private fun probeRecent() {
        hostProbe?.stop()
        hostProbe = null
        if (!started || live) return
        val hosts = prefs.recent
        if (hosts.isEmpty()) return
        hostProbe = HostProbe(hosts) { online -> ui.post { connect.setOnline(online) } }.also { it.start() }
    }

    private fun updateSourceLabels() {
        overlay.setSourceLabel(source.label)
        connect.setSourceLabel(source.label)
    }

    private fun toggleChrome() {
        val on = !overlay.chromeVisible
        overlay.setChrome(on)
        poller?.fast = on || sheet.shown
        if (on) {
            net = PhoneNet.read(this)
            refreshOverlay(System.nanoTime())
            poller?.kick()
        }
    }

    private fun showState(now: Long) {
        val g = gaveUp
        val w = weakNote
        when {
            g != null -> overlay.setProblem(g, listOf(
                Action("Reconnect", ButtonStyle.FILLED) { reconnect() },
                Action("Disconnect", ButtonStyle.TONAL) { disconnect() },
            ))
            w != null -> overlay.setProblem(Problem(Phase.PROBLEM, "Weak Wi-Fi", w), listOf(
                Action("Stop stream", ButtonStyle.DANGER) { stopEverything() },
                Action("Dismiss", ButtonStyle.TONAL) { weakNote = null; showState(System.nanoTime()) },
            ))
            else -> overlay.setProblem(Problems.explain(meter.snapshot(now).state, target, net.wifi))
        }
    }

    /** A link weak for 5 s lowers our encoder once per stream (24 fps, 2 Mbit/s) and offers Stop. */
    private fun watchLink(now: Long) {
        if (gaveUp != null || weakNote != null) return
        if (!weak.update(now, net.rssiDbm, status?.wifi?.rssiDbm)) return
        val cur = currentEnc()
        val low = if (hevc == true && status?.control == true) cur.lower() else null
        if (low != null) postSettings(low)
        weakNote = (if (low != null) "Weak link: lowered to ${low.fps} fps, ${low.mbit} Mbit/s" else "Weak link") + ". Flying? Stop turns Wi-Fi off"
    }

    /** What the goggles were last asked for in this stream, else what they report, else the saved choice. */
    private fun currentEnc(): EncSettings = sentEnc ?: status?.enc ?: prefs.enc ?: EncSettings.DEFAULT

    private fun applySettings(e: EncSettings) {
        prefs.enc = e
        postSettings(e)
    }

    private fun postSettings(e: EncSettings) {
        val ep = Endpoint.parse(prefs.host).endpoint ?: return
        val port = ep.statusPort(prefs.http)
        sentEnc = e
        overlay.setEnc(e, status, hevc)
        control.execute {
            val r = Control.settings(ep.host, port, e)
            ui.post {
                controlError = if (r.ok) null else "The goggles did not take ${e.fps} fps, ${e.mbit} Mbit/s: ${r.body.ifEmpty { "HTTP ${r.code}" }}"
                refreshOverlay(System.nanoTime())
                poller?.kick()
            }
        }
    }

    private fun refreshOverlay(now: Long) {
        overlay.setStats(Health.rows(meter.snapshot(now), hevc, probe.total.summary(now)))
        overlay.setSignals(status, statusReached, net)
        overlay.setEnc(currentEnc(), status, hevc)
        val s = status
        overlay.setFooter(controlError ?: if (s == null) "" else "Goggles ${s.version ?: ""}, up ${Fmt.uptime(s.uptimeS)}")
    }

    private fun openSheet() {
        sheet.show(source, prefs.http, support, status)
        poller?.fast = true
        poller?.kick()
    }

    private fun pickSource(s: Source) {
        source = s
        prefs.source = s
        updateSourceLabels()
        poller?.fast = overlay.chromeVisible
        if (live) startStream()
    }

    private fun connectTo(text: String, http: Boolean) {
        val parsed = Endpoint.parse(text)
        val e = parsed.endpoint
        if (e == null) {
            connect.setProblem(Problem(Phase.PROBLEM, parsed.error ?: "Invalid address", null))
            return
        }
        connect.setProblem(null)
        discoverer?.stop()
        discoverer = null
        connect.setFinding(false)
        prefs.host = e.text()
        prefs.http = http
        if (e.host != UsbGoggles.HOST) prefs.recent = RecentHosts.add(prefs.recent, e.text())
        prefs.streaming = true
        connect.setRecent(prefs.recent)
        showScreen(true)
        startStream()
    }

    private fun disconnect() {
        stopStream()
        prefs.streaming = false
        showScreen(false)
        connect.setProblem(null)
        connect.setRecent(prefs.recent)
    }

    /** After the retries ran out. */
    private fun reconnect() {
        if (live) startStream()
    }

    /**
     * Stop stream: no retry from here on (the stream and the poller end first), then the goggles end every stream,
     * release their encoder and DJI's video channels and take their network link down (POST /control?stop=1&network=down).
     * The request goes out before anything else on the goggles' side, because once the link is down nothing reaches them.
     */
    private fun stopEverything() {
        val ep = Endpoint.parse(prefs.host).endpoint
        val port = ep?.statusPort(prefs.http)
        stopStream()
        prefs.streaming = false
        showScreen(false)
        connect.setRecent(prefs.recent)
        if (ep == null || port == null) return
        bindToWifi()
        connect.setProblem(Problem(Phase.IDLE, "Stopping…", null))
        control.execute {
            val r = Control.stop(ep.host, port)
            ui.post {
                connect.setProblem(
                    if (r.ok) Problem(Phase.IDLE, "Stopped", null)
                    else Problem(Phase.PROBLEM, "Stop not confirmed", r.body.ifEmpty { "HTTP ${r.code}" })
                )
            }
        }
    }

    private fun toggleDiscovery() {
        val d = discoverer
        if (d != null) {
            d.stop()
            discoverer = null
            connect.setFinding(false)
            return
        }
        connect.setProblem(null)
        bindToWifi()
        connect.setFinding(true, "Searching…")
        @Suppress("DEPRECATION")
        val wifi = applicationContext.getSystemService(Context.WIFI_SERVICE) as WifiManager
        discoverer = Discoverer(wifi) { found ->
            ui.post {
                discoverer = null
                connect.setFinding(false)
                if (found == null) {
                    val hint = if (net.wifi) "Start Screen Cast on the goggles"
                    else Problems.NO_WIFI
                    connect.setProblem(Problem(Phase.PROBLEM, "No goggles answered", hint))
                } else {
                    connect.http = false
                    connect.host = "${found.host}:${found.port}"
                    connectTo(connect.host, false)
                }
            }
        }.also { it.start() }
    }

    /**
     * Sockets follow the phone's current Wi-Fi or Ethernet network, never one it has left: a process stays bound to the
     * network it was bound to, so after a switch to the goggles' hotspot every request went to the old network.
     */
    private fun bindToWifi() {
        val cm = getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager
        try {
            cm.bindProcessToNetwork(cm.localNetwork())
        } catch (_: RuntimeException) {
        }
    }

    private val netCallback = object : ConnectivityManager.NetworkCallback() {
        override fun onAvailable(network: android.net.Network) { ui.post { bindToWifi() } }
        override fun onLost(network: android.net.Network) { ui.post { bindToWifi() } }
    }

    private fun startStream() {
        stopStream()
        val e = Endpoint.parse(prefs.host).endpoint ?: return
        if (e.host == UsbGoggles.HOST) return startUsbStream()
        val http = prefs.http
        val effective = support.effective(source)
        val plan = StreamPlan.of(effective, http)
        val port = e.portFor(plan, http)
        target = "${e.host}:$port"
        status = null
        statusReached = false
        hevc = null
        gaveUp = null
        weakNote = null
        weak.reset()
        sentEnc = prefs.enc
        controlError = null
        bindToWifi()
        // the phone's own choice first, so the encoder usually opens with it (else it restarts once when it arrives)
        prefs.enc?.let { enc -> control.execute { Control.settings(e.host, e.statusPort(http), enc) } }
        streamer = Streamer(e.host, port, plan.http, this, 250_000_000L, true, effective).also { it.start() }
        poller = StatusPoller(e.host, e.statusPort(http)) { s ->
            if (s != null) status = s
            statusReached = s != null
        }.also {
            it.fast = overlay.chromeVisible
            it.start()
        }
    }

    private fun startUsbStream() {
        val effective = support.effective(source).let { if (it.needsHttp) Source.AUTO else it }
        target = "USB"
        status = null
        statusReached = false
        hevc = null
        gaveUp = null
        weakNote = null
        weak.reset()
        controlError = null
        streamer = Streamer("USB", 0, false, this, 250_000_000L, true, effective, open = { usbGoggles.open() }).also { it.start() }
    }

    private fun watchUsb() {
        val d = usbGoggles.device()
        if (d == null) {
            connect.setProblem(Problem(Phase.PROBLEM, "No goggles on USB", "Pick \"USB controlled by: This device\" in Android's USB notification"))
            return
        }
        if (usbGoggles.permitted(d)) connectTo(UsbGoggles.HOST, false) else usbGoggles.askPermission(d)
    }

    private fun stopStream() {
        streamer?.stop()
        streamer = null
        poller?.stop()
        poller = null
        meter.state("")
    }

    override fun onStart() {
        super.onStart()
        bindToWifi()
        try {
            (getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager).registerNetworkCallback(
                android.net.NetworkRequest.Builder().addTransportType(android.net.NetworkCapabilities.TRANSPORT_WIFI).build(), netCallback)
        } catch (_: RuntimeException) {
        }
        val f = IntentFilter(UsbGoggles.ACTION_PERMISSION)
        if (Build.VERSION.SDK_INT >= 33) registerReceiver(usbPermission, f, RECEIVER_NOT_EXPORTED) else @Suppress("UnspecifiedRegisterReceiverFlag") registerReceiver(usbPermission, f)
        ui.post(tick)
        if (probeMode != null) ui.postDelayed(report, 30_000)
        if (live && gaveUp == null) startStream()
        started = true
        probeRecent()
    }

    override fun onStop() {
        try {
            (getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager).unregisterNetworkCallback(netCallback)
        } catch (_: RuntimeException) {
        }
        unregisterReceiver(usbPermission)
        ui.removeCallbacks(tick)
        ui.removeCallbacks(report)
        if (probeMode != null) Log.i(PROBE_TAG, "final ${probeMode}\n" + probe.report(System.nanoTime()))
        synchronized(this) { csv?.flush() }
        discoverer?.stop()
        discoverer = null
        connect.setFinding(false)
        stopStream()
        started = false
        probeRecent()
        super.onStop()
    }

    @Deprecated("Deprecated in Java")
    override fun onBackPressed() {
        when {
            sheet.shown -> sheet.hide()
            live && overlay.chromeVisible -> toggleChrome()
            live -> disconnect()
            else -> super.onBackPressed()
        }
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) hideSystemBars()
    }

    @Suppress("DEPRECATION")
    private fun hideSystemBars() {
        if (Build.VERSION.SDK_INT >= 30) {
            window.setDecorFitsSystemWindows(false)
            window.insetsController?.let {
                it.hide(android.view.WindowInsets.Type.systemBars())
                it.systemBarsBehavior = android.view.WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            }
        } else {
            window.decorView.systemUiVisibility = View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY or View.SYSTEM_UI_FLAG_FULLSCREEN or
                View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or View.SYSTEM_UI_FLAG_LAYOUT_STABLE or
                View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN or View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
        }
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        decoder = VideoDecoder(holder.surface, meter, { w, h -> ui.post { surfaceView.ratio = w.toFloat() / h } }, probe::onOut)
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {}

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        decoder?.release()
        decoder = null
    }

    override fun onState(state: String) {
        meter.state(state)
    }

    override fun onInfo(info: Info) {}

    override fun onAu(au: Au) {
        hevc = au.hevc
        decoder?.submit(au)
        if (au.seq < 0) probe.onPts(au.ptsUs)
    }

    override fun onStamp(seq: Long, tapUs: Long, doneUs: Long, sendUs: Long) {
        probe.onStamp(tapUs, tapUs, doneUs, sendUs)
    }

    override fun onStat(stat: Stat) = meter.bridgeLag(stat.lagUs)

    override fun onGaveUp(reason: String) {
        ui.post {
            if (!live) return@post
            val p = Problems.explain(reason, target, net.wifi)
            gaveUp = Problem(Phase.PROBLEM, "Disconnected", "${p.title}${p.hint?.let { ". $it" } ?: ""}. Gave up after 3 tries")
            poller?.stop()
            poller = null
            overlay.setChrome(false)
            showState(System.nanoTime())
        }
    }

    override fun onRtt(ms: Double) = meter.rtt(ms)

    override fun onPong(pcUs: Long, deviceUs: Long, nowUs: Long) = sync.add(pcUs, deviceUs, nowUs)

    private companion object {
        const val PROBE_TAG = "tg-probe"
    }
}
