<#
.SYNOPSIS
  Remove the ON-erator Windows service (files and settings are left alone).
  Run from an ELEVATED PowerShell:   .\uninstall.ps1      (preview: -WhatIf)
#>
[CmdletBinding(SupportsShouldProcess = $true)]
param([string]$ServiceName = "ON-eratorService")

$svc = Get-Service -Name $ServiceName -ErrorAction SilentlyContinue
if (-not $svc) { Write-Host "Service '$ServiceName' is not installed."; exit 0 }
if ($PSCmdlet.ShouldProcess($ServiceName, "stop and delete the service")) {
    if ($svc.Status -ne "Stopped") { Stop-Service $ServiceName -Force; Start-Sleep -Seconds 2 }
    & sc.exe delete $ServiceName
}
