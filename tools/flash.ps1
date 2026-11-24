# Compile and upload the firmware over the board's UART (CH343) USB-C port - never the native USB port.
# Windows PowerShell:
#   .\tools\flash.ps1                 find the board, compile, upload
#   .\tools\flash.ps1 -Port COM12     skip detection
#   .\tools\flash.ps1 -DryRun         print what would run
param(
    [string]$Port = "",
    [string]$Fqbn = "esp32:esp32:esp32s3:USBMode=default",   # USB-OTG (TinyUSB) is required for the native HID keyboard
    [string]$UartVidPid = "1A86:55D3",                        # CH343; the board's "UART" port
    [int]$Attempts = 10,
    [switch]$CompileOnly,
    [switch]$DryRun
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$sketch = Join-Path $root "firmware\on-erator"

if (-not (Test-Path (Join-Path $sketch "config.h"))) {
    Write-Error "No firmware\on-erator\config.h - run: python tools\gen-config.py"
}

$cli = (Get-Command arduino-cli -ErrorAction SilentlyContinue).Source
if (-not $cli) { $cli = Join-Path $env:LOCALAPPDATA "arduino-cli\arduino-cli.exe" }
if (-not (Test-Path $cli)) { Write-Error "arduino-cli not found. Install it from https://arduino.github.io/arduino-cli/" }

function Run($cliArgs) {
    if ($DryRun) { Write-Host "[dry run] $cli $($cliArgs -join ' ')"; return 0 }
    & $cli @cliArgs
    return $LASTEXITCODE
}

Write-Host "==> Compiling ($Fqbn)"
if ((Run @("compile", "--fqbn", $Fqbn, $sketch)) -ne 0) { exit 1 }
if ($CompileOnly) { Write-Host "==> Compile only - done."; exit 0 }

if (-not $Port) {
    $want = $UartVidPid.Split(":")
    $json = & $cli board list --format json | ConvertFrom-Json
    $ports = if ($json.detected_ports) { $json.detected_ports } else { $json }
    foreach ($p in $ports) {
        $props = $p.port.properties
        if ($props -and ($props.vid -replace "^0x", "") -eq $want[0] -and ($props.pid -replace "^0x", "") -eq $want[1]) { $Port = $p.port.address; break }
    }
}
if (-not $Port) {
    if ($DryRun) { $Port = "<detected-port>" }
    else { Write-Error "Couldn't find the UART port (USB ID $UartVidPid). Plug in the board's UART USB-C port or pass -Port COMn." }
}

Write-Host "==> Uploading to $Port (retries up to $Attempts times; 'Wrong boot mode' failures are normal)"
for ($n = 1; $n -le $Attempts; $n++) {
    if ((Run @("upload", "--fqbn", $Fqbn, "--port", $Port, $sketch)) -eq 0) { Write-Host "==> Done."; exit 0 }
    Write-Host "==> Attempt $n failed, retrying..."
    Start-Sleep -Seconds 1
}
Write-Error "Upload failed after $Attempts attempts."
