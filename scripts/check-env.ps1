<#
.SYNOPSIS
    Checks local Windows development toolchains required for MoBridge.
#>
[CmdletBinding()]
param()

$ErrorActionPreference = 'SilentlyContinue'

Write-Host '=== MoBridge Environment Check ===' -ForegroundColor Cyan
Write-Host ("OS: {0} ({1} logical CPUs)" -f [System.Environment]::OSVersion.VersionString, [System.Environment]::ProcessorCount)
Write-Host ''

$checks = @(
    @{ Name = 'git';       Cmd = 'git';      RequiredFor = 'Source control' },
    @{ Name = 'node';      Cmd = 'node';     RequiredFor = 'Desktop UI (Vite/React)' },
    @{ Name = 'npm';       Cmd = 'npm';      RequiredFor = 'Desktop UI packages' },
    @{ Name = 'pnpm';      Cmd = 'pnpm';     RequiredFor = 'Optional package manager' },
    @{ Name = 'rustc';     Cmd = 'rustc';    RequiredFor = 'Rust host service & Tauri 2' },
    @{ Name = 'cargo';     Cmd = 'cargo';    RequiredFor = 'Rust workspace build' },
    @{ Name = 'java';      Cmd = 'java';     RequiredFor = 'Android Gradle build (JDK 17+)' },
    @{ Name = 'adb';       Cmd = 'adb';      RequiredFor = 'Phase 0-2 device probe & transport' },
    @{ Name = 'cmake';     Cmd = 'cmake';    RequiredFor = 'C++ shared-bridge / camera-source' },
    @{ Name = 'cl';        Cmd = 'cl';       RequiredFor = 'MSVC C++ compiler (run from VS Dev Prompt)' },
    @{ Name = 'msbuild';   Cmd = 'msbuild';  RequiredFor = 'WDK driver builds (IddCx / SYSVAD)' },
    @{ Name = 'signtool';  Cmd = 'signtool'; RequiredFor = 'Driver test/release signing' },
    @{ Name = 'pnputil';   Cmd = 'pnputil';  RequiredFor = 'Driver staging & install' }
)

$missing = @()
foreach ($item in $checks) {
    $found = Get-Command $item.Cmd -ErrorAction SilentlyContinue
    if ($found) {
        Write-Host ("[OK]      {0,-10} {1}" -f $item.Name, $found.Source) -ForegroundColor Green
    } else {
        Write-Host ("[MISSING] {0,-10} ({1})" -f $item.Name, $item.RequiredFor) -ForegroundColor Yellow
        $missing += $item.Name
    }
}

Write-Host ''
$sdkPaths = @(
    @{ Label = 'Android SDK'; Path = "$env:LOCALAPPDATA\Android\Sdk" },
    @{ Label = 'Windows Kits 10'; Path = "${env:ProgramFiles(x86)}\Windows Kits\10" },
    @{ Label = 'WDK Build Dir'; Path = "${env:ProgramFiles(x86)}\Windows Kits\10\Build" },
    @{ Label = 'VS 2022'; Path = "$env:ProgramFiles\Microsoft Visual Studio\2022" }
)
foreach ($p in $sdkPaths) {
    if ($p.Path -and (Test-Path -LiteralPath $p.Path)) {
        Write-Host ("[OK]      {0,-16} {1}" -f $p.Label, $p.Path) -ForegroundColor Green
    } else {
        Write-Host ("[MISSING] {0,-16} {1}" -f $p.Label, $p.Path) -ForegroundColor Yellow
    }
}

Write-Host ''
if ($missing.Count -gt 0) {
    Write-Host ("Missing tools: {0}" -f ($missing -join ', ')) -ForegroundColor Yellow
    exit 1
} else {
    Write-Host 'All checked tools are available.' -ForegroundColor Green
}
