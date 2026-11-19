package de.skye.skyaudio

import app.cash.paparazzi.DeviceConfig
import app.cash.paparazzi.Paparazzi
import org.junit.Rule
import org.junit.Test

/** Bildschirmtests ohne Gerät. Referenzbilder neu aufnehmen: ./gradlew recordPaparazziDebug */
class ScreenshotTest {
    @get:Rule
    val paparazzi = Paparazzi(deviceConfig = DeviceConfig.PIXEL_6, theme = "android:Theme.Material.NoActionBar")

    private val actions = ScreenActions({}, {}, {}, {}, {}, {}, {}, {}, {})
    private val device = FoundDevice("Küche", "192.168.4.1")
    private val status = DeviceStatus("Küche", 42, false, "playing", 48000, 78.0, 80.0, 0, "Hotspot SkyAudio-A1B2")

    @Test
    fun sending() = paparazzi.snapshot {
        SkyAudioScreen(ScreenState(true, null, device.address, status, listOf(device), false, 42, false, HotspotConnector.Phase.Connected, "skyaudio"), actions)
    }

    @Test
    fun nothingFound() = paparazzi.snapshot {
        SkyAudioScreen(ScreenState(false, "Freigabe wurde abgelehnt", "", null, emptyList(), false, 0, false, HotspotConnector.Phase.Idle, "skyaudio"), actions)
    }
}
