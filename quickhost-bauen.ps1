<#
  Baut Quick Host fuer den Raspberry Pi 5 (arm64).

  Ergebnis im Ordner "ausgabe":
    quickhost-arm64.tar   fertiges Docker-Image
    docker-compose.yml    Eintrag fuer deine Compose-Datei
    Caddyfile             Eintrag fuer dein Caddyfile

  Benoetigt weder Docker noch WSL. Der Compiler Zig wird beim ersten Mal
  von ziglang.org geladen (ca. 100 MB) und bleibt im Ordner "tools".
  Dieses Skript allein genuegt: Liegt der Quellcode nicht daneben, holt es
  den aktuellen Stand selbst von GitHub.

  Start: Doppelklick auf quickhost-bauen.cmd, oder
         powershell -ExecutionPolicy Bypass -File .\quickhost-bauen.ps1
#>
param([switch]$OhnePause)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'   # Sonst laedt PowerShell 5 sehr langsam
Set-StrictMode -Version 2

$ZigVersion = '0.17.1'
$ZigSha256  = 'b03f477a1943673e02aca0f570e8030dffd536ce1f45cbc4d3326ec31159562e'
$Project    = 'https://github.com/ThomasMair/Quick-Host/archive/refs/heads/main.zip'

# Nach einem Doppelklick schliesst sich das Fenster sonst, bevor man etwas lesen kann.
function Wait-Window {
    $own = [Environment]::GetCommandLineArgs() -match '^[-/][fc]'
    if ($OhnePause -or -not $own -or [Console]::IsInputRedirected) { return }
    Write-Host ''
    try { [void](Read-Host 'Zum Schliessen die Eingabetaste druecken') } catch { }
}
trap {
    Write-Host ''
    Write-Host "FEHLER: $_" -ForegroundColor Red
    Wait-Window
    exit 1
}

$Root  = $PSScriptRoot
$Tools = Join-Path $Root "tools\zig-$ZigVersion"
$Zig   = Join-Path $Tools 'zig.exe'
$Build = Join-Path $Root 'build'
$Out   = Join-Path $Root 'ausgabe'

function Get-Sha256([byte[]]$Bytes) {
    $sha = [Security.Cryptography.SHA256]::Create()
    try { return ([BitConverter]::ToString($sha.ComputeHash($Bytes)) -replace '-', '').ToLowerInvariant() }
    finally { $sha.Dispose() }
}

# Schreibt einen Eintrag im tar-Format. Eigener Code, weil Windows keine
# Linux-Dateirechte kennt und das Programm sonst nicht ausfuehrbar waere.
function Add-TarEntry([IO.Stream]$Stream, [string]$Name, [byte[]]$Data, [int]$Mode, [char]$Type) {
    $header = New-Object byte[] 512
    $put = {
        param([int]$Offset, [string]$Text)
        $b = [Text.Encoding]::ASCII.GetBytes($Text)
        [Array]::Copy($b, 0, $header, $Offset, $b.Length)
    }
    $octal = { param([long]$Value, [int]$Digits) [Convert]::ToString($Value, 8).PadLeft($Digits, '0') }
    & $put 0   $Name
    & $put 100 (& $octal $Mode 7)
    & $put 108 '0000000'
    & $put 116 '0000000'
    & $put 124 (& $octal $Data.Length 11)
    & $put 136 '00000000000'
    & $put 148 '        '
    & $put 156 ([string]$Type)
    & $put 257 "ustar`0"
    & $put 263 '00'
    $sum = 0
    foreach ($b in $header) { $sum += $b }
    & $put 148 ((& $octal $sum 6) + "`0 ")
    $Stream.Write($header, 0, 512)
    if ($Data.Length -gt 0) {
        $Stream.Write($Data, 0, $Data.Length)
        $rest = $Data.Length % 512
        if ($rest) { $Stream.Write((New-Object byte[] (512 - $rest)), 0, 512 - $rest) }
    }
}

function Complete-Tar([IO.Stream]$Stream) { $Stream.Write((New-Object byte[] 1024), 0, 1024) }

[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
New-Item -ItemType Directory -Force $Build, $Out | Out-Null

function Expand-Zip([string]$File, [string]$Target) {
    New-Item -ItemType Directory -Force $Target | Out-Null
    & "$env:SystemRoot\System32\tar.exe" -xf $File -C $Target --strip-components=1
    if ($LASTEXITCODE -ne 0) { throw "$File liess sich nicht entpacken. Bitte noch einmal starten." }
    Remove-Item $File
}

# --- 0. Quellcode --------------------------------------------------------------
$Source = $Root
if ('src', 'web', 'docker-compose.yml', 'Caddyfile' | Where-Object { -not (Test-Path (Join-Path $Root $_)) }) {
    Write-Host 'Lade den Quellcode von GitHub ...'
    $Source = Join-Path $Build 'quellcode'
    if (Test-Path $Source) { Remove-Item $Source -Recurse -Force }
    try { Invoke-WebRequest $Project -OutFile "$Source.zip" -UseBasicParsing }
    catch { throw "Der Quellcode liess sich nicht von GitHub laden. Besteht eine Internetverbindung?`n$_" }
    Expand-Zip "$Source.zip" $Source
}

# --- 1. Compiler ---------------------------------------------------------------
$zip = "$Tools.zip"   # Bleibt bis zum Schluss liegen: ist sie noch da, wurde das Entpacken abgebrochen.
if (-not (Test-Path $Zig) -or (Test-Path $zip)) {
    Write-Host "Lade Compiler Zig $ZigVersion (ca. 100 MB) ..."
    New-Item -ItemType Directory -Force $Tools | Out-Null
    Invoke-WebRequest "https://ziglang.org/download/$ZigVersion/zig-x86_64-windows-$ZigVersion.zip" -OutFile $zip -UseBasicParsing
    if ((Get-FileHash $zip -Algorithm SHA256).Hash -ne $ZigSha256) {
        Remove-Item $zip
        throw 'Der Compiler wurde beschaedigt geladen. Bitte noch einmal starten.'
    }
    Expand-Zip $zip $Tools
}

# --- 2. Programm uebersetzen ---------------------------------------------------
Write-Host 'Uebersetze Quick Host fuer arm64 (kann ein paar Minuten dauern) ...'
$sources = Get-ChildItem (Join-Path $Source 'src') -Filter *.cpp | Sort-Object Name | ForEach-Object { $_.FullName }
$program = Join-Path $Build 'quickhost'
# Der Kernel des Pi 5 nutzt 16-KB-Speicherseiten, daher max-page-size.
$flags = @('-target', 'aarch64-linux-musl', '-mcpu=baseline+crc', '-std=c++20', '-O2', '-flto', '-fno-rtti',
           '-Wall', '-Wextra', '-Wshadow', '-Werror', '-Wno-c23-extensions',
           '-static', '-s', '-Wl,-z,max-page-size=65536')
& $Zig c++ @flags -o $program @sources
if ($LASTEXITCODE -ne 0) { throw 'Das Uebersetzen ist fehlgeschlagen.' }

# --- 3. Docker-Image packen ----------------------------------------------------
Write-Host 'Packe Docker-Image ...'
$none = New-Object byte[] 0
$utf8 = New-Object Text.UTF8Encoding $false

$layer = New-Object IO.MemoryStream
Add-TarEntry $layer 'quickhost' ([IO.File]::ReadAllBytes($program)) 493 '0'   # 0755
Add-TarEntry $layer 'run/' $none 493 '5'
Add-TarEntry $layer 'run/quickhost/' $none 448 '5'                           # 0700
Complete-Tar $layer
$layerBytes = $layer.ToArray()
$layerSha = Get-Sha256 $layerBytes

$created = '2026-01-01T00:00:00Z'
$config = '{"architecture":"arm64","os":"linux","created":"' + $created + '",' +
    '"config":{"Entrypoint":["/quickhost"],"ExposedPorts":{"8090/tcp":{}},"WorkingDir":"/","StopSignal":"SIGTERM"},' +
    '"rootfs":{"type":"layers","diff_ids":["sha256:' + $layerSha + '"]},' +
    '"history":[{"created":"' + $created + '","created_by":"quickhost-bauen.ps1"}]}'
$configBytes = $utf8.GetBytes($config)
$configSha = Get-Sha256 $configBytes
$manifest = '[{"Config":"' + $configSha + '.json","RepoTags":["quickhost:latest"],"Layers":["' + $layerSha + '/layer.tar"]}]'

$image = Join-Path $Out 'quickhost-arm64.tar'
$file = [IO.File]::Create($image)
try {
    Add-TarEntry $file "$configSha.json" $configBytes 420 '0'                # 0644
    Add-TarEntry $file "$layerSha/" $none 493 '5'
    Add-TarEntry $file "$layerSha/layer.tar" $layerBytes 420 '0'
    Add-TarEntry $file 'manifest.json' ($utf8.GetBytes($manifest)) 420 '0'
    Complete-Tar $file
} finally { $file.Dispose() }

Copy-Item (Join-Path $Source 'docker-compose.yml'), (Join-Path $Source 'Caddyfile') $Out -Force

Write-Host ''
Write-Host ("Fertig: {0} ({1:N0} KB)" -f $image, ((Get-Item $image).Length / 1KB)) -ForegroundColor Green
Write-Host 'Auf dem Raspberry Pi:'
Write-Host '  docker load -i quickhost-arm64.tar'
Write-Host '  docker compose up -d'
Wait-Window
