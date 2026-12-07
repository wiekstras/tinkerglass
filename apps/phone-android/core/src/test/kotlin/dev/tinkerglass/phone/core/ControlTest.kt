package dev.tinkerglass.phone.core

import org.junit.Assert.*
import org.junit.Test
import java.net.ServerSocket
import java.util.concurrent.atomic.AtomicReference

class ControlTest {
    @Test fun reconnectIsBoundedWithBackoff() {
        val p = ReconnectPolicy()
        assertEquals(1000L, p.next(false))
        assertEquals(2000L, p.next(false))
        assertEquals(4000L, p.next(false))
        assertNull(p.next(false))
    }

    @Test fun aSessionThatStreamedStartsTheCountAgain() {
        val p = ReconnectPolicy(maxTries = 3)
        p.next(false)
        p.next(false)
        assertEquals(1000L, p.next(true))
        assertEquals(1, p.tries)
        assertEquals(2000L, p.next(false))
        assertEquals(4000L, p.next(false))
        assertNull(p.next(false))
    }

    @Test fun settingsQueryChoicesAndPrefs() {
        val e = EncSettings(30, 8)
        assertEquals("fps=30&mbit=8", e.query())
        assertEquals(EncSettings(30, 8), EncSettings.decode(EncSettings.encode(e)))
        assertNull(EncSettings.decode(null))
        assertNull(EncSettings.decode("61,4"))
        assertNull(EncSettings.decode("30"))
        assertNull(EncSettings.decode("x,4"))
        assertEquals(listOf(15, 24, 30, 50, 60), EncSettings.FPS_CHOICES)
        for (f in EncSettings.FPS_CHOICES) for (m in EncSettings.MBIT_CHOICES) EncSettings(f, m)
        assertThrows(IllegalArgumentException::class.java) { EncSettings(4, 4) }
        assertThrows(IllegalArgumentException::class.java) { EncSettings(30, 21) }
    }

    @Test fun sixtyAskedFiftyDelivered() {
        assertEquals(50, EncSettings(60, 4).deliveredFps(EncSettings.SOURCE_FPS))
        assertEquals(24, EncSettings(24, 4).deliveredFps(50))
    }

    @Test fun aWeakLinkLowersToTwentyFourFpsTwoMbit() {
        assertEquals(EncSettings(24, 2), EncSettings(50, 8).lower())
        assertEquals(EncSettings(15, 2), EncSettings(15, 4).lower())
        assertNull(EncSettings(24, 2).lower())
    }

    @Test fun weakOnlyAfterTheHoldTimeAndOnlyWhileWeak() {
        val w = WeakLink(holdNanos = 5_000_000_000L)
        assertFalse(w.update(0L + 1, -75, null))
        assertFalse(w.update(4_000_000_000L, -75, -40))
        assertTrue(w.update(5_100_000_000L, -40, -72))
        assertFalse(w.update(6_000_000_000L, -60, null))
        assertFalse(w.update(12_000_000_000L, -80))
        assertFalse(w.update(13_000_000_000L, null, null))
    }

    /** A one-shot HTTP server: the request line it got, and the answer it sends. */
    private fun serve(code: Int, body: String, got: AtomicReference<String>): ServerSocket {
        val srv = ServerSocket(0)
        Thread {
            srv.accept().use { s ->
                val inp = s.getInputStream()
                val req = StringBuilder()
                while (!req.endsWith("\r\n\r\n")) req.append(inp.read().toChar())
                got.set(req.lineSequence().first())
                s.getOutputStream().write("HTTP/1.1 $code X\r\nContent-Length: ${body.length}\r\nConnection: close\r\n\r\n$body".toByteArray())
            }
        }.apply { isDaemon = true }.start()
        return srv
    }

    @Test fun stopPostsStopAndNetworkDown() {
        val got = AtomicReference<String>()
        val srv = serve(200, "{\"stopping\":true}", got)
        val r = Control.stop("127.0.0.1", srv.localPort)
        srv.close()
        assertTrue(r.ok)
        assertEquals("POST /control?stop=1&network=down HTTP/1.1", got.get())
        assertTrue(r.body.contains("stopping"))
    }

    @Test fun settingsPostAndARefusal() {
        val got = AtomicReference<String>()
        val srv = serve(400, "fps must be 5 to 60", got)
        val r = Control.settings("127.0.0.1", srv.localPort, EncSettings(24, 2))
        srv.close()
        assertFalse(r.ok)
        assertEquals(400, r.code)
        assertEquals("POST /control?fps=24&mbit=2 HTTP/1.1", got.get())
        assertEquals("fps must be 5 to 60", r.body)
    }

    @Test fun unreachableIsNotOk() {
        val port = ServerSocket(0).use { it.localPort }
        val r = Control.stop("127.0.0.1", port, 500)
        assertFalse(r.ok)
        assertEquals(0, r.code)
    }

    @Test fun statusCarriesTheEncoderAndControl() {
        val s = BridgeStatus.parse("{\"schema\":1,\"source\":\"hevc\",\"sources\":[],\"source_fps\":50,\"enc_fps\":30,\"enc_mbit\":4,\"control\":true}")!!
        assertEquals(EncSettings(30, 4), s.enc)
        assertEquals(50, s.sourceFps)
        assertTrue(s.control)
        val old = BridgeStatus.parse("{\"schema\":1,\"sources\":[]}")!!
        assertNull(old.enc)
        assertFalse(old.control)
    }

    @Test fun retryCountShowsInTheHint() {
        val p = Problems.explain("closed by the goggles, retrying (2 of 3)", "x:1", true)
        assertEquals("Goggles closed the connection", p.title)
        assertTrue(p.hint!!.endsWith("Retry 2/3"))
    }
}
