package dev.tinkerglass.phone

import android.app.PendingIntent
import android.content.Context
import android.content.Intent
import android.hardware.usb.UsbConstants
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection
import android.hardware.usb.UsbEndpoint
import android.hardware.usb.UsbInterface
import android.hardware.usb.UsbManager
import android.os.Build
import dev.tinkerglass.phone.core.BytePipe
import dev.tinkerglass.phone.core.UsbIds
import dev.tinkerglass.phone.core.UsbStart
import java.io.IOException

class UsbGoggles(private val context: Context) {
    private val usb = context.getSystemService(Context.USB_SERVICE) as UsbManager

    fun device(): UsbDevice? = usb.deviceList.values.firstOrNull { it.vendorId == UsbIds.VID && it.productId == UsbIds.PID }

    fun permitted(d: UsbDevice) = usb.hasPermission(d)

    fun askPermission(d: UsbDevice) {
        val flags = if (Build.VERSION.SDK_INT >= 31) PendingIntent.FLAG_MUTABLE else 0
        val pi = PendingIntent.getBroadcast(context, 0, Intent(ACTION_PERMISSION).setPackage(context.packageName), flags)
        usb.requestPermission(d, pi)
    }

    fun open(): BytePipe {
        val d = device() ?: throw IOException("goggles not on USB")
        if (!usb.hasPermission(d)) throw IOException("USB permission not granted")
        val conn = usb.openDevice(d) ?: throw IOException("cannot open the goggles' USB")
        try {
            val video = Bulk.claim(conn, find(d, UsbIds.VIDEO) ?: throw IOException("goggles are not in the tinkerglass USB mode"))
            val control = Bulk.claim(conn, find(d, UsbIds.CONTROL0) ?: throw IOException("no control interface"))
            try {
                UsbStart.launchBridge(control, "tinkerglass-phone")
            } finally {
                control.release()
            }
            return object : BytePipe by video {
                override fun close() {
                    video.release()
                    conn.close()
                }
            }
        } catch (e: IOException) {
            conn.close()
            throw e
        }
    }

    private fun find(d: UsbDevice, protocol: Int): UsbInterface? = (0 until d.interfaceCount).map { d.getInterface(it) }.firstOrNull {
        it.interfaceClass == UsbIds.CLASS && it.interfaceSubclass == UsbIds.SUBCLASS && it.interfaceProtocol == protocol
    }

    private class Bulk(private val conn: UsbDeviceConnection, private val iface: UsbInterface, private val input: UsbEndpoint, private val output: UsbEndpoint) : BytePipe {
        @Volatile private var closed = false

        override fun write(b: ByteArray) {
            var off = 0
            while (off < b.size) {
                val n = conn.bulkTransfer(output, b, off, b.size - off, 1000)
                if (n < 0) throw IOException("USB write failed")
                off += n
            }
        }

        override fun read(buf: ByteArray): Int {
            if (closed) return -1
            val n = conn.bulkTransfer(input, buf, buf.size, 1000)
            return if (n < 0) (if (closed) -1 else 0) else n
        }

        fun release() {
            closed = true
            conn.releaseInterface(iface)
        }

        override fun close() = release()

        companion object {
            fun claim(conn: UsbDeviceConnection, iface: UsbInterface): Bulk {
                if (!conn.claimInterface(iface, true)) throw IOException("the goggles' USB interface is in use")
                var input: UsbEndpoint? = null
                var output: UsbEndpoint? = null
                for (i in 0 until iface.endpointCount) {
                    val e = iface.getEndpoint(i)
                    if (e.type != UsbConstants.USB_ENDPOINT_XFER_BULK) continue
                    if (e.direction == UsbConstants.USB_DIR_IN) input = e else output = e
                }
                if (input == null || output == null) throw IOException("no bulk endpoints")
                return Bulk(conn, iface, input, output)
            }
        }
    }

    companion object {
        const val ACTION_PERMISSION = "dev.tinkerglass.phone.USB_PERMISSION"
        const val HOST = "usb"
    }
}
