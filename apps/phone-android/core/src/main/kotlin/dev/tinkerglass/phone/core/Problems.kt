package dev.tinkerglass.phone.core

enum class Phase { IDLE, CONNECTING, LIVE, PROBLEM }

/** A stream state turned into something a person can act on. [hint] is null when the state needs none. */
class Problem(val phase: Phase, val title: String, val hint: String?)

/** Turns the streamer's state strings (exception messages included) into [Problem]s. */
object Problems {
    fun explain(state: String, target: String, phoneOnWifi: Boolean): Problem {
        val s = state.lowercase()
        val retry = RETRY.find(s)
        val core = if (retry != null) s.substring(0, retry.range.first) else s
        return when {
            state.isEmpty() -> Problem(Phase.IDLE, "Not connected", null)
            s.startsWith("connecting") -> Problem(Phase.CONNECTING, "Connecting to $target", if (phoneOnWifi) null else NO_WIFI)
            s == "streaming" -> Problem(Phase.LIVE, "Live", null)
            s.startsWith("decoder ") && !s.contains("error") -> Problem(Phase.LIVE, "Live", null)
            s == "no hevc decoder" -> Problem(Phase.PROBLEM, "No HEVC decoder", "Pick H.264 in Source")
            s == "no h.264 decoder" -> Problem(Phase.PROBLEM, "No H.264 decoder", null)
            s.startsWith("decoder error") -> Problem(Phase.CONNECTING, "Decoder restarting", null)
            !phoneOnWifi -> Problem(Phase.PROBLEM, "Phone not on Wi-Fi", NO_WIFI)
            core.contains("another pc is already casting") || core.contains("one at a time") ->
                Problem(Phase.PROBLEM, "Another viewer is watching", "One viewer at a time")
            core.startsWith("bridge:") -> Problem(Phase.PROBLEM, "The goggles ended the session", state.substring(7, core.length).trim().ifEmpty { null })
            core.contains("unable to resolve") || core.contains("unknownhost") ->
                Problem(Phase.PROBLEM, "Cannot find $target", "Check the address or tap Find goggles")
            core.contains("refused") ->
                Problem(Phase.PROBLEM, "Connection refused", "Start Screen Cast on the goggles")
            core.contains("timed out") || core.contains("failed to connect") || core.contains("unreachable") || core.contains("no route") ->
                Problem(Phase.PROBLEM, "No answer at $target", "Start Screen Cast or tap Find goggles")
            core.contains("no data for") -> Problem(Phase.PROBLEM, "Video stopped", "No data for 3 s")
            core.contains("closed by the goggles") -> Problem(Phase.PROBLEM, "Goggles closed the connection", null)
            core.startsWith("http:") -> Problem(Phase.PROBLEM, "The goggles refused the stream", state.substring(0, core.length))
            else -> Problem(Phase.PROBLEM, if (retry != null) core.replaceFirstChar { it.uppercase() } else state, null)
        }.let { p -> if (retry != null && retry.groupValues[1].isNotEmpty() && p.phase == Phase.PROBLEM) Problem(p.phase, p.title, listOfNotNull(p.hint, "Retry ${retry.groupValues[1]}/${retry.groupValues[2]}").joinToString(" · ")) else p }
    }

    private val RETRY = Regex(", retrying(?: \\((\\d+) of (\\d+)\\))?$")

    const val NO_WIFI = "Join the goggles' Wi-Fi or the same network"
}
