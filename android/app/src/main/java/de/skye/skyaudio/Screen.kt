package de.skye.skyaudio

import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawingPadding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Slider
import androidx.compose.material3.SliderDefaults
import androidx.compose.material3.Switch
import androidx.compose.material3.SwitchDefaults
import androidx.compose.material3.Text
import androidx.compose.material3.darkColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp

// Noctalia-Palette, dieselbe wie Weboberfläche und Plugin.
private object Sky {
    val Primary = Color(0xFF74C7EC)
    val OnPrimary = Color(0xFF1E1E2E)
    val Surface = Color(0xFF1E1E2E)
    val SurfaceVariant = Color(0xFF313244)
    val OnSurface = Color(0xFFCDD6F4)
    val Muted = Color(0xFFA6ADC8)
    val Outline = Color(0xFF4A4D5C)
    val Error = Color(0xFFF38BA8)
    val Glow = Color(0xFF2B3A55)
}

data class ScreenState(
    val running: Boolean,
    val error: String?,
    val host: String,
    val status: DeviceStatus?,
    val devices: List<FoundDevice>,
    val searching: Boolean,
    val volume: Int,
    val mutePhone: Boolean,
    val hotspotPhase: HotspotConnector.Phase,
    val hotspotPassword: String,
    val audioKey: String = "",   // Audio-Passwort für die Verschlüsselung, leer = aus
    val pauseOnLoss: Boolean = true,  // bei Verbindungsverlust laufende Musik/Videos pausieren
)

class ScreenActions(
    val onToggleSend: () -> Unit,
    val onSelect: (String) -> Unit,
    val onSearch: () -> Unit,
    val onVolume: (Int) -> Unit,
    val onMute: (Boolean) -> Unit,
    val onMutePhone: (Boolean) -> Unit,
    val onOpenWeb: () -> Unit,
    val onHotspot: () -> Unit,
    val onHotspotPassword: (String) -> Unit,
    val onAudioKey: (String) -> Unit = {},
    val onPauseOnLoss: (Boolean) -> Unit = {},
)

@Composable
fun SkyAudioScreen(state: ScreenState, actions: ScreenActions) {
    MaterialTheme(
        colorScheme = darkColorScheme(
            primary = Sky.Primary,
            onPrimary = Sky.OnPrimary,
            surface = Sky.Surface,
            onSurface = Sky.OnSurface,
            error = Sky.Error,
        ),
    ) {
        Column(
            Modifier
                .fillMaxSize()
                .background(Brush.verticalGradient(0f to Sky.Glow, 0.3f to Sky.Surface))
                .safeDrawingPadding()
                .verticalScroll(rememberScrollState())
                .padding(16.dp),
            verticalArrangement = Arrangement.spacedBy(14.dp),
        ) {
            Header(state)
            Button(
                onClick = actions.onToggleSend,
                enabled = state.running || state.host.isNotBlank(),
                colors = if (state.running) {
                    ButtonDefaults.buttonColors(containerColor = Sky.SurfaceVariant, contentColor = Sky.OnSurface)
                } else {
                    ButtonDefaults.buttonColors()
                },
                modifier = Modifier.fillMaxWidth().heightIn(min = 56.dp),
                shape = RoundedCornerShape(16.dp),
            ) {
                Text(if (state.running) "Senden beenden" else "Ton des Handys senden", fontSize = 16.sp, fontWeight = FontWeight.SemiBold)
            }
            state.error?.let { Text(it, color = Sky.Error, fontSize = 14.sp) }

            state.status?.let { status ->
                Card("Lautstärke am Empfänger") { VolumeRow(state, status, actions) }
                Card("Stream") { StreamInfo(status) }
                OutlinedButton(onClick = actions.onOpenWeb, modifier = Modifier.fillMaxWidth().heightIn(min = 48.dp), shape = RoundedCornerShape(12.dp)) {
                    Text("Equalizer und WLAN-Einstellungen")
                }
            }
            Card("Geräte") { DeviceList(state, actions) }
            Card("Unterwegs") { HotspotSection(state, actions) }
            Card("Verschlüsselung") { SecuritySection(state, actions) }
            Card("Handy") {
                ToggleRow(
                    "Handy beim Senden stumm schalten",
                    "Setzt die Medienlautstärke auf 0 und stellt sie danach wieder her.",
                    state.mutePhone,
                    actions.onMutePhone,
                )
                ToggleRow(
                    "Bei Verbindungsverlust pausieren",
                    "Wie beim Abziehen von Kopfhörern: Musik und Videos halten an, wenn der Empfänger nicht mehr antwortet. Gilt ab dem nächsten Senden.",
                    state.pauseOnLoss,
                    actions.onPauseOnLoss,
                )
            }
            Text(
                "Apps mit Kopierschutz erlauben das Abgreifen ihres Tons teils nicht.",
                color = Sky.Muted,
                fontSize = 12.sp,
            )
        }
    }
}

@Composable
private fun Header(state: ScreenState) {
    val subtitle = when {
        state.running && state.status != null -> "Ton läuft über ${state.status.name}"
        state.running -> "Empfänger nicht erreichbar"
        state.host.isBlank() -> "Noch kein Gerät gewählt"
        state.status == null -> "Empfänger nicht erreichbar"
        else -> "Bereit"
    }
    Column {
        Text(state.status?.name ?: "SkyAudio", fontSize = 26.sp, fontWeight = FontWeight.Bold, color = Sky.OnSurface)
        Text(subtitle, fontSize = 14.sp, color = Sky.Muted)
    }
}

@Composable
private fun Card(title: String, content: @Composable ColumnScope.() -> Unit) {
    val shape = RoundedCornerShape(16.dp)
    Column(
        Modifier
            .fillMaxWidth()
            .background(Sky.SurfaceVariant.copy(alpha = 0.55f), shape)
            .border(1.dp, Sky.Outline.copy(alpha = 0.45f), shape)
            .padding(16.dp),
        verticalArrangement = Arrangement.spacedBy(8.dp),
    ) {
        Text(title, color = Sky.Primary, fontWeight = FontWeight.Bold, fontSize = 15.sp)
        content()
    }
}

@Composable
private fun VolumeRow(state: ScreenState, status: DeviceStatus, actions: ScreenActions) {
    Row(verticalAlignment = Alignment.CenterVertically) {
        Slider(
            value = state.volume.toFloat(),
            onValueChange = { actions.onVolume(it.toInt()) },
            valueRange = 0f..100f,
            colors = SliderDefaults.colors(thumbColor = Sky.Primary, activeTrackColor = Sky.Primary, inactiveTrackColor = Sky.Surface),
            modifier = Modifier.weight(1f),
        )
        Spacer(Modifier.width(10.dp))
        Text("${state.volume} %", color = Sky.OnSurface, fontSize = 14.sp, modifier = Modifier.width(48.dp))
    }
    ToggleRow("Stumm", null, status.muted, actions.onMute)
}

@Composable
private fun InfoRow(label: String, value: String) {
    Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.SpaceBetween) {
        Text(label, color = Sky.Muted, fontSize = 13.sp)
        Text(value, color = Sky.OnSurface, fontSize = 13.sp)
    }
}

@Composable
private fun StreamInfo(status: DeviceStatus) {
    val stateText = when (status.streamState) {
        "playing" -> "Spielt"
        "buffering" -> "Puffert"
        else -> "Wartet auf Ton"
    }
    InfoRow("Zustand", stateText)
    if (status.streamState != "idle") {
        InfoRow("Puffer", "%.0f / %.0f ms".format(status.fillMs, status.targetMs))
    }
    InfoRow("Aussetzer", status.underruns.toString())
    status.batteryText?.let { InfoRow("Akku", it) }
    InfoRow("WLAN", status.wifiText)
}

@Composable
private fun DeviceList(state: ScreenState, actions: ScreenActions) {
    var manual by remember { mutableStateOf("") }
    if (state.devices.isEmpty()) {
        Text(if (state.searching) "Suche läuft …" else "Kein Gerät gefunden.", color = Sky.Muted, fontSize = 13.sp)
    }
    for (device in state.devices) {
        val selected = device.address == state.host
        val shape = RoundedCornerShape(12.dp)
        Row(
            Modifier
                .fillMaxWidth()
                .heightIn(min = 48.dp)
                .background(if (selected) Sky.Primary else Sky.Surface.copy(alpha = 0.6f), shape)
                .clickable { actions.onSelect(device.address) }
                .padding(horizontal = 12.dp, vertical = 8.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            val color = if (selected) Sky.OnPrimary else Sky.OnSurface
            Text(device.name, color = color, fontSize = 15.sp, modifier = Modifier.weight(1f))
            Text(device.address, color = color.copy(alpha = 0.75f), fontSize = 12.sp)
        }
    }
    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
        OutlinedTextField(
            value = manual,
            onValueChange = { manual = it.trim() },
            label = { Text("Adresse von Hand") },
            singleLine = true,
            keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Uri),
            modifier = Modifier.weight(1f),
        )
        OutlinedButton(
            onClick = { if (manual.isBlank()) actions.onSearch() else { actions.onSelect(manual); manual = "" } },
            enabled = !state.searching,
            modifier = Modifier.heightIn(min = 48.dp),
        ) {
            Text(if (manual.isBlank()) "Suchen" else "Nutzen")
        }
    }
}

// Audio-Passwort: muss zu dem in der Weboberfläche des Empfängers passen. Wirkt beim nächsten Senden.
@Composable
private fun SecuritySection(state: ScreenState, actions: ScreenActions) {
    val needsKey = state.status?.encrypted == true && state.audioKey.isEmpty()
    Text(
        when {
            needsKey -> "Der Empfänger verlangt ein Audio-Passwort. Ohne bleibt es stumm."
            state.audioKey.isNotEmpty() -> "Der Ton wird verschlüsselt gesendet (AES-256)."
            else -> "Aus: Der Ton geht offen durchs WLAN."
        },
        color = if (needsKey) Sky.Error else Sky.Muted,
        fontSize = 13.sp,
    )
    OutlinedTextField(
        value = state.audioKey,
        onValueChange = actions.onAudioKey,
        label = { Text("Audio-Passwort (wie am Empfänger)") },
        singleLine = true,
        visualTransformation = androidx.compose.ui.text.input.PasswordVisualTransformation(),
        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Password),
        modifier = Modifier.fillMaxWidth(),
    )
    if (state.running) Text("Änderung wirkt beim nächsten Start des Sendens.", color = Sky.Muted, fontSize = 12.sp)
}

// Direkt mit dem Hotspot des Empfängers verbinden. Android fragt einmal in einem eigenen Dialog nach.
@Composable
private fun HotspotSection(state: ScreenState, actions: ScreenActions) {
    val connected = state.hotspotPhase == HotspotConnector.Phase.Connected
    val busy = state.hotspotPhase == HotspotConnector.Phase.Connecting
    Text(
        when (state.hotspotPhase) {
            HotspotConnector.Phase.Connected -> "Mit dem Hotspot des Empfängers verbunden. Mobile Daten bleiben für andere Apps an."
            HotspotConnector.Phase.Connecting -> "Android sucht „SkyAudio-…“. Im Dialog den Empfänger antippen."
            HotspotConnector.Phase.Failed -> "Nicht verbunden: abgebrochen, falsches Passwort oder kein Empfänger in der Nähe."
            HotspotConnector.Phase.Idle -> "Ohne Heim-WLAN: Das Handy verbindet sich selbst mit dem Hotspot des Empfängers."
        },
        color = if (state.hotspotPhase == HotspotConnector.Phase.Failed) Sky.Error else Sky.Muted,
        fontSize = 13.sp,
    )
    Button(
        onClick = actions.onHotspot,
        modifier = Modifier.fillMaxWidth().heightIn(min = 48.dp),
        shape = RoundedCornerShape(12.dp),
    ) {
        Text(if (connected || busy) "Hotspot trennen" else "Mit Empfänger-Hotspot verbinden")
    }
    if (!connected) {
        OutlinedTextField(
            value = state.hotspotPassword,
            onValueChange = actions.onHotspotPassword,
            label = { Text("Hotspot-Passwort") },
            singleLine = true,
            keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Password),
            modifier = Modifier.fillMaxWidth(),
        )
    }
}

@Composable
private fun ToggleRow(title: String, detail: String?, checked: Boolean, onChange: (Boolean) -> Unit) {
    Row(verticalAlignment = Alignment.CenterVertically, modifier = Modifier.fillMaxWidth().heightIn(min = 48.dp)) {
        Column(Modifier.weight(1f)) {
            Text(title, color = Sky.OnSurface, fontSize = 14.sp)
            if (detail != null) Text(detail, color = Sky.Muted, fontSize = 12.sp)
        }
        Spacer(Modifier.width(10.dp))
        Switch(checked, onChange, colors = SwitchDefaults.colors(checkedTrackColor = Sky.Primary, checkedThumbColor = Sky.OnPrimary))
    }
}
