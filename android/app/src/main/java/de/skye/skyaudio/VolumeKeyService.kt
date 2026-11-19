package de.skye.skyaudio

import android.accessibilityservice.AccessibilityService
import android.view.KeyEvent
import android.view.accessibility.AccessibilityEvent

/**
 * Bedienungshilfe "Lautstärketasten für SkyAudio": Solange die App sendet, regeln die Lautstärketasten den
 * Empfänger statt des (stummen) Handys. Sonst gehen die Tasten unverändert ans Handy weiter. Liest keine
 * Bildschirminhalte (keine Ereignistypen abonniert), sieht also nur Tastendrücke.
 */
class VolumeKeyService : AccessibilityService() {
    override fun onKeyEvent(event: KeyEvent): Boolean {
        if (RemoteVolume.host == null) return false  // nicht am Senden: Tasten gehören dem Handy
        val delta = when (event.keyCode) {
            KeyEvent.KEYCODE_VOLUME_UP -> RemoteVolume.STEP
            KeyEvent.KEYCODE_VOLUME_DOWN -> -RemoteVolume.STEP
            else -> return false
        }
        // Gedrückt halten liefert wiederholte ACTION_DOWN: weiter regeln. ACTION_UP nur schlucken.
        if (event.action == KeyEvent.ACTION_DOWN) RemoteVolume.adjust(delta)
        return true
    }

    override fun onAccessibilityEvent(event: AccessibilityEvent?) {}
    override fun onInterrupt() {}
}
