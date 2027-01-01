<#
.SYNOPSIS
    BUILD-ONLY script for the Phase 5 `IddCx 1.6` / `UMDF 2.35` virtual display driver (`mobridge_display.dll`).
    Validates the Universal INF (`infverif /v /u`) and generates the catalog (`Inf2Cat`).
    SAFE: Does NOT install the driver, import certificates, or modify Secure Boot / BCDEdit!
#>
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$pkgDir = Join-Path $root 'pkg'
New-Item -ItemType Directory -Force -Path $pkgDir | Out-Null

$sdkVer = '10.0.26100.0'
$kits = 'C:\Program Files (x86)\Windows Kits\10'
$incUm = "$kits\Include\$sdkVer\um"
$incShared = "$kits\Include\$sdkVer\shared"
$incUcrt = "$kits\Include\$sdkVer\ucrt"
$incWdf = "$kits\Include\wdf\umdf\2.35"
$incIdd = "$kits\Include\$sdkVer\um\iddcx\1.6"
$libUm = "$kits\Lib\$sdkVer\um\x64"
$libUcrt = "$kits\Lib\$sdkVer\ucrt\x64"
$libWdf = "$kits\Lib\wdf\umdf\x64\2.35"
$libIdd = "$kits\Lib\$sdkVer\um\x64\iddcx\1.6"
$infVerif = "$kits\Tools\$sdkVer\x64\infverif.exe"
$inf2Cat = "$kits\bin\$sdkVer\x86\Inf2Cat.exe"
$vcvars = 'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat'

$src = Join-Path $root 'mobridge_display.cpp'
$obj = Join-Path $pkgDir 'mobridge_display.obj'
$dll = Join-Path $pkgDir 'mobridge_display.dll'
$infSrc = Join-Path $root 'mobridge_display.inf'
$infDst = Join-Path $pkgDir 'mobridge_display.inf'
Copy-Item -Force -LiteralPath $infSrc -Destination $infDst

$cmd = "call `"$vcvars`" && cl /nologo /std:c++20 /W3 /O2 /Zi /EHsc /D_UNICODE /DUNICODE /D_WIN32_WINNT=0x0A00 /DUMDF_VERSION_MAJOR=2 /DUMDF_VERSION_MINOR=35 /DIDDCX_VERSION_MAJOR=1 /DIDDCX_VERSION_MINOR=6 /I`"$incWdf`" /I`"$incIdd`" /I`"$incUm`" /I`"$incShared`" /I`"$incUcrt`" /c `"$src`" /Fo:`"$obj`" /Fd:`"$pkgDir\mobridge_display_c.pdb`" && link /nologo /DLL /RELEASE /DEBUG /OPT:REF /OPT:ICF /PDB:`"$pkgDir\mobridge_display.pdb`" /OUT:`"$dll`" `"$obj`" /LIBPATH:`"$libWdf`" /LIBPATH:`"$libIdd`" /LIBPATH:`"$libUm`" /LIBPATH:`"$libUcrt`" WdfDriverStubUm.lib iddcxstub.lib ntdll.lib d3d11.lib dxgi.lib kernel32.lib user32.lib advapi32.lib"

cmd /c $cmd
if ($LASTEXITCODE -ne 0) { throw "IddCx display driver compile/link failed (exit $LASTEXITCODE)" }

Write-Host "`n--- Validating Universal INF (infverif /v /u) ---" -ForegroundColor Cyan
& $infVerif /v /u $infDst
if ($LASTEXITCODE -ne 0) { throw "infverif failed (exit $LASTEXITCODE)" }

Write-Host "`n--- Generating driver catalog (Inf2Cat) ---" -ForegroundColor Cyan
& $inf2Cat /driver:$pkgDir /os:10_VB_X64
if ($LASTEXITCODE -ne 0) { throw "Inf2Cat failed (exit $LASTEXITCODE)" }

Write-Host "`nSUCCESS (BUILD-ONLY - NOT installed on host): $pkgDir" -ForegroundColor Green
Get-ChildItem $pkgDir | Select-Object Name, Length
