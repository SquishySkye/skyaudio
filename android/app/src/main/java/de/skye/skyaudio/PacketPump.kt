package de.skye.skyaudio

import java.io.IOException
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetSocketAddress

/**
 * Liest PCM aus einer Quelle und schickt es gleichmäßig als Pakete. Ohne Android-Abhängigkeit, damit der
 * JVM-Test genau diese Schleife gegen den Simulator laufen lassen kann.
 *
 * Eine Quelle liefert blockierend immer ein ganzes Paket (0 oder negativ = Ende).
 */
class PacketPump(
    private val socket: DatagramSocket,
    private val senderId: Int = Protocol.newSenderId(),
    private val sampleRate: Int = Protocol.SAMPLE_RATE,
    /** null = unverschlüsselt. Sonst geht jedes Paket (auch das Stop) als SKYE-Paket hinaus. */
    private val sealer: PacketSealer? = null,
    /** Gleichbleibende Gerätekennung und Name fürs Hello (Lautstärke und Vorrang je Gerät am Empfänger). */
    private val deviceId: Long = 0L,
    private val deviceName: String = "",
) {
    private val sealed = ByteArray(Protocol.HEADER_BYTES + Protocol.MAX_PACK * Protocol.PAYLOAD_BYTES + PacketSealer.OVERHEAD)

    /** Paketfaktor laut Gerät (SKYF-Rückmeldung): 2 = zwei Blöcke je Paket, halb so viele Funkübertragungen. */
    @Volatile var packMultiplier = 1
        private set
    @Volatile var target: InetSocketAddress? = null
    @Volatile var stopRequested = false
    @Volatile var packetsSent = 0L
        private set

    /**
     * Verbindungswächter: Das Gerät schickt jede Sekunde ein SKYF. Bleibt es [LINK_LOSS_MS] lang aus, obwohl wir Ton
     * schicken, ist die Funkverbindung weg (außer Reichweite, Akku leer). Dann einmal [onLinkLost] (aus dem
     * Rückmelde-Thread), damit der Dienst laufende Musik und Videos pausiert. Wieder Rückmeldung = wieder scharf.
     */
    @Volatile var onLinkLost: (() -> Unit)? = null
    /** Empfänger bittet um Pause, weil ein anderes Gerät Vorrang hat (aus dem Rückmelde-Thread). */
    @Volatile var onPauseRequest: (() -> Unit)? = null
    private var lastHelloMs = 0L
    private var lastPauseMs = 0L
    @Volatile private var lastAudioMs = 0L
    // Beginn des laufenden Tonstücks (nach mehr als AUDIO_GAP_MS ohne Ton). War das Gerät da schon still, schläft
    // es (Akku-Tiefschlaf): kein Verbindungsverlust, nicht pausieren, sonst schläft es nach dem Aufwachen gleich wieder.
    @Volatile private var audioRunStartMs = 0L
    @Volatile private var lastFeedbackMs = 0L   // 0 = vom Gerät noch keine Rückmeldung (ältere Firmware: nie)

    private var frameIndex = 0

    fun run(readPacket: (ByteArray, Int, Int) -> Int) {
        val packet = ByteArray(Protocol.HEADER_BYTES + Protocol.MAX_PACK * Protocol.PAYLOAD_BYTES)
        val intervalNanos = Protocol.FRAMES_PER_PACKET * 1_000_000_000L / sampleRate
        val listener = Thread({ listenForFeedback() }, "SkyAudio-Rückmeldung").apply { isDaemon = true; start() }
        var nextDue = System.nanoTime()
        var silentPackets = 0L
        val silentLimit = SILENCE_BEFORE_PAUSE_SECONDS * sampleRate / Protocol.FRAMES_PER_PACKET

        while (!stopRequested) {
            // Bei Faktor 2 zwei Blöcke hintereinander in dasselbe Paket lesen.
            var read = 0
            val blocks = packMultiplier
            for (block in 0 until blocks) {
                val got = readPacket(packet, Protocol.HEADER_BYTES + read, Protocol.PAYLOAD_BYTES)
                if (got <= 0) break
                read += got
            }
            if (read <= 0) break

            // Beim Abgreifen liefert Android auch Stille durchgehend. Nach ein paar Sekunden hören wir mit
            // dem Senden auf: Das spart Akku, und der Empfänger geht in den Ruhezustand.
            silentPackets = if (Protocol.isSilent(packet, Protocol.HEADER_BYTES, read)) silentPackets + 1 else 0
            if (silentPackets < silentLimit) {
                Protocol.writeAudioHeader(packet, senderId, frameIndex, sampleRate)
                send(packet, Protocol.HEADER_BYTES + read)
                // Alle 2 s sagen, wer wir sind (nur während Ton läuft; ältere Firmware ignoriert es)
                val nowMs = System.currentTimeMillis()
                if (deviceId != 0L && nowMs - lastHelloMs >= Protocol.HELLO_INTERVAL_MS) {
                    lastHelloMs = nowMs
                    val hello = Protocol.helloPacket(senderId, frameIndex, deviceId, deviceName, sampleRate)
                    send(hello, hello.size)
                }
            }
            frameIndex += read / Protocol.BYTES_PER_FRAME

            // AudioRecord liefert schubweise. Die Schübe auf ein Paket je 2,5 ms verteilen, außer wir hängen hinterher.
            nextDue += intervalNanos * (read / Protocol.PAYLOAD_BYTES).coerceAtLeast(1)
            val now = System.nanoTime()
            val wait = nextDue - now
            if (wait > 0) {
                Thread.sleep(wait / 1_000_000L, (wait % 1_000_000L).toInt())
            } else if (wait < -MAX_LAG_NANOS) {
                nextDue = now
            }
        }
        sendStop()
        listener.interrupt()
    }

    // Rückmeldungen auf demselben Socket. Nur vom aktuellen Ziel, damit Fremde die Paketgröße nicht verstellen.
    private fun listenForFeedback() {
        val buffer = ByteArray(64)
        try {
            socket.soTimeout = 200
        } catch (_: java.net.SocketException) {
            return
        }
        var linkDown = false
        while (!stopRequested && !socket.isClosed) {
            // Ausgelöst nur, wenn nach der letzten Rückmeldung noch Ton rausging: Stille sendet die Pumpe gar nicht.
            val feedbackAt = lastFeedbackMs
            val answeredAtStart = audioRunStartMs - feedbackAt < LINK_LOSS_MS  // sonst schläft das Gerät nur
            if (!linkDown && feedbackAt > 0 && answeredAtStart && lastAudioMs > feedbackAt &&
                System.currentTimeMillis() - feedbackAt > LINK_LOSS_MS) {
                linkDown = true
                runCatching { onLinkLost?.invoke() }
            }

            val packet = DatagramPacket(buffer, buffer.size)
            try {
                socket.receive(packet)
            } catch (_: java.net.SocketTimeoutException) {
                continue
            } catch (_: IOException) {
                return
            }
            if (packet.address != target?.address) continue
            if (Protocol.isPauseRequest(packet.data, packet.length, senderId)) {
                // Der Empfänger schickt die Bitte dreifach; einmal reagieren genügt
                val nowMs = System.currentTimeMillis()
                if (nowMs - lastPauseMs > 1000) {
                    lastPauseMs = nowMs
                    runCatching { onPauseRequest?.invoke() }
                }
                continue
            }
            val ranges = Protocol.parseNack(packet.data, packet.length, senderId)
            if (ranges != null) {
                resend(ranges)
                continue
            }
            Protocol.parseFeedback(packet.data, packet.length, senderId)?.let {
                packMultiplier = it
                lastFeedbackMs = System.currentTimeMillis()
                linkDown = false
            }
        }
    }

    // Verlauf der gesendeten Pakete (fertig verschlüsselt) für Nachforderungen (SKYN) des Geräts.
    private class SentPacket(var firstFrame: Int = 0, var frames: Int = 0, var length: Int = 0, val data: ByteArray = ByteArray(1500))
    private val history = Array(HISTORY_PACKETS) { SentPacket() }
    private var historyNext = 0

    private fun send(data: ByteArray, length: Int) {
        val destination = target ?: return
        try {
            val wire: ByteArray
            val wireLength: Int
            if (sealer != null) {
                wireLength = sealer.seal(data, length, sealed)
                wire = sealed
            } else {
                wireLength = length
                wire = data
            }
            socket.send(DatagramPacket(wire, wireLength, destination))
            packetsSent++
            // Nur Audiopakete (Typ 0) zählen und für Nachforderungen aufheben; Hello und Stop nicht
            if (length > Protocol.HEADER_BYTES && data[5].toInt() == 0) {
                val sentAt = System.currentTimeMillis()
                if (sentAt - lastAudioMs > AUDIO_GAP_MS) audioRunStartMs = sentAt
                lastAudioMs = sentAt
                synchronized(history) {
                    val slot = history[historyNext]
                    historyNext = (historyNext + 1) % HISTORY_PACKETS
                    slot.firstFrame = java.nio.ByteBuffer.wrap(data, 16, 4).order(java.nio.ByteOrder.LITTLE_ENDIAN).int
                    slot.frames = (length - Protocol.HEADER_BYTES) / Protocol.BYTES_PER_FRAME
                    slot.length = wireLength
                    System.arraycopy(wire, 0, slot.data, 0, wireLength)
                }
            }
        } catch (_: IOException) {
            // Netz gerade weg (z. B. WLAN-Wechsel). Es geht weiter, sobald es wieder da ist.
        }
    }

    private fun sendStop() {
        val stop = Protocol.stopPacket(senderId, frameIndex, sampleRate)
        send(stop, stop.size)
    }

    // Alle gespeicherten Pakete, die sich mit einer gemeldeten Lücke überschneiden, erneut schicken.
    private fun resend(ranges: List<Pair<Int, Int>>) {
        val destination = target ?: return
        synchronized(history) {
            for ((start, frames) in ranges) {
                for (slot in history) {
                    if (slot.length == 0) continue
                    val begins = slot.firstFrame - start              // Int-Überlauf rechnet wie im Gerät
                    val ends = slot.firstFrame + slot.frames - start
                    if (ends > 0 && begins < frames) {
                        try {
                            socket.send(DatagramPacket(slot.data, slot.length, destination))
                        } catch (_: IOException) {
                            return
                        }
                    }
                }
            }
        }
    }

    private companion object {
        const val HISTORY_PACKETS = 512  // ~1,3 s
        const val SILENCE_BEFORE_PAUSE_SECONDS = 3
        const val MAX_LAG_NANOS = 100_000_000L
        const val LINK_LOSS_MS = 4000L  // 4 verpasste SKYF: einzelne Verluste bei schwachem Funk lösen nichts aus
        const val AUDIO_GAP_MS = 1000L  // so lange ohne Ton = neues Tonstück (Pause, Wiedergabe angehalten)
    }
}
