package de.skye.skyaudio

import android.Manifest
import android.annotation.SuppressLint
import android.app.Activity
import android.content.Context
import android.content.pm.PackageManager
import android.media.projection.MediaProjectionConfig
import android.media.projection.MediaProjectionManager
import android.os.Build
import android.os.Bundle
import android.webkit.WebChromeClient
import android.webkit.WebView
import android.webkit.WebViewClient
import androidx.activity.ComponentActivity
import androidx.activity.compose.BackHandler
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateListOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.viewinterop.AndroidView
import androidx.core.content.ContextCompat
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.IOException

private const val POLL_INTERVAL_MS = 2000L
private const val VOLUME_ECHO_HOLD_MS = 2000L

class MainActivity : ComponentActivity() {
    private val preferences by lazy { getSharedPreferences("skyaudio", Context.MODE_PRIVATE) }
    private var pendingHost: String? = null
    private var pendingMute = false

    // Android fragt: "Soll SkyAudio den Ton aufnehmen dürfen?". Erst mit dieser Antwort startet der Dienst.
    private val projectionRequest = registerForActivityResult(ActivityResultContracts.StartActivityForResult()) { result ->
        val host = pendingHost
        val data = result.data
        if (result.resultCode == Activity.RESULT_OK && data != null && host != null) {
            StreamService.start(this, host, Protocol.UDP_PORT, result.resultCode, data, pendingMute)
        } else {
            StreamState.error.value = "Freigabe wurde abgelehnt"
        }
    }

    private val permissionRequest = registerForActivityResult(ActivityResultContracts.RequestMultiplePermissions()) { granted ->
        if (granted[Manifest.permission.RECORD_AUDIO] == true) {
            askForProjection()
        } else {
            StreamState.error.value = "Ohne die Audio-Berechtigung kann Android den Ton nicht herausgeben"
        }
    }

    private fun startSending(host: String, mutePhone: Boolean) {
        pendingHost = host
        pendingMute = mutePhone
        val wanted = buildList {
            add(Manifest.permission.RECORD_AUDIO)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) add(Manifest.permission.POST_NOTIFICATIONS)
        }
        if (wanted.all { ContextCompat.checkSelfPermission(this, it) == PackageManager.PERMISSION_GRANTED }) {
            askForProjection()
        } else {
            permissionRequest.launch(wanted.toTypedArray())
        }
    }

    private fun askForProjection() {
        val manager = getSystemService(MediaProjectionManager::class.java)
        // Ab Android 14 bietet Android auch "nur eine App" an. Der Ton soll aber vom ganzen Handy kommen.
        val intent = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
            manager.createScreenCaptureIntent(MediaProjectionConfig.createConfigForDefaultDisplay())
        } else {
            manager.createScreenCaptureIntent()
        }
        projectionRequest.launch(intent)
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()
        setContent {
            val scope = rememberCoroutineScope()
            val running by StreamState.running.collectAsState()
            val error by StreamState.error.collectAsState()
            var host by remember { mutableStateOf(preferences.getString("host", "") ?: "") }
            var mutePhone by remember { mutableStateOf(preferences.getBoolean("mutePhone", false)) }
            var volumeKeys by remember { mutableStateOf(volumeKeysEnabled()) }
            var autoOffer by remember { mutableStateOf(AutoOffer.enabled(this@MainActivity)) }
            var canPopUp by remember { mutableStateOf(AutoOffer.canPopUp(this@MainActivity)) }
            var pauseOnLoss by remember { mutableStateOf(preferences.getBoolean("pauseOnLoss", true)) }
            var status by remember { mutableStateOf<DeviceStatus?>(null) }
            val devices = remember { mutableStateListOf<FoundDevice>() }
            var searching by remember { mutableStateOf(false) }
            var showWeb by remember { mutableStateOf(false) }
            var volumeDraft by remember { mutableStateOf<Int?>(null) }
            val hotspotPhase by HotspotConnector.phase.collectAsState()
            var audioKey by remember { mutableStateOf(preferences.getString("audioKey", "") ?: "") }
            var hotspotPassword by remember {
                mutableStateOf(preferences.getString("hotspotPassword", HotspotConnector.DEFAULT_PASSWORD) ?: HotspotConnector.DEFAULT_PASSWORD)
            }
            var lastVolumeChange by remember { mutableStateOf(0L) }

            fun selectHost(address: String) {
                host = address
                preferences.edit().putString("host", address).apply()
            }

            fun search() {
                if (searching) return
                searching = true
                scope.launch {
                    val found = withContext(Dispatchers.IO) {
                        Discovery.search(if (host.isBlank()) emptyList() else listOf(host))
                    }
                    devices.clear()
                    devices.addAll(found)
                    // Merken, welche Empfänger ChaCha20 können: Der Dienst startet auch ohne Suche (AutoOffer)
                    val chachaHosts = (preferences.getStringSet("chachaHosts", emptySet()) ?: emptySet()).toMutableSet()
                    found.forEach { if (it.chacha) chachaHosts.add(it.address) else chachaHosts.remove(it.address) }
                    preferences.edit().putStringSet("chachaHosts", chachaHosts).apply()
                    if (host.isBlank() && found.size == 1) selectHost(found[0].address)
                    searching = false
                }
            }

            // Handy selbst mit dem Empfänger-Hotspot verbinden. Danach liegt der ESP immer unter 192.168.4.1.
            fun connectHotspot() {
                HotspotConnector.connect(this@MainActivity, hotspotPassword) {
                    scope.launch {
                        selectHost(Protocol.HOTSPOT_ADDRESS)
                        search()
                    }
                }
            }

            LaunchedEffect(Unit) {
                search()
                // Unterwegs (kein WLAN) und nichts gefunden: gleich den Hotspot anbieten, statt erst zu warten,
                // bis der Nutzer selbst in die WLAN-Einstellungen geht. Daheim im WLAN kommt kein Dialog.
                while (searching) delay(100)
                if (devices.isEmpty() && HotspotConnector.noWifiActive(this@MainActivity)) connectHotspot()
            }

            // Zustand des Empfängers regelmäßig abfragen.
            LaunchedEffect(host) {
                status = null
                while (host.isNotBlank()) {
                    val current = host
                    val fresh = withContext(Dispatchers.IO) {
                        try {
                            DeviceApi.status(current)
                        } catch (_: IOException) {
                            null
                        }
                    }
                    status = fresh
                    fresh?.let { RemoteVolume.applyFromDevice(it.volume) }
                    volumeKeys = volumeKeysEnabled()
                    canPopUp = AutoOffer.canPopUp(this@MainActivity)  // nach der Rückkehr aus den Einstellungen
                    // Echo eines gerade gezogenen Reglers nicht übernehmen, sonst springt er zurück.
                    if (System.currentTimeMillis() - lastVolumeChange > VOLUME_ECHO_HOLD_MS) volumeDraft = null
                    delay(POLL_INTERVAL_MS)
                }
            }

            if (showWeb) {
                BackHandler { showWeb = false }
                DeviceWebView("http://$host/")
            } else {
                SkyAudioScreen(
                    ScreenState(
                        running = running,
                        error = error,
                        host = host,
                        status = status,
                        devices = devices.toList(),
                        searching = searching,
                        volume = volumeDraft ?: status?.volume ?: 0,
                        mutePhone = mutePhone,
                        pauseOnLoss = pauseOnLoss,
                        volumeKeys = volumeKeys,
                        autoOffer = autoOffer,
                        canPopUp = canPopUp,
                        hotspotPhase = hotspotPhase,
                        hotspotPassword = hotspotPassword,
                        audioKey = audioKey,
                    ),
                    ScreenActions(
                        onToggleSend = {
                            if (running) StreamService.stop(this) else if (host.isNotBlank()) startSending(host, mutePhone)
                        },
                        onSelect = ::selectHost,
                        onSearch = ::search,
                        onVolume = { percent ->
                            volumeDraft = percent
                            lastVolumeChange = System.currentTimeMillis()
                            val target = host
                            scope.launch(Dispatchers.IO) { runCatching { DeviceApi.setVolume(target, percent) } }
                        },
                        onMute = { muted ->
                            val target = host
                            scope.launch(Dispatchers.IO) { runCatching { DeviceApi.setMuted(target, muted) } }
                        },
                        onMutePhone = { value ->
                            mutePhone = value
                            preferences.edit().putBoolean("mutePhone", value).apply()
                        },
                        onPauseOnLoss = { value ->
                            pauseOnLoss = value
                            preferences.edit().putBoolean("pauseOnLoss", value).apply()
                        },
                        onOpenWeb = { showWeb = true },
                        onAutoOffer = { value ->
                            autoOffer = value
                            preferences.edit().putBoolean(AutoOffer.PREF_ENABLED, value).apply()
                        },
                        onAllowPopUp = {
                            // Android-Seite "Über anderen Apps einblenden" direkt für SkyAudio
                            startActivity(android.content.Intent(android.provider.Settings.ACTION_MANAGE_OVERLAY_PERMISSION,
                                android.net.Uri.parse("package:$packageName")))
                        },
                        onVolumeKeys = {
                            // Direkt in die Bedienungshilfen; dort "Lautstärketasten für SkyAudio" einschalten
                            startActivity(android.content.Intent(android.provider.Settings.ACTION_ACCESSIBILITY_SETTINGS))
                        },
                        onHotspot = {
                            if (hotspotPhase == HotspotConnector.Phase.Connected || hotspotPhase == HotspotConnector.Phase.Connecting) {
                                if (running) StreamService.stop(this)
                                HotspotConnector.disconnect(this)
                            } else {
                                connectHotspot()
                            }
                        },
                        onAudioKey = { value ->
                            audioKey = value
                            // Liegt im privaten App-Speicher; andere Apps kommen nicht heran.
                            preferences.edit().putString("audioKey", value).apply()
                        },
                        onHotspotPassword = { value ->
                            hotspotPassword = value
                            preferences.edit().putString("hotspotPassword", value).apply()
                        },
                    ),
                )
            }
        }
    }

    override fun onDestroy() {
        // Ohne laufenden Ton braucht niemand mehr den Hotspot; sonst hält ihn der StreamService im selben Prozess.
        if (isFinishing && !StreamState.running.value) HotspotConnector.disconnect(this)
        super.onDestroy()
    }

    /** Ist die Bedienungshilfe "Lautstärketasten für SkyAudio" eingeschaltet? */
    private fun volumeKeysEnabled(): Boolean {
        val manager = getSystemService(android.view.accessibility.AccessibilityManager::class.java)
        return manager.getEnabledAccessibilityServiceList(android.accessibilityservice.AccessibilityServiceInfo.FEEDBACK_ALL_MASK)
            .any { it.resolveInfo.serviceInfo.packageName == packageName && it.resolveInfo.serviceInfo.name.endsWith("VolumeKeyService") }
    }
}

// Eingebettet statt im Browser: Im Hotspot ohne Internet würde der Browser über mobile Daten gehen und das
// Gerät nicht finden. Diese App ist ans WLAN gebunden (siehe SkyAudioApp), damit auch ihre WebView.
@SuppressLint("SetJavaScriptEnabled")
@androidx.compose.runtime.Composable
private fun DeviceWebView(url: String) {
    AndroidView(factory = { context ->
        WebView(context).apply {
            settings.javaScriptEnabled = true
            settings.domStorageEnabled = true
            webViewClient = WebViewClient()
            webChromeClient = WebChromeClient() // für die Bestätigungsfragen der Seite
            loadUrl(url)
        }
    })

}
