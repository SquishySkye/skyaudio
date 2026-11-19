package de.skye.skyaudio

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Assume.assumeTrue
import org.junit.Test
import java.net.DatagramSocket
import java.net.InetSocketAddress
import java.nio.ByteBuffer
import java.nio.ByteOrder
import kotlin.math.PI
import kotlin.math.roundToInt
import kotlin.math.sin

class ProtocolTest {
    @Test
    fun headerMatchesWireFormat() {
        val packet = ByteArray(Protocol.HEADER_BYTES + Protocol.PAYLOAD_BYTES)
        Protocol.writeAudioHeader(packet, senderId = 0x01020304, frameIndex = 0x0A0B0C0D)
        val buffer = ByteBuffer.wrap(packet).order(ByteOrder.LITTLE_ENDIAN)
        assertEquals(Protocol.MAGIC_AUDIO, buffer.int)
        assertEquals("SKYA", String(packet, 0, 4))
        assertEquals(1, buffer.get().toInt())      // Version
        assertEquals(0, buffer.get().toInt())      // Audio
        assertEquals(0, buffer.get().toInt())      // S16
        assertEquals(2, buffer.get().toInt())      // Stereo
        assertEquals(48000, buffer.int)
        assertEquals(0x01020304, buffer.int)
        assertEquals(0x0A0B0C0D, buffer.int)
    }

    @Test
    fun stopPacketHasOnlyHeader() {
        val packet = Protocol.stopPacket(7, 480)
        assertEquals(Protocol.HEADER_BYTES, packet.size)
        assertEquals(1, packet[5].toInt())
    }

    @Test
    fun queryIsFourMagicBytes() {
        assertEquals("SKYQ", String(Protocol.queryPacket()))
    }

    @Test
    fun senderIdIsNeverZero() {
        repeat(1000) { assertNotEquals(0, Protocol.newSenderId()) }
    }

    @Test
    fun silenceDetection() {
        val buffer = ByteArray(16)
        assertTrue(Protocol.isSilent(buffer, 0, 16))
        buffer[15] = 1
        assertFalse(Protocol.isSilent(buffer, 0, 16))
        assertTrue(Protocol.isSilent(buffer, 0, 15))
    }

    /** SKYX: ChaCha20-Poly1305 mit eigenem Salt, Header als AAD; Gegenprobe mit der Standard-Umsetzung der JVM. */
    @Test
    fun chachaPacketRoundTrip() {
        val packet = ByteArray(Protocol.HEADER_BYTES + Protocol.PAYLOAD_BYTES) { (it * 5).toByte() }
        Protocol.writeAudioHeader(packet, 0x4321, 480)
        val sealer = PacketSealer("geheim123", chacha = true)
        val out = ByteArray(packet.size + PacketSealer.OVERHEAD)
        val length = sealer.seal(packet, packet.size, out)
        assertEquals(PacketSealer.MAGIC_ENCRYPTED_CHACHA, ByteBuffer.wrap(out).order(ByteOrder.LITTLE_ENDIAN).int)
        val spec = javax.crypto.spec.PBEKeySpec("geheim123".toCharArray(), PacketSealer.CHACHA_KEY_SALT.toByteArray(), PacketSealer.KEY_ITERATIONS, 256)
        val key = javax.crypto.spec.SecretKeySpec(javax.crypto.SecretKeyFactory.getInstance("PBKDF2WithHmacSHA256").generateSecret(spec).encoded, "ChaCha20")
        val cipher = PacketSealer.chachaCipher()
        cipher.init(javax.crypto.Cipher.DECRYPT_MODE, key, javax.crypto.spec.IvParameterSpec(out.copyOfRange(20, 32)))
        cipher.updateAAD(out, 0, 20)
        val plain = cipher.doFinal(out, 32, length - 32)
        assertTrue(plain.contentEquals(packet.copyOfRange(20, packet.size)))
    }

    /** Verschlüsseltes Paket: Aufbau stimmt, lässt sich mit demselben Passwort öffnen, Manipulation fällt auf. */
    @Test
    fun sealedPacketRoundTrip() {
        val packet = ByteArray(Protocol.HEADER_BYTES + Protocol.PAYLOAD_BYTES) { (it * 7).toByte() }
        Protocol.writeAudioHeader(packet, 0x1234, 960)
        val sealer = PacketSealer("geheim123")
        val out = ByteArray(packet.size + PacketSealer.OVERHEAD)
        val length = sealer.seal(packet, packet.size, out)
        assertEquals(packet.size + PacketSealer.OVERHEAD, length)
        assertEquals(PacketSealer.MAGIC_ENCRYPTED, ByteBuffer.wrap(out).order(ByteOrder.LITTLE_ENDIAN).int)
        // PCM darf nicht im Klartext drinstehen.
        assertFalse(out.copyOfRange(32, 64).contentEquals(packet.copyOfRange(20, 52)))

        // Gegenprobe wie im Empfänger: gleicher Schlüssel, Header als AAD.
        val spec = javax.crypto.spec.PBEKeySpec("geheim123".toCharArray(), PacketSealer.KEY_SALT.toByteArray(), PacketSealer.KEY_ITERATIONS, 256)
        val key = javax.crypto.spec.SecretKeySpec(javax.crypto.SecretKeyFactory.getInstance("PBKDF2WithHmacSHA256").generateSecret(spec).encoded, "AES")
        fun open(data: ByteArray): ByteArray? = try {
            val cipher = javax.crypto.Cipher.getInstance("AES/GCM/NoPadding")
            cipher.init(javax.crypto.Cipher.DECRYPT_MODE, key, javax.crypto.spec.GCMParameterSpec(128, data, 20, 12))
            cipher.updateAAD(data, 0, 20)
            cipher.doFinal(data, 32, length - 32)
        } catch (_: javax.crypto.AEADBadTagException) { null }
        val plain = open(out)!!
        assertTrue(plain.contentEquals(packet.copyOfRange(20, packet.size)))
        val tampered = out.copyOf().also { it[40] = (it[40].toInt() xor 1).toByte() }
        assertNull("Manipulierte Daten wurden angenommen", open(tampered))
        val tamperedHeader = out.copyOf().also { it[16] = (it[16].toInt() xor 1).toByte() }  // frameIndex
        assertNull("Manipulierter Header wurde angenommen", open(tamperedHeader))

        // Zwei Pakete nie mit derselben Nonce.
        val second = ByteArray(out.size)
        sealer.seal(packet, packet.size, second)
        assertFalse(out.copyOfRange(20, 32).contentEquals(second.copyOfRange(20, 32)))
    }

    @Test
    fun replyParsing() {
        val json = """{"name":"Küche","http":80,"audio":7355}""".toByteArray()
        val data = "SKYR".toByteArray() + json
        val device = Discovery.parseReply(data, data.size, "192.168.4.1")!!
        assertEquals("Küche", device.name)
        assertEquals("192.168.4.1", device.address)
        assertNull(Discovery.parseReply("SKYRkaputt".toByteArray(), 10, "1.2.3.4"))
        assertNull(Discovery.parseReply("XXXX{}".toByteArray(), 6, "1.2.3.4"))
        assertNull(Discovery.parseReply("SKY".toByteArray(), 3, "1.2.3.4"))
    }

    @Test
    fun statusParsing() {
        val status = DeviceApi.parseStatus(
            """{"name":"Küche","volume":0.42,"muted":true,"wifi":{"mode":"ap","apSsid":"SkyAudio-A1B2"},
               "stream":{"state":"playing","rate":48000,"fillMs":78.0,"targetMs":80.0,"underruns":3}}""",
        )
        assertEquals(42, status.volume)
        assertTrue(status.muted)
        assertEquals("Hotspot SkyAudio-A1B2", status.wifiText)
        assertEquals("playing", status.streamState)
    }

    /**
     * Echter Ablauf gegen den Simulator: Geräte-Suche, dann 8 s Ton über dieselbe Schleife wie auf dem Handy.
     * Läuft nur, wenn tools/test_android_sender.sh die Adresse setzt.
     */
    @Test
    fun liveAgainstSimulator() {
        val port = System.getenv("SKYAUDIO_SIM_PORT")?.toIntOrNull()
        assumeTrue("Kein Simulator angegeben", port != null)

        val found = Discovery.search(listOf("127.0.0.1"), port!!)
        assertTrue("Suche fand den Simulator nicht: $found", found.any { it.address == "127.0.0.1" && it.name == "Simulator" })

        // Mit SKYAUDIO_SIM_KEY läuft der Simulator mit Audio-Passwort; dann muss die App verschlüsseln.
        val key = System.getenv("SKYAUDIO_SIM_KEY").orEmpty()
        DatagramSocket().use { socket ->
            val pump = PacketPump(socket, sealer = if (key.isEmpty()) null else PacketSealer(key))
            pump.target = InetSocketAddress("127.0.0.1", port)
            var frame = 0L
            val totalFrames = 8L * Protocol.SAMPLE_RATE
            val start = System.nanoTime()
            pump.run { buffer, offset, length ->
                if (frame >= totalFrames) return@run 0
                // AudioRecord blockiert, bis Daten da sind. Das muss die Attrappe nachbilden.
                val due = start + frame * 1_000_000_000L / Protocol.SAMPLE_RATE
                val wait = due - System.nanoTime()
                if (wait > 0) Thread.sleep(wait / 1_000_000L)
                for (i in 0 until length / Protocol.BYTES_PER_FRAME) {
                    val sample = (32767 * 0.5 * sin(2 * PI * 1000 * (frame + i) / Protocol.SAMPLE_RATE)).roundToInt()
                    val position = offset + i * Protocol.BYTES_PER_FRAME
                    buffer[position] = sample.toByte()
                    buffer[position + 1] = (sample shr 8).toByte()
                    buffer[position + 2] = sample.toByte()
                    buffer[position + 3] = (sample shr 8).toByte()
                }
                frame += length / Protocol.BYTES_PER_FRAME
                length
            }
            assertTrue("Zu wenige Pakete: ${pump.packetsSent}", pump.packetsSent > 1500)
        }
    }

    @Test
    fun longSilencePausesSending() {
        DatagramSocket().use { socket ->
            val pump = PacketPump(socket)
            pump.target = InetSocketAddress("127.0.0.1", 9)
            var reads = 0
            val maxReads = 3 * Protocol.SAMPLE_RATE / Protocol.FRAMES_PER_PACKET + 100
            pump.run { _, _, length -> if (++reads > maxReads) 0 else length }
            // Nach 3 s Stille (1200 Pakete) kommt nichts mehr, auch wenn weiter gelesen wird. Plus Stop-Paket.
            assertEquals(1200L, pump.packetsSent)
        }
    }

    // Verbindungswächter: Ein falscher Empfänger antwortet 1 s lang mit SKYF und schweigt dann. Die Pumpe sendet
    // weiter Ton und muss nach etwa 4 s genau einmal onLinkLost melden.
    @Test
    fun linkLossIsReportedOnce() {
        DatagramSocket(0, java.net.InetAddress.getLoopbackAddress()).use { receiver ->
            DatagramSocket().use { socket ->
                val senderId = 0x1234567
                val pump = PacketPump(socket, senderId = senderId)
                pump.target = InetSocketAddress(java.net.InetAddress.getLoopbackAddress(), receiver.localPort)
                val lost = java.util.concurrent.atomic.AtomicInteger()
                val start = System.currentTimeMillis()
                var lostAfterMs = 0L
                pump.onLinkLost = { lostAfterMs = System.currentTimeMillis() - start; lost.incrementAndGet() }

                val answering = Thread {
                    receiver.soTimeout = 200
                    val buffer = ByteArray(2048)
                    var lastReply = 0L
                    while (System.currentTimeMillis() - start < 1000) {
                        val packet = java.net.DatagramPacket(buffer, buffer.size)
                        try { receiver.receive(packet) } catch (_: java.net.SocketTimeoutException) { continue }
                        if (System.currentTimeMillis() - lastReply < 300) continue
                        lastReply = System.currentTimeMillis()
                        val reply = ByteBuffer.allocate(12).order(ByteOrder.LITTLE_ENDIAN)
                            .putInt(Protocol.MAGIC_FEEDBACK).put(1).put(1).put(0).put(16).putInt(senderId).array()
                        receiver.send(java.net.DatagramPacket(reply, reply.size, packet.socketAddress))
                    }
                }.apply { start() }

                // 7 s lauter Ton (kein Stille-Stopp), damit nach dem Schweigen weiter Audio rausgeht.
                val until = start + 7000
                pump.run { buffer, offset, length ->
                    if (System.currentTimeMillis() > until) return@run 0
                    for (i in 0 until length / 2) {
                        val sample = (8000 * sin(i * 0.05)).roundToInt()
                        buffer[offset + 2 * i] = sample.toByte()
                        buffer[offset + 2 * i + 1] = (sample shr 8).toByte()
                    }
                    Thread.sleep(2)
                    length
                }
                answering.join()
                assertEquals(1, lost.get())
                assertTrue("gemeldet nach $lostAfterMs ms", lostAfterMs in 4500..6500)
            }
        }
    }
}
