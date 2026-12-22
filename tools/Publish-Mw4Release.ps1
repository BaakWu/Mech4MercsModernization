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

# name -> Cache-Control. Objects are content-addressed and immutable; the
# manifest changes on purpose and must not be cached; the Setup exe is
# replaced every release.
$items = @(
    @{ Path = $setup;   Cache = 'public, max-age=3600' }
    @{ Path = $movies; Cache = 'public, max-age=31536000, immutable' }
    @{ Path = $manifest; Cache = 'no-store' }
)
foreach ($item in $items) {
    $name = Split-Path -Leaf $item.Path
    $mb = [math]::Round((Get-Item -LiteralPath $item.Path).Length / 1MB)
    Write-Host "uploading $name ($mb MB)"
    rclone copyto $item.Path "$Remote/$name" --header-upload "Cache-Control: $($item.Cache)"
    if ($LASTEXITCODE) { throw "rclone failed for $name" }
}

# The texture objects, one per file, named by the file's SHA-256
# (owner decision 2026-12-12). rclone skips objects that are already on the
# remote, so only new or changed content is uploaded; objects an older
# manifest still names are never deleted here.
$texDir = Join-Path $dist 'textures'
if (-not (Test-Path -LiteralPath $texDir -PathType Container)) {
    throw "Missing $texDir (tools\New-Mw4TextureFiles.ps1)"
}
$objects = @(Get-ChildItem -LiteralPath $texDir -File)
$objectBytes = ($objects | Measure-Object Length -Sum).Sum
Write-Host ("uploading textures\ ({0} object(s), {1} MB; only new or changed ones go up)" -f $objects.Count, [math]::Round($objectBytes / 1MB))
rclone copy $texDir "$Remote/textures" --header-upload "Cache-Control: public, max-age=31536000, immutable"
if ($LASTEXITCODE) { throw 'rclone failed for the texture objects' }

# Check what arrived: names and sizes on the remote.
$uploaded = @{}
$remoteObjects = (rclone lsjson $Remote | Out-String) | ConvertFrom-Json
foreach ($entry in @($remoteObjects)) {
    $uploaded[$entry.Name] = [long]$entry.Size
}
$failed = @()
foreach ($item in $items) {
    $name = Split-Path -Leaf $item.Path
    $size = (Get-Item -LiteralPath $item.Path).Length
    if (-not $uploaded.ContainsKey($name)) { $failed += "$name missing on the remote" }
    elseif ($uploaded[$name] -ne $size) { $failed += "$name is $($uploaded[$name]) bytes on the remote, $size locally" }
}
if ($failed) { throw "Upload check failed: $($failed -join '; ')" }

# The objects: count and total bytes under textures/ must match dist\.
$remoteTex = (rclone lsjson "$Remote/textures" | Out-String) | ConvertFrom-Json
$remoteCount = @($remoteTex).Count
$remoteBytes = 0
foreach ($entry in @($remoteTex)) { $remoteBytes += [long]$entry.Size }
if ($remoteCount -lt $objects.Count) {
    throw "textures\ on the remote holds $remoteCount object(s), dist\ has $($objects.Count)"
}
Write-Host ("objects on the remote: {0} ({1} MB; dist\ has {2})" -f $remoteCount, [math]::Round($remoteBytes / 1MB), $objects.Count)

if ($Prune) {
    # Flat-named release objects the remote still has but dist\ no longer
    # does, for example the 3.0.2-era .mw4tex bundles. The textures\
    # objects are never pruned (an older manifest may still name them);
    # removal waits until no released installer needs them.
    $local = @{}
    foreach ($item in $items) { $local[(Split-Path -Leaf $item.Path)] = $true }
    $stale = @()
    $remoteObjects = (rclone lsjson $Remote | Out-String) | ConvertFrom-Json
    foreach ($entry in @($remoteObjects)) {
        if ($entry.Name -like 'MW4Mercs-ModernizationPatch-*' -and -not $local.ContainsKey($entry.Name)) {
            $stale += $entry.Name
        }
    }
    foreach ($name in $stale) {
        Write-Host "pruning $name (no longer in dist\)"
        rclone delete "$Remote/$name"
        if ($LASTEXITCODE) { throw "rclone could not delete $name" }
    }
    if (-not $stale) { Write-Host 'nothing to prune' }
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
