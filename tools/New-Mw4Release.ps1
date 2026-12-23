[CmdletBinding()]
param(
    # Skip rebuilding (use what is in artifacts\).
    [switch]$NoBuild,
    # Local installer only. Leave the release manifest and HD files alone.
    [switch]$SetupOnly,
    # The approved upscaled texture pack and the skins' normal maps (both
    # gitignored, tools\hdtextures): built into the release's texture bundles
    # (dist\MW4Mercs-ModernizationPatch-Textures-<pack>-<k>of<n>.mw4tex).
    # Without them the bundles of the same pack version already in dist\ are
    # kept.
    [string]$TexturePack = '',
    [string]$NormalMaps = '',
    # The pack version names the CONTENT, not the patch (owner decision
    # 2026-12-11). Default: the newest movies pack / texture bundles in dist\.
    [string]$PackVersion = ''
)

# Builds the release: the GUI installer with the hook embedded.
#   dist\MW4Mercs-ModernizationPatch-Setup.exe (GitHub release asset)
#   dist\MW4Mercs-ModernizationPatch-Setup-<version>.exe (regression and R2)
# The version is kToolVersion in src\patcher\main.cpp (shown in the installer
# window and written to the install record). Since 2026-12-11 the installer
# is small (about 1 MB): the HD movies ship as one pack file next to it or
# are downloaded by it, and since 3.0.3 (owner decision 2026-12-12) the
# upscaled textures ship as one object per file, named by the file's
# SHA-256 (tools\New-Mw4TextureFiles.ps1 stages them in dist\textures\).
# This script also writes dist\mw4patch-manifest.ini, which
# tools\Publish-Mw4Release.ps1 uploads: the installer reads it to take
# only what is missing or changed.
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
Set-Location $repo

$main = Get-Content (Join-Path $repo 'src\patcher\main.cpp') -Raw
if ($main -notmatch 'kToolVersion\s*=\s*L"([^"]+)"') { throw 'kToolVersion not found in src\patcher\main.cpp' }
$version = $Matches[1]

$dist = Join-Path $repo 'dist'
New-Item -ItemType Directory -Path $dist -Force | Out-Null

# The current pack version names the movies pack (the only pack file whose
# name still carries it): given, or the newest by file name in dist\.
if (-not $PackVersion) {
    $names = @(Get-ChildItem -LiteralPath $dist -Filter 'MW4Mercs-ModernizationPatch-Movies-*.mw4mov' -ErrorAction SilentlyContinue | ForEach-Object { $_.BaseName -replace '^MW4Mercs-ModernizationPatch-Movies-', '' })
    $PackVersion = $names | Sort-Object -Unique | Select-Object -Last 1
    if ($PackVersion) {
        Write-Host "Pack version (newest movies pack in dist): $PackVersion"
    }
}

if (-not $NoBuild) {
    pwsh (Join-Path $repo 'src\hook\build.ps1')
    if ($LASTEXITCODE) { throw 'Hook build failed.' }
    pwsh (Join-Path $repo 'src\patcher\build.ps1')
    if ($LASTEXITCODE) { throw 'Installer build failed.' }
}

# The shipped settings must not enable development features or opt-in
# behavior by default. Since 3.0.0 (owner decision 2026-12-11) the Direct3D 11
# renderer, its per-pixel lighting and the upscaled textures are on.
$ini = Get-Content (Join-Path $repo 'artifacts\hook\mw4hook.ini') -Raw
if ($ini -match '(?im)^\s*\[debug\]') { throw 'mw4hook.ini contains a [debug] section.' }
if ($ini -match '(?im)^\s*(mw5|decay|track_pointer|gyro|full_company|solaris_full_strength)\s*=\s*1') { throw 'mw4hook.ini enables an opt-in feature by default.' }
if ($ini -notmatch '(?im)^\s*native_res\s*=\s*1\s*$') { throw 'mw4hook.ini must enable native-resolution menus.' }
if ($ini -notmatch '(?im)^\s*backend\s*=\s*d3d11') { throw 'mw4hook.ini does not turn on the Direct3D 11 backend.' }
if ($ini -notmatch '(?im)^\s*lighting\s*=\s*1') { throw 'mw4hook.ini does not turn on the per-pixel lighting.' }
if ($ini -match '(?im)^\s*view_distance\s*=\s*([2-9]|\d\d)') { throw 'mw4hook.ini turns on the shelved view distance (#174).' }
if ($ini -match '(?im)^\s*(hd_textures_dir|normal_maps_dir)\s*=') { throw 'mw4hook.ini names a development texture folder.' }

$setup = Join-Path $repo 'artifacts\MW4Mercs-ModernizationPatch-Setup.exe'
if (-not (Test-Path $setup)) { throw "Missing build output: $setup" }
$out = if ($SetupOnly) {
    Join-Path $repo "artifacts\MW4Mercs-ModernizationPatch-Setup-$version-local.exe"
} else {
    Join-Path $dist "MW4Mercs-ModernizationPatch-Setup-$version.exe"
}
Copy-Item $setup $out -Force

$setupHash = (Get-FileHash -LiteralPath $out -Algorithm SHA256).Hash.ToLowerInvariant()
Write-Host "Installer: $out"
Write-Host "SHA-256: $setupHash"
foreach ($f in 'dinput.dll', 'ddraw.dll', 'mw4hook.ini') {
    Write-Host ('  {0}  {1} (embedded)' -f (Get-FileHash (Join-Path $repo "artifacts\hook\$f") -Algorithm SHA256).Hash.ToLowerInvariant(), $f)
}

if ($SetupOnly) { return }

# The textures ship as one object per file (owner decision 2026-12-12):
# dist\textures\<sha256> plus the fragment dist\manifest-textures.ini,
# both written by tools\New-Mw4TextureFiles.ps1. Unchanged content keeps
# its object, so re-staging compresses only what changed.
if ($TexturePack) {
    pwsh (Join-Path $PSScriptRoot 'New-Mw4TextureFiles.ps1') -Pack $TexturePack -Normals $NormalMaps -OutDir $dist
    if ($LASTEXITCODE) { throw 'Staging the texture objects failed.' }
}

function Read-PackHeader([string]$Path, [int]$Count = 64) {
    # The first bytes of a pack file, without reading the whole (up to 2 GB)
    # file into memory.
    $bytes = New-Object byte[] $Count
    $file = [IO.File]::OpenRead($Path)
    try { [void]$file.Read($bytes, 0, $Count) } finally { $file.Dispose() }
    return $bytes
}
function Get-LeHex([byte[]]$Bytes) {
    # The 16-byte little-endian pack id as hex.
    return (($Bytes | ForEach-Object { $_.ToString('x2') }) -join '')
}

$moviesPack = Join-Path $dist "MW4Mercs-ModernizationPatch-Movies-$PackVersion.mw4mov"
if (-not (Test-Path -LiteralPath $moviesPack)) {
    throw "No movies pack for pack version $PackVersion in dist (tools\New-Mw4MoviesPack.ps1, or pass -PackVersion)"
}
$moviesHeader = Read-PackHeader $moviesPack
if ([Text.Encoding]::ASCII.GetString($moviesHeader[0..7]) -ne 'MW4MOV01') { throw "Not a movies pack: $moviesPack" }
$moviesCount = [BitConverter]::ToUInt32($moviesHeader, 8)
$moviesId = Get-LeHex $moviesHeader[16..31]
$moviesBytes = [BitConverter]::ToUInt64($moviesHeader, 32)

$fragment = Join-Path $dist 'manifest-textures.ini'
if (-not (Test-Path -LiteralPath $fragment)) {
    throw "No texture fragment in dist (tools\New-Mw4TextureFiles.ps1)"
}
$texRows = @(Get-Content -LiteralPath $fragment | Where-Object { $_ -ne '' -and $_ -notmatch '^#' })
$texKeys = @{}
foreach ($row in $texRows) {
    $eq = $row.IndexOf('=')
    if ($eq -le 0) { throw "Invalid texture fragment line: $row" }
    $key = $row.Substring(0, $eq)
    if ($texKeys.ContainsKey($key)) { throw "Duplicate texture fragment key: $key" }
    if ($key -notmatch '^(textures\.(count|bytes|download|digest)|tex\.\d+)$') {
        throw "Unexpected texture fragment key: $key"
    }
    $texKeys[$key] = $row.Substring($eq + 1)
}
if ($texKeys['textures.digest'] -notmatch '^[0-9a-f]{64}$' -or $texKeys['textures.count'] -notmatch '^[0-9]+$') {
    throw "The texture fragment is not complete: $fragment"
}
$texCount = [int]$texKeys['textures.count']
# Every row must be valid, and every sha it names must have its object in dist\textures.
$rowsSeen = @{}
$uniqueShas = @{}
foreach ($row in $texRows) {
    if ($row -notmatch '^tex\.') { continue }
    if ($row -notmatch '^(tex\.(\d+))=mw4patch-hd-(textures|normals)/[^|]+\|[0-9]+\|([0-9a-f]{64})$') {
        throw "Invalid texture fragment row: $row"
    }
    $rowIndex = [int]$Matches[2]
    if ($rowIndex -lt 1 -or $rowIndex -gt $texCount) { throw "Texture fragment row index out of range: $row" }
    $rowsSeen[$rowIndex] = $true
    $uniqueShas[$Matches[4]] = $true
}
if ($rowsSeen.Count -ne $texCount) { throw "The texture fragment lists $($rowsSeen.Count) rows, textures.count is $texCount" }
if ($uniqueShas.Count -eq 0) { throw "The texture fragment lists no files: $fragment" }
$objectNames = @{}
foreach ($o in @(Get-ChildItem -LiteralPath (Join-Path $dist 'textures') -File -ErrorAction SilentlyContinue)) {
    $objectNames[$o.Name] = $true
}
$missing = @($uniqueShas.Keys | Where-Object { -not $objectNames[$_] })
if ($missing) { throw "dist\textures is missing objects (for example $($missing[0]))" }

# dist\mw4patch-manifest.ini (schema=2): the movies pack with its size and
# SHA-256, and the fragment's per-file texture list. The installer takes
# only what is missing or changed, so unchanged content is never fetched
# again; Publish-Mw4Release.ps1 uploads this with no-store.
$manifest = @(
    '# MechWarrior 4 Mercenaries Modernization Patch download manifest.',
    '# The installer reads this to fetch missing HD content and to know when',
    '# an installed file is current. Regenerated by tools\New-Mw4Release.ps1.',
    'schema=2',
    "movies.count=$moviesCount",
    "movies.file=$(Split-Path -Leaf $moviesPack)",
    "movies.size=$([IO.FileInfo]::new($moviesPack).Length)",
    "movies.sha256=$((Get-FileHash -LiteralPath $moviesPack -Algorithm SHA256).Hash.ToLowerInvariant())",
    "movies.id=$moviesId"
)
$manifest += $texRows
$manifestPath = Join-Path $dist 'mw4patch-manifest.ini'
Set-Content -LiteralPath $manifestPath -Value ($manifest -join "`r`n") -Encoding ascii -NoNewline
Add-Content -LiteralPath $manifestPath -Value "`r`n"

# GitHub's /releases/latest/download/ URL needs the same asset name on every tag.
# Stage the exact regression candidate only after checking the HD content.
$githubSetup = Join-Path $dist 'MW4Mercs-ModernizationPatch-Setup.exe'
Copy-Item -LiteralPath $out -Destination $githubSetup -Force
if ((Get-FileHash -LiteralPath $githubSetup -Algorithm SHA256).Hash -ne $setupHash) {
    throw 'GitHub installer differs from the versioned regression candidate.'
}

Write-Host ''
Write-Host "Movies pack: $(Split-Path -Leaf $moviesPack)  id $moviesId  ($moviesCount movies, $([math]::Round($moviesBytes / 1MB)) MB)"
Write-Host "Textures:    $($texKeys['textures.count']) file(s), $($uniqueShas.Count) object(s) in dist\textures, digest $($texKeys['textures.digest'])"
Write-Host "Manifest:    $manifestPath"
Write-Host ''
Write-Host "GitHub release asset for v$version (after testing and approval): $githubSetup"
Write-Host 'tools\Publish-Mw4Release.ps1 uploads the versioned installer and HD content to the release host'
Write-Host '(rclone skips objects that are already there, so a minor patch only'
Write-Host 'uploads the Setup exe, the manifest and whatever content changed).'
