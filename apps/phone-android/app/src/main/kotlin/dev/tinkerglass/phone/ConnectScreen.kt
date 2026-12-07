package dev.tinkerglass.phone

import android.content.Context
import android.graphics.drawable.GradientDrawable
import android.text.InputType
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.view.inputmethod.EditorInfo
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.Switch
import android.widget.TextView
import dev.tinkerglass.phone.core.Fmt
import dev.tinkerglass.phone.core.Problem

class ConnectScreen(
    context: Context,
    private val onConnect: (String, Boolean) -> Unit,
    private val onFind: () -> Unit,
    private val onSource: () -> Unit,
    private val onForget: (String) -> Unit,
) : FrameLayout(context) {
    private val hostField: EditText
    private val httpSwitch: Switch
    private val findButton: TextView
    private val errorCard: LinearLayout
    private val errorTitle: TextView
    private val errorHint: TextView
    private val sourceButton: TextView
    private val recentBox: LinearLayout
    private val wifiBars = BarsView(context)
    private val wifiText: TextView
    private val usbText: TextView
    private val findNote: TextView
    private val usbButton: TextView
    private var usbSeen = false
    var onUsb: () -> Unit = {}
    private val cols: LinearLayout
    private val left: LinearLayout
    private val right: LinearLayout

    init {
        setBackgroundColor(M3.SURFACE)
        isClickable = true
        cols = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(context.dp(24), context.dp(24), context.dp(24), context.dp(24))
        }

        left = LinearLayout(context).apply { orientation = LinearLayout.VERTICAL }
        left.addView(context.label("Tinkerglass", 32f, M3.ON_SURFACE, true))
        left.addView(context.label("Screen Cast viewer", 15f, M3.ON_VARIANT), lp().margins(0, context.dp(6), 0, context.dp(24)))

        hostField = EditText(context).apply {
            hint = "Goggles address"
            setTextColor(M3.ON_SURFACE)
            setHintTextColor(M3.OUTLINE)
            textSize = 17f
            inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_URI
            imeOptions = EditorInfo.IME_ACTION_GO or EditorInfo.IME_FLAG_NO_EXTRACT_UI
            setSingleLine()
            background = context.round(M3.CONTAINER, 16, M3.OUTLINE, 1)
            setPadding(context.dp(20), 0, context.dp(20), 0)
            minHeight = context.dp(M3.MIN_TARGET_DP)
            setOnEditorActionListener { _, _, _ -> connect(); true }
        }
        left.addView(hostField, lp(h = context.dp(M3.MIN_TARGET_DP)))

        val row = LinearLayout(context).apply { orientation = LinearLayout.HORIZONTAL }
        row.addView(context.button("Connect", ButtonStyle.FILLED) { connect() }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        findButton = context.button("Find goggles", ButtonStyle.TONAL) { onFind() }
        row.addView(findButton, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).also { it.leftMargin = context.dp(12) })
        left.addView(row, lp().margins(0, context.dp(16), 0, 0))

        usbButton = context.button("Watch over USB", ButtonStyle.FILLED) { onUsb() }.apply { visibility = View.GONE }
        left.addView(usbButton, lp().margins(0, context.dp(12), 0, 0))

        findNote = context.label("", 13f, M3.ON_VARIANT).apply { visibility = View.GONE }
        left.addView(findNote, lp().margins(context.dp(4), context.dp(10), 0, 0))

        httpSwitch = Switch(context).apply {
            text = "HTTP (port 47802)"
            setTextColor(M3.ON_VARIANT)
            textSize = 14f
            minHeight = context.dp(M3.MIN_TARGET_DP)
        }
        left.addView(httpSwitch, lp().margins(0, context.dp(12), 0, 0))

        sourceButton = context.button("Video source and codecs", ButtonStyle.OUTLINED) { onSource() }
        left.addView(sourceButton, lp().margins(0, context.dp(8), 0, 0))

        errorCard = context.card().apply {
            background = context.round(M3.ERROR_CONTAINER, 20)
            visibility = View.GONE
        }
        errorTitle = context.label("", 16f, M3.ON_ERROR_CONTAINER, true)
        errorHint = context.label("", 14f, M3.ON_ERROR_CONTAINER)
        errorCard.addView(errorTitle)
        errorCard.addView(errorHint, lp().margins(0, context.dp(6), 0, 0))
        left.addView(errorCard, lp().margins(0, context.dp(16), 0, 0))

        right = LinearLayout(context).apply { orientation = LinearLayout.VERTICAL }
        val recentCard = context.card()
        recentCard.addView(context.label("Recent goggles", 16f, M3.ON_SURFACE, true))
        recentBox = LinearLayout(context).apply { orientation = LinearLayout.VERTICAL }
        recentCard.addView(recentBox, lp().margins(0, context.dp(8), 0, 0))
        right.addView(recentCard, lp())

        val netCard = context.card()
        netCard.addView(context.label("This phone", 16f, M3.ON_SURFACE, true))
        val wifiRow = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        wifiRow.addView(wifiBars)
        wifiText = context.label("", 14f, M3.ON_SURFACE)
        wifiRow.addView(wifiText, lp(h = ViewGroup.LayoutParams.WRAP_CONTENT).also { it.leftMargin = context.dp(12) })
        netCard.addView(wifiRow, lp().margins(0, context.dp(12), 0, 0))
        usbText = context.label("", 14f, M3.ON_VARIANT)
        netCard.addView(usbText, lp().margins(0, context.dp(10), 0, 0))
        right.addView(netCard, lp().margins(0, context.dp(16), 0, 0))

        cols.addView(left)
        cols.addView(right)
        addView(ScrollView(context).apply { addView(cols) }, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT))
        setPortrait(false)
    }

    /** Portrait: the address and buttons above the recent hosts; landscape: two columns. */
    fun setPortrait(on: Boolean) {
        cols.orientation = if (on) LinearLayout.VERTICAL else LinearLayout.HORIZONTAL
        left.layoutParams = if (on) lp() else LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
        right.layoutParams = if (on) lp().margins(0, context.dp(24), 0, 0)
        else LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).also { it.leftMargin = context.dp(32) }
    }

    var host: String
        get() = hostField.text.toString().trim()
        set(v) = hostField.setText(v)

    var http: Boolean
        get() = httpSwitch.isChecked
        set(v) {
            httpSwitch.isChecked = v
        }

    private fun connect() = onConnect(host, http)

    fun setFinding(on: Boolean, note: String? = null) {
        findButton.text = if (on) "Searching, tap to stop" else "Find goggles"
        findNote.text = note ?: ""
        findNote.visibility = if (note == null) View.GONE else View.VISIBLE
    }

    fun setSourceLabel(text: String) {
        sourceButton.text = "Video source: $text"
    }

    /** A problem in the error colours; an idle one (the stream was stopped) in the neutral ones. */
    fun setProblem(p: Problem?) {
        errorCard.visibility = if (p == null) View.GONE else View.VISIBLE
        if (p == null) return
        val idle = p.phase == dev.tinkerglass.phone.core.Phase.IDLE
        errorCard.background = context.round(if (idle) M3.CONTAINER_HIGH else M3.ERROR_CONTAINER, 20)
        errorTitle.setTextColor(if (idle) M3.ON_SURFACE else M3.ON_ERROR_CONTAINER)
        errorHint.setTextColor(if (idle) M3.ON_VARIANT else M3.ON_ERROR_CONTAINER)
        errorTitle.text = p.title
        errorHint.text = p.hint ?: ""
        errorHint.visibility = if (p.hint == null) View.GONE else View.VISIBLE
    }

    private val dots = HashMap<String, Pair<View, TextView>>()
    private var online: Set<String> = emptySet()

    fun setRecent(list: List<String>) {
        recentBox.removeAllViews()
        dots.clear()
        if (list.isEmpty()) {
            recentBox.addView(context.label("None yet", 14f, M3.ON_VARIANT))
            return
        }
        for (h in list) {
            val r = LinearLayout(context).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                minimumHeight = context.dp(M3.MIN_TARGET_DP)
                isClickable = true
                setOnClickListener {
                    hostField.setText(h)
                    connect()
                }
            }
            val dot = context.dot(M3.OUTLINE_VARIANT)
            r.addView(dot, LinearLayout.LayoutParams(context.dp(12), context.dp(12)).margins(0, 0, context.dp(12), 0))
            val text = LinearLayout(context).apply { orientation = LinearLayout.VERTICAL }
            text.addView(context.label(h, 16f, M3.ON_SURFACE))
            val state = context.label("", 13f, M3.ON_VARIANT)
            text.addView(state)
            r.addView(text, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
            r.addView(context.button("Forget", ButtonStyle.TEXT) { onForget(h) })
            recentBox.addView(r)
            dots[h] = dot to state
        }
        setOnline(online, checked = false)
    }

    fun setOnline(hosts: Set<String>, checked: Boolean = true) {
        online = hosts
        for ((h, v) in dots) {
            val on = h in hosts
            (v.first.background as GradientDrawable).setColor(if (on) M3.OK else M3.OUTLINE_VARIANT)
            v.second.text = when {
                on -> "Online"
                checked -> "Not answering"
                else -> "Checking…"
            }
            v.second.setTextColor(if (on) M3.OK else M3.ON_VARIANT)
        }
    }

    fun setNet(n: PhoneNet) {
        wifiBars.set(n.rssiDbm)
        wifiText.text = if (!n.wifi) "Wi-Fi off"
        else "Wi-Fi ${Fmt.band(n.band)}, ${Fmt.dbm(n.rssiDbm)}"
        usbText.text = when {
            usbSeen -> "Goggles on USB"
            n.usbPlugged -> "USB: no goggles seen. Plugged into them? In Android's USB notification pick \"USB controlled by: This device\""
            else -> ""
        }
        usbText.visibility = if (usbSeen || n.usbPlugged) View.VISIBLE else View.GONE
    }

    fun setUsb(seen: Boolean, n: PhoneNet) {
        usbSeen = seen
        usbButton.visibility = if (seen) View.VISIBLE else View.GONE
        setNet(n)
    }
}
