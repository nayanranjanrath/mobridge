<#
.SYNOPSIS
    Verifies inside the test VM that `MobileBridge Microphone` appears in Device Manager
    and Windows Audio endpoints, then optionally streams a 5s 440 Hz tone into audio_ring.bin.
#>
param(
    [switch]$PlayTestTone
)
$ErrorActionPreference = 'Stop'

Write-Host "--- PnP Audio Device ---" -ForegroundColor Cyan
Get-PnpDevice -Class MEDIA -ErrorAction SilentlyContinue |
    Where-Object { $_.FriendlyName -like '*MobileBridge*' } |
    Select-Object Status, Class, FriendlyName, InstanceId | Format-Table -AutoSize

Write-Host "--- Audio Endpoint Registry (Capture) ---" -ForegroundColor Cyan
Get-PnpDevice -Class AudioEndpoint -ErrorAction SilentlyContinue |
    Where-Object { $_.FriendlyName -like '*MobileBridge*' } |
    Select-Object Status, Class, FriendlyName, InstanceId | Format-Table -AutoSize

if ($PlayTestTone) {
    $hostExe = Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) 'mobridge_audio_host.exe'
    if (Test-Path $hostExe) {
        Write-Host "Feeding 5-second 440 Hz tone into audio_ring.bin (open Sound Settings / Sound Recorder now!)..." -ForegroundColor Green
        & $hostExe --self-test 5
    } else {
        Write-Warning "mobridge_audio_host.exe not found next to this script."
    }
}
