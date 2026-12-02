[CmdletBinding()]
param(
    # Skip rebuilding (use what is in artifacts\).
    [switch]$NoBuild,
    # Build without the upscaled movies (issue #52). A release needs them.
    [switch]$NoHdMovies,
    # The co-op beta (issue #16): co-op ticked by default, no movies (a small
    # download), "<version>-coop-beta<n>". Output in dist\coop-beta\ with the
    # testers' guide (docs\COOP-BETA.md).
    [switch]$CoopBeta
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
if ($CoopBeta) {
    if ($main -notmatch 'MW4PATCH_VERSION_SUFFIX L"(-coop-beta\d+)"') { throw 'co-op beta suffix not found in src\patcher\main.cpp' }
    $version += $Matches[1]
    $NoHdMovies = $true
}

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
    if ($CoopBeta) {
        pwsh (Join-Path $repo 'src\patcher\build.ps1') -HdMovies $hdMovies -CoopBeta
    } else {
        pwsh (Join-Path $repo 'src\patcher\build.ps1') -HdMovies $hdMovies
    }
    if ($LASTEXITCODE) { throw 'Installer build failed.' }
}

# The shipped settings must not enable development features or opt-in
# behavior by default.
$ini = Get-Content (Join-Path $repo 'artifacts\hook\mw4hook.ini') -Raw
if ($ini -match '(?im)^\s*\[debug\]') { throw 'mw4hook.ini contains a [debug] section.' }
if ($ini -match '(?im)^\s*(mw5|decay|track_pointer|gyro|full_company)\s*=\s*1') { throw 'mw4hook.ini enables an opt-in feature by default.' }
if ($ini -match '(?ims)^\[coop\][^\[]*^\s*enabled\s*=\s*1') { throw 'mw4hook.ini enables the co-op campaign by default.' }

$setup = Join-Path $repo 'artifacts\MW4Mercs-ModernizationPatch-Setup.exe'
if (-not (Test-Path $setup)) { throw "Missing build output: $setup" }
$dist = Join-Path $repo 'dist'
if ($CoopBeta) { $dist = Join-Path $dist 'coop-beta' }
New-Item -ItemType Directory -Path $dist -Force | Out-Null
$out = Join-Path $dist "MW4Mercs-ModernizationPatch-Setup-$version.exe"
Copy-Item $setup $out -Force
if ($CoopBeta) {
    # The testers' guide next to the installer, as plain text.
    $guide = Join-Path $dist "MW4Mercs-CoopBeta-$version-ReadMe.txt"
    Copy-Item (Join-Path $repo 'docs\COOP-BETA.md') $guide -Force
    Write-Host "Guide: $guide"
}

Write-Host "Release: $out"
Write-Host ("SHA-256: {0}" -f (Get-FileHash $out -Algorithm SHA256).Hash.ToLowerInvariant())
foreach ($f in 'dinput.dll', 'ddraw.dll', 'mw4hook.ini') {
    Write-Host ('  {0}  {1} (embedded)' -f (Get-FileHash (Join-Path $repo "artifacts\hook\$f") -Algorithm SHA256).Hash.ToLowerInvariant(), $f)
}
