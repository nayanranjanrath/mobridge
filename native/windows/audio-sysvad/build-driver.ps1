<#
.SYNOPSIS
    Compiles the minimal capture-only WDM WaveRT driver `mobridge_audio.sys` ("MobileBridge Microphone")
    using WDK 10.0.26100.0 + MSVC Build Tools, validates the Universal INF with `infverif.exe`,
    and builds the catalog with `Inf2Cat.exe`. Does NOT install the driver or modify Secure Boot!
#>
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$pkgDir = Join-Path $root 'pkg'
New-Item -ItemType Directory -Force -Path $pkgDir | Out-Null

$sdkVer = '10.0.26100.0'
$kits = 'C:\Program Files (x86)\Windows Kits\10'
$incKm = "$kits\Include\$sdkVer\km"
$incShared = "$kits\Include\$sdkVer\shared"
$incCrt = "$kits\Include\$sdkVer\km\crt"
$libKm = "$kits\Lib\$sdkVer\km\x64"
$infVerif = "$kits\Tools\$sdkVer\x64\infverif.exe"
$inf2Cat = "$kits\bin\$sdkVer\x86\Inf2Cat.exe"
$vcvars = 'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat'

$src = Join-Path $root 'mobridge_audio.cpp'
$obj = Join-Path $pkgDir 'mobridge_audio.obj'
$sys = Join-Path $pkgDir 'mobridge_audio.sys'
$infSrc = Join-Path $root 'mobridge_audio.inf'
$infDst = Join-Path $pkgDir 'mobridge_audio.inf'
Copy-Item -Force -LiteralPath $infSrc -Destination $infDst

$clCmd = "call `"$vcvars`" && cl /nologo /kernel /std:c++17 /W3 /O2 /Zi /GS /D_AMD64_ /DAMD64 /D_WIN64 /DNTDDI_VERSION=0x0A00000C /D_WIN32_WINNT=0x0A00 /I`"$incKm`" /I`"$incShared`" /I`"$incCrt`" /I`"$root`" /c `"$src`" /Fo:`"$obj`" /Fd:`"$pkgDir\mobridge_audio_c.pdb`" && link /nologo /DRIVER /SUBSYSTEM:NATIVE,10.00 /ENTRY:DriverEntry /NODEFAULTLIB /INTEGRITYCHECK /RELEASE /DEBUG /PDB:`"$pkgDir\mobridge_audio.pdb`" /OUT:`"$sys`" `"$obj`" `"$libKm\portcls.lib`" `"$libKm\stdunk.lib`" `"$libKm\ksguid.lib`" `"$libKm\ntoskrnl.lib`" `"$libKm\hal.lib`" `"$libKm\libcntpr.lib`" `"$libKm\bufferoverflowfastfailk.lib`""

cmd /c $clCmd
if ($LASTEXITCODE -ne 0) { throw "Kernel driver compile/link failed (exit $LASTEXITCODE)" }

Write-Host "`n--- Validating Universal INF (infverif /u) ---" -ForegroundColor Cyan
& $infVerif /v /u $infDst
if ($LASTEXITCODE -ne 0) { throw "infverif failed (exit $LASTEXITCODE)" }

Write-Host "`n--- Generating driver catalog (Inf2Cat) ---" -ForegroundColor Cyan
& $inf2Cat /driver:$pkgDir /os:10_VB_X64
if ($LASTEXITCODE -ne 0) { throw "Inf2Cat failed (exit $LASTEXITCODE)" }

Write-Host "`nSUCCESS: Driver package ready at $pkgDir" -ForegroundColor Green
Get-ChildItem $pkgDir | Select-Object Name, Length
