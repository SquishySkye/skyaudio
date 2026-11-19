# Startet die fertige App auf dem Windows-Bauserver und prüft: Fenster geht auf und läuft, zeigt den nachgebauten
# Empfänger (tools/fake_device.py), Schließen versteckt nur, ein zweiter Start holt das Fenster zurück, --minimized
# startet ohne Fenster. Macht Bildschirmfotos. SKYAUDIO_HOME hält alles vom Nutzerordner fern.
param([string]$AppDir = "publish", [string]$OutDir = "smoke", [string]$FakeDevice = "tools/fake_device.py")

$ErrorActionPreference = "Stop"
New-Item -ItemType Directory -Force $OutDir | Out-Null
$env:SKYAUDIO_HOME = (Resolve-Path $OutDir).Path
Add-Type -AssemblyName System.Windows.Forms, System.Drawing
Add-Type -Namespace Native -Name User32 -MemberDefinition '[DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr window);'

function Save-Screen([string]$path) {
    $bounds = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
    $bitmap = New-Object System.Drawing.Bitmap $bounds.Width, $bounds.Height
    $graphics = [System.Drawing.Graphics]::FromImage($bitmap)
    $graphics.CopyFromScreen($bounds.Location, [System.Drawing.Point]::Empty, $bounds.Size)
    $bitmap.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
}

function Wait-Window($app) {
    for ($i = 0; $i -lt 120 -and -not $app.HasExited -and $app.MainWindowHandle -eq 0; $i++) {
        Start-Sleep -Milliseconds 500
        $app.Refresh()
    }
    return (-not $app.HasExited -and $app.MainWindowHandle -ne 0)
}

$failed = $false
# Nachgebauter Empfänger auf Port 18080 (HTTP; 80 belegt der Bauserver selbst) und 7355 (Suche), damit Status, Lautstärke und Stream-Zeilen erscheinen
# UTF-8: Windows-Python schreibt sonst in der alten Codepage und bricht bei "Küche" ab
$env:PYTHONUTF8 = "1"
$env:SKYAUDIO_HTTP_PORT = "18080"  # die App fragt den Empfänger dann dort ab
$fake = Start-Process -FilePath "python" -ArgumentList "$FakeDevice --port 18080 --udp 7355" -WindowStyle Hidden -PassThru `
    -RedirectStandardOutput (Join-Path $OutDir "fake.txt") -RedirectStandardError (Join-Path $OutDir "fake-fehler.txt")
# Python startet auf dem Bauserver mal in 1 s, mal in 10 s: bis zu 15 s warten, bis er antwortet
$probe = $null
for ($i = 0; $i -lt 30 -and $probe -eq $null; $i++) {
    Start-Sleep -Milliseconds 500
    try { $probe = Invoke-RestMethod -Uri "http://127.0.0.1:18080/api/status" -TimeoutSec 2 } catch { $lastError = $_ }
}
if ($probe -ne $null) {
    Write-Host "Nachgebauter Empfänger antwortet: $($probe.name)"
} else {
    Write-Host "Nachgebauter Empfänger antwortet NICHT: $lastError"
    $failed = $true
}
@{ Host = "127.0.0.1"; DeviceName = "Küche"; Enabled = $true; PauseOnLoss = $true } | ConvertTo-Json |
    Set-Content (Join-Path $OutDir "settings.json") -Encoding UTF8

# 1. Normal starten: Fenster muss aufgehen und nach 10 s noch laufen
$app = Start-Process -FilePath (Join-Path $AppDir "SkyAudio.exe") -PassThru
$opened = Wait-Window $app
if ($opened) { Start-Sleep -Seconds 10 }
$alive = -not $app.HasExited
Save-Screen (Join-Path $OutDir "fenster.png")
Write-Host "Fenster offen: $opened, läuft noch: $alive"
if (-not ($opened -and $alive)) { $failed = $true }

# 2. Schließen versteckt nur, ein zweiter Start holt das Fenster zurück
if ($alive) {
    $window = $app.MainWindowHandle
    [void]$app.CloseMainWindow()
    Start-Sleep -Seconds 3
    $hidden = -not $app.HasExited -and -not [Native.User32]::IsWindowVisible($window)
    $second = Start-Process -FilePath (Join-Path $AppDir "SkyAudio.exe") -PassThru
    $second.WaitForExit(15000) | Out-Null
    Start-Sleep -Seconds 3
    $back = -not $app.HasExited -and $second.HasExited -and [Native.User32]::IsWindowVisible($window)
    Save-Screen (Join-Path $OutDir "wieder-offen.png")
    Write-Host "Nach dem Schließen unsichtbar und aktiv: $hidden, zweiter Start holt es zurück: $back"
    if (-not ($hidden -and $back)) { $failed = $true }
    Stop-Process -Id $app.Id -Force
}

# 3. Autostart (--minimized): läuft, aber ohne sichtbares Fenster
Start-Sleep -Seconds 1
$tray = Start-Process -FilePath (Join-Path $AppDir "SkyAudio.exe") -ArgumentList "--minimized" -PassThru
Start-Sleep -Seconds 8
$tray.Refresh()
$invisible = -not $tray.HasExited -and ($tray.MainWindowHandle -eq 0 -or -not [Native.User32]::IsWindowVisible($tray.MainWindowHandle))
Write-Host "--minimized: läuft ohne Fenster: $invisible"
if (-not $invisible) { $failed = $true }
if (-not $tray.HasExited) { Stop-Process -Id $tray.Id -Force }

Stop-Process -Id $fake.Id -Force -ErrorAction SilentlyContinue
$logFile = Join-Path $OutDir "protokoll.txt"
if (Test-Path $logFile) { Get-Content $logFile }
if ($failed) {
    Get-WinEvent -FilterHashtable @{ LogName = "Application"; Level = 2 } -MaxEvents 5 -ErrorAction SilentlyContinue |
        ForEach-Object { Write-Host $_.Message }
    exit 1
}
