# deploy.ps1 - stop the service, publish it (and the screen-capture helper) into .\publish, start it again.
#
# Run from an elevated PowerShell:   .\deploy.ps1
# (Everything is relative to this script's folder, so it works wherever you cloned the repo.)
# Log: deploy.log next to this script.

param(
    [string]$ServiceName = "ON-eratorService"
)

$projectDir = $PSScriptRoot
$publishDir = Join-Path $projectDir "publish"
$logFile    = Join-Path $projectDir "deploy.log"
$dotnet     = (Get-Command dotnet -ErrorAction SilentlyContinue).Source
if (-not $dotnet) { $dotnet = Join-Path $env:ProgramFiles "dotnet\dotnet.exe" }

function Log($msg) {
    $line = "$(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')  $msg"
    Write-Host $line
    Add-Content -Path $logFile -Value $line
}

function Publish($name, $path) {
    Log "Publishing $name..."
    $out = & $dotnet publish $path -c Release -o $publishDir 2>&1
    $code = $LASTEXITCODE
    Log ($out | Out-String).Trim()
    if ($code -ne 0) { Log "ERROR: publishing $name failed (exit $code)"; exit 1 }
}

Log "==> Deploy started"

# Stop the service so its DLLs aren't locked
$svc = Get-Service $ServiceName -ErrorAction SilentlyContinue
if ($svc -and $svc.Status -ne "Stopped") {
    Log "Stopping $ServiceName..."
    Stop-Service $ServiceName -Force
    Start-Sleep -Seconds 3
}
Get-Process -Name "OnEratorService" -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep -Seconds 1

Publish "OnEratorService"    $projectDir
Publish "ScreenCaptureHelper" (Join-Path $projectDir "ScreenCaptureHelper")

if (-not $svc) {
    Log "Service '$ServiceName' isn't installed yet - run install.ps1 first. (Publish succeeded.)"
    exit 0
}

Log "Starting $ServiceName..."
Start-Service $ServiceName
Start-Sleep -Seconds 2
$svc = Get-Service $ServiceName
Log "Service status: $($svc.Status)"
if ($svc.Status -eq "Running") { Log "==> Deploy complete"; exit 0 }
Log "ERROR: service did not start"
exit 1
