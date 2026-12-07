package dev.tinkerglass.phone

import dev.tinkerglass.phone.core.Discovery
import dev.tinkerglass.phone.core.Endpoint
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.SocketTimeoutException

class HostProbe(private val hosts: List<String>, private val onResult: (Set<String>) -> Unit) {
    @Volatile private var stopped = false
    private var thread: Thread? = null

    fun start() {
        thread = Thread(::run, "tg-probe").also { it.start() }
    }

    fun stop() {
        stopped = true
        thread?.interrupt()
    }

    private fun run() {
        try {
            DatagramSocket().use { s ->
                s.soTimeout = 100
                val buf = ByteArray(256)
                while (!stopped) {
                    val byAddr = HashMap<String, MutableList<String>>()
                    for (h in hosts) {
                        val host = Endpoint.parse(h).endpoint?.host ?: continue
                        val addr = try { InetAddress.getByName(host) } catch (_: java.io.IOException) { continue }
                        byAddr.getOrPut(addr.hostAddress ?: continue) { ArrayList() }.add(h)
                        try {
                            s.send(DatagramPacket(Discovery.request, Discovery.request.size, addr, Discovery.PORT))
                        } catch (_: java.io.IOException) {
                        }
                    }
                    val online = HashSet<String>()
                    val until = System.nanoTime() + REPLY_WAIT_MS * 1_000_000L
                    while (!stopped && System.nanoTime() < until) {
                        val p = DatagramPacket(buf, buf.size)
                        try {
                            s.receive(p)
                            if (Discovery.parse(buf, p.length) != null) byAddr[p.address.hostAddress]?.let { online.addAll(it) }
                        } catch (_: SocketTimeoutException) {
                        }
                    }
                    if (stopped) break
                    onResult(online)
                    Thread.sleep(ROUND_MS - REPLY_WAIT_MS)
                }
            }
        } catch (_: InterruptedException) {
        } catch (_: java.io.IOException) {
        }
    }

    private companion object {
        const val ROUND_MS = 3_000L
        const val REPLY_WAIT_MS = 1_000L
    }
}
