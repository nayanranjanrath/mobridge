<#
.SYNOPSIS
    Phase 0 Android device capability probe via ADB (read-only).
    Designed for TECNO Spark 10 5G and subsequent Android compatibility targets.
#>
[CmdletBinding()]
param(
    [string]$OutputDir = ''
)

if ([string]::IsNullOrWhiteSpace($OutputDir)) {
    $scriptDir = if ($PSScriptRoot) { $PSScriptRoot } else { Split-Path -Parent $MyInvocation.MyCommand.Path }
    $OutputDir = Join-Path $scriptDir '..\docs\device-reports'
}

$adb = Get-Command adb -ErrorAction SilentlyContinue
if (-not $adb) {
    Write-Error 'adb not found on PATH. Install Android SDK Platform-Tools first.'
    exit 1
}

$devices = & adb devices | Select-String -Pattern '\tdevice$'
if (-not $devices) {
    Write-Error 'No authorized Android device detected. Connect phone via USB, enable USB debugging, and authorize this PC.'
    exit 1
}

New-Item -ItemType Directory -Force -Path $OutputDir | Out-Null
$timestamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$model = (& adb shell getprop ro.product.model).Trim() -replace '[^a-zA-Z0-9_-]', '_'
$reportPath = Join-Path $OutputDir ("{0}_{1}.txt" -f $model, $timestamp)

$sections = @(
    @{ Title = 'DEVICE IDENTITY'; Cmd = 'getprop ro.product.manufacturer; getprop ro.product.model; getprop ro.product.device; getprop ro.board.platform; getprop ro.hardware; getprop ro.build.version.release; getprop ro.build.version.sdk; getprop ro.product.cpu.abi' },
    @{ Title = 'MEMORY (proc/meminfo)'; Cmd = 'cat /proc/meminfo | head -n 10' },
    @{ Title = 'BATTERY & POWER'; Cmd = 'dumpsys battery' },
    @{ Title = 'THERMAL SERVICE'; Cmd = 'dumpsys thermalservice' },
    @{ Title = 'USB STATE'; Cmd = 'dumpsys usb | head -n 120' },
    @{ Title = 'MEDIA CODECS (H.264 / AVC)'; Cmd = "dumpsys media.player | grep -iE 'avc|h264|encoder|decoder|OMX|c2\.' | head -n 150" },
    @{ Title = 'VENDOR MEDIA CODECS XML'; Cmd = "grep -iE 'name=.*(avc|hevc|opus)|size.*max|performance-point|concurrent-instances' /vendor/etc/media_codecs_c2.xml /vendor/etc/media_codecs_mediatek_video.xml /vendor/etc/media_codecs.xml 2>/dev/null | head -n 150" },
    @{ Title = 'CAMERA SERVICE SUMMARY'; Cmd = 'dumpsys media.camera | head -n 200' },
    @{ Title = 'AUDIO SERVICE SUMMARY'; Cmd = 'dumpsys audio | head -n 80' }
)

$out = New-Object System.Collections.Generic.List[string]
$out.Add("MoBridge Phase 0 Device Probe Report")
$out.Add("Generated: $(Get-Date -Format 'o')")
$out.Add("Model: $model")
$out.Add('')

foreach ($s in $sections) {
    $out.Add("==================== $($s.Title) ====================")
    $result = & adb shell $s.Cmd 2>&1
    foreach ($line in $result) { $out.Add([string]$line) }
    $out.Add('')
}

$out | Set-Content -LiteralPath $reportPath -Encoding UTF8
Write-Host "Saved Phase 0 probe report to: $reportPath" -ForegroundColor Green
