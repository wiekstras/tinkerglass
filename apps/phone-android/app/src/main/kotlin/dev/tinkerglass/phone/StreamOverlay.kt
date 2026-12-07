package dev.tinkerglass.phone

import android.content.Context
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import dev.tinkerglass.phone.core.BridgeStatus
import dev.tinkerglass.phone.core.EncSettings
import dev.tinkerglass.phone.core.Fmt
import dev.tinkerglass.phone.core.Phase
import dev.tinkerglass.phone.core.Problem
import dev.tinkerglass.phone.core.Row
import dev.tinkerglass.phone.core.Signal

/** A button in the banner: label, style, action. */
class Action(val label: String, val style: ButtonStyle, val run: () -> Unit)

/**
 * The stream screen's layer over the video. A tap anywhere outside the panel opens or closes the [chrome] (the panel
 * scrolls inside its own bounds only, so it never swallows those taps); the [banner] is on for every state that is not
 * plain live video. The panel sits at the bottom, where a thumb reaches it in portrait.
 */
class StreamOverlay(
    context: Context,
    onSource: () -> Unit,
    onDisconnect: () -> Unit,
    onStop: () -> Unit,
    private val onSettings: (EncSettings) -> Unit,
    onTap: () -> Unit,
) : FrameLayout(context) {
    private val chrome = FrameLayout(context)
    private val stateDot: View
    private val stateText: TextView
    private val sourceButton: TextView
    private val fpsRow = LinearLayout(context).apply { orientation = LinearLayout.HORIZONTAL }
    private val mbitRow = LinearLayout(context).apply { orientation = LinearLayout.HORIZONTAL }
    private val encNote: TextView
    private val mid = LinearLayout(context)
    private val stats: LinearLayout
    private val sig: LinearLayout
    private val statsBox: LinearLayout
    private val goggleBars = BarsView(context)
    private val goggleText: TextView
    private val goggleSub: TextView
    private val phoneBars = BarsView(context)
    private val phoneText: TextView
    private val warnCard: LinearLayout
    private val warnText: TextView
    private val footer: TextView
    private val banner: LinearLayout
    private val bannerTitle: TextView
    private val bannerHint: TextView
    private val bannerActions = LinearLayout(context).apply { orientation = LinearLayout.HORIZONTAL }
    private var dotColor = 0
    private var enc = EncSettings.DEFAULT
    private var portrait = false

    init {
        isClickable = true
        setOnClickListener { onTap() }
        chrome.setBackgroundColor(M3.SCRIM)
        chrome.visibility = View.GONE
        chrome.isClickable = true
        chrome.setOnClickListener { onTap() }

        val chip = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = context.round(M3.CONTAINER_HIGH, 28)
            setPadding(context.dp(20), 0, context.dp(24), 0)
            minimumHeight = context.dp(M3.MIN_TARGET_DP)
        }
        stateDot = context.dot(M3.OUTLINE)
        stateText = context.label("", 16f, M3.ON_SURFACE, true)
        chip.addView(stateDot)
        chip.addView(stateText, lp(ViewGroup.LayoutParams.WRAP_CONTENT).also { it.leftMargin = context.dp(12) })
        chrome.addView(chip, LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT, Gravity.TOP or Gravity.START).also {
            it.setMargins(context.dp(16), context.dp(16), 0, 0)
        })

        val col = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(context.dp(16), context.dp(8), context.dp(16), context.dp(16))
        }

        val controls = context.card().apply { isClickable = true }
        controls.addView(context.label("Frame rate", 14f, M3.PRIMARY, true))
        controls.addView(android.widget.HorizontalScrollView(context).apply {
            isHorizontalScrollBarEnabled = false
            addView(fpsRow)
        }, lp().margins(0, context.dp(8), 0, 0))
        controls.addView(context.label("Bitrate", 14f, M3.PRIMARY, true), lp().margins(0, context.dp(12), 0, 0))
        controls.addView(android.widget.HorizontalScrollView(context).apply {
            isHorizontalScrollBarEnabled = false
            addView(mbitRow)
        }, lp().margins(0, context.dp(8), 0, 0))
        encNote = context.label("", 13f, M3.ON_VARIANT)
        controls.addView(encNote, lp().margins(0, context.dp(10), 0, 0))
        col.addView(controls, lp())

        val buttons = LinearLayout(context).apply { orientation = LinearLayout.HORIZONTAL }
        sourceButton = context.button("Source", ButtonStyle.TONAL) { onSource() }
        buttons.addView(sourceButton, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        buttons.addView(context.button("Disconnect", ButtonStyle.TONAL) { onDisconnect() },
            LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).also { it.leftMargin = context.dp(12) })
        col.addView(buttons, lp().margins(0, context.dp(12), 0, 0))
        col.addView(context.button("Stop stream", ButtonStyle.DANGER) { onStop() }, lp().margins(0, context.dp(12), 0, 0))
        col.addView(context.label("Stop also turns the goggles' network off", 12f, M3.ON_VARIANT),
            lp().margins(context.dp(4), context.dp(6), 0, 0))

        stats = context.card().apply { isClickable = true }
        stats.addView(context.label("Stream health", 15f, M3.PRIMARY, true))
        statsBox = LinearLayout(context).apply { orientation = LinearLayout.VERTICAL }
        stats.addView(statsBox, lp().margins(0, context.dp(10), 0, 0))

        sig = context.card().apply { isClickable = true }
        sig.addView(context.label("Wi-Fi signal", 15f, M3.PRIMARY, true))
        val g = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        g.addView(goggleBars)
        val gt = LinearLayout(context).apply { orientation = LinearLayout.VERTICAL }
        goggleText = context.label("", 15f, M3.ON_SURFACE)
        goggleSub = context.label("", 12f, M3.ON_VARIANT)
        gt.addView(goggleText)
        gt.addView(goggleSub, lp().margins(0, context.dp(3), 0, 0))
        g.addView(gt, lp(ViewGroup.LayoutParams.WRAP_CONTENT).also { it.leftMargin = context.dp(12) })
        sig.addView(g, lp().margins(0, context.dp(12), 0, 0))
        val p = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        p.addView(phoneBars)
        phoneText = context.label("", 15f, M3.ON_SURFACE)
        p.addView(phoneText, lp(ViewGroup.LayoutParams.WRAP_CONTENT).also { it.leftMargin = context.dp(12) })
        sig.addView(p, lp().margins(0, context.dp(14), 0, 0))
        warnCard = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            background = context.round(M3.WARN_CONTAINER, 12)
            setPadding(context.dp(14), context.dp(10), context.dp(14), context.dp(10))
            visibility = View.GONE
        }
        warnText = context.label("", 13f, M3.WARN)
        warnCard.addView(warnText)
        sig.addView(warnCard, lp().margins(0, context.dp(14), 0, 0))
        mid.addView(stats)
        mid.addView(sig)
        col.addView(mid, lp().margins(0, context.dp(12), 0, 0))

        footer = context.label("", 12f, M3.ON_VARIANT)
        col.addView(footer, lp().margins(context.dp(4), context.dp(12), 0, 0))
        val scroll = ScrollView(context).apply { addView(col) }
        chrome.addView(scroll, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.WRAP_CONTENT, Gravity.BOTTOM).also {
            it.topMargin = context.dp(88)
        })
        addView(chrome, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT))

        banner = context.card().apply {
            background = context.round(M3.CONTAINER_HIGH, 20)
            visibility = View.GONE
            isClickable = true
        }
        bannerTitle = context.label("", 17f, M3.ON_SURFACE, true)
        bannerHint = context.label("", 14f, M3.ON_VARIANT)
        banner.addView(bannerTitle)
        banner.addView(bannerHint, lp().margins(0, context.dp(6), 0, 0))
        banner.addView(bannerActions, lp().margins(0, context.dp(12), 0, 0))
        addView(banner, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.WRAP_CONTENT, Gravity.CENTER_HORIZONTAL or Gravity.BOTTOM).also {
            it.setMargins(context.dp(16), 0, context.dp(16), context.dp(24))
        })
        setPortrait(false)
        setEnc(EncSettings.DEFAULT, null, null)
    }

    val chromeVisible: Boolean get() = chrome.visibility == View.VISIBLE

    fun setChrome(on: Boolean) {
        chrome.visibility = if (on) View.VISIBLE else View.GONE
    }

    /** Portrait stacks the cards; landscape puts health and signal side by side and keeps the banner narrow. */
    fun setPortrait(on: Boolean) {
        portrait = on
        mid.orientation = if (on) LinearLayout.VERTICAL else LinearLayout.HORIZONTAL
        stats.layoutParams = if (on) lp() else LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
        sig.layoutParams = if (on) lp().margins(0, context.dp(12), 0, 0)
        else LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).also { it.leftMargin = context.dp(16) }
        (banner.layoutParams as LayoutParams).width = if (on) LayoutParams.MATCH_PARENT else context.dp(520)
        banner.requestLayout()
    }

    fun setSourceLabel(text: String) {
        sourceButton.text = "Source: $text"
    }

    /** The chips show [e]; [status] says whether the goggles take it and what the source delivers; [hevc] is the codec seen. */
    fun setEnc(e: EncSettings, status: BridgeStatus?, hevc: Boolean?) {
        enc = e
        fpsRow.removeAllViews()
        for (f in EncSettings.FPS_CHOICES) fpsRow.addView(chip("$f", f == e.fps) { onSettings(enc.copy(fps = f)) })
        mbitRow.removeAllViews()
        for (m in EncSettings.MBIT_CHOICES) mbitRow.addView(chip("$m Mbit/s", m == e.mbit) { onSettings(enc.copy(mbit = m)) })
        val src = status?.sourceFps ?: EncSettings.SOURCE_FPS
        encNote.text = when {
            status != null && !status.control -> "Update Screen Cast to change these"
            hevc == false -> "HEVC sources only"
            e.fps > src -> "Goggles deliver ${e.deliveredFps(src)} fps max"
            else -> ""
        }
    }

    private fun chip(text: String, selected: Boolean, onClick: () -> Unit): TextView =
        context.button(text, if (selected) ButtonStyle.FILLED else ButtonStyle.OUTLINED, onClick).apply {
            setPadding(context.dp(18), 0, context.dp(18), 0)
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT).also { it.rightMargin = context.dp(8) }
        }

    /** The state chip and, for every state but live, the banner with what to do and [actions]. */
    fun setProblem(p: Problem, actions: List<Action> = emptyList()) {
        val color = when (p.phase) {
            Phase.LIVE -> M3.OK
            Phase.PROBLEM -> M3.ERROR
            Phase.CONNECTING -> M3.WARN
            Phase.IDLE -> M3.OUTLINE
        }
        if (color != dotColor) {
            dotColor = color
            stateDot.background = context.round(color, 6)
        }
        stateText.text = p.title
        val show = actions.isNotEmpty() || !(p.phase == Phase.LIVE || p.phase == Phase.IDLE)
        banner.visibility = if (show) View.VISIBLE else View.GONE
        if (!show) return
        bannerTitle.text = p.title
        bannerHint.text = p.hint ?: ""
        bannerHint.visibility = if (p.hint == null) View.GONE else View.VISIBLE
        val labels = actions.joinToString("\u0000") { it.label }
        if (bannerActions.tag != labels) {
            bannerActions.tag = labels
            bannerActions.removeAllViews()
            for ((i, a) in actions.withIndex())
                bannerActions.addView(context.button(a.label, a.style) { a.run() },
                    LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).also { if (i > 0) it.leftMargin = context.dp(12) })
        }
        bannerActions.visibility = if (actions.isEmpty()) View.GONE else View.VISIBLE
    }

    fun setStats(rows: List<Row>) {
        while (statsBox.childCount > rows.size) statsBox.removeViewAt(statsBox.childCount - 1)
        for ((i, r) in rows.withIndex()) {
            if (i >= statsBox.childCount) {
                val line = LinearLayout(context).apply { orientation = LinearLayout.HORIZONTAL }
                line.addView(context.label("", 14f, M3.ON_VARIANT), LinearLayout.LayoutParams(context.dp(96), ViewGroup.LayoutParams.WRAP_CONTENT))
                line.addView(context.label("", 14f, M3.ON_SURFACE))
                statsBox.addView(line, lp().margins(0, if (i == 0) 0 else context.dp(7), 0, 0))
            }
            val line = statsBox.getChildAt(i) as LinearLayout
            (line.getChildAt(0) as TextView).text = r.label
            (line.getChildAt(1) as TextView).text = r.value
        }
    }

    fun setSignals(status: BridgeStatus?, reached: Boolean, phone: PhoneNet) {
        val w = status?.wifi
        val gRssi = w?.rssiDbm
        goggleBars.set(gRssi)
        goggleText.text = when {
            !reached -> "Goggles: status not reachable"
            gRssi != null -> "Goggles ${Fmt.dbm(gRssi)}"
            else -> "Goggles: no reading"
        }
        goggleSub.text = when {
            w == null -> ""
            gRssi == null -> w.signalError ?: ""
            else -> listOfNotNull(
                Fmt.band(w.band).takeIf { w.band != null },
                w.mode?.let { "mode $it" },
                w.linkMbps?.let { "link $it Mbit/s" },
            ).joinToString(", ")
        }
        goggleSub.visibility = if (goggleSub.text.isEmpty()) View.GONE else View.VISIBLE
        phoneBars.set(phone.rssiDbm)
        phoneText.text = if (!phone.wifi) "Phone: not on Wi-Fi"
        else if (phone.rssiDbm == null) "Phone: no reading"
        else "Phone ${Fmt.dbm(phone.rssiDbm)}, ${Fmt.band(phone.band)}"
        val warns = listOfNotNull(Signal.warning("Goggles", gRssi), Signal.warning("Phone", phone.rssiDbm))
        warnCard.visibility = if (warns.isEmpty()) View.GONE else View.VISIBLE
        warnText.text = warns.joinToString("\n")
    }

    fun setFooter(text: String) {
        footer.text = text
    }
}
