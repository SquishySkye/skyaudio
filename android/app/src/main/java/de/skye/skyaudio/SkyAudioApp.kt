package de.skye.skyaudio

import android.app.Application
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.net.NetworkRequest

/**
 * Bindet die ganze App ans WLAN, sobald eines verbunden ist.
 *
 * Der ESP-Hotspot hat kein Internet. Android stuft so ein WLAN als "ohne Internet" ein und schickt den Verkehr
 * der Apps weiter über mobile Daten, wo 192.168.4.1 nicht zu erreichen ist. Über requestNetwork + bindProcessToNetwork
 * gehen die Sockets dieser App trotzdem übers WLAN. Da die App nur lokal spricht, darf das für den ganzen Prozess gelten.
 *
 * Läuft der ESP dagegen im Hotspot des Handys, gibt es kein WLAN-"Network". Dann bleibt die App ungebunden, und
 * Android nimmt von selbst die direkte Route über die Hotspot-Schnittstelle.
 */
class SkyAudioApp : Application() {
    override fun onCreate() {
        super.onCreate()
        AutoOffer.register(this)  // WLAN-Wechsel beobachten: Empfänger da → Freigabe-Fenster anbieten
        val connectivity = getSystemService(ConnectivityManager::class.java)
        val wifiOnly = NetworkRequest.Builder()
            .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
            // Wichtig: Ohne das würde Android nur WLANs mit Internet anbieten.
            .removeCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
            .build()
        connectivity.requestNetwork(wifiOnly, object : ConnectivityManager.NetworkCallback() {
            override fun onAvailable(network: Network) {
                // Hat die App selbst den Empfänger-Hotspot verbunden, hat dieser Vorrang vor jedem anderen WLAN.
                if (HotspotConnector.network == null) connectivity.bindProcessToNetwork(network)
            }

            override fun onLost(network: Network) {
                if (connectivity.boundNetworkForProcess == network) connectivity.bindProcessToNetwork(null)
            }
        })
    }
}
