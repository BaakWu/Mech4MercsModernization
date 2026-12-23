[CmdletBinding()]
param(
    # The rclone remote:path of the release host's bucket (Cloudflare R2,
    # custom domain dl.baakwu.com). The existing rclone remote is used as
    # is; rclone skips files that are already there with the same size and
    # time, so re-running it after a minor patch uploads only what changed.
    [string]$Remote = 'r2:mw4-releases',
    # Release version (default: kToolVersion in src\patcher\main.cpp).
    [string]$Version = '',
    # Pack version (default: the newest HD pack in dist\).
    [string]$PackVersion = '',
    # Also delete release objects on the remote that are no longer in dist\
    # (for example an old pack version). Prints what it would remove first.
    [switch]$Prune
)

# Uploads the release to the host (owner decisions 2026-12-11 and
# 2026-12-12):
#   MW4Mercs-ModernizationPatch-Setup-<version>.exe   (every release)
#   MW4Mercs-ModernizationPatch-Movies-<pack>.mw4mov  (when the movies change)
#   textures\<sha256>                                  (only new or changed
#                                                      texture objects)
#   mw4patch-manifest.ini                              (when any of these change)
# The movies pack and the objects are immutable (their names carry their
# content), so they are sent with long-lived Cache-Control; the manifest must
# never be stale, so it is sent uncached. Objects an older manifest still
# names are never deleted here. Run tools\New-Mw4Release.ps1 first.
#
# This is the owner's own host only: no tag, no GitHub release (rule 12).
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$dist = Join-Path $repo 'dist'

if (-not (Get-Command rclone -ErrorAction SilentlyContinue)) {
    throw 'rclone was not found (https://rclone.org/downloads/).'
}
$remotes = @(rclone listremotes)
if ($remotes -notcontains ($Remote -replace ':.*$', ':')) {
    throw "rclone remote '$($Remote -replace ':[^:]*$', '')' is not configured (have: $($remotes -join ' '))."
}

if (-not $Version) {
    $main = Get-Content (Join-Path $repo 'src\patcher\main.cpp') -Raw
    if ($main -notmatch 'kToolVersion\s*=\s*L"([^"]+)"') { throw 'kToolVersion not found in src\patcher\main.cpp' }
    $Version = $Matches[1]
}
if (-not $PackVersion) {
    $names = @(Get-ChildItem -LiteralPath $dist -Filter 'MW4Mercs-ModernizationPatch-Movies-*.mw4mov' -ErrorAction SilentlyContinue |
        ForEach-Object { $_.BaseName -replace '^MW4Mercs-ModernizationPatch-Movies-', '' })
    if (-not $names) { throw 'No movies pack in dist (tools\New-Mw4MoviesPack.ps1).' }
    $PackVersion = $names | Sort-Object -Unique | Select-Object -Last 1
}

$setup = Join-Path $dist "MW4Mercs-ModernizationPatch-Setup-$Version.exe"
if (-not (Test-Path -LiteralPath $setup)) { throw "Missing $setup (tools\New-Mw4Release.ps1)" }
$movies = Join-Path $dist "MW4Mercs-ModernizationPatch-Movies-$PackVersion.mw4mov"
if (-not (Test-Path -LiteralPath $movies)) { throw "Missing $movies" }
$manifest = Join-Path $dist 'mw4patch-manifest.ini'
if (-not (Test-Path -LiteralPath $manifest)) { throw "Missing $manifest (tools\New-Mw4Release.ps1)" }
if (-not (Test-Path -LiteralPath (Join-Path $dist 'textures') -PathType Container)) {
    throw "Missing $(Join-Path $dist 'textures') (tools\New-Mw4TextureFiles.ps1)"
}

Write-Host "Remote: $Remote (serves https://dl.baakwu.com/)"

$texDir = Join-Path $dist 'textures'
if (-not (Test-Path -LiteralPath $texDir -PathType Container)) {
    throw "Missing $texDir (tools\New-Mw4TextureFiles.ps1)"
}

# Validate the manifest against the files being published before uploading
# anything, so a failed New-Mw4Release run cannot publish mismatched content.
$kv = @{}
foreach ($line in @(Get-Content -LiteralPath $manifest | Where-Object { $_ -ne '' -and $_ -notmatch '^#' })) {
    $eq = $line.IndexOf('=')
    if ($eq -le 0) { throw "Invalid manifest line: $line" }
    $key = $line.Substring(0, $eq)
    if ($kv.ContainsKey($key)) { throw "Duplicate manifest key: $key" }
    $kv[$key] = $line.Substring($eq + 1)
}
if ($kv['schema'] -ne '2') { throw 'The manifest schema is not 2' }
foreach ($key in $kv.Keys) {
    if ($key -notmatch '^(schema|movies\.(count|file|size|sha256|id)|textures\.(count|bytes|download|digest)|tex\.\d+)$') {
        throw "Unexpected manifest key: $key"
    }
}
$movieName = Split-Path -Leaf $movies
if ($kv['movies.file'] -ne $movieName) { throw "Manifest movies.file does not match $movieName" }
$movieItem = Get-Item -LiteralPath $movies
if ([uint64]$kv['movies.size'] -ne [uint64]$movieItem.Length) { throw 'Manifest movies.size does not match the movie pack' }
if ($kv['movies.sha256'] -ne (Get-FileHash -LiteralPath $movies -Algorithm SHA256).Hash.ToLowerInvariant()) {
    throw 'Manifest movies.sha256 does not match the movie pack'
}
if ($kv['textures.digest'] -notmatch '^[0-9a-f]{64}$') { throw 'Manifest textures.digest is invalid' }
$texCount = [int]$kv['textures.count']
if ($texCount -lt 1 -or $texCount -gt 200000) { throw 'Manifest textures.count is invalid' }
$uniqueShas = @{}
for ($i = 1; $i -le $texCount; $i++) {
    $key = "tex.$i"
    if (-not $kv.ContainsKey($key)) { throw "Manifest is missing $key" }
    if ($kv[$key] -notmatch '^mw4patch-hd-(textures|normals)/[^|]+\|[0-9]+\|[0-9a-f]{64}$') {
        throw "Manifest $key is invalid"
    }
    $parts = $kv[$key].Split('|')
    $uniqueShas[$parts[2]] = $true
}
$objects = @(Get-ChildItem -LiteralPath $texDir -File)
$objectNames = @{}
foreach ($o in $objects) { $objectNames[$o.Name] = $true }
$missing = @($uniqueShas.Keys | Where-Object { -not $objectNames.ContainsKey($_) })
if ($missing) { throw "dist\textures is missing objects (for example $($missing[0]))" }
Write-Host "Manifest validated: $texCount texture files, $($uniqueShas.Count) objects, movie pack matches."

# Upload immutable content first: Setup, movie pack, then texture objects.
$contentItems = @(
    @{ Path = $setup;   Cache = 'public, max-age=3600' }
    @{ Path = $movies; Cache = 'public, max-age=31536000, immutable' }
)
foreach ($item in $contentItems) {
    $name = Split-Path -Leaf $item.Path
    $mb = [math]::Round((Get-Item -LiteralPath $item.Path).Length / 1MB)
    Write-Host "uploading $name ($mb MB)"
    rclone copyto $item.Path "$Remote/$name" --header-upload "Cache-Control: $($item.Cache)"
    if ($LASTEXITCODE) { throw "rclone failed for $name" }
}

$objectBytes = ($objects | Measure-Object Length -Sum).Sum
Write-Host ("uploading textures\ ({0} object(s), {1} MB; only new or changed ones go up)" -f $objects.Count, [math]::Round($objectBytes / 1MB))
rclone copy $texDir "$Remote/textures" --header-upload "Cache-Control: public, max-age=31536000, immutable"
if ($LASTEXITCODE) { throw 'rclone failed for the texture objects' }

# Check the immutable content arrived before making the manifest live.
$uploaded = @{}
$remoteObjects = (rclone lsjson $Remote | Out-String) | ConvertFrom-Json
foreach ($entry in @($remoteObjects)) { $uploaded[$entry.Name] = [long]$entry.Size }
$failed = @()
foreach ($item in $contentItems) {
    $name = Split-Path -Leaf $item.Path
    $size = (Get-Item -LiteralPath $item.Path).Length
    if (-not $uploaded.ContainsKey($name)) { $failed += "$name missing on the remote" }
    elseif ($uploaded[$name] -ne $size) { $failed += "$name is $($uploaded[$name]) bytes on the remote, $size locally" }
}
if ($failed) { throw "Upload check failed: $($failed -join '; ')" }

$remoteTex = (rclone lsjson "$Remote/textures" | Out-String) | ConvertFrom-Json
$remoteTexNames = @{}
$remoteBytes = 0
foreach ($entry in @($remoteTex)) {
    $remoteTexNames[$entry.Name] = [long]$entry.Size
    $remoteBytes += [long]$entry.Size
}
$missingRemote = @($uniqueShas.Keys | Where-Object { -not $remoteTexNames.ContainsKey($_) })
if ($missingRemote) {
    throw "textures\ on the remote is missing $($missingRemote.Count) manifest object(s) (for example $($missingRemote[0]))"
}
if (@($remoteTex).Count -lt $objects.Count) {
    throw "textures\ on the remote holds $(@($remoteTex).Count) object(s), dist\ has $($objects.Count)"
}
Write-Host ("objects on the remote: {0} ({1} MB; dist\ has {2})" -f @($remoteTex).Count, [math]::Round($remoteBytes / 1MB), $objects.Count)

# Publish the no-store manifest last, as the cutover.
Write-Host 'uploading mw4patch-manifest.ini (manifest cutover)'
rclone copyto $manifest "$Remote/mw4patch-manifest.ini" --header-upload "Cache-Control: no-store"
if ($LASTEXITCODE) { throw 'rclone failed for mw4patch-manifest.ini' }
$remoteManifest = (rclone lsjson $Remote | Out-String) | ConvertFrom-Json
$remoteManifestSize = ($remoteManifest | Where-Object { $_.Name -eq 'mw4patch-manifest.ini' } | Select-Object -First 1).Size
if ($null -eq $remoteManifestSize -or [long]$remoteManifestSize -ne (Get-Item -LiteralPath $manifest).Length) {
    throw 'Upload check failed: mw4patch-manifest.ini size differs or is missing on the remote'
}

if ($Prune) {
    # Only obsolete flat-named texture bundles are pruned. Released Setup
    # exes and movie packs stay published; texture\ objects are never pruned.
    $stale = @()
    $remoteObjects = (rclone lsjson $Remote | Out-String) | ConvertFrom-Json
    foreach ($entry in @($remoteObjects)) {
        if ($entry.Name -like 'MW4Mercs-ModernizationPatch-Textures-*.mw4tex') {
            $stale += $entry.Name
        }
    }
    if (-not $stale) { Write-Host 'nothing to prune' }
    foreach ($name in $stale) {
        Write-Host "pruning obsolete $name"
        rclone delete "$Remote/$name"
        if ($LASTEXITCODE) { throw "rclone could not delete $name" }
    }
}

Write-Host ''
Write-Host 'Live at:'
Write-Host "  https://dl.baakwu.com/MW4Mercs-ModernizationPatch-Setup-$Version.exe"
Write-Host "  https://dl.baakwu.com/mw4patch-manifest.ini (the installer reads this)"
Write-Host ''
Write-Host 'Site copy for https://baakwu.com/Mech4MercsModernization/:'
Write-Host '  [Download the latest installer](https://github.com/BaakWu/Mech4MercsModernization/releases/latest/download/MW4Mercs-ModernizationPatch-Setup.exe) (1.3 MB).'
Write-Host '  On a first install the installer itself'
Write-Host '  fetches the HD movies (about 270 MB) and, ticked, the upscaled'
Write-Host '  textures (about 8.5 GB); an update takes only what changed.'
