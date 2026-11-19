package de.skye.skyaudio

import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.security.SecureRandom
import javax.crypto.Cipher
import javax.crypto.SecretKeyFactory
import javax.crypto.spec.GCMParameterSpec
import javax.crypto.spec.PBEKeySpec
import javax.crypto.spec.SecretKeySpec

/**
 * Verschlüsselt Audiopakete mit AES-256-GCM (Format "SKYE", siehe docs/PROTOKOLL.md).
 *
 * Schlüssel = PBKDF2-HMAC-SHA256(Passwort, fester Salt, 10000 Runden): dasselbe Passwort ergibt auf jedem Gerät
 * denselben Schlüssel. Die Nonce besteht aus 8 Byte Zufall je Sealer und einem Paketzähler, wiederholt sich also
 * nie. Nur JVM-Klassen, damit der Test auf dem PC genau diesen Code gegen den Simulator prüft.
 */
class PacketSealer(passphrase: String, random: SecureRandom = SecureRandom()) {
    private val key: SecretKeySpec
    private val cipher: Cipher = Cipher.getInstance("AES/GCM/NoPadding")
    private val nonce = ByteArray(NONCE_BYTES)
    private var counter = 0
    private val random = random

    init {
        val spec = PBEKeySpec(passphrase.toCharArray(), KEY_SALT.toByteArray(Charsets.UTF_8), KEY_ITERATIONS, 256)
        val raw = SecretKeyFactory.getInstance("PBKDF2WithHmacSHA256").generateSecret(spec).encoded
        spec.clearPassword()
        key = SecretKeySpec(raw, "AES")
        raw.fill(0)
        random.nextBytes(nonce)  // die ersten 8 Byte: Zufall dieses Streams
    }

    /**
     * Verschlüsselt [length] Byte aus [packet] (Header + PCM) nach [out] und liefert die neue Länge.
     * [out] braucht [length] + [OVERHEAD] Byte.
     */
    fun seal(packet: ByteArray, length: Int, out: ByteArray): Int {
        System.arraycopy(packet, 0, out, 0, Protocol.HEADER_BYTES)
        ByteBuffer.wrap(out, 0, 4).order(ByteOrder.LITTLE_ENDIAN).putInt(MAGIC_ENCRYPTED)  // Kennung wird mitgeprüft

        if (counter == -1) random.nextBytes(nonce)  // Zähler einmal rum (nach ~132 Tagen): neuer Zufallsteil
        ByteBuffer.wrap(nonce, 8, 4).order(ByteOrder.LITTLE_ENDIAN).putInt(counter)
        counter++
        System.arraycopy(nonce, 0, out, Protocol.HEADER_BYTES, NONCE_BYTES)

        cipher.init(Cipher.ENCRYPT_MODE, key, GCMParameterSpec(TAG_BYTES * 8, nonce))
        cipher.updateAAD(out, 0, Protocol.HEADER_BYTES)
        val written = cipher.doFinal(
            packet, Protocol.HEADER_BYTES, length - Protocol.HEADER_BYTES,
            out, Protocol.HEADER_BYTES + NONCE_BYTES,
        )
        return Protocol.HEADER_BYTES + NONCE_BYTES + written
    }

    companion object {
        const val MAGIC_ENCRYPTED = 0x45594B53  // "SKYE"
        const val NONCE_BYTES = 12
        const val TAG_BYTES = 16
        const val OVERHEAD = NONCE_BYTES + TAG_BYTES
        const val KEY_SALT = "SkyAudio-Schluessel-v1"
        const val KEY_ITERATIONS = 10000
    }
}
