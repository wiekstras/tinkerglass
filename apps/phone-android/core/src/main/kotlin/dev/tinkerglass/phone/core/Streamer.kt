package dev.tinkerglass.phone.core

import java.io.IOException
import java.net.InetSocketAddress
import java.net.Socket
import java.net.SocketTimeoutException
import java.security.SecureRandom

interface StreamListener {
    fun onState(state: String)
    fun onInfo(info: Info)
    fun onAu(au: Au)
    fun onStat(stat: Stat)
    fun onRtt(ms: Double)
    fun onPong(pcUs: Long, deviceUs: Long, nowUs: Long) {}
    fun onStamp(seq: Long, tapUs: Long, doneUs: Long, sendUs: Long) {}
    /** The retries ran out ([ReconnectPolicy]); [reason] is the last failure. Nothing is tried again by itself. */
    fun onGaveUp(reason: String) {}
}

class Streamer(
    private val host: String,
    private val port: Int,
    private val http: Boolean,
    private val listener: StreamListener,
    private val pingIntervalNanos: Long = 1_000_000_000L,
    private val httpPing: Boolean = false,
    private val source: Source = Source.AUTO,
    private val policy: ReconnectPolicy = ReconnectPolicy(),
    private val open: (() -> BytePipe)? = null,
) {
    @Volatile private var stopped = false
    @Volatile private var pipe: BytePipe? = null
    private var thread: Thread? = null

    fun start() {
        val t = Thread(::loop, "tg-stream")
        thread = t
        t.start()
    }

    fun stop() {
        stopped = true
        pipe?.close()
        thread?.interrupt()
        thread?.join(2000)
    }

    private fun loop() {
        while (!stopped) {
            listener.onState(if (open != null) "connecting $host" else "connecting $host:$port")
            var why = "the stream ended"
            got = false
            try {
                session()
            } catch (e: IOException) {
                why = e.message ?: e.javaClass.simpleName
            } catch (e: WireException) {
                why = e.message ?: "bad data"
            }
            if (stopped) return
            val wait = policy.next(got)
            if (wait == null) {
                listener.onGaveUp(why)
                return
            }
            listener.onState("$why, retrying (${policy.tries} of ${policy.maxTries})")
            try {
                Thread.sleep(wait)
            } catch (_: InterruptedException) {
                return
            }
        }
    }

    /** The current session delivered video. */
    @Volatile private var got = false

    private fun session() {
        val s = open?.invoke() ?: SocketPipe(host, port)
        pipe = s
        try {
            val nonce = SecureRandom().nextInt().let { if (it == 0) 1 else it }
            val reader = Reader(nonce)
            val httpReader = HttpAuReader()
            if (http) {
                s.write("GET /stream${StreamPlan.of(source, true).query} HTTP/1.1\r\nHost: $host\r\nAccept: */*\r\nConnection: close\r\n\r\n".toByteArray())
            } else {
                s.write(Wire.hello(nonce, StreamPlan.of(source, false).pixfmt))
            }
            if (http && httpPing) startHttpPing(sessionId)
            val buf = ByteArray(64 * 1024)
            val events = ArrayList<Incoming>()
            val frames = ArrayList<Incoming.Frame>()
            var hevc = false
            var lastRx = System.nanoTime()
            var lastPing = 0L
            while (!stopped) {
                val now = System.nanoTime()
                if (!http && now - lastPing > pingIntervalNanos) {
                    s.write(Wire.ping(now / 1000))
                    lastPing = now
                }
                val n = s.read(buf)
                if (n < 0) throw IOException("closed by the goggles")
                if (n == 0) {
                    if (System.nanoTime() - lastRx > 3_000_000_000L) throw IOException("no data for 3 s")
                    continue
                }
                lastRx = System.nanoTime()
                val arrival = lastRx
                if (http) {
                    frames.clear()
                    httpReader.push(buf, 0, n, frames)
                    for (f in frames) {
                        if (!got) {
                            got = true
                            listener.onState("streaming")
                        }
                        listener.onAu(Au(f.data, f.ptsUs, if (f.hevc) Nal.isKeyHevc(f.data) else Nal.isKey(f.data), arrival, hevc = f.hevc))
                    }
                } else {
                    events.clear()
                    reader.push(buf, 0, n, events)
                    for (e in events) {
                        when (e) {
                            is Incoming.InfoRec -> {
                                hevc = e.info.pixfmt == Wire.PIXFMT_HEVC.toLong()
                                listener.onInfo(e.info)
                            }
                            is Incoming.Frame -> {
                                if (!got) {
                                    got = true
                                    listener.onState("streaming")
                                }
                                listener.onAu(Au(e.data, e.ptsUs, if (hevc) Nal.isKeyHevc(e.data) else Nal.isKey(e.data), arrival, e.seq, hevc))
                            }
                            is Incoming.Stamp -> listener.onStamp(e.seq, e.tapUs, e.doneUs, e.sendUs)
                            is Incoming.Pong -> {
                                val nowUs = arrival / 1000
                                listener.onRtt((nowUs - e.pcUs) / 1000.0)
                                listener.onPong(e.pcUs, e.deviceUs, nowUs)
                            }
                            is Incoming.StatRec -> listener.onStat(e.stat)
                            is Incoming.Done -> throw IOException("bridge: ${e.reason}")
                        }
                    }
                }
            }
            if (!http) {
                try {
                    s.write(Wire.quit())
                } catch (_: IOException) {
                }
            }
        } finally {
            sessionId++
            s.close()
            pipe = null
        }
    }

    /** Counts sessions: a /ping sampler (HTTP only) ends when its session does, not only with the streamer. */
    @Volatile private var sessionId = 0

    /** HTTP has no PING: the bridge's /ping gives its clock, sampled like a PONG (the shortest round trip wins in ClockSync). */
    private fun startHttpPing(id: Int) {
        val t = Thread({
            while (!stopped && sessionId == id) {
                try {
                    val c = java.net.URL("http://$host:$port/ping").openConnection() as java.net.HttpURLConnection
                    c.connectTimeout = 1000
                    c.readTimeout = 1000
                    val sent = System.nanoTime() / 1000
                    val body = c.inputStream.use { it.readBytes() }.toString(Charsets.US_ASCII)
                    val now = System.nanoTime() / 1000
                    c.disconnect()
                    val us = Regex("\"us\":(\\d+)").find(body)?.groupValues?.get(1)?.toLongOrNull()
                    if (us != null) listener.onPong(sent, us, now)
                } catch (_: IOException) {
                }
                try {
                    Thread.sleep(pingIntervalNanos / 1_000_000)
                } catch (_: InterruptedException) {
                    return@Thread
                }
            }
        }, "tg-ping")
        t.isDaemon = true
        t.start()
    }
}

interface BytePipe {
    fun write(b: ByteArray)

    fun read(buf: ByteArray): Int

    fun close()
}

class SocketPipe(host: String, port: Int) : BytePipe {
    private val s = Socket()

    init {
        try {
            s.tcpNoDelay = true
            s.receiveBufferSize = 256 * 1024
            s.connect(InetSocketAddress(host, port), 2000)
            s.soTimeout = 1000
        } catch (e: IOException) {
            close()
            throw e
        }
    }

    override fun write(b: ByteArray) {
        s.getOutputStream().write(b)
        s.getOutputStream().flush()
    }

    override fun read(buf: ByteArray): Int = try {
        s.getInputStream().read(buf)
    } catch (_: SocketTimeoutException) {
        0
    }

    override fun close() {
        try {
            s.close()
        } catch (_: IOException) {
        }
    }
}
