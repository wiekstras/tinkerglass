package dev.tinkerglass.phone.core

import java.io.ByteArrayOutputStream
import java.io.IOException

object UsbIds {
    const val VID = 0x2ca3
    const val PID = 0x20
    const val CLASS = 0xff
    const val SUBCLASS = 0x54
    const val CONTROL0 = 1
    const val VIDEO = 3
}

class ControlReply(val id: Int, val code: Int, val message: String)

object ControlProto {
    const val MAGIC = 0x54
    const val VERSION = 1
    const val HEADER = 8
    const val PAYLOAD_MAX = 16384
    const val ROLE_PC_APP = 2
    const val PROTOCOL_V1 = 1
    const val CODE_OK = 0
    const val CODE_ALREADY_RUNNING = 5

    fun frame(payload: ByteArray): ByteArray {
        val out = ByteArray(HEADER + payload.size)
        out[0] = MAGIC.toByte()
        out[1] = VERSION.toByte()
        val n = payload.size
        out[4] = n.toByte(); out[5] = (n ushr 8).toByte(); out[6] = (n ushr 16).toByte(); out[7] = (n ushr 24).toByte()
        payload.copyInto(out, HEADER)
        return out
    }

    fun hello(client: String): ByteArray =
        frame(Pb().msg(1, Pb().varint(1, ROLE_PC_APP.toLong()).varint(2, PROTOCOL_V1.toLong()).str(3, client)).bytes())

    fun launch(id: Int, entry: String, args: List<String>, replace: Boolean, readyMs: Int): ByteArray {
        val l = Pb().str(1, entry)
        for (a in args) l.str(2, a)
        if (replace) l.varint(3, 1)
        l.varint(4, readyMs.toLong())
        return frame(Pb().msg(2, Pb().varint(1, id.toLong()).msg(2, l)).bytes())
    }

    sealed class Server {
        object Welcome : Server()
        class Response(val reply: ControlReply) : Server()
        object Other : Server()
    }

    fun parse(payload: ByteArray): Server {
        var server: Server = Server.Other
        Pb.fields(payload) { f, _, bytes ->
            if (f == 1) server = Server.Welcome
            if (f == 2 && bytes != null) {
                var id = 0
                var code = 0
                var msg = ""
                Pb.fields(bytes) { g, v, b ->
                    when (g) {
                        1 -> id = v.toInt()
                        2 -> code = v.toInt()
                        3 -> msg = b?.toString(Charsets.UTF_8) ?: ""
                    }
                }
                server = Server.Response(ControlReply(id, code, msg))
            }
        }
        return server
    }
}

class FrameReader {
    private var buf = ByteArray(0)

    fun push(chunk: ByteArray, len: Int): List<ByteArray> {
        buf = buf + chunk.copyOf(len)
        val out = ArrayList<ByteArray>()
        while (true) {
            if (buf.isNotEmpty() && (buf[0].toInt() and 0xff) != ControlProto.MAGIC) { buf = ByteArray(0); break }
            if (buf.size < ControlProto.HEADER) break
            val n = (buf[4].toInt() and 0xff) or ((buf[5].toInt() and 0xff) shl 8) or ((buf[6].toInt() and 0xff) shl 16) or ((buf[7].toInt() and 0xff) shl 24)
            if (buf[1].toInt() != ControlProto.VERSION || n < 0 || n > ControlProto.PAYLOAD_MAX) { buf = ByteArray(0); break }
            if (buf.size < ControlProto.HEADER + n) break
            out.add(buf.copyOfRange(ControlProto.HEADER, ControlProto.HEADER + n))
            buf = buf.copyOfRange(ControlProto.HEADER + n, buf.size)
        }
        return out
    }
}

class Pb {
    private val o = ByteArrayOutputStream()

    private fun raw(v: Long) {
        var x = v
        while (x and 0x7fL.inv() != 0L) { o.write(((x and 0x7f) or 0x80).toInt()); x = x ushr 7 }
        o.write(x.toInt())
    }

    fun varint(field: Int, v: Long): Pb { raw((field shl 3).toLong()); raw(v); return this }

    fun bytes(field: Int, b: ByteArray): Pb { raw(((field shl 3) or 2).toLong()); raw(b.size.toLong()); o.write(b); return this }

    fun str(field: Int, s: String): Pb = bytes(field, s.toByteArray(Charsets.UTF_8))

    fun msg(field: Int, m: Pb): Pb = bytes(field, m.bytes())

    fun bytes(): ByteArray = o.toByteArray()

    companion object {
        fun fields(b: ByteArray, each: (field: Int, varint: Long, bytes: ByteArray?) -> Unit) {
            var i = 0
            fun rd(): Long {
                var r = 0L
                var shift = 0
                while (true) {
                    if (i >= b.size) throw IOException("truncated message")
                    val c = b[i++].toInt() and 0xff
                    r = r or ((c and 0x7f).toLong() shl shift)
                    if (c < 0x80) return r
                    shift += 7
                }
            }
            while (i < b.size) {
                val key = rd()
                val f = (key ushr 3).toInt()
                when ((key and 7).toInt()) {
                    0 -> each(f, rd(), null)
                    2 -> { val n = rd().toInt(); if (n < 0 || i + n > b.size) throw IOException("truncated message"); each(f, 0, b.copyOfRange(i, i + n)); i += n }
                    1 -> i += 8
                    5 -> i += 4
                    else -> throw IOException("bad wire type")
                }
            }
        }
    }
}

object UsbStart {
    fun launchBridge(control: BytePipe, client: String) {
        val fr = ArrayDeque<ByteArray>() to FrameReader()
        control.write(ControlProto.hello(client))
        await(control, fr) { it is ControlProto.Server.Welcome }
        control.write(ControlProto.launch(1, "screencast", listOf("usb"), true, 5000))
        val r = await(control, fr) { it is ControlProto.Server.Response && it.reply.id == 1 } as ControlProto.Server.Response
        if (r.reply.code != ControlProto.CODE_OK && r.reply.code != ControlProto.CODE_ALREADY_RUNNING)
            throw IOException("goggles refused Screen Cast: ${r.reply.message.ifEmpty { "code ${r.reply.code}" }}")
    }

    private fun await(p: BytePipe, fr: Pair<ArrayDeque<ByteArray>, FrameReader>, want: (ControlProto.Server) -> Boolean): ControlProto.Server {
        val (pending, reader) = fr
        val buf = ByteArray(ControlProto.PAYLOAD_MAX + ControlProto.HEADER)
        val until = System.nanoTime() + 8_000_000_000L
        while (System.nanoTime() < until) {
            while (pending.isNotEmpty()) {
                val m = ControlProto.parse(pending.removeFirst())
                if (want(m)) return m
            }
            val n = p.read(buf)
            if (n < 0) throw IOException("control link closed")
            pending.addAll(reader.push(buf, n))
        }
        throw IOException("goggles did not answer on USB: are the mods running?")
    }
}
