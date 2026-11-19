package de.skye.skyaudio

import org.json.JSONObject
import java.io.IOException
import java.net.HttpURLConnection
import java.net.URL

/** Zustand des Empfängers, soweit die App ihn anzeigt. */
data class DeviceStatus(
    val name: String,
    val volume: Int,
    val muted: Boolean,
    val streamState: String,
    val rate: Int,
    val fillMs: Double,
    val targetMs: Double,
    val underruns: Int,
    val wifiText: String,
    val encrypted: Boolean = false,   // Empfänger verlangt ein Audio-Passwort
    val authFailed: Int = 0,          // abgewiesene Pakete (falsches/fehlendes Passwort)
    val batteryText: String? = null,  // null = kein Akku-Messteiler am Empfänger
    val bits: Int = 16,               // übertragene Bittiefe (16/24/32, folgt dem Funk)
    val lowBattery: Boolean = false,  // Empfänger nach Spannungseinbruch neu gestartet: Akku fast leer
)

/** HTTP-Schnittstelle des Empfängers. Alle Aufrufe blockieren, also nur abseits des Haupt-Threads nutzen. */
object DeviceApi {
    private const val TIMEOUT_MS = 1500

    @Throws(IOException::class)
    fun status(host: String, port: Int = 80): DeviceStatus {
        val connection = URL("http://$host:$port/api/status").openConnection() as HttpURLConnection
        connection.connectTimeout = TIMEOUT_MS
        connection.readTimeout = TIMEOUT_MS
        try {
            val text = connection.inputStream.bufferedReader().readText()
            return parseStatus(text)
        } finally {
            connection.disconnect()
        }
    }

    internal fun parseStatus(text: String): DeviceStatus {
        val json = try {
            JSONObject(text)
        } catch (error: org.json.JSONException) {
            throw IOException("Ungültige Antwort", error)
        }
        val stream = json.optJSONObject("stream") ?: JSONObject()
        val wifi = json.optJSONObject("wifi") ?: JSONObject()
        val wifiText = when (wifi.optString("mode")) {
            "sta" -> "${wifi.optString("ssid")} · ${wifi.optInt("rssi")} dBm"
            "ap" -> "Hotspot ${wifi.optString("apSsid")}"
            else -> "Verbindet …"
        }
        return DeviceStatus(
            name = json.optString("name", "SkyAudio"),
            volume = Math.round(json.optDouble("volume", 0.0) * 100).toInt(),
            muted = json.optBoolean("muted"),
            streamState = stream.optString("state", "idle"),
            rate = stream.optInt("rate", 48000),
            fillMs = stream.optDouble("fillMs", 0.0),
            targetMs = stream.optDouble("targetMs", 0.0),
            underruns = stream.optInt("underruns"),
            wifiText = wifiText,
            encrypted = stream.optBoolean("encrypted"),
            authFailed = stream.optInt("authFailed"),
            bits = stream.optInt("bits", 16),
            lowBattery = json.optBoolean("lowBattery"),
            batteryText = json.optJSONObject("battery")?.takeIf { it.optBoolean("present") }?.let {
                "%d %% · %.2f V".format(it.optInt("percent"), it.optDouble("volts"))
            },
        )
    }

    @Throws(IOException::class)
    fun setVolume(host: String, percent: Int, port: Int = 80) =
        post(host, port, JSONObject().put("volume", percent.coerceIn(0, 100) / 100.0))

    @Throws(IOException::class)
    fun setMuted(host: String, muted: Boolean, port: Int = 80) =
        post(host, port, JSONObject().put("muted", muted))

    private fun post(host: String, port: Int, body: JSONObject) {
        val connection = URL("http://$host:$port/api/volume").openConnection() as HttpURLConnection
        connection.requestMethod = "POST"
        connection.doOutput = true
        connection.connectTimeout = TIMEOUT_MS
        connection.readTimeout = TIMEOUT_MS
        connection.setRequestProperty("Content-Type", "application/json")
        connection.setRequestProperty("X-SkyAudio", "1")
        try {
            connection.outputStream.use { it.write(body.toString().toByteArray()) }
            if (connection.responseCode != 200) throw IOException("Antwort ${connection.responseCode}")
        } finally {
            connection.disconnect()
        }
    }
}
