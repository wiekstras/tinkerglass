package dev.tinkerglass.phone

import android.content.Context
import android.graphics.drawable.GradientDrawable
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import dev.tinkerglass.phone.core.BridgeStatus
import dev.tinkerglass.phone.core.CodecSupport
import dev.tinkerglass.phone.core.Fmt
import dev.tinkerglass.phone.core.Source

/** A modal card over a scrim: pick the video source, see which codecs this phone decodes. */
class SourceSheet(
    context: Context,
    private val onPick: (Source) -> Unit,
) : FrameLayout(context) {
    private val sources = LinearLayout(context).apply { orientation = LinearLayout.VERTICAL }
    private val info = LinearLayout(context).apply { orientation = LinearLayout.VERTICAL }
    private val card: LinearLayout

    init {
        setBackgroundColor(M3.SCRIM)
        visibility = View.GONE
        isClickable = true
        setOnClickListener { hide() }
        card = context.card().apply {
            background = context.round(M3.CONTAINER, 28)
            setPadding(context.dp(24), context.dp(20), context.dp(24), context.dp(16))
            isClickable = true
            orientation = LinearLayout.HORIZONTAL
        }
        card.addView(sources)
        card.addView(info)
        val scroll = ScrollView(context).apply { addView(card) }
        addView(scroll, LayoutParams(context.dp(780), LayoutParams.WRAP_CONTENT, Gravity.CENTER).also {
            it.topMargin = context.dp(12)
            it.bottomMargin = context.dp(12)
        })
        setPortrait(false)
    }

    /** Portrait: one column across the width; landscape: the list and the codec notes side by side. */
    fun setPortrait(on: Boolean) {
        card.orientation = if (on) LinearLayout.VERTICAL else LinearLayout.HORIZONTAL
        sources.layoutParams = if (on) lp() else LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.25f)
        info.layoutParams = if (on) lp().margins(0, context.dp(16), 0, 0)
        else LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).also { it.leftMargin = context.dp(24) }
        (getChildAt(0).layoutParams as LayoutParams).apply {
            width = if (on) LayoutParams.MATCH_PARENT else context.dp(780)
            leftMargin = if (on) context.dp(12) else 0
            rightMargin = leftMargin
        }
        requestLayout()
    }

    val shown: Boolean get() = visibility == View.VISIBLE

    fun hide() {
        visibility = View.GONE
    }

    fun show(selected: Source, httpPreferred: Boolean, support: CodecSupport, status: BridgeStatus?) {
        sources.removeAllViews()
        info.removeAllViews()
        sources.addView(context.label("Video source", 22f, M3.ON_SURFACE, true))
        sources.addView(
            context.label(
                if (status == null) "Goggles not reachable"
                else "Now: ${Fmt.codec(status.codec)} (${sourceName(status.source)})",
                13f, M3.ON_VARIANT,
            ),
            lp().margins(0, context.dp(4), 0, context.dp(8)),
        )
        val offered = status?.sources?.takeIf { it.isNotEmpty() }?.toSet()
        for (s in Source.entries) {
            if (s.id != null && offered != null && s.id !in offered) continue
            sources.addView(row(s, s == selected, support.decodes(s)))
        }
        info.addView(context.label("This phone decodes", 15f, M3.PRIMARY, true), lp().margins(0, context.dp(6), 0, 0))
        for (l in support.lines()) info.addView(context.label(l, 14f, M3.ON_SURFACE), lp().margins(0, context.dp(8), 0, 0))
        support.fallbackNote(selected)?.let { info.addView(context.label(it, 13f, M3.WARN), lp().margins(0, context.dp(14), 0, 0)) }
        if (selected.needsHttp && !httpPreferred) {
            info.addView(
                context.label("Uses HTTP (port 47802)", 13f, M3.ON_VARIANT),
                lp().margins(0, context.dp(14), 0, 0),
            )
        }
        info.addView(View(context), LinearLayout.LayoutParams(1, context.dp(12)))
        info.addView(context.button("Close", ButtonStyle.TONAL) { hide() }, lp())
        visibility = View.VISIBLE
    }

    private fun sourceName(id: String?): String = Source.fromId(id).let { if (it == Source.AUTO) "unknown source" else it.label }

    private fun row(s: Source, selected: Boolean, usable: Boolean): View {
        val r = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            minimumHeight = context.dp(64)
            setPadding(context.dp(8), context.dp(8), context.dp(8), context.dp(8))
            alpha = if (usable) 1f else 0.45f
            isClickable = usable
            if (usable) setOnClickListener {
                hide()
                onPick(s)
            }
        }
        val radio = View(context).apply {
            background = GradientDrawable().apply {
                shape = GradientDrawable.OVAL
                if (selected) setColor(M3.PRIMARY) else setStroke(context.dp(2), M3.OUTLINE)
            }
        }
        r.addView(radio, LinearLayout.LayoutParams(context.dp(20), context.dp(20)))
        val t = LinearLayout(context).apply { orientation = LinearLayout.VERTICAL }
        t.addView(context.label(s.label, 16f, M3.ON_SURFACE, selected))
        t.addView(context.label(if (usable) s.detail else "Not available: this phone has no decoder for it", 13f, M3.ON_VARIANT), lp().margins(0, context.dp(3), 0, 0))
        r.addView(t, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).also { it.leftMargin = context.dp(16) })
        return r
    }
}
