<#
.SYNOPSIS
    Cleanly unregisters MobileBridge Camera CLSID {8E7B4D21-6C3A-4F92-9A55-D31E80A42B71}
    and removes C:\Program Files\MoBridge\mobridge_cam_source.dll.
#>
$ErrorActionPreference = 'Stop'
$installDir = 'C:\Program Files\MoBridge'
$dstDll = Join-Path $installDir 'mobridge_cam_source.dll'
$srcDll = (Resolve-Path -LiteralPath (Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) '..\native\windows\camera-source\build\Release\mobridge_cam_source.dll')).Path
$targetDll = if (Test-Path -LiteralPath $dstDll) { $dstDll } else { $srcDll }

$tmpScript = Join-Path $env:TEMP 'mobridge_unreg_cam.ps1'
@"
& regsvr32.exe /u /s '$targetDll'
`$code = `$LASTEXITCODE
if (Test-Path -LiteralPath '$dstDll') { Remove-Item -Force -LiteralPath '$dstDll' }
if ((Test-Path -LiteralPath '$installDir') -and ((Get-ChildItem -LiteralPath '$installDir').Count -eq 0)) { Remove-Item -Force -LiteralPath '$installDir' }
exit `$code
"@ | Set-Content -LiteralPath $tmpScript -Encoding UTF8

try {
    $proc = Start-Process -FilePath 'powershell.exe' -ArgumentList '-NoProfile','-ExecutionPolicy','Bypass','-File',$tmpScript -Verb RunAs -Wait -PassThru
    if ($proc.ExitCode -eq 0) {
        Write-Host "Unregistered & removed MobileBridge Camera cleanly." -ForegroundColor Green
    } else {
        Write-Error "Unregister failed with exit code $($proc.ExitCode)"
        exit $proc.ExitCode
    }
} finally {
    Remove-Item -Force -LiteralPath $tmpScript -ErrorAction SilentlyContinue
}
