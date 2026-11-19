package de.skye.skyaudio

import android.content.Context
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.net.NetworkRequest
import android.net.wifi.WifiNetworkSpecifier
import android.os.PatternMatcher
import kotlinx.coroutines.flow.MutableStateFlow

/**
 * Verbindet das Handy von sich aus mit dem Hotspot eines Empfängers ("SkyAudio-XXXX").
 *
 * Android 10+ erlaubt Apps das nur über einen WifiNetworkSpecifier: Android zeigt einen eigenen Dialog mit den
 * passenden Netzen in der Nähe, ein Tipp genügt, das Passwort kennt die App. Diese Verbindung gehört der App:
 * Sie bleibt nur bestehen, solange die Anfrage läuft, und Android nutzt sie nicht fürs Internet. Mobile Daten
 * bleiben also für alle anderen Apps erhalten, während diese App ihren Ton über den Hotspot schickt.
 *
 * Die Anfrage hängt bewusst am Prozess und nicht an der Activity: Der StreamService sendet weiter, auch wenn
 * die Oberfläche geschlossen wird. Erst disconnect() oder das Ende der App gibt das Netz wieder frei.
 */
object HotspotConnector {
    /** Gemeinsamer Anfang aller Hotspot-Namen, der Rest sind die letzten Stellen der MAC-Adresse. */
    const val SSID_PREFIX = "SkyAudio-"
    const val DEFAULT_PASSWORD = "skyaudio"

    enum class Phase { Idle, Connecting, Connected, Failed }

    val phase = MutableStateFlow(Phase.Idle)

    /** Das Hotspot-Netz, solange es besteht. SkyAudioApp bindet dann nicht auf ein anderes WLAN um. */
    @Volatile
    var network: Network? = null
        private set

    private var callback: ConnectivityManager.NetworkCallback? = null

    fun connect(context: Context, password: String, onConnected: () -> Unit) {
        val connectivity = context.applicationContext.getSystemService(ConnectivityManager::class.java)
        disconnect(context)

        val specifier = WifiNetworkSpecifier.Builder()
            // Präfix statt fester SSID: So passt jeder Empfänger, auch ein zweiter oder ein ausgetauschter ESP.
            .setSsidPattern(PatternMatcher(SSID_PREFIX, PatternMatcher.PATTERN_PREFIX))
            .apply { if (password.isNotEmpty()) setWpa2Passphrase(password) } // leer = offener Hotspot
            .build()
        val request = NetworkRequest.Builder()
            .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
            .removeCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET) // Der Hotspot hat keins
            .setNetworkSpecifier(specifier)
            .build()

        val newCallback = object : ConnectivityManager.NetworkCallback() {
            override fun onAvailable(network: Network) {
                this@HotspotConnector.network = network
                // Alle Sockets der App (Suche, Status, Ton, WebView) laufen ab jetzt über den Hotspot.
                connectivity.bindProcessToNetwork(network)
                phase.value = Phase.Connected
                onConnected()
            }

            override fun onUnavailable() {
                // Abgebrochen, falsches Passwort oder kein Empfänger in Reichweite.
                callback = null
                phase.value = Phase.Failed
            }

            override fun onLost(network: Network) {
                if (this@HotspotConnector.network == network) {
                    this@HotspotConnector.network = null
                    if (connectivity.boundNetworkForProcess == network) connectivity.bindProcessToNetwork(null)
                    phase.value = Phase.Idle
                }
            }
        }
        callback = newCallback
        phase.value = Phase.Connecting
        connectivity.requestNetwork(request, newCallback)
    }

    fun disconnect(context: Context) {
        val connectivity = context.applicationContext.getSystemService(ConnectivityManager::class.java)
        callback?.let { runCatching { connectivity.unregisterNetworkCallback(it) } }
        callback = null
        network?.let { if (connectivity.boundNetworkForProcess == it) connectivity.bindProcessToNetwork(null) }
        network = null
        phase.value = Phase.Idle
    }

    /** true, wenn das Handy gerade in keinem WLAN ist, also vermutlich unterwegs. */
    fun noWifiActive(context: Context): Boolean {
        val connectivity = context.applicationContext.getSystemService(ConnectivityManager::class.java)
        return connectivity.allNetworks.none {
            connectivity.getNetworkCapabilities(it)?.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) == true
        }
    }
}
