package de.skye.skyaudio

import android.app.Activity
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.job.JobInfo
import android.app.job.JobParameters
import android.app.job.JobScheduler
import android.app.job.JobService
import android.content.BroadcastReceiver
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.media.projection.MediaProjectionConfig
import android.media.projection.MediaProjectionManager
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.net.NetworkRequest
import android.os.Build
import android.os.Bundle
import android.provider.Settings
import androidx.core.app.NotificationCompat
import java.net.HttpURLConnection
import java.net.URL
import kotlin.concurrent.thread

/**
 * "Automatisch anbieten": Betritt das Handy ein WLAN, in dem ein SkyAudio-Empfänger ist (Heimnetz oder dessen
 * Hotspot), öffnet sich gleich das Android-Fenster für die Freigabe. Ein Tipp, und der Ton läuft.
 *
 * Ablauf ohne Dauerdienst (spart Akku): Android weckt [NetworkReceiver] bei jedem WLAN-Wechsel, der startet den
 * Suchauftrag [ProbeJob]. Der fragt bis zu ~50 s nach dem Empfänger (er kann gerade im Tiefschlaf sein und wacht
 * alle 30 s kurz auf). Gefunden: [PromptActivity] öffnet das Freigabe-Fenster. Ein Fenster aus dem Hintergrund
 * erlaubt Android nur mit "Über anderen Apps einblenden"; ohne diese Erlaubnis kommt eine Benachrichtigung.
 */
object AutoOffer {
    const val PREF_ENABLED = "autoOffer"
    private const val JOB_ID = 7355
    private const val CHANNEL = "found"
    private const val NOTIFICATION_ID = 2

    /** Bei jedem App-Start (und nach dem Neustart des Handys) neu anmelden; Android vergisst das sonst. */
    fun register(context: Context) {
        val connectivity = context.getSystemService(ConnectivityManager::class.java)
        val request = NetworkRequest.Builder()
            .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
            .removeCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET) // auch der Hotspot ohne Internet
            .build()
        val intent = PendingIntent.getBroadcast(
            context, 0, Intent(context, NetworkReceiver::class.java),
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_MUTABLE, // MUTABLE: Android trägt das Netz ein
        )
        runCatching { connectivity.registerNetworkCallback(request, intent) }
    }

    fun enabled(context: Context): Boolean =
        context.getSharedPreferences("skyaudio", Context.MODE_PRIVATE).getBoolean(PREF_ENABLED, true)

    /** Darf die App das Fenster selbst öffnen? (Sonst nur Benachrichtigung.) */
    fun canPopUp(context: Context): Boolean = Settings.canDrawOverlays(context)

    internal fun startProbe(context: Context) {
        val scheduler = context.getSystemService(JobScheduler::class.java)
        if (scheduler.getPendingJob(JOB_ID) != null) return  // sucht schon
        scheduler.schedule(
            JobInfo.Builder(JOB_ID, ComponentName(context, ProbeJob::class.java))
                .setRequiredNetworkType(JobInfo.NETWORK_TYPE_ANY)
                .setOverrideDeadline(0)
                .build(),
        )
    }

    /** Empfänger gefunden: Fenster öffnen (wenn erlaubt) und zusätzlich still benachrichtigen. */
    internal fun offer(context: Context, host: String) {
        val open = Intent(context, PromptActivity::class.java)
            .putExtra(PromptActivity.EXTRA_HOST, host)
            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_NO_HISTORY)
        if (canPopUp(context)) runCatching { context.startActivity(open) }

        val manager = context.getSystemService(NotificationManager::class.java)
        manager.createNotificationChannel(NotificationChannel(CHANNEL, "Empfänger gefunden", NotificationManager.IMPORTANCE_HIGH))
        val tap = PendingIntent.getActivity(context, 1, open, PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT)
        val notification = NotificationCompat.Builder(context, CHANNEL)
            .setSmallIcon(R.drawable.ic_notification)
            .setContentTitle("SkyAudio gefunden")
            .setContentText("Tippen, um den Ton des Handys zu senden")
            .setContentIntent(tap)
            .setAutoCancel(true)
            .setTimeoutAfter(10 * 60 * 1000L)
            .build()
        runCatching { manager.notify(NOTIFICATION_ID, notification) }  // ohne Benachrichtigungsrecht still nichts
    }

    internal fun clearOffer(context: Context) {
        context.getSystemService(NotificationManager::class.java).cancel(NOTIFICATION_ID)
    }

    /** Antwortet unter host über dieses Netz ein SkyAudio-Empfänger? */
    internal fun probe(network: Network?, host: String): Boolean = runCatching {
        val url = URL("http://$host/api/status")
        val connection = (network?.openConnection(url) ?: url.openConnection()) as HttpURLConnection
        connection.connectTimeout = 1500
        connection.readTimeout = 1500
        try {
            connection.responseCode == 200 && connection.inputStream.bufferedReader().readText().contains("\"stream\"")
        } finally {
            connection.disconnect()
        }
    }.getOrDefault(false)
}

/** Wird von Android bei jedem WLAN-Wechsel geweckt (siehe AutoOffer.register). */
class NetworkReceiver : BroadcastReceiver() {
    override fun onReceive(context: Context, intent: Intent) {
        if (!AutoOffer.enabled(context) || StreamState.running.value) return
        AutoOffer.startProbe(context)
    }
}

/** Nach dem Neustart des Handys die WLAN-Beobachtung wieder anmelden. */
class BootReceiver : BroadcastReceiver() {
    override fun onReceive(context: Context, intent: Intent) {
        if (intent.action == Intent.ACTION_BOOT_COMPLETED) AutoOffer.register(context)
    }
}

/** Sucht bis zu ~50 s nach dem Empfänger: gespeicherte Adresse und die Hotspot-Adresse. */
class ProbeJob : JobService() {
    @Volatile private var cancelled = false

    override fun onStartJob(params: JobParameters): Boolean {
        cancelled = false
        thread(name = "SkyAudio-Suche") {
            val saved = getSharedPreferences("skyaudio", Context.MODE_PRIVATE).getString("host", "") ?: ""
            val hosts = listOf(saved, Protocol.HOTSPOT_ADDRESS).filter { it.isNotBlank() }.distinct()
            val connectivity = getSystemService(ConnectivityManager::class.java)
            val deadline = System.currentTimeMillis() + 50_000
            var found: String? = null
            while (!cancelled && found == null && System.currentTimeMillis() < deadline && !StreamState.running.value) {
                val wifi = connectivity.allNetworks.firstOrNull {
                    connectivity.getNetworkCapabilities(it)?.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) == true
                }
                if (wifi == null) break  // WLAN schon wieder weg
                found = hosts.firstOrNull { AutoOffer.probe(wifi, it) }
                if (found == null) Thread.sleep(3000)
            }
            if (found != null && !StreamState.running.value && AutoOffer.enabled(this)) AutoOffer.offer(this, found)
            jobFinished(params, false)
        }
        return true
    }

    override fun onStopJob(params: JobParameters): Boolean {
        cancelled = true
        return false
    }
}

/**
 * Unsichtbare Zwischenseite: öffnet nur das Android-Freigabe-Fenster und startet danach das Senden.
 * Fehlt die Audio-Berechtigung (erster Start), geht es stattdessen in die App, die sie erfragt.
 */
class PromptActivity : Activity() {
    companion object {
        const val EXTRA_HOST = "host"
        private const val REQUEST = 1
    }

    private var host = ""

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        host = intent.getStringExtra(EXTRA_HOST) ?: ""
        AutoOffer.clearOffer(this)
        if (StreamState.running.value || host.isBlank()) return finish()
        if (checkSelfPermission(android.Manifest.permission.RECORD_AUDIO) != android.content.pm.PackageManager.PERMISSION_GRANTED) {
            startActivity(Intent(this, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
            return finish()
        }
        val manager = getSystemService(MediaProjectionManager::class.java)
        // Ganzer Bildschirm statt "nur eine App": Der Ton soll vom ganzen Handy kommen
        val capture = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
            manager.createScreenCaptureIntent(MediaProjectionConfig.createConfigForDefaultDisplay())
        } else {
            manager.createScreenCaptureIntent()
        }
        @Suppress("DEPRECATION") startActivityForResult(capture, REQUEST)
    }

    @Deprecated("Absichtlich die einfache Activity-API: keine Compose-/AndroidX-Abhängigkeit für dieses Fenster")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode == REQUEST && resultCode == RESULT_OK && data != null) {
            val mute = getSharedPreferences("skyaudio", Context.MODE_PRIVATE).getBoolean("mutePhone", false)
            StreamService.start(this, host, Protocol.UDP_PORT, resultCode, data, mute)
        }
        finish()
    }
}
