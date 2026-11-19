package de.skye.skyaudio

import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * SkyAudio-Netzwerkprotokoll (siehe docs/PROTOKOLL.md). Bewusst ohne Android-Abhängigkeiten,
 * damit die JVM-Tests dieselben Zeilen prüfen, die auch auf dem Handy laufen.
 */
object Protocol {
    const val UDP_PORT = 7355
    const val SAMPLE_RATE = 48000
    const val FRAMES_PER_PACKET = 120       // 2,5 ms
    const val BYTES_PER_FRAME = 4           // 16 Bit Stereo
    const val PAYLOAD_BYTES = FRAMES_PER_PACKET * BYTES_PER_FRAME
    const val HEADER_BYTES = 20
    const val HOTSPOT_ADDRESS = "192.168.4.1"

    const val MAGIC_AUDIO = 0x41594B53      // "SKYA"
    const val MAGIC_QUERY = 0x51594B53      // "SKYQ"
    const val MAGIC_REPLY = 0x52594B53      // "SKYR"
    const val MAGIC_FEEDBACK = 0x46594B53   // "SKYF": Gerät meldet Paketfaktor (1 = klein, 2 = doppelt groß)
    const val MAX_PACK = 2
    const val MAGIC_NACK = 0x4E594B53       // "SKYN": Gerät fordert fehlende Pakete nach
    const val MAGIC_CONTROL = 0x43594B53    // "SKYC": Gerät bittet um Pause (ein anderes hat Vorrang)
    const val CONTROL_PAUSE = 1
    const val NAME_BYTES = 32
    const val HELLO_INTERVAL_MS = 2000L

    /** true, wenn das Paket eine Pausenbitte an [senderId] ist. */
    fun isPauseRequest(data: ByteArray, length: Int, senderId: Int): Boolean {
        if (length < 12) return false
        val buffer = ByteBuffer.wrap(data, 0, length).order(ByteOrder.LITTLE_ENDIAN)
        return buffer.getInt(0) == MAGIC_CONTROL && buffer.getInt(8) == senderId && data[5].toInt() == CONTROL_PAUSE
    }

    /**
     * Hello: Gerätekennung (bleibt über Neustarts gleich) und Name, damit der Empfänger Lautstärke und Vorrang
     * je Gerät zuordnen kann. Gleicher Kopf wie Audio (Typ 2), wird also mit Passwort mitverschlüsselt.
     */
    fun helloPacket(senderId: Int, frameIndex: Int, deviceId: Long, name: String, sampleRate: Int = SAMPLE_RATE): ByteArray {
        val packet = ByteArray(HEADER_BYTES + 8 + NAME_BYTES)
        writeHeader(packet, TYPE_HELLO, senderId, frameIndex, sampleRate)
        ByteBuffer.wrap(packet, HEADER_BYTES, 8).order(ByteOrder.LITTLE_ENDIAN).putLong(deviceId)
        // UTF-8, höchstens 32 Byte, ohne ein Zeichen mittendrin abzuschneiden
        var cut = name.length
        var bytes = name.toByteArray(Charsets.UTF_8)
        while (bytes.size > NAME_BYTES && cut > 0) bytes = name.substring(0, --cut).toByteArray(Charsets.UTF_8)
        System.arraycopy(bytes, 0, packet, HEADER_BYTES + 8, bytes.size)
        return packet
    }

    /** Lücken (erster Frame, Anzahl) aus einer Nachforderung an [senderId]; sonst null. */
    fun parseNack(data: ByteArray, length: Int, senderId: Int): List<Pair<Int, Int>>? {
        if (length < 12) return null
        val buffer = ByteBuffer.wrap(data, 0, length).order(ByteOrder.LITTLE_ENDIAN)
        if (buffer.getInt(0) != MAGIC_NACK || buffer.getInt(8) != senderId) return null
        val count = data[5].toInt()
        if (count !in 1..8 || length < 12 + count * 8) return null
        return (0 until count).map { buffer.getInt(12 + it * 8) to buffer.getInt(16 + it * 8) }
    }

    /** Paketfaktor aus einer Rückmeldung, wenn sie an [senderId] gerichtet ist; sonst null. */
    fun parseFeedback(data: ByteArray, length: Int, senderId: Int): Int? {
        if (length < 12) return null
        val buffer = ByteBuffer.wrap(data, 0, length).order(ByteOrder.LITTLE_ENDIAN)
        if (buffer.getInt(0) != MAGIC_FEEDBACK || buffer.getInt(8) != senderId) return null
        val multiplier = data[5].toInt()
        return if (multiplier in 1..MAX_PACK) multiplier else null
    }
    private const val VERSION: Byte = 1
    private const val TYPE_AUDIO: Byte = 0
    private const val TYPE_STOP: Byte = 1
    private const val TYPE_HELLO: Byte = 2
    private const val FORMAT_S16: Byte = 0
    private const val CHANNELS: Byte = 2

    /** Schreibt den Paketkopf an den Anfang von [target]. */
    private fun writeHeader(target: ByteArray, type: Byte, senderId: Int, frameIndex: Int, sampleRate: Int) {
        ByteBuffer.wrap(target).order(ByteOrder.LITTLE_ENDIAN).apply {
            putInt(MAGIC_AUDIO)
            put(VERSION)
            put(type)
            put(FORMAT_S16)
            put(CHANNELS)
            putInt(sampleRate)
            putInt(senderId)
            putInt(frameIndex)
        }
    }

    fun writeAudioHeader(target: ByteArray, senderId: Int, frameIndex: Int, sampleRate: Int = SAMPLE_RATE) =
        writeHeader(target, TYPE_AUDIO, senderId, frameIndex, sampleRate)

    fun stopPacket(senderId: Int, frameIndex: Int, sampleRate: Int = SAMPLE_RATE): ByteArray =
        ByteArray(HEADER_BYTES).also { writeHeader(it, TYPE_STOP, senderId, frameIndex, sampleRate) }

    fun queryPacket(): ByteArray =
        ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN).putInt(MAGIC_QUERY).array()

    /** Zufällige Senderkennung ungleich 0; 0 bedeutet beim Empfänger "kein Sender". */
    fun newSenderId(random: java.util.Random = java.util.Random()): Int {
        var id = 0
        while (id == 0) id = random.nextInt()
        return id
    }

    /** true, wenn alle Samples 0 sind. Dann lohnt sich das Senden nicht. */
    fun isSilent(buffer: ByteArray, offset: Int, length: Int): Boolean {
        for (i in offset until offset + length) if (buffer[i] != 0.toByte()) return false
        return true
    }
}
