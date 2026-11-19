package de.skye.skyaudio

import android.Manifest
import android.annotation.SuppressLint
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioPlaybackCaptureConfiguration
import android.media.AudioRecord
import android.media.projection.MediaProjection
import android.media.projection.MediaProjectionManager
import android.net.wifi.WifiManager
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.PowerManager
import android.os.Process
import androidx.core.app.NotificationCompat
import androidx.core.app.ServiceCompat
import androidx.core.content.ContextCompat
import kotlinx.coroutines.flow.MutableStateFlow
import java.net.DatagramSocket
import java.net.InetSocketAddress
import kotlin.concurrent.thread

/** Für die Oberfläche: läuft gerade eine Übertragung, und ging etwas schief? */
object StreamState {
    val running = MutableStateFlow(false)
    val error = MutableStateFlow<String?>(null)
}

/**
 * Greift den Wiedergabeton des Handys ab und sendet ihn an den Empfänger.
 *
 * Abgreifen geht nur mit MediaProjection, dafür fragt Android jedes Mal einmal nach. Apps können das für sich
 * sperren (z. B. manche Streaming-Apps mit Kopierschutz); deren Ton kommt dann nicht an. Ab Android 14 muss der
 * Dienst schon im Vordergrund laufen, bevor er das MediaProjection-Objekt abholt: Die Reihenfolge ist Pflicht.
 */
class StreamService : Service() {
    private var projection: MediaProjection? = null
    private var pump: PacketPump? = null
    private var worker: Thread? = null
    private var wifiLock: WifiManager.WifiLock? = null
    private var wakeLock: PowerManager.WakeLock? = null
    private var savedMusicVolume: Int? = null

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_STOP) {
            stopStreaming()
            stopSelf()
            return START_NOT_STICKY
        }
        if (intent == null) return START_NOT_STICKY

        val host = intent.getStringExtra(EXTRA_HOST) ?: return START_NOT_STICKY
        val port = intent.getIntExtra(EXTRA_PORT, Protocol.UDP_PORT)
        val resultCode = intent.getIntExtra(EXTRA_RESULT_CODE, 0)
        val data: Intent = (if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            intent.getParcelableExtra(EXTRA_RESULT_DATA, Intent::class.java)
        } else {
            @Suppress("DEPRECATION")
            intent.getParcelableExtra(EXTRA_RESULT_DATA)
        }) ?: return START_NOT_STICKY

        ServiceCompat.startForeground(
            this,
            NOTIFICATION_ID,
            buildNotification(host),
            ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION or ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE,
        )

        stopStreaming()
        try {
            startStreaming(resultCode, data, host, port, intent.getBooleanExtra(EXTRA_MUTE_PHONE, false))
        } catch (error: Exception) {
            // Viele verschiedene Fehler möglich (Rechte, Herstelleranpassungen). Alle sollen sichtbar werden.
            fail("Ton konnte nicht abgegriffen werden: ${error.message}")
        }
        return START_NOT_STICKY
    }

    @SuppressLint("MissingPermission") // Die Aktivität fragt RECORD_AUDIO vorher ab.
    private fun startStreaming(resultCode: Int, data: Intent, host: String, port: Int, mutePhone: Boolean) {
        check(ContextCompat.checkSelfPermission(this, Manifest.permission.RECORD_AUDIO) == android.content.pm.PackageManager.PERMISSION_GRANTED) {
            "Audio-Berechtigung fehlt"
        }
        val manager = getSystemService(MediaProjectionManager::class.java)
        val newProjection = manager.getMediaProjection(resultCode, data)
            ?: throw IllegalStateException("Android hat die Freigabe abgelehnt")
        // Beendet Android die Freigabe (z. B. über die Systemleiste), hören wir sauber auf.
        newProjection.registerCallback(object : MediaProjection.Callback() {
            override fun onStop() {
                stopStreaming()
                stopSelf()
            }
        }, Handler(Looper.getMainLooper()))
        projection = newProjection

        val capture = AudioPlaybackCaptureConfiguration.Builder(newProjection)
            .addMatchingUsage(AudioAttributes.USAGE_MEDIA)
            .addMatchingUsage(AudioAttributes.USAGE_GAME)
            .addMatchingUsage(AudioAttributes.USAGE_UNKNOWN)
            .build()
        val format = AudioFormat.Builder()
            .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
            .setSampleRate(Protocol.SAMPLE_RATE)
            .setChannelMask(AudioFormat.CHANNEL_IN_STEREO)
            .build()
        val minimum = AudioRecord.getMinBufferSize(Protocol.SAMPLE_RATE, AudioFormat.CHANNEL_IN_STEREO, AudioFormat.ENCODING_PCM_16BIT)
        val record = AudioRecord.Builder()
            .setAudioFormat(format)
            .setBufferSizeInBytes(maxOf(minimum, Protocol.PAYLOAD_BYTES * 32))
            .setAudioPlaybackCaptureConfig(capture)
            .build()
        check(record.state == AudioRecord.STATE_INITIALIZED) { "Audioaufnahme ließ sich nicht einrichten" }

        acquireLocks()
        if (mutePhone) mutePhoneOutput()

        val socket = DatagramSocket()
        socket.trafficClass = TOS_AUDIO
        // Audio-Passwort aus den App-Einstellungen; leer = unverschlüsselt wie bisher.
        val preferences = getSharedPreferences("skyaudio", Context.MODE_PRIVATE)
        val audioKey = preferences.getString("audioKey", "") ?: ""
        // ChaCha20 (SKYX), wenn die letzte Suche es für diesen Empfänger gemeldet hat: entlastet den ESP
        val chacha = host in (preferences.getStringSet("chachaHosts", emptySet()) ?: emptySet()) && PacketSealer.chachaSupported()
        val newPump = PacketPump(socket, sealer = if (audioKey.isEmpty()) null else PacketSealer(audioKey, chacha = chacha),
            deviceId = deviceId(preferences), deviceName = deviceName())
        newPump.target = InetSocketAddress(host, port)
        // Wie beim Abziehen von Kopfhörern: Reißt die Verbindung ab, hält die gerade spielende App an.
        if (getSharedPreferences("skyaudio", Context.MODE_PRIVATE).getBoolean("pauseOnLoss", true)) {
            newPump.onLinkLost = { pauseMedia("Verbindung zum Empfänger verloren, Wiedergabe pausiert.") }
        }
        // Einstellung "pausieren" am Empfänger: Ein anderes Gerät hat Vorrang
        newPump.onPauseRequest = { pauseMedia("Ein anderes Gerät hat am Empfänger Vorrang, Wiedergabe pausiert.") }
        pump = newPump
        StreamState.error.value = null
        StreamState.running.value = true
        RemoteVolume.start(this, host)  // Lautstärketasten regeln ab jetzt den Empfänger
        AutoOffer.clearOffer(this)      // "SkyAudio gefunden" hat sich erledigt

        worker = thread(name = "SkyAudio-Senden") {
            Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_AUDIO)
            try {
                record.startRecording()
                newPump.run { buffer, offset, length -> record.read(buffer, offset, length, AudioRecord.READ_BLOCKING) }
            } catch (error: IllegalStateException) {
                StreamState.error.value = "Übertragung abgebrochen: ${error.message}"
            } finally {
                runCatching { record.stop() }
                record.release()
                socket.close()
            }
        }
    }

    private fun stopStreaming() {
        pump?.stopRequested = true
        pump = null
        worker?.join(WORKER_STOP_TIMEOUT_MS)
        worker = null
        projection?.stop()
        projection = null
        releaseLocks()
        restorePhoneOutput()
        StreamState.running.value = false
        RemoteVolume.stop()
    }

    private fun fail(message: String) {
        StreamState.error.value = message
        stopStreaming()
        stopSelf()
    }

    // Niedrig-Latenz-Sperre: Ohne sie schaltet Android das WLAN zwischen den Paketen in den Stromsparmodus,
    // und der Ton kommt in Schüben an. Die Wecksperre hält die CPU bei ausgeschaltetem Display wach.
    private fun acquireLocks() {
        val wifi = applicationContext.getSystemService(Context.WIFI_SERVICE) as WifiManager
        val mode = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) WifiManager.WIFI_MODE_FULL_LOW_LATENCY else @Suppress("DEPRECATION") WifiManager.WIFI_MODE_FULL_HIGH_PERF
        wifiLock = wifi.createWifiLock(mode, "SkyAudio:WLAN").apply { acquire() }
        val power = getSystemService(PowerManager::class.java)
        wakeLock = power.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "SkyAudio:Senden").apply { acquire() }
    }

    private fun releaseLocks() {
        wifiLock?.takeIf { it.isHeld }?.release()
        wifiLock = null
        wakeLock?.takeIf { it.isHeld }?.release()
        wakeLock = null
    }

    private fun mutePhoneOutput() {
        val audio = getSystemService(AudioManager::class.java)
        savedMusicVolume = audio.getStreamVolume(AudioManager.STREAM_MUSIC)
        audio.setStreamVolume(AudioManager.STREAM_MUSIC, 0, 0)
    }

    /**
     * Pausiert die gerade spielende App (YouTube, Spotify …) wie die Pause-Taste eines Kopfhörers. Android leitet
     * die Taste an die aktive Mediensitzung weiter; spielt nichts, passiert nichts. Kommt aus dem Rückmelde-Thread.
     */
    /** Gleichbleibende Kennung dieses Handys für den Empfänger (Lautstärke und Vorrang je Gerät). */
    private fun deviceId(preferences: android.content.SharedPreferences): Long {
        var id = preferences.getLong("deviceId", 0L)
        if (id == 0L) {
            while (id == 0L) id = java.security.SecureRandom().nextLong()
            preferences.edit().putLong("deviceId", id).apply()
        }
        return id
    }

    /** Name, unter dem der Empfänger das Handy zeigt: Gerätename aus den Einstellungen, sonst das Modell. */
    private fun deviceName(): String =
        runCatching { android.provider.Settings.Global.getString(contentResolver, "device_name") }.getOrNull()
            ?.takeIf { it.isNotBlank() } ?: Build.MODEL

    private fun pauseMedia(message: String) {
        val audio = getSystemService(AudioManager::class.java)
        audio.dispatchMediaKeyEvent(android.view.KeyEvent(android.view.KeyEvent.ACTION_DOWN, android.view.KeyEvent.KEYCODE_MEDIA_PAUSE))
        audio.dispatchMediaKeyEvent(android.view.KeyEvent(android.view.KeyEvent.ACTION_UP, android.view.KeyEvent.KEYCODE_MEDIA_PAUSE))
        StreamState.error.value = message
    }

    private fun restorePhoneOutput() {
        val saved = savedMusicVolume ?: return
        getSystemService(AudioManager::class.java).setStreamVolume(AudioManager.STREAM_MUSIC, saved, 0)
        savedMusicVolume = null
    }

    private fun buildNotification(host: String): Notification {
        val manager = getSystemService(NotificationManager::class.java)
        manager.createNotificationChannel(NotificationChannel(CHANNEL_ID, "Übertragung", NotificationManager.IMPORTANCE_LOW))
        val stop = PendingIntent.getService(
            this, 0, Intent(this, StreamService::class.java).setAction(ACTION_STOP), PendingIntent.FLAG_IMMUTABLE,
        )
        val open = PendingIntent.getActivity(
            this, 0, Intent(this, MainActivity::class.java), PendingIntent.FLAG_IMMUTABLE,
        )
        return NotificationCompat.Builder(this, CHANNEL_ID)
            .setSmallIcon(R.drawable.ic_notification)
            .setContentTitle("SkyAudio sendet")
            .setContentText("Ton läuft über $host")
            .setContentIntent(open)
            .setOngoing(true)
            .addAction(0, "Beenden", stop)
            .build()
    }

    override fun onDestroy() {
        stopStreaming()
        super.onDestroy()
    }

    companion object {
        private const val CHANNEL_ID = "senden"
        private const val NOTIFICATION_ID = 1
        private const val ACTION_STOP = "de.skye.skyaudio.STOP"
        private const val EXTRA_HOST = "host"
        private const val EXTRA_PORT = "port"
        private const val EXTRA_RESULT_CODE = "resultCode"
        private const val EXTRA_RESULT_DATA = "resultData"
        private const val EXTRA_MUTE_PHONE = "mutePhone"
        private const val WORKER_STOP_TIMEOUT_MS = 500L
        // Normale WLAN-Warteschlange. Voice (0xC0) brachte am Router des Nutzers Ping-Spitzen bis 350 ms und
        // Verluste, weil Voice-Pakete einzeln statt gebündelt gefunkt werden.
        private const val TOS_AUDIO = 0x00

        fun start(context: Context, host: String, port: Int, resultCode: Int, data: Intent, mutePhone: Boolean) {
            val intent = Intent(context, StreamService::class.java)
                .putExtra(EXTRA_HOST, host)
                .putExtra(EXTRA_PORT, port)
                .putExtra(EXTRA_RESULT_CODE, resultCode)
                .putExtra(EXTRA_RESULT_DATA, data)
                .putExtra(EXTRA_MUTE_PHONE, mutePhone)
            ContextCompat.startForegroundService(context, intent)
        }

        fun stop(context: Context) {
            context.startService(Intent(context, StreamService::class.java).setAction(ACTION_STOP))
        }
    }
}
