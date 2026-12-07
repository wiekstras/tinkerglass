package dev.tinkerglass.phone.core

import org.junit.Assert.*
import org.junit.Test

class ProblemsTest {
    private fun p(s: String, wifi: Boolean = true) = Problems.explain(s, "192.168.4.1:47800", wifi)

    @Test fun healthyStates() {
        assertEquals(Phase.IDLE, p("").phase)
        assertEquals(Phase.CONNECTING, p("connecting 192.168.4.1:47800").phase)
        assertEquals(Phase.LIVE, p("streaming").phase)
        assertEquals(Phase.LIVE, p("decoder c2.exynos.hevc.decoder").phase)
    }

    @Test fun connectionFailuresSayWhatToDo() {
        val refused = p("Connection refused, retrying")
        assertEquals(Phase.PROBLEM, refused.phase)
        assertTrue(refused.hint!!.contains("Screen Cast"))
        assertTrue(p("failed to connect to /192.168.4.1 (port 47800) from /:: (port 0): connect failed: ETIMEDOUT, retrying").title.contains("192.168.4.1:47800"))
        assertTrue(p("Unable to resolve host \"x\": No address associated with hostname, retrying").title.startsWith("Cannot find"))
        assertEquals("Video stopped", p("no data for 3 s, retrying").title)
        assertEquals("Goggles closed the connection", p("closed by the goggles, retrying").title)
    }

    @Test fun busyBridge() {
        val b = p("bridge: another PC is already casting: one at a time, retrying")
        assertEquals("Another viewer is watching", b.title)
    }

    @Test fun otherBridgeReason() {
        val b = p("bridge: no video within 3 s, retrying")
        assertEquals("The goggles ended the session", b.title)
        assertEquals("no video within 3 s", b.hint)
    }

    @Test fun noWifiWinsOverNetworkErrors() {
        val n = p("failed to connect to /192.168.4.1, retrying", wifi = false)
        assertEquals("Phone not on Wi-Fi", n.title)
        assertNotNull(p("connecting x", wifi = false).hint)
    }

    @Test fun codecProblems() {
        assertEquals(Phase.PROBLEM, p("no HEVC decoder").phase)
        assertTrue(p("no HEVC decoder").hint!!.contains("H.264"))
        assertEquals(Phase.CONNECTING, p("decoder error, waiting for a key frame").phase)
    }
}
