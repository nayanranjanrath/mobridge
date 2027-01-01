<#
.SYNOPSIS
    Dev-only SHA-256 test-signing for `mobridge_audio.sys` and `mobridge_audio.cat`.
    Exports ONLY the public certificate (`mobridge_dev_test.cer`) into `vm-bundle\`.
    Does NOT modify LocalMachine trust stores, Secure Boot, or Windows boot settings!
#>
param(
    [switch]$KeepCertInUserStore
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$pkgDir = Join-Path $root 'pkg'
$bundleDir = Join-Path $root 'vm-bundle'
$signtool = 'C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\signtool.exe'
$devgen = 'C:\Program Files (x86)\Windows Kits\10\Tools\10.0.26100.0\x64\devgen.exe'
$audioHost = Join-Path (Split-Path -Parent $root) 'audio-bridge\build\Release\mobridge_audio_host.exe'

foreach ($f in @('mobridge_audio.sys', 'mobridge_audio.inf', 'mobridge_audio.cat')) {
    $p = Join-Path $pkgDir $f
    if (-not (Test-Path $p)) { throw "Missing $p — run build-driver.ps1 first." }
}

Write-Host "Creating temporary dev-only code-signing certificate in CurrentUser\My..." -ForegroundColor Cyan
$cert = New-SelfSignedCertificate `
    -Type CodeSigningCert `
    -Subject 'CN=MoBridge Dev Test Driver Cert' `
    -KeyAlgorithm RSA `
    -KeyLength 2048 `
    -HashAlgorithm SHA256 `
    -NotAfter (Get-Date).AddYears(1) `
    -CertStoreLocation 'Cert:\CurrentUser\My'

try {
    New-Item -ItemType Directory -Force -Path $bundleDir | Out-Null
    $cerPath = Join-Path $bundleDir 'mobridge_dev_test.cer'
    Export-Certificate -Cert $cert -FilePath $cerPath -Force | Out-Null

    # Copy driver package (without .obj/.pdb) into vm-bundle
    foreach ($f in @('mobridge_audio.sys', 'mobridge_audio.inf', 'mobridge_audio.cat')) {
        Copy-Item -Force -LiteralPath (Join-Path $pkgDir $f) -Destination (Join-Path $bundleDir $f)
    }

    # Sign both .sys and .cat with SHA-256 (no external timestamp server required for offline VM test)
    $sysOut = Join-Path $bundleDir 'mobridge_audio.sys'
    $catOut = Join-Path $bundleDir 'mobridge_audio.cat'
    & $signtool sign /v /fd SHA256 /sha1 $cert.Thumbprint $sysOut
    if ($LASTEXITCODE -ne 0) { throw "signtool failed on mobridge_audio.sys ($LASTEXITCODE)" }
    & $signtool sign /v /fd SHA256 /sha1 $cert.Thumbprint $catOut
    if ($LASTEXITCODE -ne 0) { throw "signtool failed on mobridge_audio.cat ($LASTEXITCODE)" }

    # Also bundle devgen.exe, mobridge_audio_host.exe, and VM scripts (no private key!)
    if (Test-Path $devgen) { Copy-Item -Force -LiteralPath $devgen -Destination (Join-Path $bundleDir 'devgen.exe') }
    if (Test-Path $audioHost) { Copy-Item -Force -LiteralPath $audioHost -Destination (Join-Path $bundleDir 'mobridge_audio_host.exe') }
    foreach ($s in @('install-vm-test-driver.ps1', 'uninstall-vm-test-driver.ps1', 'verify-vm-mic.ps1')) {
        $sp = Join-Path $root $s
        if (Test-Path $sp) { Copy-Item -Force -LiteralPath $sp -Destination (Join-Path $bundleDir $s) }
    }

    Write-Host "`nSigned VM bundle ready at: $bundleDir" -ForegroundColor Green
    Write-Host "Certificate thumbprint (public .cer only copied): $($cert.Thumbprint)"
    Get-ChildItem $bundleDir | Select-Object Name, Length
} finally {
    if (-not $KeepCertInUserStore -and $cert) {
        Remove-Item -LiteralPath "Cert:\CurrentUser\My\$($cert.Thumbprint)" -ErrorAction SilentlyContinue
        Write-Host "Removed temporary signing private key from host CurrentUser\My." -ForegroundColor Gray
    }
}
