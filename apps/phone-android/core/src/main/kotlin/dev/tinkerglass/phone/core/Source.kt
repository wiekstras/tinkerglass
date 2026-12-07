package dev.tinkerglass.phone.core

const val MIME_AVC = "video/avc"
const val MIME_HEVC = "video/hevc"

/**
 * What the phone asks the goggles for. Over HTTP the choice is `/stream?source=<id>`. Over TCP the bridge only knows
 * the HELO pixel format: 3 (HEVC) means "whatever Screen Cast's `source` setting chooses", 1 (H.264) pins DJI's liveview.
 * The HEVC source therefore has no TCP form and forces HTTP.
 */
enum class Source(val id: String?, val label: String, val detail: String, val mime: String?) {
    AUTO(null, "Auto", "Goggles' choice", null),
    LIVEVIEW("liveview", "H.264 liveview", "DJI's stream, more delay", MIME_AVC),
    HEVC("hevc", "HEVC composite", "Lowest delay", MIME_HEVC);

    val needsHttp: Boolean get() = this == HEVC

    companion object {
        fun fromId(id: String?): Source = entries.firstOrNull { it.id != null && it.id == id } ?: AUTO

        /** Preference values are the ids; Auto is stored as "auto". */
        fun fromPref(value: String?): Source = if (value == "auto") AUTO else fromId(value)

        fun pref(s: Source): String = s.id ?: "auto"
    }
}

/** How a [Source] is requested: transport, the HELO pixel format (TCP) or the query (HTTP). */
class StreamPlan(val http: Boolean, val pixfmt: Int, val query: String) {
    companion object {
        fun of(source: Source, httpPreferred: Boolean): StreamPlan {
            val http = httpPreferred || source.needsHttp
            val pixfmt = if (source == Source.LIVEVIEW) Wire.PIXFMT_H264 else Wire.PIXFMT_HEVC
            val query = if (source.id != null) "?source=${source.id}" else ""
            return StreamPlan(http, pixfmt, query)
        }
    }
}
