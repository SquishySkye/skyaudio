package de.skye.skyaudio

import android.content.Context
import android.media.VolumeProvider
import android.media.session.MediaSession
import android.media.session.PlaybackState
import java.util.concurrent.Executors
import kotlinx.coroutines.flow.MutableStateFlow

/**
 * Lautstärketasten des Handys regeln den Empfänger, solange gesendet wird.
 *
 * Zwei Wege, weil Android die Tasten nicht immer gleich verteilt:
 *  1. Eine Mediensitzung mit Fernlautstärke (wie Chromecast). Android zeigt dann "SkyAudio" im Lautstärkeregler
 *     und schickt die Tasten hierher, solange diese Sitzung die aktive ist. Braucht keine Einstellung.
 *  2. Der Bedienungshilfen-Dienst [VolumeKeyService] fängt die Tasten ab, wenn der Nutzer ihn einmal eingeschaltet
 *     hat. Das klappt auch, während eine andere App (Spotify, YouTube) ihre eigene Mediensitzung hat.
 * Beide landen bei [adjust]/[setTo]. Netzaufrufe laufen auf einem eigenen Thread, nie auf dem Haupt-Thread.
 */
object RemoteVolume {
    const val STEP = 5  // Prozent je Tastendruck

    /** Ziel des Senders; null = es wird gerade nicht gesendet (dann bleiben die Tasten beim Handy). */
    @Volatile var host: String? = null
        private set

    /** Zuletzt bekannte Lautstärke des Empfängers in Prozent (für Anzeige und Tastenschritte). */
    val volume = MutableStateFlow(-1)

    private val network = Executors.newSingleThreadExecutor { Thread(it, "SkyAudio-Lautstärke").apply { isDaemon = true } }
    private var session: MediaSession? = null
    private var provider: VolumeProvider? = null
    @Volatile private var lastUserChangeMs = 0L

    fun start(context: Context, targetHost: String) {
        host = targetHost
        // Aktuelle Lautstärke holen, damit der erste Tastendruck vom richtigen Wert aus zählt
        network.execute { runCatching { DeviceApi.status(targetHost).volume }.onSuccess { applyFromDevice(it) } }

        val newProvider = object : VolumeProvider(VOLUME_CONTROL_ABSOLUTE, 100, volume.value.coerceAtLeast(0)) {
            override fun onSetVolumeTo(volume: Int) = setTo(volume)
            override fun onAdjustVolume(direction: Int) = adjust(direction * STEP)
        }
        val newSession = MediaSession(context, "SkyAudio-Lautstärke").apply {
            setPlaybackToRemote(newProvider)
            // "Spielt": Nur aktive, spielende Sitzungen bekommen die Lautstärketasten. Keine Aktionen (Play/Pause)
            // angeboten, damit Kopfhörertasten bei der eigentlichen Musik-App bleiben.
            setPlaybackState(PlaybackState.Builder().setState(PlaybackState.STATE_PLAYING, 0L, 1f).setActions(0L).build())
            isActive = true
        }
        provider = newProvider
        session = newSession
    }

    fun stop() {
        host = null
        session?.run {
            isActive = false
            release()
        }
        session = null
        provider = null
    }

    /** Um delta Prozent lauter/leiser (Tastendruck). */
    fun adjust(delta: Int) {
        val current = volume.value.takeIf { it >= 0 } ?: 50
        setTo(current + delta)
    }

    fun setTo(percent: Int) {
        val target = host ?: return
        val clamped = percent.coerceIn(0, 100)
        lastUserChangeMs = System.currentTimeMillis()
        volume.value = clamped
        provider?.currentVolume = clamped
        network.execute { runCatching { DeviceApi.setVolume(target, clamped) } }
    }

    /** Wert vom Gerät (Statusabfrage der App); überschreibt nicht, was der Nutzer gerade eben gedrückt hat. */
    fun applyFromDevice(percent: Int) {
        if (System.currentTimeMillis() - lastUserChangeMs < 2000) return
        volume.value = percent
        provider?.currentVolume = percent
    }
}
