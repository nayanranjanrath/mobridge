<#
.SYNOPSIS
    Installs mobridge_cam_source.dll into C:\Program Files\MoBridge (so FrameServer.exe / LocalService has RX
    and non-admin users cannot tamper with the DLL) and registers the 64-bit CLSID {8E7B4D21-6C3A-4F92-9A55-D31E80A42B71}.
    Does not disable any Windows security settings or download external files.
#>
$ErrorActionPreference = 'Stop'
$srcDll = (Resolve-Path -LiteralPath (Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) '..\native\windows\camera-source\build\Release\mobridge_cam_source.dll')).Path
$installDir = 'C:\Program Files\MoBridge'
$dstDll = Join-Path $installDir 'mobridge_cam_source.dll'

# Run elevated helper script from temp to avoid Start-Process quote-stripping on "Program Files".
$tmpScript = Join-Path $env:TEMP 'mobridge_reg_cam.ps1'
@"
`$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force -Path '$installDir' | Out-Null
Copy-Item -Force -LiteralPath '$srcDll' -Destination '$dstDll'
& regsvr32.exe /s '$dstDll'
exit `$LASTEXITCODE
"@ | Set-Content -LiteralPath $tmpScript -Encoding UTF8

try {
    $proc = Start-Process -FilePath 'powershell.exe' -ArgumentList '-NoProfile','-ExecutionPolicy','Bypass','-File',$tmpScript -Verb RunAs -Wait -PassThru
    if ($proc.ExitCode -eq 0) {
        Write-Host "Installed & registered MobileBridge Camera: $dstDll" -ForegroundColor Green
    } else {
        Write-Error "Registration failed with exit code $($proc.ExitCode)"
        exit $proc.ExitCode
    }
} finally {
    Remove-Item -Force -LiteralPath $tmpScript -ErrorAction SilentlyContinue
}
