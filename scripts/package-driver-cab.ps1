<#
.SYNOPSIS
    Packages MoBridge Windows drivers (`mobridge_audio` and `mobridge_display`) into clean
    x64 Microsoft Partner Center (Hardware Dev Center) submission `.cab` files.

.NOTES
    SAFE / BUILD-ONLY:
    - Does NOT install drivers, import certificates, run BCDEdit, or enable TESTSIGNING.
    - Does NOT sign packages or claim production certification.
    - Before uploading to Partner Center, sign each `.cab` with an organization EV
      code-signing certificate (FIPS hardware token or cloud HSM) via:
        signtool sign /v /fd sha256 /tr http://timestamp.digicert.com /td sha256 <file>.cab
    - Output includes `.sys`/`.dll`, `.inf`, `.pdb` (required by Microsoft crash analysis),
      and `.cat` (Microsoft regenerates `.cat` upon countersigning). Excludes `.obj` / temp files.
#>
$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$outRoot = Join-Path $repoRoot 'dist\driver-submissions'
New-Item -ItemType Directory -Force -Path $outRoot | Out-Null

$sdkVer = '10.0.26100.0'
$infVerif = "C:\Program Files (x86)\Windows Kits\10\Tools\$sdkVer\x64\infverif.exe"
$makeCab = "$env:SystemRoot\System32\makecab.exe"

if (-not (Test-Path $makeCab)) { throw "makecab.exe not found at $makeCab" }
if (-not (Test-Path $infVerif)) { throw "infverif.exe not found at $infVerif" }

function Test-PeX64([string]$path) {
    $bytes = [System.IO.File]::ReadAllBytes($path)
    if ($bytes.Length -lt 0x100) { return $false }
    if ($bytes[0] -ne 0x4D -or $bytes[1] -ne 0x5A) { return $false } # "MZ"
    $peOff = [BitConverter]::ToInt32($bytes, 0x3C)
    if ($peOff -le 0 -or ($peOff + 6) -ge $bytes.Length) { return $false }
    if ($bytes[$peOff] -ne 0x50 -or $bytes[$peOff + 1] -ne 0x45) { return $false } # "PE"
    $machine = [BitConverter]::ToUInt16($bytes, $peOff + 4)
    return ($machine -eq 0x8664) # IMAGE_FILE_MACHINE_AMD64
}

$drivers = @(
    @{
        Name    = 'mobridge_audio'
        PkgDir  = Join-Path $repoRoot 'native\windows\audio-sysvad\pkg'
        Binary  = 'mobridge_audio.sys'
        Inf     = 'mobridge_audio.inf'
        Pdb     = 'mobridge_audio.pdb'
        Cat     = 'mobridge_audio.cat'
        Kind    = 'WDM WaveRT Capture-Only Audio Driver (SYSVAD-derived, MS-PL)'
    },
    @{
        Name    = 'mobridge_display'
        PkgDir  = Join-Path $repoRoot 'native\windows\display-idd\pkg'
        Binary  = 'mobridge_display.dll'
        Inf     = 'mobridge_display.inf'
        Pdb     = 'mobridge_display.pdb'
        Cat     = 'mobridge_display.cat'
        Kind    = 'UMDF 2.35 / IddCx 1.6 Indirect Display Driver'
    }
)

$manifestEntries = @()

foreach ($d in $drivers) {
    Write-Host "`n=== Packaging $($d.Name) for Partner Center Submission ===" -ForegroundColor Cyan
    $required = @($d.Binary, $d.Inf, $d.Pdb, $d.Cat)
    foreach ($f in $required) {
        $p = Join-Path $d.PkgDir $f
        if (-not (Test-Path $p)) {
            throw "Missing required submission artifact: $p (run driver build script first)"
        }
    }

    $binPath = Join-Path $d.PkgDir $d.Binary
    if (-not (Test-PeX64 $binPath)) {
        throw "$binPath is not a valid x64 PE binary (0x8664)"
    }

    $infPath = Join-Path $d.PkgDir $d.Inf
    & $infVerif /v /u $infPath | Out-Null
    if ($LASTEXITCODE -ne 0) {
        throw "Universal INF validation failed for $infPath (exit $LASTEXITCODE)"
    }

    $cabName = "$($d.Name)_x64_submission.cab"
    $cabPath = Join-Path $outRoot $cabName
    $ddfPath = Join-Path $outRoot "$($d.Name).ddf"
    $stageDir = Join-Path $outRoot "$($d.Name)_stage"
    if (Test-Path $stageDir) { Remove-Item -Recurse -Force $stageDir }
    New-Item -ItemType Directory -Force -Path $stageDir | Out-Null

    foreach ($f in $required) {
        Copy-Item -Force -LiteralPath (Join-Path $d.PkgDir $f) -Destination (Join-Path $stageDir $f)
    }

    $ddfLines = @(
        ".OPTION EXPLICIT",
        ".Set CabinetNameTemplate=$cabName",
        ".Set DiskDirectory1=$outRoot",
        ".Set CompressionType=MSZIP",
        ".Set Cabinet=on",
        ".Set Compress=on",
        ".Set UniqueFiles=on",
        ".Set MaxDiskSize=0",
        ".Set DestinationDir=x64"
    )
    foreach ($f in $required) {
        $full = Join-Path $stageDir $f
        $ddfLines += "`"$full`""
    }
    Set-Content -Path $ddfPath -Value $ddfLines -Encoding ASCII

    & $makeCab /F $ddfPath | Out-Null
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path $cabPath)) {
        throw "makecab failed for $($d.Name) (exit $LASTEXITCODE)"
    }

    # Verify clean contents via expand -D (ensure zero .obj files AND all required files present).
    $contents = (& "$env:SystemRoot\System32\expand.exe" -D $cabPath) -join "`n"
    if ($contents -match '\.obj\b') {
        throw "Unexpected .obj file found inside $cabPath"
    }
    foreach ($f in $required) {
        if ($contents -notmatch [regex]::Escape($f)) {
            throw "Required artifact '$f' missing from $cabPath (check MaxDiskSize / makecab output)"
        }
    }

    $cabInfo = Get-Item $cabPath
    $cabHash = (Get-FileHash -Algorithm SHA256 -LiteralPath $cabPath).Hash.ToLowerInvariant()

    $fileHashes = @{}
    foreach ($f in $required) {
        $fp = Join-Path $stageDir $f
        $fileHashes[$f] = @{
            bytes  = (Get-Item $fp).Length
            sha256 = (Get-FileHash -Algorithm SHA256 -LiteralPath $fp).Hash.ToLowerInvariant()
        }
    }

    $manifestEntries += [ordered]@{
        driver         = $d.Name
        kind           = $d.Kind
        architecture   = 'amd64'
        cab_file       = $cabName
        cab_bytes      = $cabInfo.Length
        cab_sha256     = $cabHash
        signing_status = 'UNSIGNED_PRE_SUBMISSION_FOR_PARTNER_CENTER'
        installed_on_host = $false
        required_before_retail_release = 'EV code-signing cert (FIPS token/HSM) + Partner Center WHCP/HLK certification'
        files          = $fileHashes
    }

    Write-Host "  CAB: $cabPath ($($cabInfo.Length) bytes, SHA-256: $cabHash)" -ForegroundColor Green
    Remove-Item -Recurse -Force $stageDir
    Remove-Item -Force $ddfPath
}

$manifestPath = Join-Path $outRoot 'manifest.json'
[ordered]@{
    generated_utc  = (Get-Date).ToUniversalTime().ToString('o')
    wdk_version    = $sdkVer
    signing_status = 'UNSIGNED_PRE_SUBMISSION_FOR_PARTNER_CENTER'
    packages       = $manifestEntries
} | ConvertTo-Json -Depth 6 | Set-Content -Path $manifestPath -Encoding UTF8

# Clean makecab temp logs in CWD if created.
foreach ($tmp in @('setup.inf', 'setup.rpt')) {
    $tp = Join-Path (Get-Location) $tmp
    if (Test-Path $tp) { Remove-Item -Force $tp -ErrorAction SilentlyContinue }
}

Write-Host "`nSUCCESS (BUILD-ONLY, UNSIGNED PRE-SUBMISSION): $manifestPath" -ForegroundColor Green
Get-ChildItem $outRoot | Select-Object Name, Length
