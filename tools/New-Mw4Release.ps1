[CmdletBinding()]
param(
    # Skip rebuilding (use what is in artifacts\).
    [switch]$NoBuild,
    # Build without the upscaled movies (issue #52). A release needs them.
    [switch]$NoHdMovies,
    # The approved upscaled texture pack and the skins' normal maps (both
    # gitignored, tools\hdtextures): built into the release's texture bundles
    # (dist\MW4Mercs-ModernizationPatch-Textures-<version>-<k>of<n>.mw4tex).
    # Without them the bundles already in dist\ are kept.
    [string]$TexturePack = '',
    [string]$NormalMaps = ''
)

# Builds the release: the GUI installer with the hook embedded.
#   dist\MW4Mercs-ModernizationPatch-Setup-<version>.exe
# The version is kToolVersion in src\patcher\main.cpp (shown in the installer
# window and written to the install record).
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
Set-Location $repo

$main = Get-Content (Join-Path $repo 'src\patcher\main.cpp') -Raw
if ($main -notmatch 'kToolVersion\s*=\s*L"([^"]+)"') { throw 'kToolVersion not found in src\patcher\main.cpp' }
$version = $Matches[1]

# The upscaled movies (issue #52): one <name>.mp4 for each of the game's 21
# movies, in hd-movies\ (gitignored; made with tools\hdmovies, docs\HOOK.md).
$hdMovies = Join-Path $repo 'hd-movies'
$movieNames = 'CEmpty', 'clan_pack', 'cybrlogo', 'Davion', 'DropShip', 'fasalogo', 'Gameopen', 'gflag',
    'IS_pack', 'kflag', 'mektek', 'mektek_mekpak31_logo', 'mgslogo', 'MMLoop', 'MP3Loop', 'nflag',
    'no_reinforcements', 'Rogue', 'Steiner', 'wflag', 'wklogo'
if ($NoHdMovies) {
    $hdMovies = 'none'  # no such folder: built without movies
} else {
    $missing = $movieNames | Where-Object { -not (Test-Path -LiteralPath (Join-Path $hdMovies "$_.mp4")) }
    if ($missing) { throw "hd-movies\ is missing: $($missing -join ', ') (or pass -NoHdMovies)" }
}

if (-not $NoBuild) {
    pwsh (Join-Path $repo 'src\hook\build.ps1')
    if ($LASTEXITCODE) { throw 'Hook build failed.' }
    pwsh (Join-Path $repo 'src\patcher\build.ps1') -HdMovies $hdMovies
    if ($LASTEXITCODE) { throw 'Installer build failed.' }
}

# The shipped settings must not enable development features or opt-in
# behavior by default. Since 3.0.0 (owner decision 2026-12-11) the Direct3D 11
# renderer, its per-pixel lighting and the upscaled textures are on.
$ini = Get-Content (Join-Path $repo 'artifacts\hook\mw4hook.ini') -Raw
if ($ini -match '(?im)^\s*\[debug\]') { throw 'mw4hook.ini contains a [debug] section.' }
if ($ini -match '(?im)^\s*(mw5|decay|track_pointer|gyro|full_company)\s*=\s*1') { throw 'mw4hook.ini enables an opt-in feature by default.' }
if ($ini -notmatch '(?im)^\s*backend\s*=\s*d3d11') { throw 'mw4hook.ini does not turn on the Direct3D 11 backend.' }
if ($ini -notmatch '(?im)^\s*lighting\s*=\s*1') { throw 'mw4hook.ini does not turn on the per-pixel lighting.' }
if ($ini -match '(?im)^\s*view_distance\s*=\s*([2-9]|\d\d)') { throw 'mw4hook.ini turns on the shelved view distance (#174).' }
if ($ini -match '(?im)^\s*(hd_textures_dir|normal_maps_dir)\s*=') { throw 'mw4hook.ini names a development texture folder.' }

$setup = Join-Path $repo 'artifacts\MW4Mercs-ModernizationPatch-Setup.exe'
if (-not (Test-Path $setup)) { throw "Missing build output: $setup" }
$dist = Join-Path $repo 'dist'
New-Item -ItemType Directory -Path $dist -Force | Out-Null
$out = Join-Path $dist "MW4Mercs-ModernizationPatch-Setup-$version.exe"
Copy-Item $setup $out -Force

Write-Host "Release: $out"
Write-Host ("SHA-256: {0}" -f (Get-FileHash $out -Algorithm SHA256).Hash.ToLowerInvariant())
foreach ($f in 'dinput.dll', 'ddraw.dll', 'mw4hook.ini') {
    Write-Host ('  {0}  {1} (embedded)' -f (Get-FileHash (Join-Path $repo "artifacts\hook\$f") -Algorithm SHA256).Hash.ToLowerInvariant(), $f)
}

# The upscaled textures (issue #69) ship as separate bundle files next to the
# installer (too large for it and for one GitHub release file).
if ($TexturePack) {
    pwsh (Join-Path $PSScriptRoot 'New-Mw4TextureBundles.ps1') -Pack $TexturePack -Normals $NormalMaps -OutDir $dist
    if ($LASTEXITCODE) { throw 'Texture bundles failed.' }
} else {
    $bundles = @(Get-ChildItem -LiteralPath $dist -Filter "MW4Mercs-ModernizationPatch-Textures-$version-*.mw4tex")
    if ($bundles.Count) {
        Write-Host "Texture bundles (not rebuilt): $($bundles.Count) in $dist"
    } else {
        Write-Warning "No texture bundles for $version in $dist (pass -TexturePack and -NormalMaps)"
    }
}
