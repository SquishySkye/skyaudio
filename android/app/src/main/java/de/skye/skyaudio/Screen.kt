package de.skye.skyaudio

import android.os.Build
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.ExtendedFloatingActionButton
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.LargeTopAppBar
import androidx.compose.material3.ListItem
import androidx.compose.material3.ListItemDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.RadioButton
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Slider
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.dynamicDarkColorScheme
import androidx.compose.material3.dynamicLightColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.nestedscroll.nestedScroll
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalInspectionMode
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp

/*
 * Oberfläche nach Material 3 (Material You): Farben aus dem Hintergrundbild ab Android 12, hell/dunkel wie das
 * System, Standard-Bausteine (große App-Leiste, Karten, Listeneinträge, Schalter, schwebende Aktionstaste).
 * Inhaltlich dieselben Karten wie das Linux-Panel und die Windows-App: Lautstärke, Stream, Geräte,
 * Verschlüsselung, dazu das Handy-Eigene (Hotspot, Handy stumm).
 */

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
    val volumeKeys: Boolean = false,  // Bedienungshilfe für die Lautstärketasten eingeschaltet
    val autoOffer: Boolean = true,    // im WLAN mit Empfänger gleich das Freigabe-Fenster öffnen
    val canPopUp: Boolean = false,    // "Über anderen Apps einblenden" erlaubt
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
    val onVolumeKeys: () -> Unit = {},
    val onAutoOffer: (Boolean) -> Unit = {},
    val onAllowPopUp: () -> Unit = {},
)

/** Material You ab Android 12; sonst (und in den Bildschirmtests) das Standard-Farbschema von Material 3. */
@Composable
private fun SkyAudioTheme(content: @Composable () -> Unit) {
    val dark = isSystemInDarkTheme()
    val dynamic = Build.VERSION.SDK_INT >= Build.VERSION_CODES.S && !LocalInspectionMode.current
    val colors = when {
        dynamic && dark -> dynamicDarkColorScheme(LocalContext.current)
        dynamic -> dynamicLightColorScheme(LocalContext.current)
        dark -> darkColorScheme()
        else -> lightColorScheme()
    }
    MaterialTheme(colorScheme = colors, content = content)
}

@Composable
fun SkyAudioScreen(state: ScreenState, actions: ScreenActions) {
    SkyAudioTheme {
        val scroll = TopAppBarDefaults.exitUntilCollapsedScrollBehavior()
        Scaffold(
            modifier = Modifier.nestedScroll(scroll.nestedScrollConnection),
            topBar = {
                LargeTopAppBar(
                    title = {
                        Column {
                            Text(state.status?.name ?: "SkyAudio", maxLines = 1, overflow = TextOverflow.Ellipsis)
                            Text(subtitle(state), style = MaterialTheme.typography.bodyMedium,
                                color = MaterialTheme.colorScheme.onSurfaceVariant, maxLines = 1, overflow = TextOverflow.Ellipsis)
                        }
                    },
                    scrollBehavior = scroll,
                )
            },
            // Hauptaktion als schwebende Taste: Senden starten (Android fragt dann nach der Freigabe) oder beenden
            floatingActionButton = {
                if (state.running || state.host.isNotBlank()) {
                    ExtendedFloatingActionButton(
                        onClick = actions.onToggleSend,
                        containerColor = if (state.running) MaterialTheme.colorScheme.secondaryContainer else MaterialTheme.colorScheme.primaryContainer,
                    ) { Text(if (state.running) "Senden beenden" else "Ton senden") }
                }
            },
        ) { padding ->
            Column(
                Modifier
                    .fillMaxSize()
                    .padding(padding)
                    .verticalScroll(rememberScrollState())
                    .padding(start = 16.dp, end = 16.dp, bottom = 96.dp), // Platz unter der schwebenden Taste
                verticalArrangement = Arrangement.spacedBy(12.dp),
            ) {
                state.error?.let { Banner(it, error = true) }
                if (state.status?.lowBattery == true) {
                    Banner("Akku des Empfängers fast leer: Er ist nach einem Spannungseinbruch neu gestartet und sendet mit weniger Leistung. Bitte laden.", error = false)
                }
                state.status?.let { status ->
                    SectionCard("Lautstärke am Empfänger") { VolumeSection(state, status, actions) }
                    SectionCard("Stream") { StreamSection(status, state, actions) }
                }
                SectionCard("Geräte") { DeviceSection(state, actions) }
                SectionCard("Verschlüsselung") { SecuritySection(state, actions) }
                SectionCard("Unterwegs") { HotspotSection(state, actions) }
                SectionCard("Handy") {
                    SwitchItem("Automatisch anbieten, wenn SkyAudio da ist",
                        "Betritt das Handy ein WLAN mit Empfänger, öffnet sich gleich das Freigabe-Fenster. Ein Tipp, und der Ton läuft.",
                        state.autoOffer, actions.onAutoOffer)
                    if (state.autoOffer && !state.canPopUp) {
                        ListItem(
                            headlineContent = { Text("Fenster aus dem Hintergrund erlauben") },
                            supportingContent = {
                                Text("„Über anderen Apps einblenden“ erlauben, bei Xiaomi zusätzlich „Pop-up-Fenster im Hintergrund anzeigen“. Sonst kommt nur eine Benachrichtigung.")
                            },
                            trailingContent = { FilledTonalButton(onClick = actions.onAllowPopUp) { Text("Erlauben") } },
                            colors = itemColors(),
                        )
                    }
                    SwitchItem("Handy beim Senden stumm schalten", "Setzt die Medienlautstärke auf 0 und stellt sie danach wieder her.",
                        state.mutePhone, actions.onMutePhone)
                    ListItem(
                        headlineContent = { Text("Lautstärketasten regeln den Empfänger") },
                        supportingContent = {
                            Text(if (state.volumeKeys) "An: Beim Senden ändern die Tasten die Lautstärke am Empfänger."
                                 else "Einmal in den Bedienungshilfen „Lautstärketasten für SkyAudio“ einschalten. Ohne klappt es nur, wenn Android die Tasten von selbst hierher schickt.")
                        },
                        trailingContent = if (state.volumeKeys) null else {
                            { FilledTonalButton(onClick = actions.onVolumeKeys) { Text("Einschalten") } }
                        },
                        colors = itemColors(),
                    )
                }
                Text("Apps mit Kopierschutz erlauben das Abgreifen ihres Tons teils nicht.",
                    style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.padding(horizontal = 4.dp))
            }
        }
    }
}

/** Zeile unter dem Gerätenamen, dieselben Zustände wie im Linux-Panel. */
private fun subtitle(state: ScreenState): String = when {
    state.running && state.status != null -> "Ton läuft über ${state.status.name}"
    state.running -> "Empfänger nicht erreichbar"
    state.host.isBlank() -> "Bitte einen Empfänger wählen"
    state.status == null -> "Empfänger nicht erreichbar"
    else -> "Senden ist aus"
}

@Composable
private fun SectionCard(title: String, content: @Composable ColumnScope.() -> Unit) {
    Card(Modifier.fillMaxWidth(), colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLow)) {
        Column(Modifier.padding(vertical = 12.dp)) {
            Text(title, style = MaterialTheme.typography.titleMedium, color = MaterialTheme.colorScheme.primary,
                modifier = Modifier.padding(horizontal = 16.dp, vertical = 4.dp))
            content()
        }
    }
}

/** Hinweis- oder Fehlerkarte (Fehler in den Fehlerfarben des Schemas). */
@Composable
private fun Banner(text: String, error: Boolean) {
    val scheme = MaterialTheme.colorScheme
    Card(
        Modifier.fillMaxWidth(),
        colors = CardDefaults.cardColors(
            containerColor = if (error) scheme.errorContainer else scheme.tertiaryContainer,
            contentColor = if (error) scheme.onErrorContainer else scheme.onTertiaryContainer,
        ),
    ) { Text(text, style = MaterialTheme.typography.bodyMedium, modifier = Modifier.padding(16.dp)) }
}

// Listeneinträge liegen auf der Karte: transparenter Hintergrund statt der Standard-Fläche
@Composable
private fun itemColors() = ListItemDefaults.colors(containerColor = Color.Transparent)

@Composable
private fun SwitchItem(title: String, detail: String?, checked: Boolean, onChange: (Boolean) -> Unit) {
    ListItem(
        headlineContent = { Text(title) },
        supportingContent = detail?.let { { Text(it) } },
        trailingContent = { Switch(checked, onChange) },
        colors = itemColors(),
    )
}

@Composable
private fun VolumeSection(state: ScreenState, status: DeviceStatus, actions: ScreenActions) {
    Row(Modifier.padding(horizontal = 16.dp), verticalAlignment = Alignment.CenterVertically) {
        Slider(value = state.volume.toFloat(), onValueChange = { actions.onVolume(it.toInt()) }, valueRange = 0f..100f,
            modifier = Modifier.weight(1f))
        Spacer(Modifier.width(12.dp))
        Text("${state.volume} %", style = MaterialTheme.typography.labelLarge, modifier = Modifier.width(48.dp))
    }
    SwitchItem("Stumm", null, status.muted, actions.onMute)
}

@Composable
private fun InfoRow(label: String, value: String) {
    Row(Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 4.dp), horizontalArrangement = Arrangement.SpaceBetween) {
        Text(label, style = MaterialTheme.typography.bodyMedium, color = MaterialTheme.colorScheme.onSurfaceVariant)
        Text(value, style = MaterialTheme.typography.bodyMedium)
    }
}

@Composable
private fun StreamSection(status: DeviceStatus, state: ScreenState, actions: ScreenActions) {
    InfoRow("Zustand", when (status.streamState) {
        "playing" -> "Spielt"
        "buffering" -> "Puffert"
        else -> "Wartet auf Ton"
    })
    if (status.streamState != "idle") {
        InfoRow("Format", "%.1f kHz · %d Bit".format(status.rate / 1000.0, status.bits))
        InfoRow("Puffer", "%.0f / %.0f ms".format(status.fillMs, status.targetMs))
    }
    InfoRow("Aussetzer", status.underruns.toString())
    status.batteryText?.let { InfoRow("Akku", it) }
    InfoRow("WLAN", status.wifiText)
    TextButton(onClick = actions.onOpenWeb, modifier = Modifier.padding(horizontal = 4.dp)) {
        Text("Equalizer und Einstellungen im Browser")
    }
    SwitchItem("Bei Verbindungsverlust pausieren",
        "Wie beim Abziehen von Kopfhörern: Musik und Videos halten an, wenn der Empfänger nicht mehr antwortet.",
        state.pauseOnLoss, actions.onPauseOnLoss)
}

@Composable
private fun DeviceSection(state: ScreenState, actions: ScreenActions) {
    var manual by remember { mutableStateOf("") }
    if (state.devices.isEmpty() && !state.searching) {
        Text("Kein Empfänger gefunden. Unterwegs zuerst mit dem Hotspot verbinden (unten).",
            style = MaterialTheme.typography.bodyMedium, color = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.padding(horizontal = 16.dp, vertical = 8.dp))
    }
    for (device in state.devices) {
        val selected = device.address == state.host
        ListItem(
            headlineContent = { Text(device.name) },
            supportingContent = { Text(device.address) },
            leadingContent = { RadioButton(selected = selected, onClick = { actions.onSelect(device.address) }) },
            colors = itemColors(),
            modifier = Modifier.fillMaxWidth(),
        )
    }
    Row(Modifier.padding(horizontal = 16.dp), verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
        OutlinedTextField(
            value = manual,
            onValueChange = { manual = it.trim() },
            label = { Text("Adresse von Hand") },
            singleLine = true,
            keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Uri),
            modifier = Modifier.weight(1f),
        )
        if (state.searching) {
            CircularProgressIndicator(Modifier.size(24.dp), strokeWidth = 3.dp)
        } else {
            FilledTonalButton(onClick = { if (manual.isBlank()) actions.onSearch() else { actions.onSelect(manual); manual = "" } }) {
                Text(if (manual.isBlank()) "Suchen" else "Nutzen")
            }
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
        style = MaterialTheme.typography.bodyMedium,
        color = if (needsKey) MaterialTheme.colorScheme.error else MaterialTheme.colorScheme.onSurfaceVariant,
        modifier = Modifier.padding(horizontal = 16.dp, vertical = 4.dp),
    )
    OutlinedTextField(
        value = state.audioKey,
        onValueChange = actions.onAudioKey,
        label = { Text("Audio-Passwort (wie am Empfänger)") },
        singleLine = true,
        visualTransformation = PasswordVisualTransformation(),
        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Password),
        modifier = Modifier.fillMaxWidth().padding(horizontal = 16.dp),
    )
    if (state.running) {
        Text("Änderung wirkt beim nächsten Start des Sendens.", style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant, modifier = Modifier.padding(horizontal = 16.dp, vertical = 4.dp))
    }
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
        style = MaterialTheme.typography.bodyMedium,
        color = if (state.hotspotPhase == HotspotConnector.Phase.Failed) MaterialTheme.colorScheme.error else MaterialTheme.colorScheme.onSurfaceVariant,
        modifier = Modifier.padding(horizontal = 16.dp, vertical = 4.dp),
    )
    if (!connected) {
        OutlinedTextField(
            value = state.hotspotPassword,
            onValueChange = actions.onHotspotPassword,
            label = { Text("Hotspot-Passwort") },
            singleLine = true,
            visualTransformation = PasswordVisualTransformation(),
            keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Password),
            modifier = Modifier.fillMaxWidth().padding(horizontal = 16.dp),
        )
        Spacer(Modifier.height(8.dp))
    }
    OutlinedButton(onClick = actions.onHotspot, modifier = Modifier.fillMaxWidth().padding(horizontal = 16.dp),
        contentPadding = PaddingValues(vertical = 12.dp)) {
        Text(if (connected || busy) "Hotspot trennen" else "Mit Empfänger-Hotspot verbinden")
    }
}
