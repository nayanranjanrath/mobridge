<#
.SYNOPSIS
    Installs the test-signed `MobileBridge Microphone` WaveRT driver ONLY inside an isolated
    Windows 11 test VM (never on an everyday Secure Boot PC).
#>
param(
    [switch]$ConfirmInsideTestVm
)
$ErrorActionPreference = 'Stop'

if (-not $ConfirmInsideTestVm) {
    Write-Error "Safety stop: pass -ConfirmInsideTestVm ONLY when running inside a dedicated Windows 11 test VM."
    exit 1
}

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    Write-Error "Run this script in an elevated (Administrator) PowerShell inside the test VM."
    exit 1
}

$bcd = (& bcdedit /enum '{current}' 2>&1) | Out-String
if ($bcd -notmatch 'testsigning\s+Yes') {
    Write-Warning "testsigning is NOT enabled in this VM yet."
    Write-Host "Inside the test VM (with Secure Boot disabled in VM settings), run:" -ForegroundColor Yellow
    Write-Host "  bcdedit /set testsigning on"
    Write-Host "Then reboot the VM and re-run this script."
    exit 2
}

$dir = Split-Path -Parent $MyInvocation.MyCommand.Path
$cer = Join-Path $dir 'mobridge_dev_test.cer'
$inf = Join-Path $dir 'mobridge_audio.inf'
$devgen = Join-Path $dir 'devgen.exe'

if (-not (Test-Path $cer) -or -not (Test-Path $inf)) {
    throw "Missing mobridge_dev_test.cer or mobridge_audio.inf in $dir"
}

Write-Host "1/4 Trusting dev test certificate (public .cer only) inside test VM..." -ForegroundColor Cyan
Import-Certificate -FilePath $cer -CertStoreLocation 'Cert:\LocalMachine\Root' | Out-Null
Import-Certificate -FilePath $cer -CertStoreLocation 'Cert:\LocalMachine\TrustedPublisher' | Out-Null

Write-Host "2/4 Adding driver package to VM DriverStore via pnputil..." -ForegroundColor Cyan
& pnputil.exe /add-driver $inf /install
if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 259) {
    throw "pnputil failed (exit $LASTEXITCODE)"
}

Write-Host "3/4 Creating virtual device node ROOT\MoBridgeAudio..." -ForegroundColor Cyan
$existing = Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.HardwareID -contains 'ROOT\MoBridgeAudio' }
if (-not $existing) {
    if (-not (Test-Path $devgen)) { throw "Missing devgen.exe in $dir" }
    & $devgen /add /bus ROOT /hardwareid 'ROOT\MoBridgeAudio'
    if ($LASTEXITCODE -ne 0) { throw "devgen failed (exit $LASTEXITCODE)" }
    Start-Sleep -Seconds 2
} else {
    Write-Host "ROOT\MoBridgeAudio already present."
}

Write-Host "4/4 Checking device status..." -ForegroundColor Cyan
Get-PnpDevice -ErrorAction SilentlyContinue |
    Where-Object { $_.FriendlyName -like '*MobileBridge*' -or $_.HardwareID -contains 'ROOT\MoBridgeAudio' } |
    Select-Object Status, Class, FriendlyName, InstanceId | Format-Table -AutoSize
