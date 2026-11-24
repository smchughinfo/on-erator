<#
.SYNOPSIS
  Install (or update) the ON-erator Windows service.

.DESCRIPTION
  Run from an ELEVATED PowerShell in this folder:   .\install.ps1
  Preview without changing anything:               .\install.ps1 -WhatIf

  What it does:
    1. Checks for the .NET SDK and ffmpeg (warns, doesn't fail, if ffmpeg is missing).
    2. Publishes OnEratorService and ScreenCaptureHelper into .\publish
    3. Creates the "ON-eratorService" Windows service (automatic start, runs as LocalSystem - required so it
       can see the Windows sign-in screen) and tells Windows to restart it if it ever crashes.
    4. Starts it.

  To update later, run .\deploy.ps1 (stops, republishes, starts).
#>
[CmdletBinding(SupportsShouldProcess = $true)]
param(
    [string]$ServiceName = "ON-eratorService"
)

$ErrorActionPreference = "Stop"
$projectDir = $PSScriptRoot
$publishDir = Join-Path $projectDir "publish"
$exe        = Join-Path $publishDir "OnEratorService.exe"

function Step($msg) { Write-Host "==> $msg" }

# --- elevation (not needed for a -WhatIf preview) ---
$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin -and -not $WhatIfPreference) {
    Write-Error "Run this from an elevated (Administrator) PowerShell."
}

# --- prerequisites ---
$dotnet = (Get-Command dotnet -ErrorAction SilentlyContinue).Source
if (-not $dotnet) { Write-Error ".NET SDK not found. Install the .NET 10 SDK: https://dotnet.microsoft.com/download" }
$sdks = (& $dotnet --list-sdks) -join "`n"
if ($sdks -notmatch "(?m)^10\.") { Write-Warning "No .NET 10 SDK found (the service targets net10.0-windows). Installed: `n$sdks" }

$ffmpeg = "C:\ffmpeg\bin\ffmpeg.exe"
$settings = Join-Path $projectDir "appsettings.json"
if (Test-Path $settings) {
    try { $cfg = Get-Content $settings -Raw | ConvertFrom-Json; if ($cfg.FfmpegPath) { $ffmpeg = $cfg.FfmpegPath } } catch { }
}
if (-not (Test-Path $ffmpeg)) {
    Write-Warning "ffmpeg not found at $ffmpeg - live video won't work until you install it and/or set FfmpegPath in appsettings.json."
}

# --- publish ---
if ($PSCmdlet.ShouldProcess($publishDir, "dotnet publish OnEratorService + ScreenCaptureHelper")) {
    Step "Publishing OnEratorService"
    & $dotnet publish $projectDir -c Release -o $publishDir
    if ($LASTEXITCODE -ne 0) { Write-Error "Publishing the service failed." }
    Step "Publishing ScreenCaptureHelper"
    & $dotnet publish (Join-Path $projectDir "ScreenCaptureHelper") -c Release -o $publishDir
    if ($LASTEXITCODE -ne 0) { Write-Error "Publishing the helper failed." }
}

# --- service ---
$existing = Get-Service -Name $ServiceName -ErrorAction SilentlyContinue
if ($existing) {
    if ($PSCmdlet.ShouldProcess($ServiceName, "stop the existing service and point it at $exe")) {
        if ($existing.Status -ne "Stopped") { Stop-Service $ServiceName -Force; Start-Sleep -Seconds 2 }
        & sc.exe config $ServiceName binPath= "`"$exe`"" start= auto | Out-Null
    }
} else {
    if ($PSCmdlet.ShouldProcess($ServiceName, "create Windows service (automatic start, LocalSystem)")) {
        New-Service -Name $ServiceName -BinaryPathName "`"$exe`"" -DisplayName "ON-erator Service" `
            -Description "ON-erator: serial link, screen capture, mouse and live video for the ESP32-S3" `
            -StartupType Automatic | Out-Null
    }
}
if ($PSCmdlet.ShouldProcess($ServiceName, "configure restart-on-failure")) {
    & sc.exe failure $ServiceName reset= 86400 actions= restart/5000/restart/5000/restart/60000 | Out-Null
}
if ($PSCmdlet.ShouldProcess($ServiceName, "start the service")) {
    Start-Service $ServiceName
    Start-Sleep -Seconds 2
    Get-Service $ServiceName | Format-Table Name, Status, StartType -AutoSize
}

Write-Host ""
Write-Host "Done. appsettings.json has SerialPort set to ""auto"" (it finds the board's UART chip by USB ID). If you have"
Write-Host "two adapters of the same kind, set it to the COM port Device Manager shows for 'USB-Enhanced-SERIAL CH343'"
Write-Host "and then run: Restart-Service $ServiceName"
