package dev.tinkerglass.phone.core

import org.junit.Assert.*
import org.junit.Test
import java.io.IOException

class UsbControlTest {
    private fun hex(b: ByteArray) = b.joinToString("") { "%02x".format(it) }

    @Test fun helloMatchesTheTypeScriptClient() {
        assertEquals("5401000009000000" + "0a07080210011a01" + "78", hex(ControlProto.hello("x")))
    }

    @Test fun launchRequestCarriesEntryArgsReplaceAndTimeout() {
        val f = ControlProto.launch(1, "screencast", listOf("usb"), true, 5000)
        val payload = f.copyOfRange(8, f.size)
        assertEquals(payload.size, f[4].toInt() and 0xff)
        var entry = ""
        val args = ArrayList<String>()
        var replace = 0L
        var ready = 0L
        var id = 0L
        Pb.fields(payload) { k, _, req ->
            assertEquals(2, k)
            Pb.fields(req!!) { g, v, l ->
                if (g == 1) id = v
                if (g == 2) Pb.fields(l!!) { h, w, s ->
                    when (h) { 1 -> entry = String(s!!); 2 -> args.add(String(s!!)); 3 -> replace = w; 4 -> ready = w }
                }
            }
        }
        assertEquals(listOf(1L, 1L, 5000L), listOf(id, replace, ready))
        assertEquals("screencast", entry)
        assertEquals(listOf("usb"), args)
    }

    private class Script(vararg replies: ByteArray) : BytePipe {
        val sent = ArrayList<ByteArray>()
        private val q = ArrayDeque(replies.toList())
        override fun write(b: ByteArray) { sent.add(b) }
        override fun read(buf: ByteArray): Int {
            if (sent.isEmpty()) return 0
            val r = q.removeFirstOrNull() ?: return -1
            r.copyInto(buf); return r.size
        }
        override fun close() {}
    }

    private fun welcome() = ControlProto.frame(Pb().msg(1, Pb().varint(1, 1)).bytes())
    private fun response(id: Int, code: Int, msg: String = "") =
        ControlProto.frame(Pb().msg(2, Pb().varint(1, id.toLong()).varint(2, code.toLong()).str(3, msg)).bytes())

    @Test fun startsTheBridgeAfterTheWelcome() {
        val p = Script(welcome(), response(1, 0))
        UsbStart.launchBridge(p, "phone")
        assertEquals(2, p.sent.size)
    }

    @Test fun frameSplitAcrossTransfersStillParses() {
        val w = welcome() + response(1, 5)
        val p = Script(w.copyOfRange(0, 5), w.copyOfRange(5, w.size))
        UsbStart.launchBridge(p, "phone")
    }

    @Test fun aRefusalSaysWhy() {
        val e = assertThrows(IOException::class.java) { UsbStart.launchBridge(Script(welcome(), response(1, 4, "UI not running")), "p") }
        assertTrue(e.message!!.contains("UI not running"))
    }
}
