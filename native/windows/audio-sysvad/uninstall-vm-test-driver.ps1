<#
.SYNOPSIS
    Completely removes `MobileBridge Microphone` (`ROOT\MoBridgeAudio`), its DriverStore package,
    and the temporary dev test certificate from the test VM.
#>
param(
    [switch]$ConfirmInsideTestVm
)
$ErrorActionPreference = 'Stop'

if (-not $ConfirmInsideTestVm) {
    Write-Error "Safety stop: pass -ConfirmInsideTestVm when running inside the test VM."
    exit 1
}

$devs = Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object {
    $_.HardwareID -contains 'ROOT\MoBridgeAudio' -or $_.FriendlyName -like '*MobileBridge Microphone*'
}
foreach ($d in $devs) {
    Write-Host "Removing device: $($d.InstanceId)" -ForegroundColor Cyan
    & pnputil.exe /remove-device $d.InstanceId
}

$oemLines = & pnputil.exe /enum-drivers
$currentOem = $null
foreach ($line in $oemLines) {
    if ($line -match 'Published Name\s*:\s*(oem\d+\.inf)') {
        $currentOem = $matches[1]
    }
    if ($line -match 'mobridge_audio\.inf' -and $currentOem) {
        Write-Host "Deleting driver package: $currentOem" -ForegroundColor Cyan
        & pnputil.exe /delete-driver $currentOem /uninstall /force
        $currentOem = $null
    }
}

foreach ($store in @('Cert:\LocalMachine\Root', 'Cert:\LocalMachine\TrustedPublisher')) {
    Get-ChildItem $store -ErrorAction SilentlyContinue |
        Where-Object { $_.Subject -eq 'CN=MoBridge Dev Test Driver Cert' } |
        ForEach-Object {
            Write-Host "Removing cert $($_.Thumbprint) from $store" -ForegroundColor Cyan
            Remove-Item -LiteralPath $_.PSPath -Force
        }
}

Write-Host "Clean uninstall complete." -ForegroundColor Green
