package de.skye.skyaudio

import org.json.JSONException
import org.json.JSONObject
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.Inet4Address
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.NetworkInterface
import java.net.SocketTimeoutException
import java.nio.ByteBuffer
import java.nio.ByteOrder

/** [chacha]: Empfänger entschlüsselt ChaCha20-Poly1305 (SKYX), ältere Firmware nur AES-GCM. */
data class FoundDevice(val name: String, val address: String, val httpPort: Int = 80, val audioPort: Int = Protocol.UDP_PORT,
                       val chacha: Boolean = false)

/**
 * Sucht Empfänger. Jede Adresse im eigenen /24 wird einzeln angeschrieben: Das klappt auch dort, wo
 * Broadcast nicht ankommt, also oft im Handy-Hotspot oder in Gäste-WLANs.
 */
object Discovery {
    fun search(extra: List<String> = emptyList(), port: Int = Protocol.UDP_PORT, waitMs: Long = 1200): List<FoundDevice> {
        val found = LinkedHashMap<String, FoundDevice>()
        DatagramSocket(null).use { socket ->
            socket.reuseAddress = true
            socket.bind(InetSocketAddress(0))
            val query = Protocol.queryPacket()

            buildTargets(extra).forEachIndexed { index, target ->
                try {
                    socket.send(DatagramPacket(query, query.size, InetAddress.getByName(target), port))
                } catch (_: java.io.IOException) {
                    // Adresse gerade nicht erreichbar, z. B. Netz gewechselt. Die anderen trotzdem versuchen.
                }
                // Sanft verteilen, 254 Pakete auf einmal würden das WLAN kurz fluten.
                if (index % 16 == 15) Thread.sleep(10)
            }

            val buffer = ByteArray(1024)
            val deadline = System.currentTimeMillis() + waitMs
            while (true) {
                val remaining = deadline - System.currentTimeMillis()
                if (remaining <= 0) break
                socket.soTimeout = remaining.toInt().coerceAtLeast(1)
                val packet = DatagramPacket(buffer, buffer.size)
                try {
                    socket.receive(packet)
                } catch (_: SocketTimeoutException) {
                    break
                }
                parseReply(packet.data, packet.length, packet.address.hostAddress ?: continue)?.let { found[it.address] = it }
            }
        }
        return found.values.sortedBy { it.name }
    }

    internal fun parseReply(data: ByteArray, length: Int, address: String): FoundDevice? {
        if (length <= 4) return null
        val magic = ByteBuffer.wrap(data, 0, 4).order(ByteOrder.LITTLE_ENDIAN).int
        if (magic != Protocol.MAGIC_REPLY) return null
        return try {
            val info = JSONObject(String(data, 4, length - 4, Charsets.UTF_8))
            FoundDevice(
                name = info.optString("name", address),
                address = address,
                httpPort = info.optInt("http", 80),
                audioPort = info.optInt("audio", Protocol.UDP_PORT),
                chacha = info.optJSONArray("ciphers")?.let { list -> (0 until list.length()).any { list.optString(it) == "chacha20" } } == true,
            )
        } catch (_: JSONException) {
            null
        }
    }

    private fun buildTargets(extra: List<String>): List<String> {
        val targets = LinkedHashSet<String>(extra)
        val interfaces = try {
            NetworkInterface.getNetworkInterfaces()?.toList().orEmpty()
        } catch (_: java.net.SocketException) {
            emptyList()
        }
        for (networkInterface in interfaces) {
            val usable = try {
                networkInterface.isUp && !networkInterface.isLoopback
            } catch (_: java.net.SocketException) {
                false
            }
            // Mobilfunk-Schnittstellen haben keine Empfänger; dort wäre die Suche nur Datenverbrauch.
            if (!usable || networkInterface.name.startsWith("rmnet") || networkInterface.name.startsWith("ccmni")) continue

            for (address in networkInterface.inetAddresses.toList().filterIsInstance<Inet4Address>()) {
                val own = address.address
                val prefix = "${own[0].toInt() and 255}.${own[1].toInt() and 255}.${own[2].toInt() and 255}"
                val ownHost = own[3].toInt() and 255
                if (prefix == "192.168.4") targets.add(Protocol.HOTSPOT_ADDRESS)
                for (host in 1..254) if (host != ownHost) targets.add("$prefix.$host")
            }
        }
        return targets.toList()
    }
}
